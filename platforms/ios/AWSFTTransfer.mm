#import "AWSFTTransfer.h"
#include "file_transfer_multipart.h"
#include <charconv>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>

namespace {

// 错误只暴露稳定的状态码，不把 URL、文件名、临时凭证或远端响应带入 NSError。
id failure(ft_status code, NSError **error) {
    if (error) {
        static NSString *const names[] = {
            @"FT_OK", @"FT_INVALID", @"FT_NOT_FOUND", @"FT_CONFLICT", @"FT_STORAGE_ERROR",
            @"FT_OUT_OF_MEMORY", @"FT_INTERNAL", @"FT_TOO_LARGE", @"FT_S3_FAILED",
            @"FT_FILE_ERROR", @"FT_EXPIRED", @"FT_CHANGED", @"FT_UNCERTAIN", @"FT_BUSY"
        };
        NSString *name = code >= 0 && code <= FT_BUSY ? names[code] : @"FT_INTERNAL";
        *error = [NSError errorWithDomain:@"AWSFTTransfer" code:code
                                 userInfo:@{NSLocalizedDescriptionKey: name}];
    }
    return nil;
}

// 先验证完整的十进制表示，再转换到 C ABI 的实际位宽。禁止布尔值、负数、小数和截断。
template <class T>
bool integer(id value, T &out, bool allowString = false) {
    if ([value isKindOfClass:NSNumber.class]) {
        if (CFGetTypeID((__bridge CFTypeRef)value) == CFBooleanGetTypeID()) return false;
        value = [value stringValue];
    } else if (!allowString || ![value isKindOfClass:NSString.class]) {
        return false;
    }
    NSString *text = value;
    if (!text.length || text.length > 20) return false;
    const char *p = text.UTF8String;
    if (!p || *p < '0' || *p > '9' || strlen(p) != text.length) return false;
    auto result = std::from_chars(p, p + text.length, out);
    return result.ec == std::errc{} && result.ptr == p + text.length;
}

// 每次调用独立持有不可变字符串，保证进度回调期间即使调用者修改原字典，C 指针也不会悬空。
struct Inputs {
    ft_s3_target target{};
    ft_transfer_options options{};
    NSMutableArray<NSString *> *strings = [NSMutableArray array];

    const char *text(NSString *value, NSUInteger maxBytes) {
        if (![value isKindOfClass:NSString.class] || !value.length || value.length > maxBytes) return nullptr;
        NSString *copy = [value copy];
        const char *p = copy.UTF8String;
        // C 字符串不能携带内嵌 NUL，拒绝静默截短的对象键、任务 ID 和目录名。
        if (!p || strlen(p) > maxBytes || strlen(p) != [copy lengthOfBytesUsingEncoding:NSUTF8StringEncoding])
            return nullptr;
        [strings addObject:copy];
        return p;
    }

    bool readTarget(NSDictionary *dict) {
        if (![dict isKindOfClass:NSDictionary.class]) return false;
        target.struct_size = sizeof(target);
        target.abi_version = FT_ABI_VERSION;
        target.endpoint = text(dict[@"endpoint"], 270);
        target.region = text(dict[@"region"], 63);
        target.bucket = text(dict[@"bucket"], 63);
        target.object_key = text(dict[@"objectKey"], 1024);
        target.access_key_id = text(dict[@"accessKeyId"], 1024);
        target.secret_access_key = text(dict[@"secretAccessKey"], 4096);
        target.session_token = text(dict[@"sessionToken"], 65536);
        // Apple 后端使用系统信任链。斜杠是 C 参数占位值，宿主不能替换证书目录。
        target.system_ca_directory = "/";
        return target.endpoint && target.region && target.bucket && target.object_key && target.access_key_id &&
               target.secret_access_key && target.session_token &&
               integer(dict[@"expirationUnixSeconds"], target.expiration_unix_seconds, true);
    }

    bool location(NSDictionary *dict, bool needsTask) {
        if (![dict isKindOfClass:NSDictionary.class]) return false;
        NSString *path = dict[@"directory"];
        if (![path isKindOfClass:NSString.class] || ![path hasPrefix:@"/"]) return false;
        // iOS 沙盒可能以 /var 开头。只展开系统别名，用户提供的子路径仍由任务库逐级拒绝符号链接。
        if ([path hasPrefix:@"/var/"] || [path hasPrefix:@"/tmp/"])
            path = [@"/private" stringByAppendingString:path];
        options.struct_size = sizeof(options);
        options.abi_version = FT_ABI_VERSION;
        options.directory = text(path, 4095);
        options.scope = text(dict[@"scope"], 100);
        if (needsTask) options.task_id = text(dict[@"taskId"], 255);
        return options.directory && options.scope && (!needsTask || options.task_id);
    }

    bool readOptions(NSDictionary *dict) {
        return location(dict, true) && integer(dict[@"partBytes"], options.part_bytes) &&
               integer(dict[@"concurrency"], options.concurrency) && integer(dict[@"maxParts"], options.max_parts);
    }
};

// 安全作用域只在本次同步调用内持有。沙盒内 URL 无须额外授权，最终以只读打开结果为准。
struct LocalFile {
    NSURL *scoped = nil;
    int fd = -1;

    ~LocalFile() {
        if (fd >= 0) close(fd);
        [scoped stopAccessingSecurityScopedResource];
    }

    bool source(NSURL *url) {
        if (![url isKindOfClass:NSURL.class] || !url.isFileURL) return false;
        if ([url startAccessingSecurityScopedResource]) scoped = url;
        const char *path = url.fileSystemRepresentation;
        if (!path) return false;
        fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        struct stat info{};
        return fd >= 0 && fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && lseek(fd, 0, SEEK_CUR) >= 0;
    }
};

NSDictionary *progressInfo(const ft_transfer_progress &p) {
    // 将在途字节和已确认字节分开传给界面与 RN。任务快照仍只包含已提交的断点。
    return @{@"totalBytes": @(p.total_bytes).stringValue, @"confirmedBytes": @(p.confirmed_bytes).stringValue,
             @"transferredBytes": @(p.transferred_bytes).stringValue,
             @"transferredParts": @(p.transferred_parts), @"reusedParts": @(p.reused_parts),
             @"peakInFlight": @(p.peak_in_flight), @"completed": @(p.completed != 0), @"etag": @(p.etag)};
}

void notify(AWSFTProgress callback, NSDictionary *info) {
    // 观察者异常不能越过 C 边界或改变已提交的传输结果。
    if (!callback) return;
    try {
        callback(info);
    } catch (...) {}
}

void report(const ft_transfer_progress *progress, void *context) {
    @autoreleasepool {
        notify((__bridge AWSFTProgress)context, progressInfo(*progress));
    }
}

enum class Operation { Upload, Download, Verify };

NSDictionary *transfer(Operation op, NSDictionary *target, NSURL *source, NSString *name,
                       NSDictionary *options, AWSFTProgress progress, NSError **error) {
    Inputs input;
    if (!input.readTarget(target) || !input.readOptions(options)) return failure(FT_INVALID, error);
    ft_transfer_progress out{};
    out.struct_size = sizeof(out);
    out.abi_version = FT_ABI_VERSION;
    // 回调仅在 C 函数返回之前在当前线程调用，保持 block 的强引用直至传输结束。
    __attribute__((objc_precise_lifetime)) AWSFTProgress listener = [progress copy];
    auto callback = listener ? report : nullptr;
    void *context = (__bridge void *)listener;
    ft_status status;
    if (op == Operation::Download) {
        const char *destination = input.text(name, 255);
        if (!destination) return failure(FT_INVALID, error);
        status = ft_s3_download_file_observed(&input.target, destination, &input.options, callback, context, &out);
    } else {
        LocalFile file;
        if (!file.source(source)) return failure(FT_FILE_ERROR, error);
        if (op == Operation::Verify) {
            status = ft_s3_verify_upload_fd(&input.target, file.fd, &input.options, &out);
        } else {
            status = ft_s3_upload_fd_observed(&input.target, file.fd, &input.options, callback, context, &out);
        }
    }
    return status == FT_OK ? progressInfo(out) : failure(status, error);
}

NSDictionary *snapshot(const char *task, const ft_task_view &view) {
    // 句柄下次访问或关闭时字符串失效，在此转换为独立的 Foundation 对象。
    return @{@"taskId": @(task), @"resourceId": @(view.resource_id), @"resultId": @(view.result_id),
             @"direction": view.direction == FT_UPLOAD ? @"upload" : @"download",
             @"intent": view.intent == FT_RUN ? @"run" : view.intent == FT_PAUSE ? @"pause" : @"cancel",
             @"phase": view.phase == FT_ACTIVE ? @"active" : view.phase == FT_FINALIZING ? @"finalizing" : @"succeeded",
             @"totalBytes": @(view.size_bytes).stringValue, @"confirmedBytes": @(view.confirmed_bytes).stringValue,
             @"pendingAck": @(view.pending_ack != 0)};
}

NSDictionary *smallObject(bool put, NSDictionary *target, NSURL *url, NSString *etag,
                          AWSFTProgress progress, NSError **error) {
    Inputs input;
    if (!input.readTarget(target)) return failure(FT_INVALID, error);
    LocalFile file;
    const char *expected = nullptr;
    const char *path = nullptr;
    if (put) {
        if (!file.source(url)) return failure(FT_FILE_ERROR, error);
    } else {
        expected = input.text(etag, 255);
        if (!expected || ![url isKindOfClass:NSURL.class] || !url.isFileURL)
            return failure(FT_INVALID, error);
        path = url.fileSystemRepresentation;
        if (!path) return failure(FT_FILE_ERROR, error);
        file.fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (file.fd < 0) return failure(FT_FILE_ERROR, error);
    }
    ft_s3_result result{};
    result.struct_size = sizeof(result);
    result.abi_version = FT_ABI_VERSION;
    notify(progress, @{@"totalBytes": NSNull.null, @"transferredBytes": @"0",
                       @"confirmedBytes": @"0", @"completed": @NO});
    auto status = put ? ft_s3_put_fd(&input.target, file.fd, &result)
                      : ft_s3_get_fd(&input.target, file.fd, expected, &result);
    if (status != FT_OK) {
        // 失败时仅清理本次新建且仍指向同一 inode 的临时文件。
        struct stat opened{}, current{};
        if (!put && fstat(file.fd, &opened) == 0 && lstat(path, &current) == 0 &&
            opened.st_dev == current.st_dev && opened.st_ino == current.st_ino) unlink(path);
        return failure(status, error);
    }
    NSString *bytes = @(result.bytes).stringValue;
    notify(progress, @{@"totalBytes": bytes, @"transferredBytes": bytes,
                       @"confirmedBytes": bytes, @"completed": @YES});
    return @{@"bytes": @(result.bytes), @"httpStatus": @(result.http_status), @"etag": @(result.etag)};
}

} // namespace

@implementation AWSFTTransfer

+ (NSDictionary *)upload:(NSDictionary *)target source:(NSURL *)url options:(NSDictionary *)options
                progress:(AWSFTProgress)progress error:(NSError **)error {
    return transfer(Operation::Upload, target, url, nil, options, progress, error);
}

+ (NSDictionary *)download:(NSDictionary *)target destination:(NSString *)name options:(NSDictionary *)options
                  progress:(AWSFTProgress)progress error:(NSError **)error {
    return transfer(Operation::Download, target, nil, name, options, progress, error);
}

+ (NSDictionary *)verifyUpload:(NSDictionary *)target source:(NSURL *)url options:(NSDictionary *)options
                        error:(NSError **)error {
    return transfer(Operation::Verify, target, url, nil, options, nil, error);
}

+ (BOOL)cleanup:(NSDictionary *)target options:(NSDictionary *)options error:(NSError **)error {
    Inputs input;
    ft_status status = input.readTarget(target) && input.readOptions(options)
        ? ft_s3_cleanup_cancelled(&input.target, &input.options) : FT_INVALID;
    if (status != FT_OK) failure(status, error);
    return status == FT_OK;
}

+ (id)store:(NSString *)action options:(NSDictionary *)options error:(NSError **)error {
    if (![action isKindOfClass:NSString.class]) return failure(FT_INVALID, error);
    bool pending = [action isEqualToString:@"pending"];
    bool list = pending || [action isEqualToString:@"unfinished"];
    bool acknowledge = [action isEqualToString:@"acknowledge"];
    int intent = [action isEqualToString:@"resume"] ? FT_RUN : [action isEqualToString:@"pause"] ? FT_PAUSE :
                 [action isEqualToString:@"cancel"] ? FT_CANCEL : -1;
    if (!list && !acknowledge && intent < 0 && ![action isEqualToString:@"get"]) return failure(FT_INVALID, error);

    Inputs input;
    if (!input.location(options, !list)) return failure(FT_INVALID, error);
    ft_store *raw = nullptr;
    auto status = ft_store_open(input.options.directory, input.options.scope, &raw);
    if (status != FT_OK) return failure(status, error);
    std::unique_ptr<ft_store, decltype(&ft_store_close)> store(raw, ft_store_close);
    if (list) {
        const char *const *tasks = nullptr;
        uint32_t count = 0;
        status = (pending ? ft_store_pending : ft_store_unfinished)(store.get(), &tasks, &count);
        if (status != FT_OK) return failure(status, error);
        NSMutableArray *ids = [NSMutableArray arrayWithCapacity:count];
        for (uint32_t i = 0; i < count; ++i) [ids addObject:@(tasks[i])];
        return [ids copy];
    }

    const char *task = input.options.task_id;
    if (acknowledge) {
        status = ft_store_acknowledge(store.get(), task);
        return status == FT_OK ? @YES : failure(status, error);
    }
    ft_task_view view{};
    view.struct_size = sizeof(view);
    view.abi_version = FT_ABI_VERSION;
    status = ft_store_get(store.get(), task, &view);
    if (status == FT_OK && intent >= 0) {
        // 同一任务可能被另一个工作线程接管。只提交刚读到的代次，冲突时不覆盖新意图。
        status = ft_store_change(store.get(), task, view.epoch, static_cast<uint32_t>(intent));
        if (status == FT_OK) status = ft_store_get(store.get(), task, &view);
    }
    return status == FT_OK ? snapshot(task, view) : failure(status, error);
}

+ (NSDictionary *)put:(NSDictionary *)target source:(NSURL *)url progress:(AWSFTProgress)progress
                 error:(NSError **)error {
    return smallObject(true, target, url, nil, progress, error);
}

+ (NSDictionary *)get:(NSDictionary *)target destination:(NSURL *)temporaryURL expectedETag:(NSString *)etag
              progress:(AWSFTProgress)progress error:(NSError **)error {
    return smallObject(false, target, temporaryURL, etag, progress, error);
}

@end

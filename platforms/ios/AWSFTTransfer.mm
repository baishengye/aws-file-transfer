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
        NSString *name = code == FT_CANCELED ? @"FT_CANCELED" :
                         code >= 0 && code <= FT_BUSY ? names[code] : @"FT_INTERNAL";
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
    ft_presigned_target presigned{};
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

    // 保留签名原始字节。NSURLComponents 的解码和重组可能破坏查询串签名。
    bool readPresigned(NSDictionary *dict, bool cleanup = false) {
        if (![dict isKindOfClass:NSDictionary.class]) return false;
        presigned.struct_size = sizeof(presigned);
        presigned.abi_version = FT_ABI_VERSION;
        presigned.system_ca_directory = "/";
        presigned.resource_id = text(dict[@"resourceId"], 1024);
        // 入队前拒绝把链接当成稳定标识，避免留下必然无法使用的待办。
        if (!presigned.resource_id || strstr(presigned.resource_id, "://") ||
            strpbrk(presigned.resource_id, "\r\n")) return false;
        if (cleanup) return true; // 本地清理不得要求续签，也不读取已失效的 URL。
        presigned.url = text(dict[@"url"], 32768);
        return presigned.url &&
               (!strncmp(presigned.url, "https://", 8) || !strncmp(presigned.url, "http://", 7));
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

    // 单次上传沿用任务身份和可选票据，无须为分片参数提供占位值。
    bool readPutOptions(NSDictionary *dict) {
        if (!location(dict, true)) return false;
        options.concurrency = 1;
        return (!dict[@"maxParts"] || (integer(dict[@"maxParts"], options.max_parts) && !options.max_parts)) &&
               (!dict[@"ticket"] || (integer(dict[@"ticket"], options.scheduler_ticket) && options.scheduler_ticket));
    }

    bool readOptions(NSDictionary *dict) {
        return location(dict, true) && integer(dict[@"partBytes"], options.part_bytes) &&
               integer(dict[@"concurrency"], options.concurrency) && options.concurrency >= 1 &&
               options.concurrency <= FT_MAX_CONCURRENT_PARTS && integer(dict[@"maxParts"], options.max_parts) &&
               (!dict[@"ticket"] || (integer(dict[@"ticket"], options.scheduler_ticket) && options.scheduler_ticket));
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

template <class Callback, class Value>
void notify(Callback callback, Value info) {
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

enum class Operation { Upload, Download, Presigned, Verify };

NSDictionary *transfer(Operation op, NSDictionary *target, NSURL *source, NSString *name,
                       NSDictionary *options, AWSFTProgress progress, NSError **error) {
    Inputs input;
    const bool byURL = op == Operation::Presigned;
    if (!(byURL ? input.readPresigned(target) : input.readTarget(target)) || !input.readOptions(options))
        return failure(FT_INVALID, error);
    ft_transfer_progress out{};
    out.struct_size = sizeof(out);
    out.abi_version = FT_ABI_VERSION;
    // 回调仅在 C 函数返回之前在当前线程调用，保持 block 的强引用直至传输结束。
    __attribute__((objc_precise_lifetime)) AWSFTProgress listener = [progress copy];
    auto callback = listener ? report : nullptr;
    void *context = (__bridge void *)listener;
    ft_status status;
    if (op == Operation::Download || byURL) {
        const char *destination = input.text(name, 255);
        if (!destination) return failure(FT_INVALID, error);
        status = byURL
            ? ft_s3_download_url_observed(&input.presigned, destination, &input.options, callback, context, &out)
            : ft_s3_download_file_observed(&input.target, destination, &input.options, callback, context, &out);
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

// 只在调度器返回 FT_OK 后转交上下文所有权。回调可从任意一个归还名额的线程进入。
using Ready = void (^)(NSError *);
void schedulerReady(ft_status status, void *data) {
    @autoreleasepool {
        Ready block = (__bridge_transfer Ready)data;
        NSError *error = nil;
        if (status != FT_OK) failure(status, &error);
        try { block(error); } catch (...) {}
    }
}

id queueAction(ft_store *store, NSString *action, const char *task, NSDictionary *options, NSError **error) {
    ft_status status;
    if ([action isEqual:@"queueList"]) {
        const ft_queue_record *rows = nullptr;
        uint32_t count = 0;
        status = ft_store_queue_list(store, &rows, &count);
        if (status != FT_OK) return failure(status, error);
        NSMutableArray *records = [NSMutableArray arrayWithCapacity:count];
        for (uint32_t i = 0; i < count; ++i) {
            [records addObject:@{@"taskId": @(rows[i].task_id), @"paused": @(rows[i].paused != 0),
                @"direction": rows[i].direction == FT_UPLOAD ? @"upload" : @"download"}];
        }
        return [records copy];
    }
    if ([action isEqual:@"queueRemove"]) {
        status = ft_store_queue_remove(store, task);
    } else {
        NSNumber *paused = options[@"paused"];
        if (![paused isKindOfClass:NSNumber.class] ||
            CFGetTypeID((__bridge CFTypeRef)paused) != CFBooleanGetTypeID()) return failure(FT_INVALID, error);
        if ([action isEqual:@"queuePause"]) {
            status = ft_store_queue_pause(store, task, paused.boolValue);
        } else {
            NSString *direction = options[@"direction"];
            if (![direction isEqual:@"upload"] && ![direction isEqual:@"download"]) return failure(FT_INVALID, error);
            status = ft_store_queue_add(store, task, [direction isEqual:@"upload"] ? FT_UPLOAD : FT_DOWNLOAD,
                                        paused.boolValue);
        }
    }
    return status == FT_OK ? @YES : failure(status, error);
}

} // namespace

@implementation AWSFTTransfer

+ (NSDictionary *)schedule:(NSDictionary *)request error:(NSError **)error {
    if (![request isKindOfClass:NSDictionary.class]) return failure(FT_INVALID, error);
    NSString *op = request[@"op"];
    uint64_t ticket = 0;
    ft_status status;
    if ([op isEqual:@"stats"]) {
        uint32_t running = 0, waiting = 0, reserved = 0;
        ft_scheduler_stats(&running, &waiting, &reserved);
        return @{@"running": @(running), @"waiting": @(waiting), @"reservedRequests": @(reserved)};
    }
    if ([op isEqual:@"configure"]) {
        // 省略配置时恢复默认名额。只设置总文件数时，任一方向都可用满总预算。
        uint32_t files = 2, parts = 2, requests = 2;
        if ((request[@"files"] && !integer(request[@"files"], files)) ||
            (request[@"parts"] && !integer(request[@"parts"], parts)) ||
            (request[@"requests"] && !integer(request[@"requests"], requests))) return failure(FT_INVALID, error);
        uint32_t uploads = files, downloads = files;
        if ((request[@"uploads"] && !integer(request[@"uploads"], uploads)) ||
            (request[@"downloads"] && !integer(request[@"downloads"], downloads))) return failure(FT_INVALID, error);
        status = ft_scheduler_configure_ex(files, parts, requests, uploads, downloads);
    } else if ([op isEqual:@"claimUrlUpload"]) {
        Inputs input;
        if (!input.readPutOptions(request[@"options"])) return failure(FT_INVALID, error);
        status = ft_scheduler_claim_url_upload(&input.options, input.text(request[@"url"], 32768), &ticket);
        return status == FT_OK ? @{@"ticket": @(ticket)} : failure(status, error);
    } else if ([op isEqual:@"claim"]) {
        Inputs input;
        NSDictionary *options = request[@"options"];
        if (!input.location(options, true) || !integer(options[@"concurrency"], input.options.concurrency))
            return failure(FT_INVALID, error);
        NSString *direction = request[@"direction"];
        if ([direction isEqual:@"upload"]) {
            status = ft_scheduler_claim(&input.options, FT_UPLOAD, input.text(request[@"endpoint"], 270),
                input.text(request[@"bucket"], 63), input.text(request[@"objectKey"], 1024), nullptr, &ticket);
        } else if ([direction isEqual:@"download"]) {
            status = ft_scheduler_claim(&input.options, FT_DOWNLOAD, nullptr, nullptr, nullptr,
                                        input.text(request[@"destination"], 255), &ticket);
        } else {
            return failure(FT_INVALID, error);
        }
        return status == FT_OK ? @{@"ticket": @(ticket)} : failure(status, error);
    } else {
        if (!integer(request[@"ticket"], ticket) || !ticket) return failure(FT_INVALID, error);
        if ([op isEqual:@"withdraw"]) return @{@"withdrawn": @(ft_scheduler_withdraw(ticket) == FT_OK)};
        if ([op isEqual:@"cancelUrlUpload"]) {
            status = ft_scheduler_cancel_url_upload(ticket);
            if (status == FT_CONFLICT || status == FT_NOT_FOUND) return @{@"canceled": @NO};
            return status == FT_OK ? @{@"canceled": @YES} : failure(status, error);
        }
        if ([op isEqual:@"enqueue"]) {
            // 在同一次调度中取得等待标记，避免用全局统计推断单个任务的状态。
            uint32_t queued = 0;
            status = ft_scheduler_enqueue_ex(ticket, &queued);
            return status == FT_OK ? @{@"queued": @(queued != 0)} : failure(status, error);
        }
        if ([op isEqual:@"finish"]) status = ft_scheduler_finish(ticket);
        else if ([op isEqual:@"release"]) status = ft_scheduler_release(ticket);
        else return failure(FT_INVALID, error);
    }
    return status == FT_OK ? @{} : failure(status, error);
}

+ (void)whenReady:(NSNumber *)ticket completion:(Ready)completion {
    if (!completion) return;
    uint64_t value = 0;
    void *data = (__bridge_retained void *)[completion copy];
    ft_status status = integer(ticket, value) && value
        ? ft_scheduler_on_ready(value, schedulerReady, data) : FT_INVALID;
    if (status != FT_OK) schedulerReady(status, data);
}

+ (NSDictionary *)upload:(NSDictionary *)target source:(NSURL *)url options:(NSDictionary *)options
                progress:(AWSFTProgress)progress error:(NSError **)error {
    return transfer(Operation::Upload, target, url, nil, options, progress, error);
}

+ (NSDictionary *)uploadByURL:(NSString *)url source:(NSURL *)file
                      headers:(NSDictionary<NSString *, NSString *> *)headers options:(NSDictionary *)options
                     progress:(AWSFTProgress)progress error:(NSError **)error {
    Inputs input;
    if (!input.readPutOptions(options) || (headers && ![headers isKindOfClass:NSDictionary.class]) ||
        headers.count > 32) return failure(FT_INVALID, error);
    // 只借用本次调用的文件和授权。签名路径、查询串与头字段均不经过 URL 组件重组。
    input.presigned = {sizeof(ft_presigned_target), FT_ABI_VERSION, input.text(url, 32768), nullptr, "/"};
    if (!input.presigned.url) return failure(FT_INVALID, error);
    const char *fields[64];
    uint32_t count = 0;
    for (NSString *name in headers) {
        const char *key = input.text(name, 128);
        const char *value = input.text(headers[name], 8192);
        if (!key || !value || count >= 64) return failure(FT_INVALID, error);
        fields[count++] = key;
        fields[count++] = value;
    }
    LocalFile source;
    if (!source.source(file)) return failure(FT_FILE_ERROR, error);
    ft_transfer_progress out{};
    out.struct_size = sizeof(out);
    out.abi_version = FT_ABI_VERSION;
    __attribute__((objc_precise_lifetime)) AWSFTProgress listener = [progress copy];
    auto status = ft_s3_upload_url_fd_observed(&input.presigned, source.fd, count ? fields : nullptr, count,
        &input.options, listener ? report : nullptr, (__bridge void *)listener, &out);
    return status == FT_OK ? progressInfo(out) : failure(status, error);
}

+ (NSDictionary *)download:(NSDictionary *)target destination:(NSString *)name options:(NSDictionary *)options
                  progress:(AWSFTProgress)progress error:(NSError **)error {
    return transfer(Operation::Download, target, nil, name, options, progress, error);
}

+ (NSDictionary *)downloadByURL:(NSDictionary *)target destination:(NSString *)name options:(NSDictionary *)options
                       progress:(AWSFTProgress)progress error:(NSError **)error {
    return transfer(Operation::Presigned, target, nil, name, options, progress, error);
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

+ (BOOL)cleanupByURL:(NSDictionary *)target options:(NSDictionary *)options error:(NSError **)error {
    Inputs input;
    ft_status status = input.readPresigned(target, true) && input.readOptions(options)
        ? ft_s3_cleanup_url(&input.presigned, &input.options) : FT_INVALID;
    if (status != FT_OK) failure(status, error);
    return status == FT_OK;
}

+ (id)store:(NSString *)action options:(NSDictionary *)options error:(NSError **)error {
    if (![action isKindOfClass:NSString.class]) return failure(FT_INVALID, error);
    bool pending = [action isEqualToString:@"pending"];
    bool queue = [@[@"queueAdd", @"queuePause", @"queueRemove", @"queueList"] containsObject:action];
    bool list = pending || [action isEqualToString:@"unfinished"] || [action isEqualToString:@"queueList"];
    bool acknowledge = [action isEqualToString:@"acknowledge"];
    int intent = [action isEqualToString:@"resume"] ? FT_RUN : [action isEqualToString:@"pause"] ? FT_PAUSE :
                 [action isEqualToString:@"cancel"] ? FT_CANCEL : -1;
    if (!queue && !list && !acknowledge && intent < 0 && ![action isEqualToString:@"get"]) return failure(FT_INVALID, error);

    Inputs input;
    if (!input.location(options, !list)) return failure(FT_INVALID, error);
    ft_store *raw = nullptr;
    auto status = ft_store_open(input.options.directory, input.options.scope, &raw);
    if (status != FT_OK) return failure(status, error);
    std::unique_ptr<ft_store, decltype(&ft_store_close)> store(raw, ft_store_close);
    if (queue) return queueAction(store.get(), action, input.options.task_id, options, error);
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

// 句柄只负责一次调用的参数、回调和控制顺序。名额、目标排他及待办都由共享核心管理。
@implementation AWSFTManagedTask {
    uint64_t _ticket;
    NSDictionary *_options;
    NSDictionary *_target;
    NSURL *_source;
    NSString *_destination;
    BOOL _byURL;
    BOOL _paused;
    BOOL _cancelled;
    BOOL _inFlight;
    BOOL _executing;
    dispatch_group_t _firstEvent;
    dispatch_queue_t _events;
    AWSFTStateChange _onStateChange;
}

- (instancetype)initWithTicket:(uint64_t)ticket {
    if ((self = [super init])) {
        _ticket = ticket;
        // 同一文件的排队通知、传输和完成回调依次执行。等待名额时不占用线程。
        _events = dispatch_queue_create_with_target("io.awsft.task", DISPATCH_QUEUE_SERIAL,
                                                   dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
    }
    return self;
}

// 以下异步通知在持锁期间提交，只捕获当前监听器和状态，用户代码不在锁内运行。
- (void)postState:(NSString *)state {
    AWSFTStateChange listener = _onStateChange;
    if (listener) dispatch_async(_events, ^{ notify(listener, state); });
}

- (AWSFTStateChange)onStateChange {
    @synchronized (self) { return _onStateChange; }
}

- (void)setOnStateChange:(AWSFTStateChange)listener {
    @synchronized (self) {
        if (!_ticket) return;
        _onStateChange = [listener copy];
        if (_paused && !_inFlight && !_cancelled) [self postState:@"paused"];
    }
}

- (void)dealloc {
    // 正在执行或等待通知时有回调持有本实例，只有空闲实例才能到达这里。
    if (_ticket) ft_scheduler_release(_ticket);
}

- (BOOL)recordPause:(BOOL)paused error:(NSError **)error {
    NSMutableDictionary *fields = [_options mutableCopy];
    fields[@"paused"] = @(paused);
    return [AWSFTTransfer store:@"queuePause" options:fields error:error] != nil;
}

+ (instancetype)open:(NSDictionary *)target source:(NSURL *)source destination:(NSString *)name
               byURL:(BOOL)byURL options:(NSDictionary *)options restore:(BOOL)restore error:(NSError **)error {
    Inputs input;
    if (!(byURL ? input.readPresigned(target) : input.readTarget(target)) ||
        !input.readOptions(options) || options[@"ticket"] ||
        input.options.part_bytes < (source ? 5u * 1024 * 1024 : 256u * 1024) ||
        input.options.part_bytes > 8u * 1024 * 1024 || input.options.max_parts > 10000)
        return failure(FT_INVALID, error);
    uint64_t ticket = 0;
    auto status = source
        ? ft_scheduler_claim(&input.options, FT_UPLOAD, input.target.endpoint, input.target.bucket,
                             input.target.object_key, nullptr, &ticket)
        : ft_scheduler_claim(&input.options, FT_DOWNLOAD, nullptr, nullptr, nullptr, input.text(name, 255), &ticket);
    if (status != FT_OK) return failure(status, error);

    AWSFTManagedTask *task = [[self alloc] initWithTicket:ticket];
    // 只复制已校验的字段，外部字典或可变字符串的修改不能改变已排队的任务。
    NSString *direction = source ? @"upload" : @"download";
    task->_options = @{@"directory": @(input.options.directory), @"scope": @(input.options.scope),
        @"taskId": @(input.options.task_id), @"direction": direction, @"paused": @NO, @"ticket": @(ticket),
        @"partBytes": @(input.options.part_bytes), @"concurrency": @(input.options.concurrency),
        @"maxParts": @(input.options.max_parts)};
    task->_byURL = byURL;
    task->_target = byURL
        ? @{@"url": @(input.presigned.url), @"resourceId": @(input.presigned.resource_id)}
        : @{@"endpoint": @(input.target.endpoint), @"region": @(input.target.region),
        @"bucket": @(input.target.bucket), @"objectKey": @(input.target.object_key),
        @"accessKeyId": @(input.target.access_key_id), @"secretAccessKey": @(input.target.secret_access_key),
        @"sessionToken": @(input.target.session_token), @"expirationUnixSeconds": @(input.target.expiration_unix_seconds)};
    task->_source = [source copy];
    task->_destination = [name copy];

    if (!restore) {
        if (![AWSFTTransfer store:@"queueAdd" options:task->_options error:error]) return nil;
        return task;
    }
    NSArray *rows = [AWSFTTransfer store:@"queueList" options:task->_options error:error];
    if (!rows) return nil;
    NSDictionary *record = nil;
    for (NSDictionary *row in rows) {
        if ([row[@"taskId"] isEqual:task->_options[@"taskId"]]) { record = row; break; }
    }
    if (!record) return failure(FT_NOT_FOUND, error);
    if (![record[@"direction"] isEqual:direction]) return failure(FT_CONFLICT, error);
    // 可能在传输成功后、删除待办前退出。不能自动重放成功或合并结果未知的上传。
    NSError *reason = nil;
    NSDictionary *row = [AWSFTTransfer store:@"get" options:task->_options error:&reason];
    if (!row && reason.code != FT_NOT_FOUND) return failure((ft_status)reason.code, error);
    if (row && (![row[@"direction"] isEqual:direction] || [row[@"phase"] isEqual:@"succeeded"] ||
                [row[@"intent"] isEqual:@"cancel"])) return failure(FT_CONFLICT, error);
    if (source && [row[@"phase"] isEqual:@"finalizing"]) return failure(FT_UNCERTAIN, error);
    task->_paused = [record[@"paused"] boolValue] || [row[@"intent"] isEqual:@"pause"];
    return task;
}

+ (instancetype)upload:(NSDictionary *)target source:(NSURL *)url options:(NSDictionary *)options
               restore:(BOOL)restore error:(NSError **)error {
    if (![url isKindOfClass:NSURL.class] || !url.isFileURL) return failure(FT_INVALID, error);
    return [self open:target source:url destination:nil byURL:NO options:options restore:restore error:error];
}

+ (instancetype)download:(NSDictionary *)target destination:(NSString *)name options:(NSDictionary *)options
                 restore:(BOOL)restore error:(NSError **)error {
    return [self open:target source:nil destination:name byURL:NO options:options restore:restore error:error];
}

+ (instancetype)downloadByURL:(NSDictionary *)target destination:(NSString *)name options:(NSDictionary *)options
                      restore:(BOOL)restore error:(NSError **)error {
    return [self open:target source:nil destination:name byURL:YES options:options restore:restore error:error];
}

// 等待时可能还没创建分片任务，只需操作待办。已进入传输时先等首次回调或同步调用退出。
- (BOOL)change:(NSString *)intent error:(NSError **)error {
    NSError *reason = nil;
    NSDictionary *row = [AWSFTTransfer store:@"get" options:_options error:&reason];
    if (_executing && !row && reason.code == FT_NOT_FOUND) {
        // 只在首次文件指纹计算或远端元数据探测期间走这条路径。工作线程先发信号再获取实例锁，
        // 这样这里能安全重试一次，也不会漏掉刚刚创建的任务行。
        dispatch_group_wait(_firstEvent, DISPATCH_TIME_FOREVER);
        reason = nil;
        row = [AWSFTTransfer store:@"get" options:_options error:&reason];
    }
    if (!row && reason.code == FT_NOT_FOUND) return YES;
    if (!row) {
        if (error) *error = reason;
        return NO;
    }
    if ([row[@"intent"] isEqual:intent] || ([intent isEqual:@"resume"] && [row[@"intent"] isEqual:@"run"]))
        return YES;
    return [AWSFTTransfer store:intent options:_options error:error] != nil;
}

// 释放资源不等于用户主动关闭，成功、失败、取消都只发出各自的结果。
- (BOOL)releaseTicket:(NSError **)error {
    ft_status status = _inFlight ? FT_BUSY : ft_scheduler_release(_ticket);
    if (status != FT_OK) { failure(status, error); return NO; }
    _ticket = 0;
    _target = nil;
    _source = nil;
    _options = nil;
    _destination = nil;
    _onStateChange = nil;
    return YES;
}

- (BOOL)close:(NSError **)error {
    @synchronized (self) {
        if (!_ticket) return YES;
        AWSFTStateChange listener = _onStateChange;
        if (![self releaseTicket:error]) return NO;
        if (listener) dispatch_async(_events, ^{ notify(listener, @"closed"); });
        return YES;
    }
}

- (BOOL)cleanCancelled:(NSError **)error {
    NSError *reason = nil;
    NSDictionary *row = [AWSFTTransfer store:@"get" options:_options error:&reason];
    if (!row && reason.code != FT_NOT_FOUND) {
        if (error) *error = reason;
        return NO;
    }
    if (row) {
        BOOL cleaned = _byURL ? [AWSFTTransfer cleanupByURL:_target options:_options error:error]
                              : [AWSFTTransfer cleanup:_target options:_options error:error];
        if (!cleaned) return NO;
    }
    if (![AWSFTTransfer store:@"queueRemove" options:_options error:error]) return NO;
    return [self releaseTicket:error];
}

- (BOOL)pause:(NSError **)error {
    @synchronized (self) {
        if (!_ticket || _cancelled) { failure(FT_CONFLICT, error); return NO; }
        if (![self change:@"pause" error:error]) return NO;
        BOOL changed = !_paused;
        _paused = YES;
        if (_inFlight) ft_scheduler_withdraw(_ticket);
        if (![self recordPause:YES error:error]) return NO;
        if (!_inFlight && changed) [self postState:@"paused"];
        return YES;
    }
}

- (BOOL)cancel:(NSError **)error {
    @synchronized (self) {
        if (!_ticket) { failure(FT_CONFLICT, error); return NO; }
        if (![self change:@"cancel" error:error]) return NO;
        _cancelled = YES;
        if (!_inFlight) {
            AWSFTStateChange listener = _onStateChange;
            if (![self cleanCancelled:error]) return NO;
            if (listener) dispatch_async(_events, ^{ notify(listener, @"canceled"); });
            return YES;
        }
        // 释放同步 C 调用持有的文件与任务锁后才可以清理。
        ft_scheduler_withdraw(_ticket);
        return YES;
    }
}

// 同步传输固定在本任务串行队列上执行。调度、控制和状态派发共用一条处理路径。
- (NSDictionary *)transferWithProgress:(AWSFTProgress)progress error:(NSError **)error {
    if (_byURL)
        return [AWSFTTransfer downloadByURL:_target destination:_destination options:_options
                                   progress:progress error:error];
    return _source ? [AWSFTTransfer upload:_target source:_source options:_options progress:progress error:error]
                   : [AWSFTTransfer download:_target destination:_destination options:_options
                                    progress:progress error:error];
}

- (void)run:(NSError *)reason progress:(AWSFTProgress)progress
 completion:(void (^)(NSDictionary *, NSError *))completion {
    AWSFTStateChange running = nil;
    @synchronized (self) {
        if (!reason && !_paused && !_cancelled) running = _onStateChange;
    }
    // running 允许同步暂停或取消。此时尚未开启首条进度等待，避免回调等待自己。
    notify(running, @"running");
    @synchronized (self) {
        if (!reason && (_paused || _cancelled)) failure(FT_CONFLICT, &reason);
        _executing = !reason;
        if (_executing) {
            _firstEvent = dispatch_group_create();
            dispatch_group_enter(_firstEvent);
        }
    }
    NSDictionary *result = nil;
    if (!reason) {
        // 同步调用与它的进度回调只在本工作线程执行，首个事件与提前退出共用同一通知。
        dispatch_group_t ready = _firstEvent;
        __block BOOL started = NO;
        void (^signal)(void) = ^{
            if (!started) {
                started = YES;
                dispatch_group_leave(ready);
            }
        };
        AWSFTProgress report = ^(NSDictionary *event) {
            signal();
            @synchronized (self) {
                if (self->_paused || self->_cancelled) return;
            }
            // 宿主监听器在实例锁外运行，可以从回调内暂停。
            notify(progress, event);
        };
        result = [self transferWithProgress:report error:&reason];
        signal();
    }
    NSString *state = @"failed";
    AWSFTStateChange listener = nil;
    @synchronized (self) {
        listener = _onStateChange;
        _executing = _inFlight = NO;
        _firstEvent = nil;
        ft_scheduler_finish(_ticket);
        if (_cancelled) {
            if ([self cleanCancelled:&reason]) {
                state = @"canceled";
                failure(FT_CONFLICT, &reason);
            }
            result = nil;
        } else if (_paused) {
            state = @"paused";
            failure(FT_CONFLICT, &reason);
            result = nil;
        } else if ([result[@"completed"] boolValue]) {
            if (![AWSFTTransfer store:@"queueRemove" options:_options error:&reason]) result = nil;
            else state = @"completed";
            [self releaseTicket:nil];
        } else if (reason) {
            // 失败保留待办。续签后由宿主以 restore:YES 和新的凭证重新打开。
            [self releaseTicket:nil];
        } else {
            // maxParts 用完时只结束本轮，不释放任务或伪造完成。
            state = @"partial";
        }
    }
    notify(listener, state);
    completion(result, reason);
}

- (BOOL)startWithProgress:(AWSFTProgress)progress completion:(void (^)(NSDictionary *, NSError *))completion
                    error:(NSError **)error {
    @synchronized (self) {
        if (!completion) { failure(FT_INVALID, error); return NO; }
        if (!_ticket || _cancelled) { failure(FT_CONFLICT, error); return NO; }
        if (_inFlight) { failure(FT_BUSY, error); return NO; }
        if (_paused) {
            if (![self change:@"resume" error:error] || ![self recordPause:NO error:error]) return NO;
            _paused = NO;
        }
        uint32_t queued = 0;
        ft_status status = ft_scheduler_enqueue_ex(_ticket, &queued);
        if (status != FT_OK) { failure(status, error); return NO; }
        _inFlight = YES;
        // 获准通知可能同步到达，先把真实的等待事件放入同一串行队列。
        if (queued) [self postState:@"queued"];
        [AWSFTTransfer whenReady:@(_ticket) completion:^(NSError *reason) {
            dispatch_async(self->_events, ^{
                [self run:reason progress:progress completion:completion];
            });
        }];
        return YES;
    }
}

@end

#import "ManualTransfer.h"
#import <AWSFTDiagnostics/AWSFTDiagnostics.h>
#import <CommonCrypto/CommonDigest.h>
#import <fcntl.h>
#import <sys/stat.h>
#import <unistd.h>

static const int64_t Part = 5 * 1024 * 1024;
static NSString *const Destination = @"download.bin";

/// 始终分块读取。拒绝目录、管道、超出片数上限的文件和读取期间发生的变更。
static NSData *Digest(int fd, int64_t *length) {
    struct stat before, after;
    if (fstat(fd, &before) || !S_ISREG(before.st_mode) ||
        before.st_size <= 0 || before.st_size > Part * 10000) return nil;
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    uint8_t buffer[64 * 1024];
    for (off_t offset = 0; offset < before.st_size;) {
        ssize_t n = pread(fd, buffer, MIN(sizeof buffer, (size_t)(before.st_size - offset)), offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return nil;
        CC_SHA256_Update(&ctx, buffer, (CC_LONG)n);
        offset += n;
    }
    if (fstat(fd, &after) || before.st_size != after.st_size ||
        before.st_mtimespec.tv_sec != after.st_mtimespec.tv_sec ||
        before.st_mtimespec.tv_nsec != after.st_mtimespec.tv_nsec) return nil;
    uint8_t bytes[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(bytes, &ctx);
    *length = before.st_size;
    return [NSData dataWithBytes:bytes length:sizeof bytes];
}

static NSData *Fingerprint(NSURL *url, int64_t *length) {
    BOOL scoped = [url startAccessingSecurityScopedResource];
    __block NSData *hash = nil;
    NSFileCoordinator *coordinator = [[NSFileCoordinator alloc] initWithFilePresenter:nil];
    [coordinator coordinateReadingItemAtURL:url options:0 error:nil byAccessor:^(NSURL *item) {
        int fd = open(item.fileSystemRepresentation, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
        if (fd >= 0) {
            hash = Digest(fd, length);
            close(fd);
        }
    }];
    if (scoped) [url stopAccessingSecurityScopedResource];
    return hash;
}

static BOOL Generate(NSURL *url) {
    int fd = open(url.fileSystemRepresentation, O_CREAT | O_WRONLY | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return NO;
    uint8_t block[64 * 1024];
    size_t left = 13 * 1024 * 1024;
    while (left > 0) {
        arc4random_buf(block, sizeof block);
        ssize_t n = write(fd, block, MIN(left, sizeof block));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        left -= n;
    }
    return close(fd) == 0 && left == 0;
}

/// 不将路径、服务端响应或凭证写入界面与日志。
static NSString *Advice(NSError *error) {
    NSString *code = error.localizedDescription;
    if ([code isEqual:@"FT_UNCERTAIN"]) return @"合并结果未知。请核实远端内容，避免重复合并。";
    if ([code isEqual:@"FT_CHANGED"]) return @"原文件或对象已变化，请清理后重试。";
    if ([code isEqual:@"FT_EXPIRED"]) return @"临时凭证过期，请重试以重新获取。";
    if ([code isEqual:@"FT_FILE_ERROR"] || [code isEqual:@"FT_STORAGE_ERROR"])
        return @"请检查文件权限与设备空间。";
    return @"请求未完成，请检查服务和网络后重试。";
}

/// 速度和剩余时间跟随分片内的传输量。恢复时排除原断点，重试回退时重新采样。
static AWSFTProgress Observe(BOOL upload, ManualUpdate update) {
    __block int64_t base = -1, previous = -1;
    __block NSTimeInterval start = 0;
    return ^(NSDictionary *progress) {
        int64_t bytes = [progress[@"transferredBytes"] longLongValue];
        NSTimeInterval now = NSProcessInfo.processInfo.systemUptime;
        if (base < 0 || bytes < previous) {
            base = bytes;
            start = now;
        }
        previous = bytes;
        double speed = now > start && bytes > base ? (bytes - base) / (now - start) : -1;
        NSString *status = upload ? @"上传中" : @"下载中";
        if (bytes == [progress[@"totalBytes"] longLongValue]) {
            // 所有在途数据都已送出或收到，仍需等待分片确认、合并或文件发布。
            status = upload ? @"正在确认上传结果" : @"正在保存下载文件";
        }
        update(status, bytes, speed);
    };
}

@implementation ManualTransfer {
    BOOL _play, _ownsRemote, _downloaded;
    NSString *_run;
    NSURL *_directory, *_source;
    NSData *_digest;
}

- (instancetype)initWithPlay:(BOOL)play {
    if ((self = [super init])) {
        _play = play;
        _run = [NSUUID.UUID.UUIDString.lowercaseString stringByReplacingOccurrencesOfString:@"-" withString:@""];
    }
    return self;
}

- (BOOL)prepare:(NSURL *)source {
    NSURL *parent = NSFileManager.defaultManager.temporaryDirectory.URLByResolvingSymlinksInPath;
    NSURL *folder = [parent URLByAppendingPathComponent:[@"manual-" stringByAppendingString:_run] isDirectory:YES];
    if (![NSFileManager.defaultManager createDirectoryAtURL:folder withIntermediateDirectories:NO
                                                attributes:@{ NSFilePosixPermissions: @0700 } error:nil]) return NO;
    _directory = folder;
    _source = source ?: [folder URLByAppendingPathComponent:@"sample.bin"];
    if ((source || Generate(_source)) && (_digest = Fingerprint(_source, &_length))) {
        _name = source ? source.lastPathComponent : @"示例文件.bin";
        return YES;
    }
    [self cleanup];
    return NO;
}

- (NSDictionary *)options:(BOOL)upload {
    // 为公网服务缩短单次下载区间，较大文件仍不超过一万个区间。
    int64_t part = !upload && _play ? MAX(256 * 1024, (_length + 9999) / 10000) : Part;
    return @{@"directory": _directory.path, @"scope": @"manual",
             @"taskId": [_run stringByAppendingString:upload ? @"-up" : @"-down"],
             @"partBytes": @(part), @"concurrency": @2, @"maxParts": @0};
}

- (NSString *)upload:(ManualUpdate)update {
    int64_t length = 0;
    if (![_digest isEqual:Fingerprint(_source, &length)] || length != _length)
        return @"原文件已变化或无法访问，请清理并重选。";

    update(@"正在申请临时凭证", -1, -1);
    NSDictionary *target = [AWSFTFixture targetForRun:_run play:_play create:!_ownsRemote];
    if (!target) return @"无法连接或创建测试目标，请检查服务后重试。";
    // 只有本轮建桶收到肯定答复，清理时才能操作远端对象。
    _ownsRemote = YES;
    NSError *error = nil;
    NSDictionary *result;
    if (_uncertain) {
        update(@"正在核实远端内容", -1, -1);
        result = [AWSFTTransfer verifyUpload:target source:_source options:[self options:YES] error:&error];
    } else {
        result = [AWSFTTransfer upload:target source:_source options:[self options:YES]
                               progress:Observe(YES, update) error:&error];
    }
    if (![result[@"completed"] boolValue] || [result[@"confirmedBytes"] longLongValue] != _length) {
        if ([error.localizedDescription isEqual:@"FT_UNCERTAIN"]) _uncertain = YES;
        return Advice(error);
    }
    _uploaded = YES;
    _uncertain = NO;
    return nil;
}

- (NSString *)download:(ManualUpdate)update {
    if (!_downloaded) {
        NSDictionary *target = [AWSFTFixture targetForRun:_run play:_play create:NO];
        if (!target) return @"无法获取临时凭证，请检查服务后重试。";
        NSError *error = nil;
        NSDictionary *result = [AWSFTTransfer download:target destination:Destination options:[self options:NO]
                                             progress:Observe(NO, update) error:&error];
        if (![result[@"completed"] boolValue]) return Advice(error);
        _downloaded = YES;
    }
    update(@"正在校验 SHA-256", _length, -1);
    int64_t length = 0;
    if (![_digest isEqual:Fingerprint([_directory URLByAppendingPathComponent:Destination], &length)]
        || length != _length) return @"校验失败，请清理后重新测试。";
    if (![AWSFTTransfer store:@"acknowledge" options:[self options:YES] error:nil] ||
        ![AWSFTTransfer store:@"acknowledge" options:[self options:NO] error:nil])
        return @"任务确认失败，请重试。";
    _verified = YES;
    update(@"校验通过，正在清理", _length, -1);
    return [self cleanup] ? nil : @"临时数据可能仍然保留，请重试清理。";
}

- (BOOL)cleanup {
    _cleanupPending = YES;
    if (_ownsRemote) {
        if (!_uploaded && !_uncertain) {
            NSDictionary *up = [self options:YES];
            NSArray *tasks = [AWSFTTransfer store:@"unfinished" options:up error:nil];
            if (!tasks) return NO;
            if ([tasks containsObject:up[@"taskId"]]) {
                // 若中止失败必须保留本地 uploadId，便于下次清理。
                if (![AWSFTTransfer store:@"cancel" options:up error:nil]) return NO;
                NSDictionary *target = [AWSFTFixture targetForRun:_run play:_play create:NO];
                if (!target || ![AWSFTTransfer cleanup:target options:up error:nil]) return NO;
            }
        }
        if (![AWSFTFixture cleanupRun:_run play:_play]) return NO;
        _ownsRemote = NO;
    }
    // 仅清理本次创建的随机目录，绝不删除所选原文件。
    if (_directory && ![NSFileManager.defaultManager removeItemAtURL:_directory error:nil]) return NO;
    _directory = nil;
    _source = nil;
    _digest = nil;
    _cleanupPending = NO;
    return YES;
}
@end

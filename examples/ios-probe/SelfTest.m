// 仅编入模拟器诊断应用。每个阶段由 simctl 启动独立进程，进程间只保留本轮文件和 SDK 断点。
#import <Foundation/Foundation.h>
#import <CommonCrypto/CommonDigest.h>
#import <AWSFTDiagnostics/AWSFTDiagnostics.h>

#if !TARGET_OS_SIMULATOR
#error The probe must run on an iOS Simulator.
#endif

static const NSUInteger Total = 13 * 1024 * 1024;
static const NSUInteger Part = 5 * 1024 * 1024;
static NSString *const Download = @"verified.bin";

static NSDictionary *Options(NSURL *root, NSString *task, BOOL first) {
    return @{@"directory": root.path, @"scope": @"probe", @"taskId": task,
             @"partBytes": @(Part), @"concurrency": first ? @1 : @2, @"maxParts": first ? @1 : @0};
}

static id Store(NSString *action, NSDictionary *options) {
    return [AWSFTTransfer store:action options:options error:nil];
}

// 与其他移动端使用相同的合成模式，按偏移写入，避免重复数据掩盖分段偏移错误。
static BOOL Generate(NSURL *url, NSString *run, NSUInteger length) {
    const char *seed = run.UTF8String;
    NSMutableData *data = [NSMutableData dataWithLength:length];
    uint8_t *bytes = data.mutableBytes;
    for (NSUInteger i = 0; i < length; ++i)
        bytes[i] = (uint8_t)(seed[i % 32] ^ (i % 251) ^ (i >> 16));
    return [data writeToURL:url options:NSDataWritingWithoutOverwriting error:nil];
}

static NSData *Digest(NSURL *url, NSUInteger length) {
    NSData *data = [NSData dataWithContentsOfURL:url options:NSDataReadingMappedIfSafe error:nil];
    if (data.length != length) return nil;
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(data.bytes, (CC_LONG)data.length, digest);
    return [NSData dataWithBytes:digest length:sizeof(digest)];
}

static BOOL Paused(NSDictionary *options) {
    NSDictionary *row = Store(@"get", options);
    return [Store(@"unfinished", options) isEqual:@[options[@"taskId"]]] &&
           [row[@"taskId"] isEqual:options[@"taskId"]] && [row[@"direction"] isEqual:options[@"taskId"]] &&
           [row[@"phase"] isEqual:@"active"] && [row[@"intent"] isEqual:@"pause"] &&
           [row[@"confirmedBytes"] isEqual:@(Part).stringValue] && [row[@"pendingAck"] isEqual:@NO];
}

static BOOL Completed(NSDictionary *options, NSString *result, BOOL pending) {
    NSDictionary *row = Store(@"get", options);
    return [row[@"taskId"] isEqual:options[@"taskId"]] && [row[@"direction"] isEqual:options[@"taskId"]] &&
           [row[@"phase"] isEqual:@"succeeded"] && [row[@"pendingAck"] isEqual:@(pending)] &&
           [row[@"confirmedBytes"] isEqual:@(Total).stringValue] && [row[@"resultId"] isEqual:result];
}

// 最后一片的回执和远端合并或本地发布成功是两个独立事件。
static BOOL Progress(NSArray<NSDictionary *> *events, NSDictionary *result, BOOL first) {
    NSArray *expected = first ? @[@0, @(Part)] : @[@(Part), @(2 * Part), @(Total), @(Total)];
    if (![result[@"completed"] isEqual:@(!first)] ||
        ![result[@"transferredBytes"] isEqual:result[@"confirmedBytes"]] ||
        ![result[@"confirmedBytes"] isEqual:[expected.lastObject stringValue]] ||
        ![result[@"transferredParts"] isEqual:(first ? @1 : @2)] ||
        ![result[@"reusedParts"] isEqual:(first ? @0 : @1)] ||
        ([result[@"etag"] length] > 0) == first) return NO;
    // 只对起点、已提交回执和完成事件计数。网络较慢时，同一断点可出现多次在途更新。
    NSUInteger next = 0;
    for (NSDictionary *event in events) {
        if (next >= expected.count) return NO;
        NSString *live = event[@"transferredBytes"];
        if (![live isKindOfClass:NSString.class]) return NO;
        int64_t bytes = live.longLongValue;
        BOOL sample = next > 0 && ![event[@"completed"] boolValue] &&
                      [event[@"confirmedBytes"] isEqual:[expected[next - 1] stringValue]];
        NSUInteger i = sample ? next - 1 : next;
        BOOL done = !first && i + 1 == expected.count;
        if (![event[@"totalBytes"] isEqual:@(Total).stringValue] ||
            ![event[@"confirmedBytes"] isEqual:[expected[i] stringValue]] ||
            ![live isEqual:@(bytes).stringValue] || bytes < [expected[i] longLongValue] ||
            bytes > [expected.lastObject longLongValue] ||
            (next == 0 && ![live isEqual:event[@"confirmedBytes"]]) ||
            ![event[@"reusedParts"] isEqual:result[@"reusedParts"]] ||
            ![event[@"transferredParts"] isEqual:@(done ? i - 1 : i)] ||
            ![event[@"completed"] isEqual:@(done)]) return NO;
        if (!sample) ++next;
    }
    return next == expected.count;
}

static NSString *Multipart(NSURL *root, NSDictionary *target, NSString *stage, NSMutableArray *samples) {
    BOOL up = [stage hasPrefix:@"up"], first = [stage hasSuffix:@"1"];
    NSDictionary *options = Options(root, up ? @"upload" : @"download", first);
    NSURL *source = [root URLByAppendingPathComponent:@"source.bin"];
    NSURL *copy = [root URLByAppendingPathComponent:Download];
    if (!first) {
        if (!Paused(options)) return @"reopen";
        if (!Store(@"resume", options) || ![Store(@"get", options)[@"intent"] isEqual:@"run"]) return @"resume";
    }
    if (up && first) {
        // 首次网络请求前令凭据失效。随后用同一个任务 ID 和有效授权继续。
        NSMutableDictionary *expired = [target mutableCopy];
        expired[@"expirationUnixSeconds"] = @1;
        NSError *error = nil;
        if ([AWSFTTransfer upload:expired source:source options:options progress:nil error:&error] ||
            ![error.localizedDescription isEqual:@"FT_EXPIRED"]) return @"expiry";
    }
    NSMutableArray *events = [NSMutableArray array];
    __block NSTimeInterval start = 0;
    AWSFTProgress observe = ^(NSDictionary *event) {
        if (samples && first) {
            // 记录首个 5 MiB 分片内的真实采样。起点、已确认、已全部交给网络栈的回调均不计入。
            NSTimeInterval now = NSProcessInfo.processInfo.systemUptime;
            if (!events.count) start = now;
            int64_t bytes = [event[@"transferredBytes"] longLongValue];
            if (bytes > 0 && bytes < (int64_t)Part && [event[@"confirmedBytes"] isEqual:@"0"] &&
                ![event[@"completed"] boolValue] && samples.count < 64) {
                [samples addObject:@[@((int64_t)((now - start) * 1000)), @(bytes)]];
            }
        }
        [events addObject:event];
    };
    NSDictionary *result = up ?
        [AWSFTTransfer upload:target source:source options:options progress:observe error:nil] :
        [AWSFTTransfer download:target destination:Download options:options progress:observe error:nil];
    if (!result) return up ? @"upload" : @"download";
    if (!Progress(events, result, first)) return @"progress";
    if (first) {
        if (!Store(@"pause", options) || !Paused(options)) return @"pause";
        if (!up && [NSFileManager.defaultManager fileExistsAtPath:copy.path]) return @"early_publish";
        return @"PASS";
    }
    if (![Store(@"unfinished", options) isEqual:@[]] ||
        !Completed(options, up ? result[@"etag"] : Download, YES)) return @"snapshot";
    if (!up) {
        if (![Digest(source, Total) isEqual:Digest(copy, Total)]) return @"digest";
        // 重启后再读取上传结果，核对下载使用了同一版本，再分别确认两个任务。
        NSDictionary *upload = Options(root, @"upload", NO);
        if (![Store(@"pending", options) isEqual:@[@"download", @"upload"]] ||
            !Completed(upload, result[@"etag"], YES)) return @"pending";
        if (!Store(@"acknowledge", upload) || !Store(@"acknowledge", options) ||
            !Completed(upload, result[@"etag"], NO) || !Completed(options, Download, NO) ||
            ![Store(@"pending", options) isEqual:@[]]) return @"ack";
    }
    return @"PASS";
}

// 仅在本机服务中测试中止未合并的上传，公共站点不会产生额外上传会话。
static NSString *Cancel(NSURL *root, NSDictionary *target) {
    NSDictionary *options = Options(root, @"cancel", YES);
    NSDictionary *result = [AWSFTTransfer upload:target source:[root URLByAppendingPathComponent:@"source.bin"]
                                           options:options progress:nil error:nil];
    if (![result[@"confirmedBytes"] isEqual:@(Part).stringValue] ||
        ![Store(@"cancel", options)[@"intent"] isEqual:@"cancel"] ||
        ![AWSFTTransfer cleanup:target options:options error:nil] ||
        ![AWSFTTransfer cleanup:target options:options error:nil] ||
        ![Store(@"unfinished", options) isEqual:@[]]) return @"cancel";
    return @"PASS";
}

static NSString *Small(NSURL *root, NSDictionary *target, NSString *run) {
    const NSUInteger size = 64 * 1024;
    NSURL *source = [root URLByAppendingPathComponent:@"small.bin"];
    NSURL *copy = [root URLByAppendingPathComponent:@"small-copy.bin"];
    if (!Generate(source, run, size)) return @"source";
    NSMutableArray *events = [NSMutableArray array];
    AWSFTProgress observe = ^(NSDictionary *event) { [events addObject:event]; };
    NSString *bytes = @(size).stringValue;
    NSArray *expected = @[@{@"totalBytes": NSNull.null, @"transferredBytes": @"0",
                            @"confirmedBytes": @"0", @"completed": @NO},
                          @{@"totalBytes": bytes, @"transferredBytes": bytes,
                            @"confirmedBytes": bytes, @"completed": @YES}];
    NSDictionary *put = [AWSFTTransfer put:target source:source progress:observe error:nil];
    if ([put[@"bytes"] unsignedIntegerValue] != size || ![put[@"etag"] length] ||
        ![events isEqual:expected]) return @"put";
    [events removeAllObjects];
    NSError *error = nil;
    NSURL *stale = [root URLByAppendingPathComponent:@"stale.bin"];
    if ([AWSFTTransfer get:target destination:stale expectedETag:@"\"changed\"" progress:observe error:&error] ||
        ![error.localizedDescription isEqual:@"FT_CHANGED"] || [NSFileManager.defaultManager fileExistsAtPath:stale.path] ||
        ![events isEqual:@[expected.firstObject]]) return @"stale";
    [events removeAllObjects];
    NSDictionary *get = [AWSFTTransfer get:target destination:copy expectedETag:put[@"etag"] progress:observe error:nil];
    if ([get[@"bytes"] unsignedIntegerValue] != size || ![events isEqual:expected] ||
        ![Digest(source, size) isEqual:Digest(copy, size)]) return @"get";
    return @"PASS";
}

static NSString *Execute(NSString *run, NSString *stage, BOOL play, NSMutableArray *samples) {
    NSFileManager *manager = NSFileManager.defaultManager;
    NSURL *base = [manager URLForDirectory:NSApplicationSupportDirectory inDomain:NSUserDomainMask
                         appropriateForURL:nil create:YES error:nil];
    // 按端点隔离清理标记，禁止将本地测试的授权标记用于公共站点。
    NSString *folder = [(play ? @"play-probe-" : @"local-probe-") stringByAppendingString:run];
    NSURL *root = [base.URLByResolvingSymlinksInPath URLByAppendingPathComponent:folder isDirectory:YES];
    NSURL *owned = [root URLByAppendingPathComponent:@"created"];
    BOOL first = [stage isEqual:(play ? @"small" : @"up1")];
    if (first && ![manager createDirectoryAtURL:root withIntermediateDirectories:NO attributes:nil error:nil])
        return @"directory";
    if ([stage isEqual:@"cleanup"]) {
        // 建桶结果不明或发生冲突时，绝不尝试删除同名存储桶。
        if (![manager fileExistsAtPath:owned.path]) return @"unconfirmed";
        if (![AWSFTFixture cleanupRun:run play:play]) return @"remote_cleanup";
        return [manager removeItemAtURL:root error:nil] ? @"PASS" : @"local_cleanup";
    }
    if (!first && ![manager fileExistsAtPath:owned.path]) return @"unconfirmed";
    if ([stage isEqual:@"up1"] && !Generate([root URLByAppendingPathComponent:@"source.bin"], run, Total))
        return @"source";
    // 每次启动均重新换取 STS，进程间不保存密钥或令牌。
    NSDictionary *target = [AWSFTFixture targetForRun:run play:play create:first];
    if (!target) return @"sts";
    if (first && ![[NSData data] writeToURL:owned options:NSDataWritingWithoutOverwriting error:nil]) {
        [AWSFTFixture cleanupRun:run play:play];
        return @"marker";
    }
    if ([stage isEqual:@"small"]) return Small(root, target, run);
    if ([stage isEqual:@"cancel"]) return Cancel(root, target);
    if (samples) {
        // --live 模式用于本机限速实验。前后两次进程均使用同一端点以便复用断点。
        NSMutableDictionary *local = target.mutableCopy;
        local[@"endpoint"] = @"http://127.0.0.1:19642";
        target = local;
    }
    return Multipart(root, target, stage, samples);
}

// 主线程只识别启动参数。手动打开应用时不执行传输，自动验证从不读取用户选择的文件。
BOOL AWSFTRunSelfTest(void) {
    NSArray<NSString *> *args = NSProcessInfo.processInfo.arguments;
    NSUInteger index = [args indexOfObject:@"--awsft-self-test"];
    if (index == NSNotFound || index + 3 >= args.count) return NO;
    NSString *run = args[index+1], *stage = args[index+2], *mode = args[index+3];
    BOOL play = [mode isEqual:@"play"], live = [mode isEqual:@"live"];
    NSArray *allowed = play ? @[@"small", @"cleanup"] :
        @[@"up1", @"up2", @"down1", @"down2", @"cancel", @"small", @"cleanup"];
    if ((!play && !live && ![mode isEqual:@"local"]) || ![allowed containsObject:stage] ||
        run.length != 32 || [run rangeOfCharacterFromSet:
            [NSCharacterSet characterSetWithCharactersInString:@"0123456789abcdef"].invertedSet].location != NSNotFound)
        return NO;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        @autoreleasepool {
            NSMutableArray *samples = live ? [NSMutableArray array] : nil;
            NSString *status = Execute(run, stage, play, samples);
            // 限速回执只额外携带相对毫秒和字节数，不包含凭据、URL 或文件内容。
            NSMutableDictionary *report = [@{@"run": run, @"stage": stage, @"mode": mode, @"status": status,
                                             @"pid": @(NSProcessInfo.processInfo.processIdentifier)} mutableCopy];
            if (live && ([stage isEqual:@"up1"] || [stage isEqual:@"down1"])) report[@"samples"] = samples;
            NSData *json = [NSJSONSerialization dataWithJSONObject:report options:0 error:nil];
            NSURL *cache = [NSFileManager.defaultManager URLsForDirectory:NSCachesDirectory
                                                               inDomains:NSUserDomainMask].firstObject;
            NSString *name = [NSString stringWithFormat:@"awsft-%@-%@.json", run, stage];
            [json writeToURL:[cache URLByAppendingPathComponent:name] options:NSDataWritingAtomic error:nil];
        }
    });
    return YES;
}

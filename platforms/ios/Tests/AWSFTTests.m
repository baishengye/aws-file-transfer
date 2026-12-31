#import <XCTest/XCTest.h>
#import <AWSFT/AWSFT.h>

// 用受控的安全作用域打开过程覆盖“已获准、首次进度前”的窗口，不依赖网络或真实文件授权。
@interface DelayedSource : NSObject <NSCopying>
@property(nonatomic, strong) XCTestExpectation *opening;
@property(nonatomic, strong) dispatch_semaphore_t proceed;
@property(nonatomic, strong) NSURL *url;
@end
@implementation DelayedSource
- (BOOL)isKindOfClass:(Class)type { return type == NSURL.class || [super isKindOfClass:type]; }
- (id)copyWithZone:(NSZone *)zone { return self; }
- (BOOL)isFileURL { return YES; }
- (BOOL)startAccessingSecurityScopedResource {
    [self.opening fulfill];
    dispatch_semaphore_wait(self.proceed, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC * 3));
    return NO;
}
- (const char *)fileSystemRepresentation { return self.url.fileSystemRepresentation; }
@end

// 只替换需要网络的数据传输。真实实例、SQLite 待办、调度与释放流程不变。
@interface TwoBatchTask : AWSFTManagedTask
@end
@implementation TwoBatchTask {
    BOOL _sentFirstBatch;
}
- (NSDictionary *)transferWithProgress:(AWSFTProgress)progress error:(NSError **)error {
    NSDictionary *result = @{@"completed": @(_sentFirstBatch)};
    _sentFirstBatch = YES;
    progress(result);
    return result;
}
@end

@interface AWSFTTests : XCTestCase
@property(nonatomic, strong) NSURL *directory;
@end

@implementation AWSFTTests

- (void)setUp {
    [super setUp];
    NSFileManager *files = NSFileManager.defaultManager;
    NSURL *root = [files.temporaryDirectory URLByAppendingPathComponent:NSUUID.UUID.UUIDString isDirectory:YES];
    XCTAssertTrue([files createDirectoryAtURL:root withIntermediateDirectories:NO attributes:nil error:nil]);
    self.directory = root.URLByResolvingSymlinksInPath;
}

- (void)tearDown {
    XCTAssertTrue([NSFileManager.defaultManager removeItemAtURL:self.directory error:nil]);
    [super tearDown];
}

// 使用早已过期的占位授权，所有传输断言均在网络请求之前完成。
- (NSDictionary *)target {
    return @{@"endpoint": @"https://storage.invalid", @"region": @"us-east-1", @"bucket": @"test-bucket",
             @"objectKey": @"sample.bin", @"accessKeyId": @"id", @"secretAccessKey": @"key",
             @"sessionToken": @"token", @"expirationUnixSeconds": @1};
}

- (NSDictionary *)options {
    return @{@"directory": self.directory.path, @"scope": @"account-a", @"taskId": @"upload-1",
             @"partBytes": @(5 * 1024 * 1024), @"concurrency": @1, @"maxParts": @0};
}

- (void)testReleaseFramework {
    XCTAssertEqual(ft_abi_version(), FT_ABI_VERSION);
    XCTAssertNil(NSClassFromString(@"AWSFTFixture"));
    NSMutableDictionary *target = self.target.mutableCopy;
    // 使用已过期的占位凭证。到达过期校验即说明正式框架接受该端点，不会访问外部服务。
    for (NSString *endpoint in @[@"http://127.0.0.1:19640", @"http://192.168.1.10:9000",
                                 @"http://storage.invalid", @"https://storage.invalid"]) {
        target[@"endpoint"] = endpoint;
        NSError *error = nil;
        XCTAssertNil([AWSFTTransfer download:target destination:@"sample" options:self.options progress:nil error:&error]);
        XCTAssertEqual(error.code, FT_EXPIRED, @"%@", endpoint);
    }
    for (NSString *endpoint in @[@"http://", @"http://storage.invalid:0", @"http://user@storage.invalid",
                                 @"http://storage.invalid/bucket", @"ftp://storage.invalid"]) {
        target[@"endpoint"] = endpoint;
        NSError *error = nil;
        XCTAssertNil([AWSFTTransfer download:target destination:@"sample" options:self.options progress:nil error:&error]);
        XCTAssertEqual(error.code, FT_INVALID, @"%@", endpoint);
    }
}

// 单次 PUT 不需要分片选项。先断言票据占用同一份上传预算，再在打开网络之前取消。
- (void)testCancelAdmittedSignedPutDoesNotWriteJournal {
    NSMutableDictionary *options = [@{@"directory": self.directory.path, @"scope": @"a", @"taskId": @"one"} mutableCopy];
    NSString *url = @"https://storage.invalid/%E4%B8%AD%20a.bin";
    NSURL *file = [self.directory URLByAppendingPathComponent:@"file.bin"];
    XCTAssertTrue([[NSData data] writeToURL:file atomically:YES]);
    NSDictionary *request = @{@"op": @"claimUrlUpload", @"url": url, @"options": options};
    NSNumber *ticket = [AWSFTTransfer schedule:request error:nil][@"ticket"];
    XCTAssertNotNil(ticket);
    if (!ticket) return;
    NSDictionary *enqueue = @{@"op": @"enqueue", @"ticket": ticket};
    XCTAssertEqualObjects([AWSFTTransfer schedule:enqueue error:nil][@"queued"], @NO);
    [self expectFiles:1 waiting:0 reserved:1];
    NSDictionary *cancel = @{@"op": @"cancelUrlUpload", @"ticket": ticket};
    XCTAssertEqualObjects([AWSFTTransfer schedule:cancel error:nil][@"canceled"], @YES);
    options[@"ticket"] = ticket;
    NSError *error = nil;
    NSDictionary *headers = @{@"Content-Type": @"application/octet-stream"};
    XCTAssertNil([AWSFTTransfer uploadByURL:[url stringByAppendingString:@"?x=a%2Bb"] source:file headers:headers
                                    options:options progress:nil error:&error]);
    XCTAssertEqual(error.code, FT_CANCELED);
    XCTAssertEqualObjects(error.localizedDescription, @"FT_CANCELED");
    XCTAssertEqual(ft_scheduler_release(ticket.unsignedLongLongValue), FT_OK);
    [self expectFiles:0 waiting:0 reserved:0];
    NSArray *items = [NSFileManager.defaultManager contentsOfDirectoryAtPath:self.directory.path error:nil];
    XCTAssertEqualObjects(items, @[@"file.bin"]);
}

- (void)testRejectInvalidSignedPutHeaders {
    NSURL *file = [self.directory URLByAppendingPathComponent:@"file.bin"];
    XCTAssertTrue([[NSData data] writeToURL:file atomically:YES]);
    // %c 格式化会跳过零字符，按 UTF-16 数组构造才能实际覆盖内嵌 NUL。
    const unichar chars[] = {'a', 0, 'b'};
    NSString *nul = [NSString stringWithCharacters:chars length:3];
    for (NSDictionary *fields in @[@{@"Host": @"localhost"}, @{@"content-Length": @"0"},
                                     @{@"x-meta": @"one", @"X-Meta": @"two"},
                                     @{@"X-Meta": @"one\r\nX-Other: two"}, @{@"X-Meta": nul}]) {
        NSError *error = nil;
        XCTAssertNil([AWSFTTransfer uploadByURL:@"https://storage.invalid/a" source:file headers:fields
                                        options:self.options progress:nil error:&error]);
        XCTAssertEqual(error.code, FT_INVALID);
    }
    [self expectFiles:0 waiting:0 reserved:0];
}

- (void)testTaskReopenAndScopeIsolation {
    // 用 C API 创建任务，关闭后通过 Objective-C API 再次打开同一任务库。
    ft_store *store = NULL;
    XCTAssertEqual(ft_store_open(self.directory.fileSystemRepresentation, "account-a", &store), FT_OK);
    if (!store) return;
    XCTAssertEqual(ft_store_create_upload(store, "upload-1", "sample", 123, 5 * 1024 * 1024), FT_OK);
    ft_store_close(store);

    XCTAssertEqualObjects([AWSFTTransfer store:@"unfinished" options:self.options error:nil], @[@"upload-1"]);
    NSDictionary *paused = [AWSFTTransfer store:@"pause" options:self.options error:nil];
    XCTAssertEqualObjects(paused[@"intent"], @"pause");
    XCTAssertEqualObjects(paused[@"totalBytes"], @"123");
    // 重新打开任务库只读取可恢复的字节数，不会把先前的在途数据当成断点。
    XCTAssertEqualObjects(paused[@"confirmedBytes"], @"0");
    XCTAssertNil(paused[@"transferredBytes"]);
    NSMutableDictionary *other = self.options.mutableCopy;
    other[@"scope"] = @"account-b";
    XCTAssertEqualObjects([AWSFTTransfer store:@"unfinished" options:other error:nil], @[]);
    NSError *error = nil;
    XCTAssertNil([AWSFTTransfer store:@"get" options:other error:&error]);
    XCTAssertEqual(error.code, FT_NOT_FOUND);
    NSDictionary *resumed = [AWSFTTransfer store:@"resume" options:self.options error:nil];
    XCTAssertEqualObjects(resumed[@"intent"], @"run");
}

- (void)testRejectInvalidDestinationBeforeAuthorization {
    NSError *error = nil;
    XCTAssertNil([AWSFTTransfer download:self.target destination:@"../outside" options:self.options
                               progress:nil error:&error]);
    XCTAssertEqual(error.code, FT_INVALID);
}

- (void)testExpiredDownloadCleansTemporaryFile {
    NSURL *file = [self.directory URLByAppendingPathComponent:@"copy.bin"];
    NSMutableArray *events = [NSMutableArray array];
    NSError *error = nil;
    XCTAssertNil([AWSFTTransfer get:self.target destination:file expectedETag:@"\"v1\""
                           progress:^(NSDictionary *event) { [events addObject:event]; } error:&error]);
    XCTAssertEqual(error.code, FT_EXPIRED);
    XCTAssertEqualObjects(error.localizedDescription, @"FT_EXPIRED");
    XCTAssertEqual(events.count, 1u);
    XCTAssertEqualObjects(events.firstObject[@"completed"], @NO);
    XCTAssertEqualObjects(events.firstObject[@"confirmedBytes"], @"0");
    XCTAssertEqualObjects(events.firstObject[@"transferredBytes"], @"0");
    XCTAssertFalse([NSFileManager.defaultManager fileExistsAtPath:file.path]);
}

- (void)testDownloadPreservesExistingFile {
    NSURL *file = [self.directory URLByAppendingPathComponent:@"original.bin"];
    NSData *original = [@"保留原文件" dataUsingEncoding:NSUTF8StringEncoding];
    XCTAssertTrue([original writeToURL:file atomically:YES]);
    NSError *error = nil;
    XCTAssertNil([AWSFTTransfer get:self.target destination:file expectedETag:@"\"v1\"" progress:nil error:&error]);
    XCTAssertEqual(error.code, FT_FILE_ERROR);
    XCTAssertEqualObjects([NSData dataWithContentsOfURL:file], original);
}

// 通过实际调度接口申请名额，避免用网络时序推断并发数。
- (NSNumber *)enqueue:(NSString *)taskId upload:(BOOL)upload parts:(uint32_t)parts {
    NSMutableDictionary *options = self.options.mutableCopy;
    options[@"taskId"] = taskId;
    options[@"concurrency"] = @(parts);
    NSDictionary *claim = upload
        ? @{@"op": @"claim", @"direction": @"upload", @"options": options, @"objectKey": taskId,
            @"endpoint": self.target[@"endpoint"], @"bucket": self.target[@"bucket"]}
        : @{@"op": @"claim", @"direction": @"download", @"options": options, @"destination": taskId};
    NSNumber *ticket = [AWSFTTransfer schedule:claim error:nil][@"ticket"];
    XCTAssertNotNil(ticket);
    if (!ticket) return @0;
    NSDictionary *enqueue = @{@"op": @"enqueue", @"ticket": ticket};
    XCTAssertNotNil([AWSFTTransfer schedule:enqueue error:nil]);
    return ticket;
}

- (void)expectFiles:(NSUInteger)running waiting:(NSUInteger)waiting reserved:(NSUInteger)reserved {
    NSDictionary *stats = [AWSFTTransfer schedule:@{@"op": @"stats"} error:nil];
    XCTAssertEqualObjects(stats[@"running"], @(running));
    XCTAssertEqualObjects(stats[@"waiting"], @(waiting));
    XCTAssertEqualObjects(stats[@"reservedRequests"], @(reserved));
}

- (void)testDirectionalBudgets {
    NSDictionary *limits = @{@"op": @"configure", @"files": @4, @"parts": @4, @"requests": @12,
                             @"uploads": @1, @"downloads": @2};
    XCTAssertNotNil([AWSFTTransfer schedule:limits error:nil]);
    NSNumber *up1 = [self enqueue:@"u1" upload:YES parts:4];
    NSNumber *up2 = [self enqueue:@"u2" upload:YES parts:1];
    [self expectFiles:1 waiting:1 reserved:4];
    // 上传满额时不挡住下载。两个方向都受各自的文件数上限约束。
    NSNumber *down1 = [self enqueue:@"d1" upload:NO parts:3];
    NSNumber *down2 = [self enqueue:@"d2" upload:NO parts:2];
    NSNumber *down3 = [self enqueue:@"d3" upload:NO parts:1];
    [self expectFiles:3 waiting:2 reserved:9];
    XCTAssertEqual(ft_scheduler_release(up1.unsignedLongLongValue), FT_OK);
    [self expectFiles:3 waiting:1 reserved:6];
    XCTAssertEqual(ft_scheduler_release(down1.unsignedLongLongValue), FT_OK);
    [self expectFiles:3 waiting:0 reserved:4];
    for (NSNumber *ticket in @[up2, down2, down3]) {
        XCTAssertEqual(ft_scheduler_release(ticket.unsignedLongLongValue), FT_OK);
    }
    XCTAssertNotNil([AWSFTTransfer schedule:@{@"op": @"configure"} error:nil]);
}

- (void)testBudgetBoundsAndDefaults {
    NSError *error = nil;
    for (NSDictionary *bad in @[@{@"files": @9}, @{@"parts": @5}, @{@"requests": @33}, @{@"uploads": @9},
                                @{@"downloads": @9}, @{@"downloads": @0}, @{@"uploads": @YES}, @{@"files": @1.5}]) {
        NSMutableDictionary *request = bad.mutableCopy;
        request[@"op"] = @"configure";
        XCTAssertNil([AWSFTTransfer schedule:request error:&error]);
        XCTAssertEqual(error.code, FT_INVALID);
    }
    NSMutableDictionary *options = self.options.mutableCopy;
    options[@"concurrency"] = @5;
    XCTAssertNil([AWSFTManagedTask download:self.target destination:@"five.bin" options:options restore:NO error:&error]);
    XCTAssertEqual(error.code, FT_INVALID);
    NSDictionary *limits = @{@"op": @"configure", @"files": @8, @"parts": @4, @"requests": @32};
    XCTAssertNotNil([AWSFTTransfer schedule:limits error:nil]);
    NSMutableArray<NSNumber *> *tickets = [NSMutableArray array];
    for (int i = 0; i < 9; ++i) {
        [tickets addObject:[self enqueue:[NSString stringWithFormat:@"max-%d", i] upload:YES parts:4]];
    }
    [self expectFiles:8 waiting:1 reserved:32];
    for (NSNumber *ticket in tickets) XCTAssertEqual(ft_scheduler_release(ticket.unsignedLongLongValue), FT_OK);

    // 不传任何配置恢复 2 文件、2 分片、2 名额，四分片任务自动受限。
    XCTAssertNotNil([AWSFTTransfer schedule:@{@"op": @"configure"} error:nil]);
    NSNumber *first = [self enqueue:@"first" upload:YES parts:4];
    NSNumber *second = [self enqueue:@"second" upload:NO parts:1];
    [self expectFiles:1 waiting:1 reserved:2];
    XCTAssertEqual(ft_scheduler_release(first.unsignedLongLongValue), FT_OK);
    XCTAssertEqual(ft_scheduler_release(second.unsignedLongLongValue), FT_OK);
    [self expectFiles:0 waiting:0 reserved:0];
}

// 只占一个名额，不发起网络请求，让后续任务确定地进入等待状态。
- (void)testManagedTaskWaitPauseRestoreAndCancel {
    NSError *error = nil;
    NSDictionary *limit = @{@"op": @"configure", @"files": @1, @"parts": @1, @"requests": @1};
    XCTAssertNotNil([AWSFTTransfer schedule:limit error:&error]);
    NSMutableDictionary *owner = self.options.mutableCopy;
    owner[@"taskId"] = @"owner";
    NSDictionary *claim = @{@"op": @"claim", @"options": owner, @"direction": @"download",
                            @"destination": @"owner.bin"};
    NSNumber *ticket = [AWSFTTransfer schedule:claim error:&error][@"ticket"];
    XCTAssertNotNil(ticket);
    if (!ticket) return;
    NSDictionary *enqueue = @{@"op": @"enqueue", @"ticket": ticket};
    XCTAssertNotNil([AWSFTTransfer schedule:enqueue error:&error]);
    AWSFTManagedTask *job = [AWSFTManagedTask download:self.target destination:@"result.bin"
                                              options:self.options restore:NO error:&error];
    XCTAssertNotNil(job);
    XCTAssertNil([AWSFTManagedTask download:self.target destination:@"other.bin"
                                    options:self.options restore:NO error:&error]);
    XCTAssertEqual(error.code, FT_BUSY);
    NSMutableDictionary *other = self.options.mutableCopy;
    other[@"scope"] = @"account-b";
    XCTAssertNil([AWSFTManagedTask download:self.target destination:@"result.bin"
                                    options:other restore:NO error:&error]);
    XCTAssertEqual(error.code, FT_CONFLICT);
    XCTestExpectation *paused = [self expectationWithDescription:@"排队时暂停"];
    XCTAssertTrue([job startWithProgress:nil completion:^(NSDictionary *result, NSError *reason) {
        XCTAssertNil(result);
        XCTAssertEqual(reason.code, FT_CONFLICT);
        [paused fulfill];
    } error:&error]);
    NSDictionary *stats = [AWSFTTransfer schedule:@{@"op": @"stats"} error:&error];
    XCTAssertEqualObjects(stats[@"waiting"], @1);
    XCTAssertEqualObjects(stats[@"running"], @1);
    XCTAssertEqualObjects(stats[@"reservedRequests"], @1);
    XCTAssertFalse([job close:&error]);
    XCTAssertEqual(error.code, FT_BUSY);
    XCTAssertTrue([job pause:&error]);
    [self waitForExpectationsWithTimeout:5 handler:nil];
    XCTAssertTrue([job close:&error]);
    XCTAssertNil([AWSFTTransfer store:@"get" options:self.options error:&error]);
    XCTAssertEqual(error.code, FT_NOT_FOUND);
    NSArray *records = [AWSFTTransfer store:@"queueList" options:self.options error:&error];
    NSArray *expected = @[@{@"taskId": @"upload-1", @"direction": @"download", @"paused": @YES}];
    XCTAssertEqualObjects(records, expected);
    XCTAssertEqualObjects([AWSFTTransfer store:@"queueList" options:other error:&error], @[]);
    XCTAssertNil([AWSFTManagedTask upload:self.target source:self.directory options:self.options
                                  restore:YES error:&error]);
    XCTAssertEqual(error.code, FT_CONFLICT);

    job = [AWSFTManagedTask download:self.target destination:@"result.bin" options:self.options restore:YES error:&error];
    XCTAssertNotNil(job);
    XCTestExpectation *cancelled = [self expectationWithDescription:@"重新排队后撤销"];
    XCTAssertTrue([job startWithProgress:nil completion:^(NSDictionary *result, NSError *reason) {
        XCTAssertNil(result);
        XCTAssertEqual(reason.code, FT_CONFLICT);
        [cancelled fulfill];
    } error:&error]);
    XCTAssertTrue([job cancel:&error]);
    [self waitForExpectationsWithTimeout:5 handler:nil];
    XCTAssertEqualObjects([AWSFTTransfer store:@"queueList" options:self.options error:&error], @[]);
    NSDictionary *release = @{@"op": @"release", @"ticket": ticket};
    XCTAssertNotNil([AWSFTTransfer schedule:release error:&error]);
    XCTAssertEqual(ft_scheduler_configure(2, 2, 2), FT_OK);
}

- (void)testControlBeforeFirstProgress {
    NSError *error = nil;
    for (NSNumber *cancel in @[@NO, @YES]) {
        DelayedSource *source = [DelayedSource new];
        source.opening = [self expectationWithDescription:@"开始打开文件"];
        source.proceed = dispatch_semaphore_create(0);
        source.url = [self.directory URLByAppendingPathComponent:@"not-found.bin"];
        AWSFTManagedTask *task = [AWSFTManagedTask upload:self.target source:(NSURL *)source
                                                  options:self.options restore:NO error:&error];
        XCTAssertNotNil(task);
        XCTestExpectation *finished = [self expectationWithDescription:@"首次进度前响应控制"];
        XCTAssertTrue([task startWithProgress:nil completion:^(NSDictionary *result, NSError *reason) {
            XCTAssertNil(result);
            XCTAssertEqual(reason.code, FT_CONFLICT);
            [finished fulfill];
        } error:&error]);
        [self waitForExpectations:@[source.opening] timeout:5];
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC),
                       dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            dispatch_semaphore_signal(source.proceed);
        });
        XCTAssertTrue(cancel.boolValue ? [task cancel:&error] : [task pause:&error]);
        [self waitForExpectations:@[finished] timeout:5];
        if (!cancel.boolValue) {
            NSArray *records = [AWSFTTransfer store:@"queueList" options:self.options error:&error];
            XCTAssertEqualObjects(records.firstObject[@"paused"], @YES);
            XCTAssertTrue([task cancel:&error]);
        }
        XCTAssertEqualObjects([AWSFTTransfer store:@"queueList" options:self.options error:&error], @[]);
    }
}

- (void)testManagedTaskErrorReleasesClaim {
    NSError *error = nil;
    AWSFTManagedTask *job = [AWSFTManagedTask download:self.target destination:@"sample.bin"
                                              options:self.options restore:NO error:&error];
    XCTAssertNotNil(job);
    XCTestExpectation *completed = [self expectationWithDescription:@"过期后归还任务和名额"];
    XCTAssertTrue([job startWithProgress:nil completion:^(NSDictionary *result, NSError *reason) {
        XCTAssertNil(result);
        XCTAssertEqual(reason.code, FT_EXPIRED);
        [completed fulfill];
    } error:&error]);
    [self waitForExpectationsWithTimeout:5 handler:nil];
    XCTAssertNil([AWSFTManagedTask download:self.target destination:@"sample.bin" options:self.options
                                    restore:NO error:&error]);
    XCTAssertEqual(error.code, FT_BUSY);
    job = [AWSFTManagedTask download:self.target destination:@"sample.bin" options:self.options
                             restore:YES error:&error];
    XCTAssertNotNil(job);
    XCTAssertTrue([job cancel:&error]);
    XCTAssertEqualObjects([AWSFTTransfer store:@"queueList" options:self.options error:&error], @[]);
    XCTAssertEqual(ft_scheduler_configure(2, 2, 2), FT_OK);
}

// 当入队与释放名额紧挨着发生时，仍应收到本次入队时的准确标记，不能事后查询总数推断。
- (void)testEnqueueReturnsWaitingDecision {
    XCTAssertEqual(ft_scheduler_configure(1, 1, 1), FT_OK);
    NSMutableArray<NSNumber *> *tickets = [NSMutableArray array];
    for (NSString *name in @[@"first", @"second"]) {
        NSMutableDictionary *options = self.options.mutableCopy;
        options[@"taskId"] = name;
        NSDictionary *claim = @{@"op": @"claim", @"direction": @"download", @"options": options, @"destination": name};
        NSNumber *ticket = [AWSFTTransfer schedule:claim error:nil][@"ticket"];
        XCTAssertNotNil(ticket);
        [tickets addObject:ticket];
        NSDictionary *enqueue = @{@"op": @"enqueue", @"ticket": ticket};
        NSDictionary *result = [AWSFTTransfer schedule:enqueue error:nil];
        XCTAssertEqualObjects(result[@"queued"], @(tickets.count == 2));
    }
    for (NSNumber *ticket in tickets) XCTAssertEqual(ft_scheduler_release(ticket.unsignedLongLongValue), FT_OK);
    XCTAssertEqual(ft_scheduler_configure(2, 2, 2), FT_OK);
}

- (void)testWaitingThenRunningBeforeExpiredFailure {
    XCTAssertEqual(ft_scheduler_configure(1, 1, 1), FT_OK);
    NSNumber *owner = [self enqueue:@"owner" upload:YES parts:1];
    AWSFTManagedTask *task = [AWSFTManagedTask download:self.target destination:@"copy.bin"
                                               options:self.options restore:NO error:nil];
    NSMutableArray *events = [NSMutableArray array];
    XCTestExpectation *done = [self expectationWithDescription:@"获准后执行真实过期授权检查"];
    task.onStateChange = ^(NSString *state) {
        [events addObject:state];
        if ([state isEqual:@"running"]) {
            // 观察者抛异常不能改变错误码、阻止完成回调或泄漏任务名额。
            @throw [NSException exceptionWithName:@"Observer" reason:@"test" userInfo:nil];
        }
    };
    XCTAssertTrue([task startWithProgress:nil completion:^(NSDictionary *result, NSError *reason) {
        XCTAssertNil(result);
        XCTAssertEqual(reason.code, FT_EXPIRED);
        XCTAssertEqualObjects(events, (@[@"queued", @"running", @"failed"]));
        [done fulfill];
    } error:nil]);
    XCTAssertEqual(ft_scheduler_release(owner.unsignedLongLongValue), FT_OK);
    [self waitForExpectations:@[done] timeout:5];
    XCTAssertNil(task.onStateChange);
    [self expectFiles:0 waiting:0 reserved:0];
    XCTAssertEqual(ft_scheduler_configure(2, 2, 2), FT_OK);
}

- (void)testReentrantPauseThenCloseRestoreAndCancel {
    XCTAssertEqual(ft_scheduler_configure(1, 1, 1), FT_OK);
    NSNumber *owner = [self enqueue:@"owner" upload:NO parts:1];
    NSURL *source = [self.directory URLByAppendingPathComponent:@"never-opened.bin"];
    AWSFTManagedTask *task = [AWSFTManagedTask upload:self.target source:source options:self.options
                                            restore:NO error:nil];
    NSMutableArray *events = [NSMutableArray array];
    XCTestExpectation *paused = [self expectationWithDescription:@"从排队通知暂停"];
    XCTestExpectation *closed = [self expectationWithDescription:@"主动关闭一次"];
    __weak AWSFTManagedTask *weakTask = task;
    task.onStateChange = ^(NSString *state) {
        [events addObject:state];
        if ([state isEqual:@"queued"]) XCTAssertTrue([weakTask pause:nil]);
        if ([state isEqual:@"closed"]) [closed fulfill];
    };
    XCTAssertTrue([task startWithProgress:nil completion:^(NSDictionary *result, NSError *reason) {
        XCTAssertEqual(reason.code, FT_CONFLICT);
        XCTAssertEqualObjects(events, (@[@"queued", @"paused"]));
        [paused fulfill];
    } error:nil]);
    [self waitForExpectations:@[paused] timeout:5];
    XCTAssertTrue([task pause:nil]);
    XCTAssertTrue([task close:nil]);
    XCTAssertTrue([task close:nil]);
    [self waitForExpectations:@[closed] timeout:5];
    XCTAssertEqualObjects(events, (@[@"queued", @"paused", @"closed"]));
    XCTAssertEqual(ft_scheduler_release(owner.unsignedLongLongValue), FT_OK);

    AWSFTManagedTask *restored = [AWSFTManagedTask upload:self.target source:source options:self.options
                                                restore:YES error:nil];
    XCTestExpectation *canceled = [self expectationWithDescription:@"从运行通知取消，不等待首个进度"];
    __weak AWSFTManagedTask *weakRestored = restored;
    restored.onStateChange = ^(NSString *state) {
        [events addObject:state];
        if ([state isEqual:@"running"]) XCTAssertTrue([weakRestored cancel:nil]);
    };
    XCTAssertTrue([restored startWithProgress:^(NSDictionary *event) {
        XCTFail(@"取消后不应开始传输");
    } completion:^(NSDictionary *result, NSError *reason) {
        XCTAssertEqual(reason.code, FT_CONFLICT);
        XCTAssertEqualObjects(events, (@[@"queued", @"paused", @"closed", @"paused", @"running", @"canceled"]));
        [canceled fulfill];
    } error:nil]);
    [self waitForExpectations:@[canceled] timeout:5];
    XCTAssertEqualObjects([AWSFTTransfer store:@"queueList" options:self.options error:nil], @[]);
    XCTAssertEqual(ft_scheduler_configure(2, 2, 2), FT_OK);
}

- (void)testBothDirectionsPartialThenCompleted {
    for (NSNumber *upload in @[@YES, @NO]) {
        NSMutableDictionary *options = self.options.mutableCopy;
        options[@"maxParts"] = @1;
        AWSFTManagedTask *task = upload.boolValue
            ? [TwoBatchTask upload:self.target source:self.directory options:options restore:NO error:nil]
            : [TwoBatchTask download:self.target destination:@"copy.bin" options:options restore:NO error:nil];
        NSMutableArray *events = [NSMutableArray array];
        task.onStateChange = ^(NSString *state) { [events addObject:state]; };
        for (NSUInteger round = 0; round < 2; ++round) {
            XCTestExpectation *done = [self expectationWithDescription:@"分批结束"];
            XCTAssertTrue([task startWithProgress:^(NSDictionary *event) {
                [events addObject:@"progress"];
            } completion:^(NSDictionary *result, NSError *reason) {
                XCTAssertNil(reason);
                XCTAssertEqualObjects(result[@"completed"], @(round == 1));
                [events addObject:@"completion"];
                [done fulfill];
            } error:nil]);
            [self waitForExpectations:@[done] timeout:5];
        }
        XCTAssertEqualObjects(events, (@[@"running", @"progress", @"partial", @"completion",
                                        @"running", @"progress", @"completed", @"completion"]));
        XCTAssertTrue([task close:nil]);
        XCTAssertNil(task.onStateChange);
        XCTAssertEqualObjects([AWSFTTransfer store:@"queueList" options:options error:nil], @[]);
    }
}

// 验证签名 URL 只进入下载分支。无效值在发起请求前被拒绝，错误信息也不回显授权。
- (void)testPresignedInputBoundary {
    NSString *link = @"https://storage.invalid/test?x=secret-marker";
    NSString *nul = [link stringByAppendingFormat:@"%Cextra", (unichar)0];
    NSString *longId = [@"" stringByPaddingToLength:342 withString:@"中" startingAtIndex:0];
    NSString *longURL = [link stringByPaddingToLength:32769 withString:@"x" startingAtIndex:0];
    for (NSDictionary *target in @[@{@"resourceId": @"id"}, @{@"url": link},
                                    @{@"resourceId": link, @"url": link},
                                    @{@"resourceId": longId, @"url": link},
                                    @{@"resourceId": @"id", @"url": longURL},
                                    @{@"resourceId": @"id", @"url": [NSNull null]},
                                    @{@"resourceId": @"id", @"url": nul},
                                    @{@"resourceId": @"id", @"url": @"file:///tmp/private?x=secret-marker"}]) {
        NSError *error = nil;
        XCTAssertNil([AWSFTTransfer downloadByURL:target destination:@"x" options:self.options
                                         progress:nil error:&error]);
        XCTAssertEqual(error.code, FT_INVALID);
        XCTAssertEqualObjects(error.localizedDescription, @"FT_INVALID");
        XCTAssertNil([AWSFTManagedTask downloadByURL:target destination:@"x" options:self.options restore:NO error:&error]);
        XCTAssertEqual(error.code, FT_INVALID);
    }
    XCTAssertEqualObjects([AWSFTTransfer store:@"queueList" options:self.options error:nil], @[]);
    NSDictionary *target = @{@"url": link, @"resourceId": @"id"};
    NSError *error = nil;
    XCTAssertNil([AWSFTTransfer downloadByURL:target destination:@"../x" options:self.options
                                     progress:nil error:&error]);
    XCTAssertEqual(error.code, FT_INVALID);
    XCTAssertNil([AWSFTTransfer download:target destination:@"x" options:self.options progress:nil error:&error]);
    XCTAssertEqual(error.code, FT_INVALID);
    XCTAssertFalse([AWSFTTransfer cleanupByURL:@{@"resourceId": @"id"} options:self.options error:&error]);
    XCTAssertEqual(error.code, FT_NOT_FOUND);
}

- (void)testPresignedManagedTaskSharesDestinationAndRestoresWithoutStoredURL {
    NSDictionary *target = @{@"url": @"https://storage.invalid/file?token=presigned-secret-marker",
                             @"resourceId": @"file-id"};
    NSError *error = nil;
    AWSFTManagedTask *job = [AWSFTManagedTask downloadByURL:target destination:@"copy.bin"
                                                  options:self.options restore:NO error:&error];
    XCTAssertNotNil(job);
    NSMutableDictionary *other = self.options.mutableCopy;
    other[@"taskId"] = @"different-task";
    XCTAssertNil([AWSFTManagedTask download:self.target destination:@"copy.bin" options:other restore:NO error:&error]);
    XCTAssertEqual(error.code, FT_CONFLICT);
    XCTAssertTrue([job pause:&error]);
    XCTAssertTrue([job close:&error]);
    NSArray *queue = [AWSFTTransfer store:@"queueList" options:self.options error:&error];
    XCTAssertEqualObjects(queue, (@[@{@"taskId": @"upload-1", @"direction": @"download", @"paused": @YES}]));
    NSData *marker = [@"presigned-secret-marker" dataUsingEncoding:NSUTF8StringEncoding];
    BOOL checkedDatabase = NO;
    NSDirectoryEnumerator *entries = [NSFileManager.defaultManager enumeratorAtURL:self.directory
        includingPropertiesForKeys:nil options:0 errorHandler:nil];
    for (NSURL *entry in entries) {
        if (![entry.lastPathComponent hasPrefix:@"file-transfer.db"]) continue;
        if ([entry.lastPathComponent isEqualToString:@"file-transfer.db"]) checkedDatabase = YES;
        NSData *data = [NSData dataWithContentsOfURL:entry];
        XCTAssertNotNil(data);
        XCTAssertEqual([data rangeOfData:marker options:0 range:NSMakeRange(0, data.length)].location, NSNotFound);
    }
    XCTAssertTrue(checkedDatabase);
    NSDictionary *renewed = @{@"url": @"https://storage.invalid/file?token=reissued", @"resourceId": @"file-id"};
    job = [AWSFTManagedTask downloadByURL:renewed destination:@"copy.bin" options:self.options restore:YES error:&error];
    XCTAssertNotNil(job);
    XCTAssertTrue([job cancel:&error]);
    XCTAssertEqualObjects([AWSFTTransfer store:@"queueList" options:self.options error:nil], @[]);
    [self expectFiles:0 waiting:0 reserved:0];
}

@end

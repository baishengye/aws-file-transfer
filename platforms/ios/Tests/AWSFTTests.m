#import <XCTest/XCTest.h>
#import <AWSFT/AWSFT.h>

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
    target[@"endpoint"] = @"http://127.0.0.1:19640";
    NSError *error = nil;
    XCTAssertNil([AWSFTTransfer download:target destination:@"sample" options:self.options progress:nil error:&error]);
    // 正式 SDK 先拒绝 HTTP。诊断版本允许回环端点，随后才会返回 FT_EXPIRED。
    XCTAssertEqual(error.code, FT_INVALID);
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

@end

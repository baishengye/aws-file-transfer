#import "AWSFTFixture.h"
#include "minio_play.h"
#include <TargetConditionals.h>
#if !TARGET_OS_SIMULATOR
#error The iOS diagnostic service can only run in the simulator
#endif

namespace {
using namespace probe::play;
constexpr char local[] = "http://127.0.0.1:19640";
std::string identifier(NSString *run) {
    if (run.length != 32 || [run lengthOfBytesUsingEncoding:NSUTF8StringEncoding] != 32)
        throw std::invalid_argument("run");
    std::string value(run.UTF8String);
    if (!validRun(value)) throw std::invalid_argument("run");
    return value;
}

// RustFS 只在本机回环监听。测试账号只签发临时授权，不交给 SDK。
Grant localGrant() {
    Client issuer(local, region, "", "ft-local-test", "ft-local-test-only-2026", "");
    const auto reply = issuer.request("AssumeRole", "POST", "/",
        "Action=AssumeRole&Version=2011-06-15&DurationSeconds=900", {}, {}, false, true);
    if (reply.error || reply.status != 200 || reply.body.size() > 128 * 1024)
        throw std::runtime_error("grant");
    const auto node = field(reply.body, "Credentials");
    Grant result{field(node, "AccessKeyId"), field(node, "SecretAccessKey"),
                 field(node, "SessionToken"), field(node, "Expiration")};
    for (const auto &value : result)
        for (unsigned char c : value)
            if (c < 33 || c > 126 || c == '<' || c == '>') throw std::runtime_error("encoding");
    return result;
}
}

@implementation AWSFTFixture
+ (NSDictionary *)targetForRun:(NSString *)run play:(BOOL)play create:(BOOL)create {
    try {
        const auto value = identifier(run);
        const auto grant = play ? authorize("/", value, create) : localGrant();
        NSISO8601DateFormatter *formatter = [NSISO8601DateFormatter new];
        NSDate *expiry = [formatter dateFromString:@(grant[3].c_str())];
        if (!expiry) {
            formatter.formatOptions |= NSISO8601DateFormatWithFractionalSeconds;
            expiry = [formatter dateFromString:@(grant[3].c_str())];
        }
        if (!expiry) {
            if (play && create) cleanup("/", value);
            return nil;
        }
        return @{@"endpoint": play ? @(endpoint) : @(local), @"region": @(region),
                 @"bucket": play ? [@"ft-" stringByAppendingString:run] : @"ft-harmony-test",
                 @"objectKey": [run stringByAppendingString:@"/data"],
                 @"accessKeyId": @(grant[0].c_str()), @"secretAccessKey": @(grant[1].c_str()),
                 @"sessionToken": @(grant[2].c_str()), @"expirationUnixSeconds": @((int64_t)expiry.timeIntervalSince1970)};
    } catch (...) {
        return nil; // 诊断输出不包含凭证、响应或文件地址。
    }
}

+ (BOOL)cleanupRun:(NSString *)run play:(BOOL)play {
    try {
        const auto value = identifier(run);
        if (play) return cleanup("/", value);
        const auto grant = localGrant();
        Client client(local, region, "", grant[0].c_str(), grant[1].c_str(), grant[2].c_str());
        const auto path = "/ft-harmony-test/" + value + "/data";
        const auto removed = client.request("DeleteObject", "DELETE", path);
        if (removed.status != 404 && (removed.error || removed.status != 204)) return NO;
        return client.request("HeadObject", "HEAD", path).status == 404;
    } catch (...) {
        return NO;
    }
}
@end

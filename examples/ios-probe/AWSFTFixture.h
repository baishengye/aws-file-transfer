#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN
/// 仅供模拟器诊断。仅在显式点击开始上传或运行公开站专项时使用 Play。
@interface AWSFTFixture : NSObject
/// run 为本轮随机的 32 位小写十六进制串。首次上传传 YES，续传、下载传 NO。
+ (nullable NSDictionary *)targetForRun:(NSString *)run play:(BOOL)play create:(BOOL)create;
/// 调用前需确认本轮已取得目标，未合并的分片须先通过 SDK 取消并清理。
+ (BOOL)cleanupRun:(NSString *)run play:(BOOL)play;
@end
NS_ASSUME_NONNULL_END

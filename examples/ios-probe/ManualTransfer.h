#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN
/// 工作队列按序传递状态和当前方向的速度、含在途数据的传输字节数。速度为负表示暂无样本。
typedef void (^ManualUpdate)(NSString *status, int64_t transferredBytes, double bytesPerSecond);

/// 一个实例仅管理一次诊断。工作方法同步执行，请在串行队列调用，方法返回后再读取结果。
@interface ManualTransfer : NSObject
@property(nonatomic, readonly) NSString *name;
@property(nonatomic, readonly) int64_t length;
@property(nonatomic, readonly) BOOL uploaded;
@property(nonatomic, readonly) BOOL uncertain;
@property(nonatomic, readonly) BOOL verified;
@property(nonatomic, readonly) BOOL cleanupPending;
- (instancetype)initWithPlay:(BOOL)play;
/// 传空时在本轮目录生成 13 MiB 示例。验证原文件不请求网络。
- (BOOL)prepare:(nullable NSURL *)source;
/// 成功返回 nil，失败返回面向用户的提示。合并结果不明时只执行核实。
- (nullable NSString *)upload:(ManualUpdate)update;
/// 下载并验证成功后尝试自动清理测试对象和本轮目录。
- (nullable NSString *)download:(ManualUpdate)update;
/// 失败时保留清理所需的断点，允许用户稍后重试。
- (BOOL)cleanup;
@end
NS_ASSUME_NONNULL_END

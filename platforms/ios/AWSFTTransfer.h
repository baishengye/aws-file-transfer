#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

/// 工作线程上的同步通知。字节数为十进制字符串，completed 才表示整个任务成功。
typedef void (^AWSFTProgress)(NSDictionary *progress);

/**
 * S3 传输和本地任务管理。请在工作线程调用所有方法，更新界面时自行切回主线程。
 *
 * target 包含 endpoint、region、bucket、objectKey、accessKeyId、secretAccessKey、
 * sessionToken 和 expirationUnixSeconds。每次调用重新传入有效临时凭证。
 * options 包含 directory、scope、taskId、partBytes、concurrency 和 maxParts。
 * directory 是已存在的应用私有目录绝对路径。返回 nil 或 NO 表示失败，
 * error.localizedDescription 为 FT_ 错误码。
 *
 * 分片上传和分段下载的进度包含三个十进制字符串。totalBytes 是文件总字节数，
 * transferredBytes 包含当前在途字节，传输中约每 200 毫秒更新，重试时可能回退。
 * confirmedBytes 只统计已提交的回执，重启后按此断点恢复。以 completed 判断成功。
 */
__attribute__((visibility("default")))
@interface AWSFTTransfer : NSObject

- (instancetype)init NS_UNAVAILABLE;
+ (instancetype)new NS_UNAVAILABLE;

/// 直接打开可随机读取的本地文件 URL，创建或继续分片上传。返回本批次的最终进度。
+ (nullable NSDictionary *)upload:(NSDictionary *)target
                            source:(NSURL *)url
                           options:(NSDictionary *)options
                          progress:(nullable AWSFTProgress)progress
                             error:(NSError * _Nullable * _Nullable)error;

/// 分段下载到 directory 下的单个文件名。全部校验成功后发布，禁止覆盖已有文件。
+ (nullable NSDictionary *)download:(NSDictionary *)target
                        destination:(NSString *)name
                            options:(NSDictionary *)options
                           progress:(nullable AWSFTProgress)progress
                              error:(NSError * _Nullable * _Nullable)error;

/// 仅在合并结果不确定且已确认对象归属时使用。完整比对本地文件与远端对象，不重放合并。
+ (nullable NSDictionary *)verifyUpload:(NSDictionary *)target
                                  source:(NSURL *)url
                                 options:(NSDictionary *)options
                                   error:(NSError * _Nullable * _Nullable)error;

/// 任务取消且执行者退出后，中止远端上传会话或删除尚未发布的下载临时文件。
+ (BOOL)cleanup:(NSDictionary *)target
         options:(NSDictionary *)options
           error:(NSError * _Nullable * _Nullable)error;

/**
 * 对指定 directory、scope 操作任务库。pending、unfinished 返回任务 ID 数组。
 * 其余操作须提供 taskId，get、pause、resume、cancel 返回任务快照，acknowledge
 * 成功返回 @YES。resume 只更改意图，随后需重新调用上传或下载。
 */
+ (nullable id)store:(NSString *)action
             options:(NSDictionary *)options
               error:(NSError * _Nullable * _Nullable)error;

/// 整文件上传 0 至 8 MiB。返回 bytes、httpStatus 和带双引号的 etag，不建立任务。
+ (nullable NSDictionary *)put:(NSDictionary *)target
                         source:(NSURL *)url
                       progress:(nullable AWSFTProgress)progress
                          error:(NSError * _Nullable * _Nullable)error;

/// 条件下载 0 至 8 MiB 到全新私有临时文件。返回成功后由调用方发布文件。
+ (nullable NSDictionary *)get:(NSDictionary *)target
                    destination:(NSURL *)temporaryURL
                   expectedETag:(NSString *)etag
                       progress:(nullable AWSFTProgress)progress
                          error:(NSError * _Nullable * _Nullable)error;

@end

NS_ASSUME_NONNULL_END

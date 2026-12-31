#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

/// 工作线程上的同步通知。字节数为十进制字符串，completed 才表示整个任务成功。
typedef void (^AWSFTProgress)(NSDictionary *progress);

/// 单个托管任务的状态变化，取值见 AWSFTManagedTask.onStateChange。
typedef void (^AWSFTStateChange)(NSString *state);

/**
 * S3 传输和本地任务管理。请在工作线程调用所有方法，更新界面时自行切回主线程。
 *
 * 临时凭证模式下，target 包含 endpoint、region、bucket、objectKey、accessKeyId、secretAccessKey、
 * sessionToken 和 expirationUnixSeconds。每次调用重新传入有效临时凭证。
 * 预签名下载单独使用 downloadByURL，target 仅需 url 和 resourceId。
 * 预签名上传使用 uploadByURL，直接提供完整 PUT 地址和对应的签名请求头。
 * options 包含 directory、scope、taskId、partBytes、concurrency 和 maxParts。
 * concurrency 为 1 至 4 的整数，实际分片并发同时受全局配置限制。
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

/**
 * 共享分片调度器，仅操作内存。configure 接受总文件数 files（1 至 8）、单文件的
 * 分片上限 parts（1 至 4）、全局请求名额 requests（1 至 32），三者默认均为 2。
 * uploads 和 downloads 分别限制同时上传或下载的文件数（1 至 8），省略时各取 files。
 * 仅在没有任务实例时允许配置。stats 返回 running、waiting、reservedRequests。
 * 分片任务建议通过 AWSFTManagedTask 管理。单次 PUT 不创建持久化任务。
 *
 * PUT 通过 claimUrlUpload 登记 options 和移除查询串的 url，沿用 enqueue、whenReady 和 release。
 * 已获准时使用 cancelUrlUpload 和 ticket 请求取消，返回 canceled 标记请求是否已接受。
 * 等待中仍使用 withdraw 撤回。实际结果以传输函数返回值为准。
 *
 * 自定义桥可用 claim 登记 direction、options 与写入目标，返回 ticket。上传目标
 * 为 endpoint、bucket、objectKey，下载为 destination。enqueue 返回 queued 布尔值，
 * 表示本次调度是否需要等待。无论是否等待，入队后都应订阅 whenReady，
 * 获准后将 ticket 放进传输 options。撤回等待用 withdraw。执行退出后用 finish 归还
 * 名额，release 释放任务和目标。op 放在请求字典中，不能持久化或复用旧 ticket。
 */
+ (nullable NSDictionary *)schedule:(NSDictionary *)request
                              error:(NSError * _Nullable * _Nullable)error;

/// 等待名额不占用网络线程。完成回调只调用一次，可能同步触发或运行在其他工作线程。
+ (void)whenReady:(NSNumber *)ticket completion:(void (^)(NSError * _Nullable error))completion;

/// 直接打开可随机读取的本地文件 URL，创建或继续分片上传。返回本批次的最终进度。
+ (nullable NSDictionary *)upload:(NSDictionary *)target
                            source:(NSURL *)url
                           options:(NSDictionary *)options
                          progress:(nullable AWSFTProgress)progress
                             error:(NSError * _Nullable * _Nullable)error;

/**
 * 通过预签名 PUT 地址流式上传一个普通文件，无须 STS 凭证。地址需保持原始编码。
 * headers 仅传服务端要求的请求头，最多 32 对，不得自行指定 Host 或 Content-Length。
 * options 需包含 directory、scope、taskId，可选 ticket。每次只占一个请求名额。
 * 传输中请保持文件不变。仅在收到成功响应后确认字节数，无 ETag 时返回空字符串。
 * 无分片、断点或自动重试。取消或丢失响应时远端可能已写入，重试前请核实结果。
 */
+ (nullable NSDictionary *)uploadByURL:(NSString *)url
                                source:(NSURL *)file
                               headers:(nullable NSDictionary<NSString *, NSString *> *)headers
                               options:(NSDictionary *)options
                              progress:(nullable AWSFTProgress)progress
                                 error:(NSError * _Nullable * _Nullable)error;

/// 分段下载到 directory 下的单个文件名。全部校验成功后发布，禁止覆盖已有文件。
+ (nullable NSDictionary *)download:(NSDictionary *)target
                        destination:(NSString *)name
                            options:(NSDictionary *)options
                           progress:(nullable AWSFTProgress)progress
                              error:(NSError * _Nullable * _Nullable)error;

/**
 * 使用完整 GET 预签名 URL 分段下载，调度、进度及目录规则与 download 相同。
 * target.url 是服务端原样返回的字符串（最长 32768 个 UTF-8 字节），不要先解码或再编码。
 * target.resourceId 是跨续签稳定的资源标识（1 至 1024 个 UTF-8 字节），不要使用 URL。
 * 更换链接时沿用 resourceId、目标文件名和原任务选项，SDK 校验文件版本后再续传。
 */
+ (nullable NSDictionary *)downloadByURL:(NSDictionary *)target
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
 * 预签名下载取消后，核实任务及文件身份并清理本地临时文件。
 * target 只需原 resourceId，无须有效 URL，不会发起网络请求。
 */
+ (BOOL)cleanupByURL:(NSDictionary *)target
             options:(NSDictionary *)options
               error:(NSError * _Nullable * _Nullable)error;

/**
 * 对指定 directory、scope 操作任务库。pending、unfinished 返回任务 ID 数组。
 * 其余操作须提供 taskId，get、pause、resume、cancel 返回任务快照，acknowledge
 * 成功返回 @YES。resume 只更改意图，随后需重新调用上传或下载。
 * queueList 按入队顺序列出 taskId、direction 和 paused。queueAdd 需传以上三个
 * 字段，queuePause 需 taskId 和布尔值 paused，queueRemove 需 taskId。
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

/**
 * 单个原生分片任务。创建时独占任务与写入目标，并将待办写入当前作用域的任务库。
 * 创建和控制涉及本地存储，请放在工作线程。提供 restore:YES 接管同方向旧待办时，
 * 由宿主重新提供原文件、目标和有效授权。等待日志不会保存这些数据。
 */
__attribute__((visibility("default")))
@interface AWSFTManagedTask : NSObject

- (instancetype)init NS_UNAVAILABLE;
+ (instancetype)new NS_UNAVAILABLE;

+ (nullable instancetype)upload:(NSDictionary *)target
                         source:(NSURL *)url
                        options:(NSDictionary *)options
                        restore:(BOOL)restore
                          error:(NSError * _Nullable * _Nullable)error;

+ (nullable instancetype)download:(NSDictionary *)target
                      destination:(NSString *)name
                          options:(NSDictionary *)options
                          restore:(BOOL)restore
                            error:(NSError * _Nullable * _Nullable)error;

/**
 * 创建预签名下载任务。授权只在内存中保留，恢复时由宿主传入新的 URL 和相同 resourceId。
 * FT_EXPIRED 后请使用新授权和 restore:YES 重新创建句柄。
 */
+ (nullable instancetype)downloadByURL:(NSDictionary *)target
                            destination:(NSString *)name
                                options:(NSDictionary *)options
                                restore:(BOOL)restore
                                  error:(NSError * _Nullable * _Nullable)error;

/**
 * 上传、下载共用的状态回调。建议启动前设置。设为 nil 后停止接收新事件。
 * queued 仅在本轮确实排队时发出，running 表示已获准执行，早于打开文件或首条进度。
 * paused 表示已暂停，partial 表示本批片数用完，二者都可再次启动。
 * completed、failed、canceled 分别表示完成、失败和取消。主动关闭空闲句柄时发出 closed。
 * 恢复为暂停的实例设置回调时也会收到 paused。短期凭证过期由宿主重新授权和创建实例。
 * 同一任务在后台串行通知，状态回调可以请求暂停或取消。刷新界面请切回主线程。
 * 监听器需要引用本任务时请弱引用，避免循环持有。
 */
@property (nonatomic, copy, nullable) AWSFTStateChange onStateChange;

/// 启动或恢复，成功入队后本轮 completion 恰好一次。回调在工作线程，勿阻塞或抛异常。
/// 暂停或取消导致本轮以 FT_CONFLICT 退出。暂停时保留句柄，等待回调后可再次调用此方法。
- (BOOL)startWithProgress:(nullable AWSFTProgress)progress
               completion:(void (^)(NSDictionary * _Nullable result, NSError * _Nullable failure))completion
                    error:(NSError * _Nullable * _Nullable)error;

/// 保存暂停意图，撤回未执行请求。已进入传输但尚无任务行时，等待首次进度或传输退出。
- (BOOL)pause:(NSError * _Nullable * _Nullable)error;

/// 保存取消意图，执行者退出后清理并移除待办。若任务空闲，会在当前工作线程同步清理。
- (BOOL)cancel:(NSError * _Nullable * _Nullable)error;

/// 释放空闲句柄，保留待办以便下次恢复。正在排队或执行时返回 FT_BUSY。
- (BOOL)close:(NSError * _Nullable * _Nullable)error;

@end

NS_ASSUME_NONNULL_END

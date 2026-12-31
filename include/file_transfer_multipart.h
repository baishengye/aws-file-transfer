/**
 * @file
 * @brief 分片上传和分段下载的同步工作线程接口。
 *
 * 每次调用只操作一个任务，任务由目录、scope 和 task_id 共同标识。
 * 任务库使用 SDK 的独立 SQLite 文件。调用方提供临时授权并负责到期后续签。
 * 恢复时可以更新凭据、并发和本次片数预算，不能更换目标、分片大小或源内容。
 *
 * @par 运行与恢复
 * 调用前为选项和进度结构体填写 struct_size 以及 FT_ABI_VERSION。
 * 进度仅在 FT_OK 时有效。completed 为 0 时可以再次调用同一接口继续执行。
 * 成功任务在宿主调用 ft_store_acknowledge() 前可通过 ft_store_pending() 查询。
 * 零字节对象请使用整文件接口。
 */
#ifndef FT_FILE_TRANSFER_MULTIPART_H
#define FT_FILE_TRANSFER_MULTIPART_H
#ifndef FT_FILE_TRANSFER_S3_H
#include "file_transfer_s3.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 一次操作的完整预签名 GET 或 PUT 地址。URL 只在本次执行期间借用，禁止持久化。
 * 续签后须提供相同的资源标识。客户端不解码、拼接或重新签名路径与查询参数。
 */
typedef struct {
    uint32_t struct_size;            /**< 设为 sizeof(ft_presigned_target)。 */
    uint32_t abi_version;            /**< 设为 FT_ABI_VERSION。 */
    const char *url;                 /**< 完整 HTTP 或 HTTPS 地址，最多 32768 字节，须已编码。 */
    const char *resource_id;         /**< 下载的非敏感业务文件标识，PUT 忽略。1 到 1024 字节，不可使用 URL。 */
    const char *system_ca_directory; /**< HTTPS 同 ft_s3_target，iOS 固定传 "/"。 */
} ft_presigned_target;

/** @brief 同一进程所有分片上传、分段下载合计最多同时处理的文件数。 */
#define FT_MAX_CONCURRENT_FILES 8u
/** @brief 每个文件最多并发传输的分片数。 */
#define FT_MAX_CONCURRENT_PARTS 4u
/** @brief 全部文件可共享的分片名额上限。 */
#define FT_MAX_CONCURRENT_REQUESTS 32u

/** @brief 分片传输专用状态码。 */
enum {
    FT_CANCELED = 15, /**< 单次 PUT 已取消，远端可能已收到请求。 */
    FT_UNCERTAIN = 12  /**< 远端合并结果无法确认。请先核实对象，禁止盲目重建或再次合并。 */
};

/** @brief 任务定位与单次调度参数。所有字符串在调用结束前应保持有效。 */
typedef struct {
    uint32_t struct_size;   /**< 设为 sizeof(ft_transfer_options)。 */
    uint32_t abi_version;   /**< 设为 FT_ABI_VERSION。 */
    const char *directory;  /**< 宿主已创建的私有目录绝对路径，最长 4095 字节。 */
    const char *scope;      /**< 账号和环境的稳定隔离标识，1 到 100 个 UTF-8 字节。 */
    const char *task_id;    /**< 作用域内唯一的任务标识，1 到 255 个 UTF-8 字节。 */
    uint64_t part_bytes;    /**< 上传片长 5 至 8 MiB，下载段长 256 KiB 至 8 MiB。最多 10000 片，恢复和清理沿用原值。 */
    uint32_t concurrency;   /**< 单个任务的数据请求并发上限，支持 1 至 4。 */
    uint32_t max_parts;     /**< 本次最多新传输的片数，1 到 10000。0 表示传完所有缺片。 */
    uint64_t scheduler_ticket; /**< 普通调用设为 0，自动参与全局调度。托管任务填入已获准的实例编号。 */
} ft_transfer_options;

/** @brief 本次工作结束时的任务进度，已确认字节包含本次复用的分片。 */
typedef struct {
    uint32_t struct_size;       /**< 设为 sizeof(ft_transfer_progress)。 */
    uint32_t abi_version;       /**< 设为 FT_ABI_VERSION。 */
    uint64_t total_bytes;       /**< 文件总字节数。 */
    uint64_t confirmed_bytes;   /**< 已提交回执的字节数，可能分布在不相邻区间。 */
    uint32_t transferred_parts; /**< 本次实际发送并提交的分片或下载区间数。 */
    uint32_t reused_parts;      /**< 本次开始时校验通过并复用的片数。 */
    uint32_t completed;         /**< 1 表示远端已合并或本地已发布，0 表示还有缺片。 */
    uint32_t peak_in_flight;    /**< 实测 HTTP 请求的并发峰值。无完整采样时为 0。 */
    char etag[256];             /**< 完成时返回带双引号的对象 ETag，未完成时为空。 */
    uint64_t transferred_bytes; /**< 已确认 + 在途字节。上传为交给 HTTP 发送层，下载为已收到的正文。重试可回退，不用于恢复。 */
} ft_transfer_progress;

/**
 * @brief 分片传输的实时进度回调，运行在调用传输函数的工作线程。
 * @param[in] progress 仅在回调期间有效，保留时请复制。不会包含文件内容或凭证。
 * @param[in] user_data 调用方提供的上下文，需保持有效直到传输函数返回。
 * @note 分片传输中约每 200 毫秒采样，有变化就通知，无变化时约每秒补报原值。起点、分片确认、成功完成立即通知。
 *       进度展示用 transferred_bytes，断点用 confirmed_bytes。最后一片确认时 completed 仍为 0，只有合并或发布成功才为 1。
 *       请快速返回，禁止跨 C 边界抛异常。函数返回后不会再回调。
 */
typedef void (*ft_progress_callback)(const ft_transfer_progress *progress, void *user_data);

/** @brief 以去掉查询串的 URL 申请单次上传实例，入队、就绪和释放沿用全局调度器。
 * @param options 使用目录、scope、task_id，单次上传只占一个请求名额。
 * @param url 已编码的 HTTP(S) 地址，建议只传协议、主机和完整路径。
 * @param ticket 成功返回本进程内的实例编号。使用后调用 ft_scheduler_release。
 */
FT_PUBLIC ft_status ft_scheduler_claim_url_upload(const ft_transfer_options *options, const char *url, uint64_t *ticket);

/** @brief 请求取消已获准的单次上传。排队中应使用 ft_scheduler_withdraw。
 * @param ticket 此次上传的实例编号。FT_OK 表示已接受请求，最终结果以执行返回值为准。
 */
FT_PUBLIC ft_status ft_scheduler_cancel_url_upload(uint64_t ticket);

/**
 * @brief 使用完整预签名 PUT 地址流式发送一个文件。仅一次请求，不重试、不记录断点。
 * @param target 已编码的 URL 和系统 CA。无需 STS，忽略 resource_id。
 * @param fd 借用的可读普通文件描述符。长度已知，可为空，执行中禁止改写。
 * @param headers 交替排列的请求头名和值。0 项可传 NULL。禁止重复和覆盖 Host、Content-Length 等协议头。
 * @param header_count 字符串数量，必须为偶数，最多 64 个。名称 1 到 128 字节，值 1 到 8192 个可打印 ASCII 字节。
 * @param options 任务身份及可选调度票据。每次占一个名额，忽略分片大小。max_parts 必须为零。
 * @param callback 可选的工作线程进度回调。只有成功后才更新 confirmed_bytes。
 * @param user_data 回调上下文，在函数返回前保持有效。
 * @param out 成功时返回最终进度。无 ETag 时为空字符串。
 * @warning 取消或丢失响应并不能证明远端未写入。再次上传前由业务方核对结果。
 */
FT_PUBLIC ft_status ft_s3_upload_url_fd_observed(const ft_presigned_target *target, int fd,
    const char *const *headers, uint32_t header_count, const ft_transfer_options *options,
    ft_progress_callback callback, void *user_data, ft_transfer_progress *out);

/**
 * @brief 对同一个源文件创建或恢复分片上传。每次运行分块计算源文件身份。
 * @param[in] target 目标及临时凭证，需允许分片上传、列片和合并。
 * @param[in] fd 借用的可读普通文件描述符。调用期间保持有效，文件不可修改。
 * @param[in] options 任务标识、分片和并发设置。
 * @param[out] out 已初始化的进度缓冲区。
 * @retval FT_OK 本次预算已执行或任务已完成，请检查 completed。
 * @retval FT_CHANGED 源内容、存储目标或任务绑定发生变化。
 * @retval FT_EXPIRED 临时授权已到期，续签后可以恢复。
 * @retval FT_UNCERTAIN 合并已发出或可能已发出，需要先核实远端状态。
 * @retval FT_BUSY 任务正在执行。
 */
FT_PUBLIC ft_status ft_s3_upload_fd(const ft_s3_target *target, int fd, const ft_transfer_options *options,
                                    ft_transfer_progress *out);

/**
 * @brief 分片上传并按顺序通知恢复起点、每片回执提交和最终成功。
 * @param[in] target 存储目标和上传授权。
 * @param[in] fd 保持有效的只读源文件描述符。
 * @param[in] options 原任务标识、分片大小及本次调度设置。
 * @param[in] callback 可空的 ft_progress_callback，报告发送进度和已确认断点。
 * @param[in] user_data 传给回调的上下文，可为空。
 * @param[out] out 已初始化的进度缓冲区。
 * @return 同 ft_s3_upload_fd。失败时可能已有部分进度回调，使用函数返回码判定本次结果。
 * @see ft_s3_upload_fd
 */
FT_PUBLIC ft_status ft_s3_upload_fd_observed(const ft_s3_target *target, int fd, const ft_transfer_options *options,
                                             ft_progress_callback callback, void *user_data, ft_transfer_progress *out);

/**
 * @brief 合并结果未知时，显式比对整个远端对象，确认内容一致后提交成功记录。
 * @param[in] target 原目标及允许 HEAD 和条件 Range GET 的临时授权。
 * @param[in] fd 原上传源的可读描述符，调用期间不得更改文件。
 * @param[in] options 原任务标识和片长。核对时按片串行读取整个对象，不使用本次片数预算。
 * @param[out] out 已初始化的进度缓冲区。核对成功时 transferred_parts 为 0。
 * @pre 宿主已确认对象键的归属，允许按内容一致认定成功。相同内容不证明是本次上传创建的对象。
 * @note 此操作只发起读取请求，不能重放合并。无法核实时保留原阶段。
 * @retval FT_OK 原源文件与远端全部字节一致，成功结果可供确认。
 * @retval FT_CONFLICT 任务不处于等待核实的上传合并阶段。
 * @retval FT_CHANGED 目标、源内容或远端对象发生变化。
 */
FT_PUBLIC ft_status ft_s3_verify_upload_fd(const ft_s3_target *target, int fd, const ft_transfer_options *options,
                                           ft_transfer_progress *out);

/**
 * @brief 在应用私有目录中创建或恢复分段下载，校验完整后发布且不覆盖既有文件。
 * @param[in] target 对象及临时凭证，需允许 HEAD 与条件 Range GET。
 * @param[in] destination 目录内的单个目标文件名，最长 255 字节。禁止路径分隔符、控制字符、
 *             单点和双点目录或 .ft- 前缀。请为每个任务分配独立的文件名。
 * @param[in] options 任务标识、分片和并发设置。宿主不得改动 SDK 临时文件。
 * @param[out] out 已初始化的进度缓冲区。
 * @retval FT_OK 本次预算已执行或任务已完成，请检查 completed。
 * @retval FT_CHANGED 对象版本、长度或绑定目标已改变。
 * @retval FT_CONFLICT 文件名已占用或任务状态不允许继续。
 * @retval FT_FILE_ERROR 创建、同步、写入或发布临时文件失败。
 * @retval FT_BUSY 任务正在执行。
 */
FT_PUBLIC ft_status ft_s3_download_file(const ft_s3_target *target, const char *destination,
                                        const ft_transfer_options *options, ft_transfer_progress *out);

/**
 * @brief 分段下载并通知已确认的进度。文件同步落盘且区间回执提交后才会计数。
 * @param[in] target 存储目标和条件读取授权。
 * @param[in] destination 应用私有目录中的目标文件名。
 * @param[in] options 原任务标识、分片大小及本次调度设置。
 * @param[in] callback 可空的 ft_progress_callback，报告接收进度、已提交区间和最终发布结果。
 * @param[in] user_data 传给回调的上下文，可为空。
 * @param[out] out 已初始化的进度缓冲区。
 * @return 同 ft_s3_download_file。失败时不得将最后一次已确认字节数视为成功。
 * @see ft_s3_download_file
 */
FT_PUBLIC ft_status ft_s3_download_file_observed(const ft_s3_target *target, const char *destination,
                                                 const ft_transfer_options *options, ft_progress_callback callback,
                                                 void *user_data, ft_transfer_progress *out);

/**
 * @brief 为已取消的任务终止远端上传会话或删除未发布的下载临时文件，可重复执行。
 * @param[in] target 原存储目标和有效临时凭证。清理上传需要中止分片上传权限。
 * @param[in] options 原任务标识和分片大小。并发和片数预算应为合法值，清理不会传输新片。
 * @pre 先用 ft_store_change() 将意图设置为 FT_CANCEL，再等待执行者退出。
 * @return 清理完成返回 FT_OK。任务保留在库中，仍为取消状态。
 * @retval FT_BUSY 仍有执行者，请等待原调用结束后重试。
 * @retval FT_CONFLICT 任务未取消、正在发布或已完成。
 * @retval FT_CHANGED 目标绑定或临时文件身份发生变化。
 */
FT_PUBLIC ft_status ft_s3_cleanup_cancelled(const ft_s3_target *target, const ft_transfer_options *options);

/**
 * @brief 按预签名 GET 地址下载文件。支持 Range 和强 ETag 时，跨进程复用已确认区间。
 * @param[in] target 下载授权和跨续签保持不变的资源标识。
 * @param[in] destination 私有目录内的新文件名，禁止覆盖。
 * @param[in] options 传输参数和任务标识。
 * @param[in] callback 进度回调，可为空。
 * @param[in] user_data 回调上下文。
 * @param[in,out] out 已初始化的结果。成功后检查 completed。
 * @retval FT_EXPIRED 授权明确过期，取得新 URL 后可使用原任务重试。
 * @retval FT_CHANGED 已绑定的资源、文件长度或对象版本不一致。
 * @retval FT_S3_FAILED 请求失败或响应缺少必要信息。
 */
FT_PUBLIC ft_status ft_s3_download_url_observed(const ft_presigned_target *target, const char *destination,
                                                const ft_transfer_options *options, ft_progress_callback callback,
                                                void *user_data, ft_transfer_progress *out);

/**
 * @brief 清理已取消的预签名下载。仅检查本地任务与临时文件，不需要有效授权或网络。
 * @param[in] target 仅使用结构大小、版本和 resource_id，url 和 system_ca_directory 可为空。
 * @param[in] options 原任务的 scope、task_id 和片长。
 * @return 清理成功返回 FT_OK，未取消或绑定不一致时拒绝删除。
 */
FT_PUBLIC ft_status ft_s3_cleanup_url(const ft_presigned_target *target, const ft_transfer_options *options);

/**
 * @brief 配置同一进程内共享的分片传输预算，同时将两个方向的上限重置为 files。存在任务实例时返回 FT_BUSY。
 * @param[in] files 同时运行的文件数上限，1 至 8，默认 2。
 * @param[in] parts 单文件的请求数上限，1 至 4，默认 2。
 * @param[in] requests 全部文件的请求名额上限，1 至 32，默认 2。
 */
FT_PUBLIC ft_status ft_scheduler_configure(uint32_t files, uint32_t parts, uint32_t requests);

/**
 * @brief 空闲时设置总预算和分方向文件上限。上传和下载合计最多 8 个文件。
 * @param[in] files 上传与下载同时执行的文件数上限，1 至 8。
 * @param[in] parts 单文件的分片并发上限，1 至 4，仍受传输选项 concurrency 限制。
 * @param[in] requests 所有文件共享的分片请求名额，1 至 32。
 * @param[in] uploads 同时执行的上传文件数上限，1 至 8，受 files 限制。
 * @param[in] downloads 同时执行的下载文件数上限，1 至 8，受 files 限制。
 * @retval FT_INVALID 参数越界，原设置不变。
 * @retval FT_BUSY 存在持有、排队或运行中的任务，原设置不变。
 */
FT_PUBLIC ft_status ft_scheduler_configure_ex(uint32_t files, uint32_t parts, uint32_t requests,
                                              uint32_t uploads, uint32_t downloads);

/**
 * @brief 获取同一时刻的调度快照。输出指针可以为空。
 * @param[out] running 已获准的文件数。
 * @param[out] waiting 正在等待名额的文件数，不含已暂停任务。
 * @param[out] reserved 已分配的请求名额数，并非实际 HTTP 连接数。
 */
FT_PUBLIC void ft_scheduler_stats(uint32_t *running, uint32_t *waiting, uint32_t *reserved);

/**
 * @brief 创建任务实例，独占任务标识和写入目标，直到释放。此操作不访问网络或磁盘。
 * @param[in] options 提供目录、作用域、任务标识、请求并发及结构版本。应将结构体清零后初始化。
 * @param[in] direction FT_UPLOAD 或 FT_DOWNLOAD。
 * @param[in] endpoint 上传端点，下载传空指针。
 * @param[in] bucket 上传存储桶，下载传空指针。
 * @param[in] object_key 上传目标原始键，下载传空指针。
 * @param[in] destination 目录内的下载文件名，上传传空指针。
 * @param[out] ticket 仅在本进程当前生命周期内有效的正整数。不可跨进程持久化。
 * @retval FT_BUSY 同一目录、作用域和任务标识的实例已存在。
 * @retval FT_CONFLICT 同一远端对象或本地下载路径已被占用。
 */
FT_PUBLIC ft_status ft_scheduler_claim(const ft_transfer_options *options, uint32_t direction, const char *endpoint,
                                       const char *bucket, const char *object_key, const char *destination, uint64_t *ticket);

/**
 * @brief 申请名额，按入队顺序调度，某一方向已满时允许另一方向继续。成功后注册一次就绪通知。
 * @param[in] ticket 已创建或上一轮已结束的实例。
 */
FT_PUBLIC ft_status ft_scheduler_enqueue(uint64_t ticket);

/**
 * @brief 入队并返回本次调度结果。通过 ft_scheduler_on_ready() 继续接收获准或撤回通知。
 * @param[in] ticket 已创建或上一轮已结束的实例。
 * @param[out] queued 不可为空。成功时 1 表示入队后仍在等待，0 表示立即获准。失败时置 0。
 * @note 结果与派发在同一临界区内确定。任务随后可能已获准，请勿用此值代替就绪通知。
 */
FT_PUBLIC ft_status ft_scheduler_enqueue_ex(uint64_t ticket, uint32_t *queued);

/**
 * @brief 可能同步或在任意工作线程触发。快速返回，不抛异常。在工作线程执行获准的传输。
 * @param[in] status FT_OK 表示分配成功，FT_CONFLICT 表示已撤回。
 * @param[in] data 注册时提供的上下文。
 */
typedef void (*ft_scheduler_callback)(ft_status status, void *data);

/**
 * @brief 每轮只注册一次。返回 FT_OK 时保证通知一次，失败时不触发通知。
 * @param[in] ticket 已入队的实例。
 * @param[in] callback 就绪或撤回通知。
 * @param[in] data 在通知前保持有效的上下文。
 */
FT_PUBLIC ft_status ft_scheduler_on_ready(uint64_t ticket, ft_scheduler_callback callback, void *data);

/**
 * @brief 仅撤回尚未获准的任务。已获准时返回 FT_CONFLICT，需改用任务库控制执行意图。
 * @param[in] ticket 待撤回的实例。成功后保留写入目标，可再次入队。
 */
FT_PUBLIC ft_status ft_scheduler_withdraw(uint64_t ticket);

/**
 * @brief 本轮结束后归还名额，保留任务与写入目标。正在执行时返回 FT_BUSY。
 * @param[in] ticket 对应本轮的实例。
 */
FT_PUBLIC ft_status ft_scheduler_finish(uint64_t ticket);

/**
 * @brief 关闭实例并归还名额和写入目标。正在执行时返回 FT_BUSY，应等待其退出。
 * @param[in] ticket 待关闭的实例。
 */
FT_PUBLIC ft_status ft_scheduler_release(uint64_t ticket);

#ifdef __cplusplus
}
#endif
#endif

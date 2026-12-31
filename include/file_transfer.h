/**
 * @file
 * @brief 上传和下载任务的本地持久化接口（预览版）。
 *
 * 任务库保存执行意图、传输进度、分片回执和待确认结果。调用方负责网络请求、
 * 文件读写、发布和远端清理。任务标识、资源标识及回执会写入数据库，请勿传入
 * 凭据、预签名 URL 或其他敏感信息。
 *
 * @par 线程与所有权
 * 所有调用同步执行。一个句柄由一个工作线程串行使用，读、写、关闭均不可并发。
 * 同一任务的状态变更应串行提交。输入字符串须为以 NUL 结尾的非空 UTF-8，
 * 调用方负责在函数返回前保持其有效。输出字符串和数组由句柄持有，调用方不能
 * 修改或释放，需要保留时请在同一句柄的下一次调用或关闭之前复制。
 *
 * @par 任务状态与代次
 * 新任务以 FT_ACTIVE、FT_RUN 和代次 1 开始。派发请求时保存当前代次，提交回执
 * 时传回派发时的值。变更意图、接管执行、更换下载临时文件或回退合并与发布阶段后，
 * 通过 ft_store_get() 读取新代次。旧请求不得改用新代次补交回执。
 * 上传合并或下载发布前先进入 FT_FINALIZING，核实结果后再确认成功。
 * 重启后通过 ft_store_unfinished() 找到待继续、待核实或待清理的任务。
 * 成功结果在宿主确认前保留，可通过 ft_store_pending() 单独获取。
 */
#ifndef FT_FILE_TRANSFER_H
#define FT_FILE_TRANSFER_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief 当前 C ABI 版本，用于初始化公开结构体的 abi_version 字段。 */
#define FT_ABI_VERSION 1u
/** @brief 标记动态库对外导出的 C 函数。 */
#define FT_PUBLIC __attribute__((visibility("default")))

/** @brief 绑定账号作用域的任务库句柄，由 ft_store_open() 创建。 */
typedef struct ft_store ft_store;

/**
 * @brief 接口返回的状态码。C++ 异常由实现转换为状态码。
 *
 * 任务库接口的公共错误包括参数无效、存储失败、内存不足和内部错误。
 * 查询缺失记录返回 FT_NOT_FOUND，更新缺失任务返回 FT_CONFLICT。
 * 仅在返回 FT_OK 时使用查询结果。
 */
typedef int32_t ft_status;

/** @brief 通用状态码。 */
enum {
    FT_OK = 0,            /**< 操作成功。 */
    FT_INVALID = 1,       /**< 参数、结构体大小或 ABI 版本不符合约定。 */
    FT_NOT_FOUND = 2,     /**< 查询的任务、分片回执或远端对象不存在。 */
    FT_CONFLICT = 3,      /**< 任务标识重复，或操作与当前任务、代次或回执冲突。 */
    FT_STORAGE_ERROR = 4, /**< 目录检查、数据库打开、迁移或读写失败。 */
    FT_OUT_OF_MEMORY = 5, /**< 分配内存失败。 */
    FT_INTERNAL = 6,      /**< 未归类的内部错误。 */
    FT_BUSY = 13          /**< 任务已被持有或调度器正在使用。 */
};

/** @brief 任务的执行意图，与处理阶段分别存储。 */
enum {
    FT_RUN = 0,   /**< 允许执行当前阶段的操作。 */
    FT_PAUSE = 1, /**< 暂停派发及回执提交，保留已确认进度。 */
    FT_CANCEL = 2 /**< 取消后不可恢复，上传会话或临时文件由调用方负责清理。 */
};

/** @brief 任务的持久化阶段。 */
enum {
    FT_ACTIVE = 0,     /**< 可变更执行意图，处于运行状态时可提交回执。 */
    FT_FINALIZING = 1, /**< 回执已齐全，等待确认远端合并或本地文件发布结果。 */
    FT_SUCCEEDED = 2   /**< 传输结果已保存，是否仍待宿主确认由 pending_ack 表示。 */
};

/** @brief 创建后固定的传输方向。 */
enum {
    FT_UPLOAD = 0,  /**< 上传到远端对象。 */
    FT_DOWNLOAD = 1 /**< 下载到本地文件。 */
};

/**
 * @brief ft_store_get() 返回的任务快照。
 *
 * 结构体存储由调用方提供，字符串指针借用自句柄。尚未设置或不适用的字符串为
 * 空字符串。经由同一句柄执行下一次调用后，已复制的数值仍可使用。
 */
typedef struct {
    uint32_t struct_size;       /**< 输入缓冲区大小，初始化为 sizeof(ft_task_view)，成功后为写入大小。 */
    uint32_t abi_version;       /**< 调用前设为 FT_ABI_VERSION。 */
    const char *resource_id;    /**< 宿主指定的资源标识。 */
    const char *upload_id;      /**< 当前上传会话标识，上传成功或确认取消清理后清空。 */
    const char *result_id;      /**< 成功时保存的业务结果标识，宿主确认后仍保留。 */
    uint64_t size_bytes;        /**< 文件总字节数。 */
    uint64_t part_bytes;        /**< 标准分片字节数，尾片可能更短。 */
    uint64_t confirmed_bytes;   /**< 已确认分片的字节数之和，分片可能不连续。 */
    uint64_t epoch;             /**< 当前执行代次，用于识别过期回执。 */
    uint32_t intent;            /**< 执行意图，取 FT_RUN、FT_PAUSE 或 FT_CANCEL。 */
    uint32_t phase;             /**< 处理阶段，取 FT_ACTIVE、FT_FINALIZING 或 FT_SUCCEEDED。 */
    uint32_t pending_ack;       /**< 1 表示成功结果待宿主确认，0 表示无待确认结果。 */
    uint32_t direction;         /**< 传输方向，取 FT_UPLOAD 或 FT_DOWNLOAD。 */
    const char *object_version; /**< 下载时固定的远端对象版本标识。 */
    const char *temporary_id;   /**< 下载临时文件的身份标识，替换时必须更新，确认取消清理后清空。 */
} ft_task_view;

/**
 * @brief 查询运行时库支持的 C ABI 版本。
 * @return 当前实现的 FT_ABI_VERSION，独立于数据库版本。
 */
FT_PUBLIC uint32_t ft_abi_version(void);

/**
 * @brief 打开指定作用域的任务库，按需建库或在事务中升级旧库。
 * @param[in] private_directory 已存在的应用私有目录绝对路径。不能为根目录，
 *            路径组件不得包含符号链接、单点或双点目录。
 * @param[in] scope 宿主为环境、租户和账号分配的稳定标识，最多 100 个 UTF-8 字节。
 *            各作用域独立建库，目录名使用可逆的十六进制编码。
 * @param[out] out 非空句柄输出地址。成功时由调用方负责关闭，失败时置为 NULL。
 * @retval FT_OK 可使用返回的句柄。
 * @retval FT_INVALID 路径格式、作用域或输出地址无效。
 * @retval FT_STORAGE_ERROR 路径不可用、数据库属于其他应用、版本未知或初始化失败。
 * @see ft_store_close
 */
FT_PUBLIC ft_status ft_store_open(const char *private_directory, const char *scope, ft_store **out);

/**
 * @brief 关闭任务库，释放句柄及其持有的所有查询结果。
 * @param[in] store 要关闭的句柄。允许传入 NULL。非空句柄只能关闭一次。
 * @pre 同一句柄的其他调用均已返回。
 */
FT_PUBLIC void ft_store_close(ft_store *store);

/**
 * @brief 创建上传任务及分片计划，初始上传会话为空。
 * @param[in] store 任务库句柄。
 * @param[in] task 作用域内唯一的任务标识，上传和下载共用该标识空间。
 * @param[in] resource 宿主用于定位源文件的稳定资源标识。
 * @param[in] bytes 文件总字节数，范围为 1 至 INT64_MAX。
 * @param[in] part_bytes 标准分片大小，范围为 1 至 INT64_MAX 字节。
 * @retval FT_OK 任务已创建，尚未发起远端上传。
 * @retval FT_INVALID 分片大小或总长度无效，或向上取整的片数超过 UINT32_MAX。
 * @retval FT_CONFLICT 任务标识已存在，原记录保持不变。
 * @see ft_store_bind_upload
 */
FT_PUBLIC ft_status ft_store_create_upload(ft_store *store, const char *task, const char *resource,
                                           uint64_t bytes, uint64_t part_bytes);

/**
 * @brief 创建下载任务并固定对象版本和临时文件身份。
 * @param[in] store 任务库句柄。
 * @param[in] task 作用域内唯一的任务标识。
 * @param[in] resource 宿主用于定位远端对象的稳定资源标识。
 * @param[in] bytes 对象总字节数，范围为 1 至 INT64_MAX。
 * @param[in] part_bytes 标准下载区间大小，范围为 1 至 INT64_MAX 字节。
 * @param[in] version 本次下载固定使用的版本标识，例如保留双引号的 ETag。
 * @param[in] temporary 宿主分配的临时文件标识，应能区分同一路径下的不同文件。
 * @retval FT_OK 任务已创建。调用方负责创建和维护临时文件。
 * @retval FT_INVALID 分片计划无效或片数超过 UINT32_MAX。
 * @retval FT_CONFLICT 任务标识已存在。
 */
FT_PUBLIC ft_status ft_store_create_download(ft_store *store, const char *task, const char *resource,
                                             uint64_t bytes, uint64_t part_bytes, const char *version,
                                             const char *temporary);

/**
 * @brief 更换下载临时文件，在同一事务内清除所有回执、清零进度并将代次加一。
 * @param[in] store 任务库句柄。
 * @param[in] task 处于 FT_ACTIVE 且意图为 FT_RUN 的下载任务。
 * @param[in] epoch 更换前的当前代次。
 * @param[in] temporary 新文件的标识，必须与旧标识不同。
 * @retval FT_OK 对象版本保持不变。请重新读取代次再派发下载。
 * @retval FT_CONFLICT 任务状态或代次不匹配，或重复使用旧文件标识。
 */
FT_PUBLIC ft_status ft_store_reset_download(ft_store *store, const char *task, uint64_t epoch,
                                            const char *temporary);

/**
 * @brief 记录一个已持久化的下载区间，并在同一事务内更新确认字节数。
 * @pre 调用方已核验响应状态、Content-Range、版本及长度，并完成按偏移写入和文件同步。
 * @param[in] store 任务库句柄。
 * @param[in] task 处于 FT_ACTIVE 且意图为 FT_RUN 的下载任务。
 * @param[in] epoch 派发区间请求时的代次。
 * @param[in] version 请求对应的对象版本标识。
 * @param[in] temporary 实际写入的临时文件标识。
 * @param[in] number 从 1 开始的区间编号，可乱序提交。
 * @param[in] length 实际写入的字节数，须符合分片计划，尾片按剩余字节数计算。
 * @retval FT_OK 已保存。重复提交相同回执不会重复累计进度。
 * @retval FT_CONFLICT 任务、代次、版本、文件、区间或已有回执不匹配。
 */
FT_PUBLIC ft_status ft_store_commit_range(ft_store *store, const char *task, uint64_t epoch,
                                          const char *version, const char *temporary,
                                          uint32_t number, uint64_t length);

/**
 * @brief 在发布下载文件前核验全部区间，并在同一事务内将任务转为 FT_FINALIZING。
 * @pre 调用方已同步临时文件。只有本调用成功后才可执行发布操作。
 * @param[in] store 任务库句柄。
 * @param[in] task 处于 FT_ACTIVE 且意图为 FT_RUN 的下载任务。
 * @param[in] epoch 当前执行代次。
 * @param[in] version 已核实的对象版本。
 * @param[in] temporary 待发布的临时文件标识。
 * @retval FT_OK 已记录发布意图。期间不再接受暂停、取消或区间回执。
 * @retval FT_CONFLICT 任务、代次、版本、临时文件不匹配，或回执未完整覆盖对象。
 * @note 进程重启后先核实文件是否已发布，避免重复发布或覆盖已有文件。
 * @see ft_store_finish_download
 * @see ft_store_rollback_finalizing
 */
FT_PUBLIC ft_status ft_store_publishing(ft_store *store, const char *task, uint64_t epoch,
                                       const char *version, const char *temporary);

/**
 * @brief 检查下载区间完整性，保存成功结果并标记为待确认。
 * @pre 调用方已验证并发布完整文件。此函数仅检查持久化回执和任务元数据。
 * @param[in] store 任务库句柄。
 * @param[in] task 处于 FT_FINALIZING 且意图为 FT_RUN 的下载任务。兼容旧调用方的 FT_ACTIVE 任务。
 * @param[in] epoch 本次下载的执行代次。
 * @param[in] version 已发布文件对应的对象版本。
 * @param[in] temporary 本次下载使用的临时文件标识。
 * @param[in] result_id 宿主可用于追踪发布结果的持久标识。
 * @retval FT_OK 任务进入 FT_SUCCEEDED，结果等待宿主确认。
 * @retval FT_CONFLICT 任务身份或状态不匹配，或回执未完整覆盖对象。
 * @see ft_store_acknowledge
 */
FT_PUBLIC ft_status ft_store_finish_download(ft_store *store, const char *task, uint64_t epoch,
                                             const char *version, const char *temporary,
                                             const char *result_id);

/**
 * @brief 读取任务快照，不改变代次或任务状态。
 * @param[in] store 任务库句柄。
 * @param[in] task 任务标识。
 * @param[in,out] out 调用方提供的快照，先设置 struct_size 和 abi_version。
 *                输出字符串须在同一句柄的下一次调用或关闭前复制。
 * @retval FT_OK 已写入快照。旧版上传结构体只可读取原有字段。
 * @retval FT_NOT_FOUND 此作用域中没有该任务。
 * @retval FT_INVALID 参数、版本或结构体大小无效。
 */
FT_PUBLIC ft_status ft_store_get(ft_store *store, const char *task, ft_task_view *out);

/**
 * @brief 变更执行意图。意图实际改变时，代次加一并保留已有回执。
 * @param[in] store 任务库句柄。
 * @param[in] task 处于 FT_ACTIVE 的任务。
 * @param[in] epoch 变更前的当前代次。
 * @param[in] intent 目标意图，取 FT_RUN、FT_PAUSE 或 FT_CANCEL。
 * @retval FT_OK 意图已生效。以当前代次重复设置相同意图时，代次不变。
 * @retval FT_INVALID 意图值无效。
 * @retval FT_CONFLICT 阶段或代次不匹配，或尝试恢复已取消的任务。
 * @note 宿主负责停止派发、处理在途请求和清理上传会话或下载临时文件。
 * @see ft_store_mark_cleaned
 */
FT_PUBLIC ft_status ft_store_change(ft_store *store, const char *task, uint64_t epoch, uint32_t intent);

/**
 * @brief 新执行者接管运行中的任务，保留会话及回执并将代次加一。
 * @param[in] store 已打开的任务库句柄。
 * @param[in] task 需要接管的任务标识。
 * @param[in] epoch 接管前的当前代次。
 * @retval FT_OK 旧执行者尚未提交的回执将被拒绝，请调用 ft_store_get() 读取新代次。
 * @retval FT_CONFLICT 任务未处于 FT_ACTIVE 和 FT_RUN，或代次不匹配。
 */
FT_PUBLIC ft_status ft_store_reopen(ft_store *store, const char *task, uint64_t epoch);

/**
 * @brief 绑定远端上传会话。更换会话时清除旧分片回执并清零进度，代次不变。
 * @param[in] store 任务库句柄。
 * @param[in] task 处于 FT_ACTIVE 且意图为 FT_RUN 的上传任务。
 * @param[in] epoch 当前执行代次。
 * @param[in] upload 远端返回的上传会话标识 UploadId。
 * @retval FT_OK 会话已绑定。再次绑定相同标识时保留已有进度。
 * @retval FT_CONFLICT 任务方向、状态或代次不匹配。
 */
FT_PUBLIC ft_status ft_store_bind_upload(ft_store *store, const char *task, uint64_t epoch, const char *upload);

/**
 * @brief 将远端已确认的上传分片回执与累计进度一起提交。
 * @param[in] store 任务库句柄。
 * @param[in] task 处于 FT_ACTIVE 且意图为 FT_RUN 的上传任务。
 * @param[in] epoch 派发分片请求时的代次。
 * @param[in] upload 请求使用的上传会话标识。
 * @param[in] number 从 1 开始的分片编号，可乱序提交。
 * @param[in] length 分片字节数，须符合分片计划，尾片按剩余字节数计算。
 * @param[in] etag 远端返回的该分片 ETag，按原值保存和比较。
 * @retval FT_OK 已保存。相同回执重复提交只累计一次。
 * @retval FT_CONFLICT 任务、代次、会话、编号、长度或已有回执不匹配。
 */
FT_PUBLIC ft_status ft_store_commit_part(ft_store *store, const char *task, uint64_t epoch, const char *upload,
                                        uint32_t number, uint64_t length, const char *etag);

/**
 * @brief 核对远端 ListParts 后，撤销缺失或不一致的本地上传回执并扣减该片已确认的字节数。
 * @param[in] store 已打开的任务库句柄。
 * @param[in] task 处于 FT_ACTIVE 且意图为 FT_RUN 的上传任务。
 * @param[in] epoch 本次核对使用的当前执行代次。
 * @param[in] upload 本次核对的上传会话标识 UploadId。
 * @param[in] number 从 1 开始且位于分片计划内的编号。
 * @retval FT_OK 已在同一事务内删除回执并更新进度。回执本就不存在时进度不变。
 * @retval FT_INVALID 句柄、任务标识或上传会话标识无效。
 * @retval FT_CONFLICT 任务、状态、代次、会话或分片编号不匹配。
 * @retval FT_STORAGE_ERROR 数据库操作失败，事务回滚。
 * @note 仅修改本地记录，保留远端会话和其他分片。重传成功后调用 ft_store_commit_part()。
 */
FT_PUBLIC ft_status ft_store_discard_part(ft_store *store, const char *task, uint64_t epoch,
                                         const char *upload, uint32_t number);

/**
 * @brief 读取指定分片的本地回执，可用于对照远端 ListParts 或查找缺失的下载区间。
 * @param[in] store 任务库句柄。
 * @param[in] task 上传或下载任务标识。
 * @param[in] number 从 1 开始的分片编号。
 * @param[out] length 已确认字节数的输出地址。
 * @param[out] etag 借用字符串的输出地址。上传返回分片 ETag，下载返回对象版本标识。
 *             字符串仅在同一句柄的下一次调用或关闭前有效。
 * @retval FT_OK 找到回执。
 * @retval FT_NOT_FOUND 任务或回执不存在，输出长度为 0，字符串指针为 NULL。
 * @retval FT_INVALID 编号为 0 或参数无效。
 */
FT_PUBLIC ft_status ft_store_get_part(ft_store *store, const char *task, uint32_t number,
                                      uint64_t *length, const char **etag);

/**
 * @brief 校验上传分片已完整覆盖文件，记录即将发起远端合并的状态。
 * @param[in] store 任务库句柄。
 * @param[in] task 处于 FT_ACTIVE 且意图为 FT_RUN 的上传任务。
 * @param[in] epoch 当前执行代次。
 * @param[in] upload 当前上传会话标识。
 * @retval FT_OK 任务进入 FT_FINALIZING，后续不再接受分片回执或意图变更。
 * @retval FT_CONFLICT 任务、代次或会话不匹配，或分片不完整。
 * @note 由调用方执行远端合并。若合并结果不确定，先核实远端结果再调用 ft_store_finish()。
 */
FT_PUBLIC ft_status ft_store_finalizing(ft_store *store, const char *task, uint64_t epoch, const char *upload);

/**
 * @brief 将确定尚未合并或发布的任务退回 FT_ACTIVE，递增代次并保留已确认的回执。
 * @pre 调用方已确认上传合并未执行（未发出或远端明确拒绝），或下载文件未发布，且没有在途操作。
 * @warning 任务库无法检查远端对象或本地文件。结果未知时禁止回退，须先核实实际结果。
 * @param[in] store 任务库句柄。
 * @param[in] task 处于 FT_FINALIZING 且意图为 FT_RUN 的任务。
 * @param[in] epoch 进入合并或发布时的执行代次。
 * @param[in] binding 上传传入 UploadId，下载传入临时文件标识。
 * @retval FT_OK 已回退。请重新读取代次，旧代次不能再提交成功结果。
 * @retval FT_CONFLICT 任务状态、代次或绑定标识不匹配，任务保持不变。
 * @see ft_store_get
 */
FT_PUBLIC ft_status ft_store_rollback_finalizing(ft_store *store, const char *task, uint64_t epoch,
                                                const char *binding);

/**
 * @brief 在确认远端合并成功后保存上传结果，清空会话标识并标记为待确认。
 * @param[in] store 任务库句柄。
 * @param[in] task 处于 FT_FINALIZING 的上传任务。
 * @param[in] epoch 合并对应的执行代次。
 * @param[in] upload 合并对应的上传会话标识。
 * @param[in] result_id 宿主可用于追踪远端结果的持久标识。
 * @retval FT_OK 任务进入 FT_SUCCEEDED，结果等待宿主确认。
 * @retval FT_CONFLICT 任务、阶段、代次或会话不匹配，包括重复完成同一任务。
 * @see ft_store_acknowledge
 */
FT_PUBLIC ft_status ft_store_finish(ft_store *store, const char *task, uint64_t epoch, const char *upload,
                                   const char *result_id);

/**
 * @brief 按任务标识升序列出当前作用域内仍需处理的任务。
 * @details 包括运行中、已暂停、处于 FT_FINALIZING 的任务，以及取消后仍保留上传会话
 *          或下载临时文件标识的任务。成功任务即使尚未确认也不在此列表中。
 * @param[in] store 任务库句柄。
 * @param[out] tasks 由句柄持有的只读任务标识数组，空列表返回 NULL。
 * @param[out] count 数组中的任务个数。
 * @retval FT_OK 查询成功。查询本身不改变意图、阶段或代次。
 * @retval FT_INTERNAL 记录数超过 UINT32_MAX 或出现内部错误。
 * @warning 请在同一句柄的下一次调用或关闭前复制所有需要的标识。逐项处理前通过
 *          ft_store_get() 复查状态，不能自动恢复已暂停任务或重放结果未知的合并操作。
 * @see ft_store_mark_cleaned
 * @see ft_store_pending
 */
FT_PUBLIC ft_status ft_store_unfinished(ft_store *store, const char *const **tasks, uint32_t *count);

/**
 * @brief 确认已完成取消清理，清空上传会话和下载临时文件标识。
 * @pre 调用方已停止在途操作，并确认对应上传会话或临时文件已清理或不存在。
 * @param[in] store 任务库句柄。
 * @param[in] task 处于 FT_ACTIVE 且意图为 FT_CANCEL 的任务。
 * @param[in] epoch 取消生效后通过 ft_store_get() 读取的当前代次。
 * @retval FT_OK 已标记，重复确认仍成功。任务保留取消状态、原代次、已确认进度和回执。
 * @retval FT_CONFLICT 任务不存在、状态不符或代次不匹配。
 * @warning 此函数只更新本地记录。实际清理失败或结果未知时请保留标识以便重试。
 * @see ft_store_unfinished
 */
FT_PUBLIC ft_status ft_store_mark_cleaned(ft_store *store, const char *task, uint64_t epoch);

/**
 * @brief 按任务标识升序列出本作用域中成功但尚未确认的上传和下载任务。
 * @param[in] store 任务库句柄。
 * @param[out] tasks 只读任务标识数组的输出地址，元素个数由 count 指定。
 * @param[out] count 任务个数的输出地址。为 0 时无需访问数组。
 * @retval FT_OK 查询成功，空列表同样返回成功。
 * @retval FT_INTERNAL 记录数超过 UINT32_MAX 或出现内部错误。
 * @warning 数组及其中的字符串均归句柄所有。遍历中若要调用 ft_store_get()
 *          或其他同句柄接口，请先复制所有需要的任务标识。
 */
FT_PUBLIC ft_status ft_store_pending(ft_store *store, const char *const **tasks, uint32_t *count);

/**
 * @brief 宿主完成业务处理后，清除成功结果的待确认标记，保留任务和结果。
 * @param[in] store 任务库句柄。
 * @param[in] task 已成功的任务标识。
 * @retval FT_OK 已确认。重复确认同一成功任务仍返回成功。
 * @retval FT_CONFLICT 任务不存在或尚未成功。
 * @note 进程可能在业务处理完成后、确认前退出。宿主应按任务标识幂等处理结果。
 */
FT_PUBLIC ft_status ft_store_acknowledge(ft_store *store, const char *task);

/** @brief 等待及运行中的托管任务。仅保存恢复所需的标识、方向和暂停意图。 */
typedef struct {
    const char *task_id; /**< 非敏感任务标识。 */
    uint32_t direction;  /**< FT_UPLOAD 或 FT_DOWNLOAD。 */
    uint32_t paused;     /**< 1 表示宿主明确暂停。重启后需显式恢复。 */
} ft_queue_record;

/**
 * @brief 按登记顺序读取本作用域的待办任务。由宿主重新提供文件位置及授权。
 * @param[in] store 任务库句柄。
 * @param[out] records 句柄持有的借用数组。为空时返回空指针。
 * @param[out] count 记录数。
 */
FT_PUBLIC ft_status ft_store_queue_list(ft_store *store, const ft_queue_record **records, uint32_t *count);

/**
 * @brief 在入队前登记待办任务。重复登记返回 FT_BUSY，不修改已有记录。
 * @param[in] store 任务库句柄。
 * @param[in] task_id 任务标识，最长 255 字节。
 * @param[in] direction FT_UPLOAD 或 FT_DOWNLOAD。
 * @param[in] paused 0 或 1。
 */
FT_PUBLIC ft_status ft_store_queue_add(ft_store *store, const char *task_id, uint32_t direction, uint32_t paused);

/**
 * @brief 更新待办的暂停标记。记录缺失返回 FT_NOT_FOUND。执行中任务还需变更任务库意图。
 * @param[in] store 任务库句柄。
 * @param[in] task_id 任务标识。
 * @param[in] paused 1 为暂停，0 为允许重新排队。
 */
FT_PUBLIC ft_status ft_store_queue_pause(ft_store *store, const char *task_id, uint32_t paused);

/**
 * @brief 幂等删除待办，不改动分片断点及待确认结果。
 * @param[in] store 任务库句柄。
 * @param[in] task_id 任务标识。
 */
FT_PUBLIC ft_status ft_store_queue_remove(ft_store *store, const char *task_id);

#ifdef __cplusplus
}
#endif
#endif

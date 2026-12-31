/**
 * @file
 * @brief 使用临时凭据和文件描述符进行小对象的整文件上传与条件下载。
 *
 * 接口在调用线程同步执行，建议在工作线程调用。每次调用最多发起一次请求，
 * 不自动重试、刷新凭据或创建任务库记录。支持零字节对象，单个对象上限为
 * FT_SMALL_OBJECT_MAX 字节。请求或响应正文整体缓存在内存中。
 *
 * @par 线程与所有权
 * 调用方持有目标结构、输入字符串、文件描述符和结果缓冲区。函数返回前保持输入
 * 有效且不变，禁止关闭或复用文件描述符。并发调用请分别提供结果缓冲区和下载
 * 临时文件。接口从偏移 0 读写，保持文件当前位置不变，文件描述符由调用方关闭。
 *
 * @par 结构体初始化
 * 每次调用前将目标和结果的 struct_size 分别设为 sizeof(ft_s3_target) 和
 * sizeof(ft_s3_result)，将各自的 abi_version 设为 FT_ABI_VERSION。
 * 所有字符串均以 NUL 结尾，长度限制按字节计，不含末尾 NUL。
 */
#ifndef FT_FILE_TRANSFER_S3_H
#define FT_FILE_TRANSFER_S3_H
#ifndef FT_FILE_TRANSFER_H
#include "file_transfer.h"
#endif
#ifdef __cplusplus
extern "C" {
#endif

/** @brief 小对象传输专用状态码，与 file_transfer.h 中的通用状态码共同使用。 */
enum {
    FT_TOO_LARGE = 7,  /**< 源文件、响应正文或声明的下载长度超限，或响应缓冲区溢出。 */
    FT_S3_FAILED = 8,  /**< 请求失败、响应状态异常，或响应头与正文不符合约定。 */
    FT_FILE_ERROR = 9, /**< 文件描述符、文件类型、访问模式或权限不合要求，或文件读写、同步失败。 */
    FT_EXPIRED = 10,   /**< 请求前凭据已到期，或无法取得当前系统时间。 */
    FT_CHANGED = 11    /**< 检测到本地文件变化、HTTP 412 或响应 ETag 与预期不符。 */
};

/** @brief 单个小对象允许的最大字节数，包含 8 MiB 边界。 */
#define FT_SMALL_OBJECT_MAX (8u * 1024u * 1024u)

/**
 * @brief 单次 S3 操作的目标地址和显式临时凭据。
 *
 * 请求使用路径形式访问存储桶和对象。传入原始 UTF-8 对象键，接口会保留路径
 * 分隔符并对需要转义的字节进行百分号编码。预先编码的百分号会被再次编码。
 *
 * @warning 三个凭据字段均必填，只接受不含空格的可见 ASCII 字符。不要将凭据
 *          写入任务库、日志或错误报告。调用方负责在再次请求前更新过期凭据。
 */
typedef struct {
    uint32_t struct_size; /**< 调用方提供的结构体大小，单位为字节。 */
    uint32_t abi_version; /**< 调用前设为 FT_ABI_VERSION。 */
    /**
     * @brief HTTP 或 HTTPS 端点，仅含协议、主机及可选端口，最长 270 字节。
     *
     * 不含路径、末尾斜杠、用户信息、查询参数或片段。IPv6 地址需加方括号。
     * 显式传入 http:// 时使用明文，文件和会话令牌可能被旁路读取。
     * 推荐使用 https://。证书校验失败时不会切换到 HTTP。
     */
    const char *endpoint;
    const char *region;            /**< 签名区域，如 us-east-1，最长 63 字节。 */
    const char *bucket;            /**< 符合 S3 命名规则的存储桶名，长度为 3 至 63 字节。 */
    const char *object_key;        /**< 原始 UTF-8 键，1 至 1024 字节，禁止控制字符和单点、双点路径段。 */
    const char *access_key_id;     /**< 临时访问密钥标识，最长 1024 字节。 */
    const char *secret_access_key; /**< 临时访问密钥，最长 4096 字节。 */
    const char *session_token;     /**< 会话令牌，最长 65536 字节。 */
    int64_t expiration_unix_seconds; /**< 凭据到期时间，以 Unix 秒表示，须晚于请求时的系统时间。 */
    const char *system_ca_directory; /**< HTTP 忽略此字段，HTTPS 必填。iOS 固定传 "/"，由系统验证证书。其他平台传系统 CA 目录绝对路径，最长 4096 字节。 */
} ft_s3_target;

/**
 * @brief 调用方持有的小对象传输结果，ETag 直接存储在结构体内。
 *
 * 仅当返回 FT_OK 时才可使用 bytes 和 etag。即使收到 HTTP 200，后续响应校验或
 * 文件写入仍可能失败。输出结构体大小或 ABI 版本无效时，接口不会更新其内容。
 */
typedef struct {
    uint32_t struct_size; /**< 输入缓冲区大小，成功后为实际写入的结构体大小。 */
    uint32_t abi_version; /**< 调用前设为 FT_ABI_VERSION。 */
    uint64_t bytes;       /**< 成功上传或下载的正文大小，单位为字节。 */
    int32_t http_status;  /**< 收到的 HTTP 状态码，未取得响应状态时为 0。 */
    char etag[256];       /**< 保留双引号并以 NUL 结尾的对象 ETag，最长 255 字节。 */
} ft_s3_result;

/**
 * @brief 读取整个源文件并执行一次 PutObject。
 * @param[in] target 已初始化的目标和临时凭据，调用期间保持有效。
 * @param[in] fd 借用的可读普通文件描述符，须支持按偏移读取。调用期间禁止修改源文件。
 * @param[in,out] out 已初始化的结果缓冲区。成功时包含上传字节数和远端返回的 ETag。
 * @retval FT_OK 收到 HTTP 200 和有效的对象 ETag。
 * @retval FT_INVALID 目标、凭据格式、结构体大小或 ABI 版本无效。
 * @retval FT_EXPIRED 无法确认凭据仍在有效期内，未发起请求。
 * @retval FT_TOO_LARGE 文件或响应超限。
 * @retval FT_FILE_ERROR 文件不可读、类型不符合要求或读取失败。
 * @retval FT_CHANGED 读取时检测到源文件变化，或远端返回 HTTP 412。
 * @retval FT_S3_FAILED 请求失败或响应无效。若请求已发出，重试前请核实远端结果。
 * @retval FT_OUT_OF_MEMORY 分配内存失败。
 * @see ft_s3_get_fd
 */
FT_PUBLIC ft_status ft_s3_put_fd(const ft_s3_target *target, int fd, ft_s3_result *out);

/**
 * @brief 使用 If-Match 条件下载整个对象，校验响应后写入并同步临时文件。
 * @param[in] target 已初始化的目标和临时凭据，调用期间保持有效。
 * @param[in] fd 借用的新建私有空文件描述符。须为可写普通文件，未设置 O_APPEND，
 *            硬链接数不超过 1，组用户和其他用户无权限，建议创建时使用 0600。
 * @param[in] expected_etag 预期对象 ETag，保留首尾双引号，含引号共 3 至 255 个可见
 *            ASCII 字符，内部不得包含空格或双引号。可直接传入上次上传的 out->etag。
 * @param[in,out] out 已初始化的结果缓冲区，可复用提供 expected_etag 的上传结果。
 * @retval FT_OK HTTP 200、ETag 和 Content-Length 均已核验，写入及文件同步成功。
 * @retval FT_INVALID 目标、凭据格式、预期 ETag 或结构体无效。
 * @retval FT_EXPIRED 无法确认凭据仍在有效期内，未发起请求。
 * @retval FT_NOT_FOUND 远端返回 HTTP 404。
 * @retval FT_CHANGED 远端返回 HTTP 412、ETag 不匹配或检测到临时文件变化。
 * @retval FT_TOO_LARGE 响应正文或声明的长度超限。
 * @retval FT_FILE_ERROR 临时文件不符合要求，或写入、同步失败。
 * @retval FT_S3_FAILED 请求失败或响应无效，包括缺少长度或声明长度与正文不符。
 * @retval FT_OUT_OF_MEMORY 分配内存失败。
 * @warning 响应校验失败时不会写入正文。写入或同步失败时可能已留下部分或全部数据。
 *          仅在返回 FT_OK 后由调用方发布文件，失败时丢弃该临时文件。
 */
FT_PUBLIC ft_status ft_s3_get_fd(const ft_s3_target *target, int fd, const char *expected_etag, ft_s3_result *out);
#ifdef __cplusplus
}
#endif
#endif

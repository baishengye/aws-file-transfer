/** 本次调用使用的存储目标及临时授权。凭证应仅存于内存，避免记录或序列化整个对象。 */
export interface S3Target {
  /** 仅含协议、主机及可选端口的 HTTPS 或 HTTP 地址。HTTP 明文传输，请优先使用 HTTPS。 */
  readonly endpoint: string;
  /** 用于 SigV4 签名的存储区域。 */
  readonly region: string;
  /** 路径式寻址使用的存储桶名称。 */
  readonly bucket: string;
  /** 未经 URL 转义的对象键，最多 1024 个 UTF-8 字节，由 SDK 编码。 */
  readonly objectKey: string;
  /** 临时访问密钥标识，与本次会话的密钥和令牌配套使用。 */
  readonly accessKeyId: string;
  /** 临时访问密钥，仅用于请求签名。 */
  readonly secretAccessKey: string;
  /** 与临时访问密钥一起签发的会话令牌。 */
  readonly sessionToken: string;
  /** 临时凭证到期时间，使用 Unix 时间戳，单位为秒。 */
  readonly expirationUnixSeconds: number;
}

/** 仅用于分段下载的预签名 GET 授权，禁止在日志或任务库中保存完整 URL。 */
export interface PresignedTarget {
  /** 服务端返回的原始 HTTP 或 HTTPS GET 地址，最多 32768 个 UTF-8 字节，建议使用 HTTPS。 */
  readonly url: string;
  /** 宿主提供的稳定资源标识，1 至 1024 个 UTF-8 字节，不能使用完整 URL 或其他凭证。 */
  readonly resourceId: string;
}

/** 一次 PUT 上传授权。仅在内存中使用，禁止写入日志或任务库。 */
export interface UrlUploadTarget {
  /** 原始预签名 PUT 地址。保留百分号编码和全部查询参数。 */
  readonly url: string;
  /** 可选的签名请求头，依次填写名称和值，最多 32 对。例如 ['Content-Type', 'application/pdf']。 */
  readonly headers?: string[];
}

/** 整文件请求只有一次远端确认。开始时总长度未知，成功后才报告完整字节数。 */
export interface SmallObjectProgress {
  /** 开始时为 null，成功后为十进制的对象字节数。 */
  readonly totalBytes: string | null;
  /** 开始时为字符串 0，成功后为完整字节数。 */
  readonly confirmedBytes: string;
  /** 仅在整次请求成功后为 true。空文件也以此字段判断完成。 */
  readonly completed: boolean;
}

/** 整文件请求成功后返回的元数据。 */
export interface S3Result {
  /** 上传或下载的对象字节数。 */
  readonly bytes: number;
  /** 成功响应的 HTTP 状态码。 */
  readonly httpStatus: number;
  /** 服务端返回的 ETag，包含双引号，可直接用作条件下载的 expectedETag。 */
  readonly etag: string;
}

/** 分片传输的任务标识和调度参数。数值参数均为整数。 */
export interface TransferOptions {
  /** 已存在的应用私有目录绝对路径，最多 4095 个 UTF-8 字节。任务库和下载文件位于该目录下。 */
  readonly directory: string;
  /** 用于隔离环境、租户和账号的非空标识，最多 100 个 UTF-8 字节，不得包含凭证。 */
  readonly scope: string;
  /** 在同一 scope 内唯一的稳定任务 ID，长度为 1 至 255 个 UTF-8 字节。 */
  readonly taskId: string;
  /** 单位为字节。上传片长 5 至 8 MiB，下载段长 256 KiB 至 8 MiB。末片可以更短，恢复和清理沿用原值。 */
  readonly partBytes: number;
  /** 单文件请求的分片并发数，取 1 至 4 的整数，受全局预算约束。 */
  readonly concurrency: number;
  /** 本次调用最多传输的片数。0 表示处理全部剩余分片，1 至 10000 表示分批处理。 */
  readonly maxParts: number;
  /** 调度器签发的临时句柄，仅供已获准的任务使用。普通调用省略，由原生层自动分配。 */
  readonly ticket?: number;
}

/** 分片传输及预签名 PUT 进度。字节数以十进制字符串保留 64 位整数精度。 */
export interface TransferProgress {
  /** 任务的总字节数。 */
  readonly totalBytes: string;
  /** 当前已确认字节与在途字节总和。用于界面展示，重试时可能回退，不能用作断点。 */
  readonly transferredBytes: string;
  /** 已写入任务库的分片回执对应的字节数之和。单次 PUT 只在成功时确认全部字节。 */
  readonly confirmedBytes: string;
  /** 本次调用实际传输的片数。 */
  readonly transferredParts: number;
  /** 本次调用复用的已确认片数。 */
  readonly reusedParts: number;
  /** 整个任务是否完成。仅完成当前批次时为 false，宿主可继续调用。 */
  readonly completed: boolean;
  /** 完成时返回带双引号的对象 ETag，未完成时为空字符串。 */
  readonly etag: string;
  /** 本次调用观测到的在途请求并发峰值。 */
  readonly peakInFlight: number;
}

/** 客户端订阅事件。只包含任务标识和计数，不包含文件内容或授权。 */
export interface TransferProgressEvent {
  /** 任务所属的隔离范围。 */
  readonly scope: string;
  /** 宿主指定的任务 ID。 */
  readonly taskId: string;
  /** 上传或下载。 */
  readonly direction: 'upload' | 'download';
  /** 本次通知对应的进度快照。 */
  readonly progress: TransferProgress;
}

/**
 * 异步上传最多 8 MiB 的普通文件。原生桥复制描述符，原描述符由调用方关闭。
 * @param target 目标对象和临时写入凭证。
 * @param fd 可读且支持按偏移读取的文件描述符。
 * @param caDirectory 系统 CA 目录读取函数或绝对路径，仅 HTTPS 使用。
 * @returns Promise 返回传输结果。凭证已过期时以 FT_EXPIRED 拒绝，文件过大时以 FT_TOO_LARGE 拒绝。
 */
export const put: (target: S3Target, fd: number, caDirectory: string | (() => string)) => Promise<S3Result>;
/**
 * 异步下载最多 8 MiB 的对象。原描述符由调用方关闭，临时文件仅在成功后发布。
 * @param target 目标对象和临时读取凭证。
 * @param fd 新建私有空文件的可写描述符，禁止追加模式及多个硬链接。
 * @param expectedETag 含双引号的预期 ETag，用于 If-Match。
 * @param caDirectory 系统 CA 目录读取函数或绝对路径，仅 HTTPS 使用。
 * @returns Promise 返回传输结果。版本不符时以 FT_CHANGED 拒绝，文件不可写时以 FT_FILE_ERROR 拒绝。
 */
export const get: (target: S3Target, fd: number, expectedETag: string, caDirectory: string | (() => string)) => Promise<S3Result>;
/**
 * 创建或继续分片上传。调用方负责关闭原描述符。
 * @param target 目标对象与临时凭证。
 * @param fd 支持按偏移读取的普通文件描述符。
 * @param options 本次传输的任务标识和调度参数。
 * @param caDirectory 系统 CA 目录读取函数或绝对路径，仅 HTTPS 使用。
 * @param onProgress 可选进度回调。片内有进展时约每 200 毫秒通知一次，分片确认及任务成功时另行通知。
 * @param onAdmission 调度通知。true 表示实际等待，false 表示已获准。
 * @returns Promise 返回进度。合并结果无法确认时以 FT_UNCERTAIN 拒绝。
 */
export const upload: (target: S3Target, fd: number, options: TransferOptions, caDirectory: string | (() => string),
  onProgress?: (progress: TransferProgress) => void, onAdmission?: (queued: boolean) => void) => Promise<TransferProgress>;
/**
 * 核实合并结果未知的上传，只用 HEAD 和逐段条件 GET 读取对象，不重发合并请求。
 * 宿主应先确认对象键归属和独占写入权。内容一致无法证明对象由本次上传创建。
 * @param target 原存储目标和具备对象读取权限的临时凭证。
 * @param fd 上传时使用的源文件描述符，须支持按偏移读取。原生桥复制 fd，宿主关闭原描述符并保持源文件内容不变。
 * @param options 原任务标识和分片大小。核对完整对象，不受 maxParts 限制。
 * @param caDirectory 系统 CA 目录读取函数或绝对路径，仅 HTTPS 使用。
 * @returns 全部内容一致时将任务标记成功并返回进度。阶段不符时以 FT_CONFLICT 拒绝，内容变化时以 FT_CHANGED 拒绝。
 */
export const verifyUpload: (target: S3Target, fd: number, options: TransferOptions, caDirectory: string | (() => string)) => Promise<TransferProgress>;
/**
 * 创建或继续分段下载。
 * @param target 目标对象与临时凭证。
 * @param destination 应用私有目录下尚不存在的单个文件名。
 * @param options 本次传输的任务标识和调度参数。
 * @param caDirectory 系统 CA 目录读取函数或绝对路径，仅 HTTPS 使用。
 * @param onProgress 可选进度回调。片内有进展时约每 200 毫秒通知一次，分片确认及任务成功时另行通知。
 * @param onAdmission 调度通知。true 表示实际等待，false 表示已获准。
 * @returns Promise 返回进度。参数不合法时以 FT_INVALID 拒绝。
 */
export const download: (target: S3Target, destination: string, options: TransferOptions, caDirectory: string | (() => string),
  onProgress?: (progress: TransferProgress) => void, onAdmission?: (queued: boolean) => void) => Promise<TransferProgress>;
/**
 * 清理已取消任务的远端上传会话或本地下载临时文件，允许重复调用。
 * @param target 原目标及有效临时凭证。上传任务需要终止分片上传的权限。
 * @param options 与原任务一致的目录、scope、任务 ID 和分片大小。
 * @param caDirectory 系统 CA 目录读取函数或绝对路径，仅 HTTPS 使用。
 * @returns 清理后 Promise 完成。尚未取消时以 FT_CONFLICT 拒绝，收到 FT_BUSY 时待原任务结束后重试。
 */
export const cleanup: (target: S3Target, options: TransferOptions, caDirectory: string | (() => string)) => Promise<void>;

/** 使用原始 PUT 授权直接流式发送文件，单次请求不建断点。 */
export const uploadByUrl: (target: UrlUploadTarget, fd: number, options: TransferOptions,
  caDirectory: string | (() => string), onProgress?: (progress: TransferProgress) => void,
  onAdmission?: (queued: boolean) => void) => Promise<TransferProgress>;
/** 使用原始 GET 授权下载，不将签名或临时令牌加入调度参数。 */
export const downloadByUrl: (target: PresignedTarget, destination: string, options: TransferOptions,
  caDirectory: string | (() => string), onProgress?: (progress: TransferProgress) => void,
  onAdmission?: (queued: boolean) => void) => Promise<TransferProgress>;
/** 只清理已取消任务对应的本地临时文件。 */
export const cleanupByUrl: (resourceId: string, options: TransferOptions) => Promise<void>;

/** 当前进程内所有实例共享的调度统计。 */
export interface TransferStats {
  /** 已分配执行名额的任务数。 */
  readonly running: number;
  /** 正在排队的任务数，暂停任务除外。 */
  readonly waiting: number;
  /** 已分配的分片请求名额，并非实时网络连接数。 */
  readonly reservedRequests: number;
}

export const configure: (files: number, parts: number, requests: number, uploads: number, downloads: number) => void;
export const stats: () => TransferStats;
export const claim: (options: TransferOptions, direction: string, name: string, bucket?: string,
  objectKey?: string) => number;
export const enqueue: (ticket: number) => boolean;
export const ready: (ticket: number) => Promise<void>;
export const withdraw: (ticket: number) => boolean;
/** 请求中止已经获准的单次 PUT，返回值只表示是否已接收取消请求。 */
export const cancelUrlUpload: (ticket: number) => boolean;
export const finish: (ticket: number) => void;
export const release: (ticket: number) => void;

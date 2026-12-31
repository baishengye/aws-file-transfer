import certManager from '@ohos.security.certManager';
import systemDateTime from '@ohos.systemDateTime';
import native, { TransferSnapshot, QueueRecord } from 'libftcore.so';
import s3, { S3Target, PresignedTarget, UrlUploadTarget, S3Result, SmallObjectProgress, TransferOptions, TransferProgress, TransferProgressEvent, TransferStats } from 'libfts3.so';
export { TransferSnapshot, QueueRecord, S3Target, PresignedTarget, UrlUploadTarget, S3Result, SmallObjectProgress, TransferOptions, TransferProgress, TransferProgressEvent, TransferStats };

/** 单个文件的可见状态。partial 表示达到本轮片数上限，调用方仍需继续传输。 */
export type TransferState = 'queued' | 'running' | 'paused' | 'retrying' | 'partial' |
  'completed' | 'failed' | 'canceled' | 'closed';

type StateListener = (state: TransferState) => void;

function reportState(listener: StateListener | undefined, state: TransferState): void {
  if (listener === undefined) return;
  try {
    listener(state);
  } catch {
    // 状态观察者的同步异常不影响本轮传输，不记录可能含业务信息的异常文本。
  }
}

function failureState(error: Error): TransferState {
  if (error.message === 'FT_CANCELED') return 'canceled';
  if (error.message === 'FT_CLOSED') return 'closed';
  return 'failed';
}

// 等原生调用退出并释放名额后通知结果。退订进度、分片确认或字节数达到总量都不代表成功。
function observeResult(pending: Promise<TransferProgress>, listener?: StateListener): Promise<TransferProgress> {
  if (listener === undefined) return pending;
  return pending.then((value: TransferProgress): TransferProgress => {
    reportState(listener, value.completed ? 'completed' : 'partial');
    return value;
  }, (error: Error): TransferProgress => {
    reportState(listener, failureState(error));
    throw error;
  });
}

function observeAdmission(listener?: StateListener): ((queued: boolean) => void) | undefined {
  if (listener === undefined) return undefined;
  return (queued: boolean): void => reportState(listener, queued ? 'queued' : 'running');
}

// 原生桥复制文件描述符并读取端点后，仅 HTTPS 会调用此函数。证书目录由系统提供。
function systemCA(): string {
  try {
    if (canIUse('SystemCapability.Security.CertificateManager') &&
      typeof certManager.getCertificateStorePath === 'function') {
      return certManager.getCertificateStorePath({ certType: certManager.CertType.CA_CERT_SYSTEM });
    }
  } catch {
    // 系统接口不可用时返回空串，由原生桥拒绝缺少 CA 目录的 HTTPS 请求。
  }
  return '';
}

// 整文件 API 一次请求只有一个确认点。不能把读取本地文件或排入发送缓冲区的字节冒充已传输进度。
function smallEvent(listener: (progress: SmallObjectProgress) => void, bytes: number | null): void {
  const value: SmallObjectProgress = {
    totalBytes: bytes === null ? null : bytes.toString(),
    confirmedBytes: bytes === null ? '0' : bytes.toString(),
    completed: bytes !== null
  };
  try {
    listener(value);
  } catch {
    // 观察者的同步异常不改变传输结果。
  }
}

async function observeSmall(start: () => Promise<S3Result>,
  listener?: (progress: SmallObjectProgress) => void): Promise<S3Result> {
  if (listener === undefined) return start();
  if (typeof listener !== 'function') throw new Error('FT_INVALID');
  const pending = start(); // 先让原生桥复制 fd，再进入宿主代码。
  smallEvent(listener, null);
  const result = await pending;
  smallEvent(listener, result.bytes);
  return result;
}

/**
 * 单次上传或下载最多 8 MiB 的完整对象。
 * 每次调用使用宿主提供的临时凭证，不自动续签、重试或创建持久化任务。
 * 原生桥在入队前复制文件描述符。宿主负责关闭原描述符，传输结束前须保持文件内容稳定。
 */
export class SmallObjectTransfer {
  /**
   * 从文件开头读取全部内容，向指定对象发起一次 PUT 请求。
   * @param target 存储目标与对此对象有写入权限的临时凭证。
   * @param fd 支持按偏移读取的普通文件描述符，须具有读权限。
   * @param onProgress 可选回调。整文件请求只通知开始和成功，失败时不会发送完成通知。
   * @returns 成功时 Promise 返回字节数、HTTP 状态和带双引号的 ETag。失败时以错误码拒绝，
   * 包括 FT_TOO_LARGE、FT_EXPIRED、FT_FILE_ERROR 和 FT_S3_FAILED。
   */
  static put(target: S3Target, fd: number, onProgress?: (progress: SmallObjectProgress) => void): Promise<S3Result> {
    return observeSmall(() => s3.put(target, fd, systemCA), onProgress);
  }

  /**
   * 使用 If-Match 下载指定版本。校验响应后写入并同步临时文件。
   * 宿主应在成功后发布文件，失败时丢弃临时文件。
   * @param target 存储目标与对此对象有读取权限的临时凭证。
   * @param fd 新建私有空文件的可写描述符，禁用追加模式，不得有多个硬链接，建议权限 0600。
   * @param expectedETag 预期的对象 ETag，保留两端双引号，可直接传入上传结果的 etag。
   * @param onProgress 可选回调。开始时总长度未知，校验和写盘成功后才报告完整字节数。
   * @returns 成功时 Promise 返回传输结果。版本不符或文件变化时以 FT_CHANGED 拒绝，
   * 对象不存在时以 FT_NOT_FOUND 拒绝，超出大小限制时以 FT_TOO_LARGE 拒绝。
   */
  static get(target: S3Target, fd: number, expectedETag: string,
    onProgress?: (progress: SmallObjectProgress) => void): Promise<S3Result> {
    return observeSmall(() => s3.get(target, fd, expectedETag, systemCA), onProgress);
  }
}

/** 单次预签名 PUT 直传。由原生调度器分配名额，不创建任务库记录、不重试。 */
export class UrlUpload {
  /**
   * 使用完整 PUT 地址流式上传文件，保留签名及服务端指定的请求头。
   * @param target 预签名 URL 和可选的请求头名值数组。
   * @param fd 有读取权限的完整文件。入队时复制描述符，宿主关闭原描述符，并保持文件内容不变。
   * @param options 任务身份及调度参数。concurrency 设为 1，maxParts 设为 0，partBytes 不影响实际传输。
   * @param onProgress 可选的字节进度回调，只有成功响应才会确认文件字节。
   * @param onStateChange 可选的等待、运行和结束通知。
   * @returns 成功后返回最终进度。取消或丢失响应时远端可能已经写入，重传前应先核实。
   */
  static uploadByUrl(target: UrlUploadTarget, fd: number, options: TransferOptions,
    onProgress?: (progress: TransferProgress) => void, onStateChange?: (state: TransferState) => void): Promise<TransferProgress> {
    if (onStateChange !== undefined && typeof onStateChange !== 'function') return Promise.reject(new Error('FT_INVALID'));
    const pending = s3.uploadByUrl(target, fd, options, systemCA, onProgress, observeAdmission(onStateChange));
    return observeResult(pending, onStateChange);
  }
}

/**
 * 在应用私有目录内保存分片断点。继续同一任务时沿用原目录、scope、任务 ID、目标对象和分片大小。
 * 非空对象最多分为 10000 片。零字节对象请使用 SmallObjectTransfer。
 * 当 completed 为 false 时，再次调用相同方法可继续传输。临时凭证过期后由宿主提供新凭证。
 * 任务完成后可通过 TransferStore.pending 查询，宿主保存业务结果后调用 TransferStore.acknowledge 确认。
 * 可选的 onProgress 在 ArkTS 线程依次报告恢复起点、分片内进度、已确认片和最终成功。慢消费者可能合并中间通知。
 * 只有 completed 为 true 才表示合并或发布已成功。以 Promise 拒绝判断失败，不会通过回调传递凭证或文件内容。
 * 任务占用时 Promise 以 FT_BUSY 拒绝。收到 FT_UNCERTAIN 时应先核实传输结果，避免重复提交。
 */
export class ResumableTransfer {
  /**
   * 上传普通文件，恢复时核对本地断点与远端已接收的分片。
   * @param target 目标对象及允许发起分片上传、列片、传片和合并的临时凭证。
   * @param fd 可读且支持按偏移读取的源文件描述符。原生桥在入队前复制 fd，宿主负责关闭原描述符，
   * 直到任务完成前应保持源内容不变。
   * @param options 持久化任务标识、分片大小、并发数及本次调用的片数上限。
   * @param onProgress 可选回调。transferredBytes 含在途字节，confirmedBytes 只含已确认的分片。同步异常不改变传输结果，Promise 结束后不再调用。
   * @param onStateChange 可选单文件状态回调。实际等待时通知 queued，获准后通知 running，分批未完成时通知 partial。
   * @returns Promise 返回本次调用结束时的进度。已过期的凭证会导致 FT_EXPIRED，源文件变化会导致 FT_CHANGED。
   */
  static upload(target: S3Target, fd: number, options: TransferOptions,
    onProgress?: (progress: TransferProgress) => void, onStateChange?: (state: TransferState) => void): Promise<TransferProgress> {
    if (onStateChange !== undefined && typeof onStateChange !== 'function') return Promise.reject(new Error('FT_INVALID'));
    const pending = s3.upload(target, fd, options, systemCA, onProgress, observeAdmission(onStateChange));
    return observeResult(pending, onStateChange);
  }

  /**
   * 上传以 FT_UNCERTAIN 拒绝且任务仍处于 finalizing 阶段时，显式核实合并结果。
   * 宿主应先确认对象键归属、独占写入权，并允许按内容一致认定成功。内容一致无法证明对象由本次上传创建。
   * 仅向远端发起 HEAD 和逐段条件 GET，不重发合并请求。无法核实时保留原阶段。
   * @param target 原存储目标和具备查询元数据、读取对象权限的临时凭证。
   * @param fd 原上传源文件的可读描述符，须支持按偏移读取。原生桥在入队前复制 fd，宿主负责关闭原描述符，
   * 并在整个核对期间保持源文件内容不变。
   * @param options 原任务标识和分片大小。完整核对需要串行读取整个对象，读取范围不受 maxParts 限制。
   * @returns 全部字节一致时任务标记成功，Promise 返回进度，transferredParts 为 0。阶段不符时以
   * FT_CONFLICT 拒绝，目标、源文件或远端对象发生变化时以 FT_CHANGED 拒绝。
   */
  static verifyUpload(target: S3Target, fd: number, options: TransferOptions): Promise<TransferProgress> {
    return s3.verifyUpload(target, fd, options, systemCA);
  }

  /**
   * 分段下载并持久化已确认区间，完成后将文件发布到 options.directory 下。
   * @param target 目标对象及允许查询元数据和分段读取的临时凭证。
   * @param destination 尚不存在的单个文件名，最多 255 个 UTF-8 字节。不能含路径分隔符或控制字符，
   * 不能为单点、双点或以 .ft- 开头。续传时使用原文件名。
   * @param options 持久化任务标识、分片大小、并发数及本次调用的片数上限。
   * @param onProgress 可选回调。transferredBytes 含在途字节，confirmedBytes 只含已确认的分片。同步异常不改变传输结果，Promise 结束后不再调用。
   * @param onStateChange 可选单文件状态回调。实际等待时通知 queued，获准后通知 running，分批未完成时通知 partial。
   * @returns Promise 返回本次调用结束时的进度。对象版本变化时以 FT_CHANGED 拒绝，目标已存在时以
   * FT_CONFLICT 拒绝，参数不合法时以 FT_INVALID 拒绝。
   */
  static download(target: S3Target, destination: string, options: TransferOptions,
    onProgress?: (progress: TransferProgress) => void, onStateChange?: (state: TransferState) => void): Promise<TransferProgress> {
    if (onStateChange !== undefined && typeof onStateChange !== 'function') return Promise.reject(new Error('FT_INVALID'));
    const pending = s3.download(target, destination, options, systemCA, onProgress, observeAdmission(onStateChange));
    return observeResult(pending, onStateChange);
  }

  /**
   * 用服务端签发的 GET 链接创建或继续下载。原生层探测区间、核对版本并保存断点。
   * @param target 原始预签名地址和稳定资源标识。不可重排查询参数或重新编码签名。
   * @param destination 私有目录中的单个新文件名，恢复时沿用。
   * @param options 任务参数。可用 maxParts 限制本轮传输的段数。
   * @param onProgress 可选逐文件在途和确认进度。
   * @param onStateChange 可选调度与结束通知。
   * @returns 仅 completed 为 true 时目标文件可用。链接过期时可用新授权和相同任务参数续传。
   */
  static downloadByUrl(target: PresignedTarget, destination: string, options: TransferOptions,
    onProgress?: (progress: TransferProgress) => void, onStateChange?: (state: TransferState) => void): Promise<TransferProgress> {
    if (onStateChange !== undefined && typeof onStateChange !== 'function') return Promise.reject(new Error('FT_INVALID'));
    const pending = s3.downloadByUrl(target, destination, options, systemCA, onProgress, observeAdmission(onStateChange));
    return observeResult(pending, onStateChange);
  }

  /**
   * 在 TransferStore.cancel 成功且传输结束后清理预签名下载的本地临时文件。
   * @param resourceId 原任务的稳定资源标识。无需 URL 或系统证书目录。
   * @param options 原目录、账号、任务标识和分段大小。
   * @returns 清理完成后无返回值。不访问网络，也不删除已发布的文件。
   */
  static cleanupByUrl(resourceId: string, options: TransferOptions): Promise<void> {
    return s3.cleanupByUrl(resourceId, options);
  }

  /**
   * 在 TransferStore.cancel 成功且原传输结束后，终止未完成的远端分片上传或清理本地下载临时文件。
   * 清理后任务记录仍保留取消状态，可重复清理。
   * @param target 原存储目标及有效临时凭证。上传清理需要终止分片上传的权限。
   * @param options 沿用原目录、scope、任务 ID 和分片大小。
   * @returns 清理完成后 Promise 成功且无返回值。任务尚未取消时以 FT_CONFLICT 拒绝。
   * 目标绑定或临时文件身份变化时以 FT_CHANGED 拒绝。若以 FT_BUSY 拒绝，应等待原传输结束后重试。
   */
  static cleanup(target: S3Target, options: TransferOptions): Promise<void> {
    return s3.cleanup(target, options, systemCA);
  }
}

// 每个字段只读取一次，异步续签前后使用相同的任务参数和存储目标。
function copyTarget(target: S3Target): S3Target {
  return {
    endpoint: target.endpoint,
    region: target.region,
    bucket: target.bucket,
    objectKey: target.objectKey,
    accessKeyId: target.accessKeyId,
    secretAccessKey: target.secretAccessKey,
    sessionToken: target.sessionToken,
    expirationUnixSeconds: target.expirationUnixSeconds
  };
}

// 仅将与授权有关的差异留在这里。排队、续签时序、暂停和持久化对两种下载方式完全相同。
interface Authorization<T> {
  copy: (target: T) => T;
  same: (original: T, next: T) => boolean;
  claim: (target: T, options: TransferOptions, destination?: string) => number;
  send: (target: T, fd: number, destination: string | undefined, options: TransferOptions,
    report: (value: TransferProgress) => void) => Promise<TransferProgress>;
  cleanup: (target: T, options: TransferOptions) => Promise<void>;
}

const credentials: Authorization<S3Target> = {
  copy: copyTarget,
  same: (a: S3Target, b: S3Target): boolean =>
    a.endpoint === b.endpoint && a.region === b.region && a.bucket === b.bucket && a.objectKey === b.objectKey,
  claim: claimTarget,
  send: (target: S3Target, fd: number, destination: string | undefined, options: TransferOptions,
    report: (value: TransferProgress) => void): Promise<TransferProgress> =>
    destination === undefined ? ResumableTransfer.upload(target, fd, options, report)
      : ResumableTransfer.download(target, destination, options, report),
  cleanup: (target: S3Target, options: TransferOptions): Promise<void> => ResumableTransfer.cleanup(target, options)
};

function copyPresigned(target: PresignedTarget): PresignedTarget {
  const url = target.url;
  const resourceId = target.resourceId;
  // 进入等待队列前排除明显错误。完整 URL 格式和 UTF-8 字节上限由原生层校验。
  if (typeof url !== 'string' || url.length > 32768 || (!url.startsWith('https://') && !url.startsWith('http://')) ||
    typeof resourceId !== 'string' || resourceId.length === 0 || resourceId.length > 1024 ||
    resourceId.includes('://') || /[\x00\r\n]/.test(resourceId)) throw new Error('FT_INVALID');
  return { url: url, resourceId: resourceId };
}

const presigned: Authorization<PresignedTarget> = {
  copy: copyPresigned,
  same: (a: PresignedTarget, b: PresignedTarget): boolean => a.resourceId === b.resourceId &&
    (!a.url.startsWith('https://') || b.url.startsWith('https://')),
  claim: (_target: PresignedTarget, options: TransferOptions, destination?: string): number => {
    if (destination === undefined) throw new Error('FT_INVALID');
    return TransferScheduler.claimDownload(options, destination);
  },
  send: (target: PresignedTarget, _fd: number, destination: string | undefined, options: TransferOptions,
    report: (value: TransferProgress) => void): Promise<TransferProgress> => {
    if (destination === undefined) throw new Error('FT_INVALID');
    return ResumableTransfer.downloadByUrl(target, destination, options, report);
  },
  cleanup: (target: PresignedTarget, options: TransferOptions): Promise<void> =>
    ResumableTransfer.cleanupByUrl(target.resourceId, options)
};

function validConcurrency(value: number): boolean {
  return Number.isInteger(value) && value >= 1 && value <= 4;
}

function copyOptions(options: TransferOptions, ticket?: number): TransferOptions {
  return {
    directory: options.directory,
    scope: options.scope,
    taskId: options.taskId,
    partBytes: options.partBytes,
    concurrency: options.concurrency,
    maxParts: options.maxParts,
    ticket: ticket ?? options.ticket
  };
}

/**
 * 使用 new TransferClient() 创建客户端。多个客户端与队列共享 TransferScheduler 的并发预算。
 * 同一目录、scope 和任务 ID 标识同一任务。重复提交以 FT_BUSY 拒绝，名额不足时在原生层排队。
 * 仅支持 maxParts 为 0 的任务，分批传输请使用 ResumableTransfer。调用时复制目标和任务参数。
 * 仅在原生传输返回 FT_EXPIRED 后调用一次 renew，使用新凭证重试一次。续签期间仍占用任务和并发名额。
 * 续签异常以 FT_EXPIRED 拒绝，变更 endpoint、region、bucket 或 objectKey 时以 FT_CHANGED 拒绝。
 */
export class TransferClient {
  private readonly active: TransferOptions[] = [];
  private closing?: Promise<void>;
  private drained?: () => void;
  private readonly listeners: Array<(event: TransferProgressEvent) => void> = [];

  /**
   * 订阅本实例的上传和下载进度，包含任务 ID、scope、方向、实时传输量及已确认字节数。
   * @param listener 在 ArkTS 线程接收新进度。同步异常不影响其他订阅或任务。
   * @returns 解除本次订阅的函数。可重复调用。关闭客户端时自动解除所有订阅。
   */
  subscribe(listener: (event: TransferProgressEvent) => void): () => void {
    this.requireOpen();
    if (typeof listener !== 'function') throw new Error('FT_INVALID');
    // 每次订阅使用单独的包装函数，同一个回调订阅两次也可以分别解绑。
    const entry = (event: TransferProgressEvent): void => listener(event);
    this.listeners.push(entry);
    return (): void => {
      const index = this.listeners.indexOf(entry);
      if (index >= 0) this.listeners.splice(index, 1);
    };
  }

  private observe(direction: 'upload' | 'download',
    onProgress?: (progress: TransferProgress) => void): (saved: TransferOptions, progress: TransferProgress) => void {
    let previous: string = '';
    let previousTime = -1;
    return (saved: TransferOptions, progress: TransferProgress): void => {
      // 合并紧邻的重复事件，保留原生约每秒一次的同值补报。
      const current = progress.confirmedBytes + '/' + progress.transferredBytes +
        (progress.completed ? '/done' : '/active');
      const now = uptimeMillis();
      if (this.closing !== undefined || (current === previous && now - previousTime < 500)) return;
      previousTime = now;
      previous = current;
      const event: TransferProgressEvent = { scope: saved.scope, taskId: saved.taskId, direction, progress };
      const snapshot = this.listeners.slice();
      try {
        if (onProgress !== undefined) onProgress(progress);
      } catch {
        // 订阅者的错误不能传播到上传、下载和其他订阅者。
      }
      for (const listener of snapshot) {
        if (!this.listeners.includes(listener)) continue;
        try {
          listener(event);
        } catch {
          // 不记录宿主抛出的异常，异常文本可能包含业务信息。
        }
      }
    };
  }

  /**
   * 上传或继续上传普通文件。重试会重新打开任务库，复用已确认的分片。
   * @param target 目标对象和临时上传凭证。
   * @param fd 可按偏移读取的源文件描述符。重试会再次使用原描述符，宿主必须等 Promise 完成后再关闭，
   * 且在整个传输期间保持文件内容不变。
   * @param options 任务标识和调度参数。maxParts 必须为 0，否则以 FT_INVALID 拒绝。
   * @param renew 返回同一存储目标及新临时凭证的异步回调。回调内请勿等待此实例关闭。
   * @param onProgress 可选的单任务回调。包含在途进度，续签时不会重复通知相同起点。
   * @param onStateChange 可选单文件状态回调。等待时通知 queued，获准后通知 running，续签时通知 retrying。
   * @returns Promise 返回最后一次原生调用的进度。客户端已关闭或关闭后无法继续续签、重试时以 FT_CLOSED 拒绝。
   */
  async upload(target: S3Target, fd: number, options: TransferOptions,
    renew: () => Promise<S3Target>, onProgress?: (progress: TransferProgress) => void,
    onStateChange?: (state: TransferState) => void): Promise<TransferProgress> {
    if ((onProgress !== undefined && typeof onProgress !== 'function') ||
      (onStateChange !== undefined && typeof onStateChange !== 'function')) throw new Error('FT_INVALID');
    const report = this.observe('upload', onProgress);
    const pending = this.transfer(credentials, target, options, fd, undefined, renew, report, onStateChange);
    return observeResult(pending, onStateChange);
  }

  /**
   * 下载或继续下载对象，验证所有分段后在任务目录中发布文件。
   * @param target 目标对象和临时读取凭证。
   * @param destination 任务目录下尚不存在的单个文件名，续传时使用原文件名。
   * @param options 任务标识和调度参数。maxParts 必须为 0，否则以 FT_INVALID 拒绝。
   * @param renew 返回同一存储目标及新临时凭证的异步回调。回调内请勿等待此实例关闭。
   * @param onProgress 可选的单任务回调。包含在途进度，续签时不会重复通知相同起点。
   * @param onStateChange 可选单文件状态回调。等待时通知 queued，获准后通知 running，续签时通知 retrying。
   * @returns Promise 返回最后一次原生调用的进度。客户端已关闭或关闭后无法继续续签、重试时以 FT_CLOSED 拒绝。
   */
  async download(target: S3Target, destination: string, options: TransferOptions,
    renew: () => Promise<S3Target>, onProgress?: (progress: TransferProgress) => void,
    onStateChange?: (state: TransferState) => void): Promise<TransferProgress> {
    if ((onProgress !== undefined && typeof onProgress !== 'function') ||
      (onStateChange !== undefined && typeof onStateChange !== 'function')) throw new Error('FT_INVALID');
    const report = this.observe('download', onProgress);
    const pending = this.transfer(credentials, target, options, -1, destination, renew, report, onStateChange);
    return observeResult(pending, onStateChange);
  }

  /**
   * 使用预签名 GET 链接下载，授权明确过期时至多续签一次。
   * @param target 原始链接和稳定资源标识。
   * @param destination 单个新文件名。
   * @param options 任务参数，maxParts 为 0。
   * @param renew 为同一资源重新获取授权，不能从 HTTPS 降级到 HTTP。
   * @param onProgress 可选进度回调。
   * @param onStateChange 可选状态通知，续签前通知 retrying。
   * @returns 版本变化时以 FT_CHANGED 拒绝，其他错误按原生状态码返回。
   */
  async downloadByUrl(target: PresignedTarget, destination: string, options: TransferOptions,
    renew: () => Promise<PresignedTarget>, onProgress?: (progress: TransferProgress) => void,
    onStateChange?: (state: TransferState) => void): Promise<TransferProgress> {
    if ((onProgress !== undefined && typeof onProgress !== 'function') ||
      (onStateChange !== undefined && typeof onStateChange !== 'function')) throw new Error('FT_INVALID');
    const report = this.observe('download', onProgress);
    const pending = this.transfer(presigned, target, options, -1, destination, renew, report, onStateChange);
    return observeResult(pending, onStateChange);
  }

  /**
   * 停止接收新任务、发起续签和重试。已经开始的传输或续签会继续执行，持久化任务意图保持不变。
   * @returns 所有在途调用结束后 Promise 完成。重复调用返回同一个 Promise，已关闭的实例不能重新打开。
   */
  close(): Promise<void> {
    if (this.closing === undefined) {
      this.listeners.length = 0;
      this.closing = new Promise<void>((resolve) => {
        if (this.active.length === 0) {
          resolve();
        } else {
          this.drained = () => resolve();
        }
      });
    }
    return this.closing;
  }

  private requireOpen(): void {
    if (this.closing !== undefined) {
      throw new Error('FT_CLOSED');
    }
  }

  private reserve(options: TransferOptions): void {
    // 属性访问器可能同步调用 close。读取调用方的参数后，再次检查实例是否仍然开放。
    this.requireOpen();
    if (options.maxParts !== 0 || !validConcurrency(options.concurrency)) throw new Error('FT_INVALID');
    // 实例只记录未结束的调用供 close 等待。去重、方向限制与排队均由同一原生调度器处理。
    this.active.push(options);
  }

  private async transfer<T>(auth: Authorization<T>, target: T, options: TransferOptions, fd: number,
    destination: string | undefined, renew: () => Promise<T>,
    report: (saved: TransferOptions, value: TransferProgress) => void,
    onStateChange?: StateListener): Promise<TransferProgress> {
    this.requireOpen();
    let original: T;
    let saved: TransferOptions;
    try {
      original = auth.copy(target);
      saved = copyOptions(options);
    } catch {
      throw new Error('FT_INVALID');
    }
    if (typeof renew !== 'function') {
      throw new Error('FT_INVALID');
    }
    this.reserve(saved);
    let owned: number | undefined;
    try {
      // 内存队列在提交时已经占用任务与目标。直接使用客户端时同样先占用，直到续签和重试完全结束。
      let queued = false;
      if (saved.ticket === undefined) {
        owned = auth.claim(original, saved, destination);
        queued = TransferScheduler.enqueue(owned);
      }
      const ticket = saved.ticket ?? owned;
      if (ticket === undefined) throw new Error('FT_INTERNAL');
      const ready = TransferScheduler.ready(ticket);
      if (queued) reportState(onStateChange, 'queued');
      await ready;
      reportState(onStateChange, 'running');
      const config = copyOptions(saved, ticket);
      const notify = (value: TransferProgress): void => report(config, value);
      try {
        return await auth.send(original, fd, destination, config, notify);
      } catch (error) {
        // 原生层收齐同批请求后仅报告一次失败，续签按任务执行，不按分片执行。
        if (!(error instanceof Error)) {
          throw new Error('FT_INTERNAL');
        }
        if (error.message !== 'FT_EXPIRED') {
          throw error as Error;
        }
      }
      this.requireOpen();
      reportState(onStateChange, 'retrying');
      // 回调内可能已关闭客户端，不能再发起续签。
      this.requireOpen();
      let next: T;
      try {
        next = auth.copy(await renew());
      } catch {
        // 宿主异常和返回值的属性访问器可能携带凭证，不向调用方转发原始异常。
        throw new Error('FT_EXPIRED');
      }
      this.requireOpen();
      if (!auth.same(original, next)) {
        throw new Error('FT_CHANGED');
      }
      // 第二次过期直接返回给宿主，等待重试完成再释放名额。
      reportState(onStateChange, 'running');
      return await auth.send(next, fd, destination, config, notify);
    } finally {
      if (owned !== undefined) TransferScheduler.release(owned);
      this.active.splice(this.active.indexOf(saved), 1);
      if (this.active.length === 0 && this.drained !== undefined) {
        this.drained();
        this.drained = undefined;
      }
    }
  }
}

/**
 * 查询和控制应用私有目录中的持久化任务，确认宿主已处理的成功结果。
 * 仅可更改活动任务的执行意图，重复设置同一意图不会重置进度。正在合并上传、发布下载文件
 * 或已成功的任务若收到暂停、恢复或取消请求，Promise 将以 FT_CONFLICT 拒绝。
 * 同一任务始终使用创建时的目录和 scope。scope 为非空稳定标识，最多 100 个 UTF-8 字节，
 * 应区分环境、租户和账号，不得包含凭证。参数无效或存储操作失败时 Promise 分别以
 * FT_INVALID 或 FT_STORAGE_ERROR 拒绝。
 */
export class TransferStore {
  // 多次异步入队需要保留调用顺序。这里只串行化很短的日志事务，网络和等待名额不占用这条链。
  private static journal: Promise<void> = Promise.resolve();

  /**
   * 列出重启后可接管的待办标记，不会自动打开文件或访问网络。
   * @param directory 私有任务目录。
   * @param scope 任务所属的隔离范围。
   * @returns 按首次入队顺序排列的列表，包括正在执行或暂停的托管任务。
   */
  static queueList(directory: string, scope: string): Promise<QueueRecord[]> {
    return TransferStore.journal.then(() => native.queueList(directory, scope));
  }

  /**
   * 保存待办标记。TransferManager 已自动维护此日志，底层桥接可以单独调用。
   * @param directory 私有任务目录。
   * @param scope 任务所属的隔离范围。
   * @param taskId 稳定的非敏感任务标识。
   * @param direction upload 或 download。
   * @param paused 是否暂停。
   * @returns 持久化后完成。重复添加返回 FT_BUSY。
   */
  static queueAdd(directory: string, scope: string, taskId: string, direction: string, paused: boolean): Promise<void> {
    return TransferStore.writeJournal(() => native.queueAdd(directory, scope, taskId, direction, paused));
  }

  /**
   * 更新日志中的暂停标记。已有传输断点时，须另外控制任务的执行意图。
   * @param directory 私有任务目录。
   * @param scope 任务所属的隔离范围。
   * @param taskId 已登记的任务标识。
   * @param paused 是否暂停。
   * @returns 持久化后完成。
   */
  static queuePause(directory: string, scope: string, taskId: string, paused: boolean): Promise<void> {
    return TransferStore.writeJournal(() => native.queuePause(directory, scope, taskId, paused));
  }

  /**
   * 仅删除待办日志，保留断点和未确认结果。请先关闭该任务的执行者。
   * @param directory 私有任务目录。
   * @param scope 任务所属的隔离范围。
   * @param taskId 要移除的任务标识。
   * @returns 持久化后完成，可重复移除。
   */
  static queueRemove(directory: string, scope: string, taskId: string): Promise<void> {
    return TransferStore.writeJournal(() => native.queueRemove(directory, scope, taskId));
  }

  private static writeJournal(action: () => Promise<void>): Promise<void> {
    const result = TransferStore.journal.then(action);
    TransferStore.journal = result.catch(() => {});
    return result;
  }


  /**
   * 读取单个任务在查询时的状态，不改变确认标记。
   * @param directory 已存在的应用私有目录绝对路径。
   * @param scope 任务所属的隔离范围标识。
   * @param taskId 任务 ID。
   * @returns Promise 返回任务快照，找不到任务时以 FT_NOT_FOUND 拒绝。
   */
  static get(directory: string, scope: string, taskId: string): Promise<TransferSnapshot> {
    return native.get(directory, scope, taskId);
  }

  /**
   * 保存暂停意图，保留已确认的分片。调用成功时，在途请求可能仍在结束过程中。
   * @param directory 已存在的应用私有目录绝对路径。
   * @param scope 任务所属的隔离范围标识。
   * @param taskId 要暂停的任务 ID。
   * @returns 暂停意图持久化后 Promise 完成。任务不存在时以 FT_NOT_FOUND 拒绝，
   * 任务已取消或状态冲突时以 FT_CONFLICT 拒绝。
   */
  static pause(directory: string, scope: string, taskId: string): Promise<void> {
    return native.pause(directory, scope, taskId);
  }

  /**
   * 允许任务继续执行。此操作不发起网络请求，宿主需再次调用 ResumableTransfer.upload 或 download。
   * @param directory 已存在的应用私有目录绝对路径。
   * @param scope 任务所属的隔离范围标识。
   * @param taskId 要恢复的任务 ID。
   * @returns 运行意图持久化后 Promise 完成。任务不存在时以 FT_NOT_FOUND 拒绝，
   * 任务已取消或状态冲突时以 FT_CONFLICT 拒绝。
   */
  static resume(directory: string, scope: string, taskId: string): Promise<void> {
    return native.resume(directory, scope, taskId);
  }

  /**
   * 持久化不可恢复的取消意图。宿主还需单独调用 ResumableTransfer.cleanup 清理上传会话或下载临时文件。
   * @param directory 已存在的应用私有目录绝对路径。
   * @param scope 任务所属的隔离范围标识。
   * @param taskId 要取消的任务 ID。
   * @returns 取消意图持久化后 Promise 完成。任务不存在时以 FT_NOT_FOUND 拒绝，状态冲突时以 FT_CONFLICT 拒绝。
   */
  static cancel(directory: string, scope: string, taskId: string): Promise<void> {
    return native.cancel(directory, scope, taskId);
  }

  /**
   * 列出已成功且仍待宿主确认的任务。应用重启后可再次查询。
   * @param directory 已存在的应用私有目录绝对路径。
   * @param scope 任务所属的隔离范围标识。
   * @returns Promise 返回任务 ID 数组。没有待确认结果时返回空数组，查询失败时拒绝。
   */
  static pending(directory: string, scope: string): Promise<string[]> {
    return native.pending(directory, scope);
  }

  /**
   * 列出当前作用域中运行、暂停、正在合并上传或发布下载文件，以及已取消但仍待清理的任务。
   * 查询不会自动恢复任务。处理前请用 get 复查阶段和执行意图，避免恢复已暂停的任务或重发合并请求。
   * 成功待确认的任务请用 pending 查询。
   * @param directory 已存在的应用私有目录绝对路径。
   * @param scope 任务所属的隔离范围标识。
   * @returns Promise 返回按任务 ID 升序排列的字符串数组，无匹配项时返回空数组。存储访问失败时以 FT_STORAGE_ERROR 拒绝。
   */
  static unfinished(directory: string, scope: string): Promise<string[]> {
    return native.unfinished(directory, scope);
  }

  /**
   * 清除成功任务的待确认标记。宿主应按任务 ID 幂等保存业务结果后再确认。
   * 重复确认同一成功任务是安全的，任务详情仍可查询。
   * @param directory 已存在的应用私有目录绝对路径。
   * @param scope 任务所属的隔离范围标识。
   * @param taskId 已完成业务处理的任务 ID。
   * @returns 确认成功后 Promise 完成且无返回值，任务不存在或尚未成功时以 FT_CONFLICT 拒绝。
   */
  static acknowledge(directory: string, scope: string, taskId: string): Promise<void> {
    return native.acknowledge(directory, scope, taskId);
  }
}

/** 排队任务的进度。按本轮新增的传输字节估算速度，包含在途字节。 */
export interface TransferQueueProgress extends TransferProgress {
  /** 从本次起点到当前的平均字节数每秒。首次通知、未新增字节或时间不足时为 null。 */
  readonly bytesPerSecond: number | null;
  /** 按平均速度估计的剩余整秒数，向上取整。无法估算或等待合并、发布时为 null，成功后为 0。 */
  readonly remainingSeconds: number | null;
}

// 使用包含休眠时间的单调时钟。系统时间被用户校准时，不会将时钟跳变误算为传输耗时。
function uptimeMillis(): number {
  try {
    return systemDateTime.getUptime(systemDateTime.TimeType.STARTUP);
  } catch {
    // 暂时缺少时钟时仍发送真实进度，下一次有效采样重新计时。
    return -1;
  }
}

// 每次入队各自保存基线。复用断点的字节、排队耗时和重新核验前失效的进度不计入速度。
function measureProgress(listener: (value: TransferQueueProgress) => void): (value: TransferProgress) => void {
  let startTime = -1;
  let startBytes = 0;
  let previousBytes = 0;
  return (value: TransferProgress): void => {
    const now = uptimeMillis();
    // 分片任务最大 10000 × 8 MiB，低于 Number 可精确表示的整数上限。
    // 兼容仅报告分片确认值的旧版事件。重试导致实时传输量回退时重设速度基线。
    const transferred = value.transferredBytes ?? value.confirmedBytes;
    const bytes = Number(transferred);
    if (startTime < 0 || now < startTime || bytes < previousBytes) {
      startTime = now;
      startBytes = bytes;
    }
    previousBytes = bytes;
    const elapsed = now - startTime;
    const speed = elapsed > 0 && bytes > startBytes ? (bytes - startBytes) * 1000 / elapsed : null;
    const left = Number(value.totalBytes) - bytes;
    const estimate = speed !== null && left > 0 ? Math.ceil(left / speed) : null;
    const event: TransferQueueProgress = {
      totalBytes: value.totalBytes,
      confirmedBytes: value.confirmedBytes,
      transferredBytes: transferred,
      transferredParts: value.transferredParts,
      reusedParts: value.reusedParts,
      completed: value.completed,
      etag: value.etag,
      peakInFlight: value.peakInFlight,
      bytesPerSecond: speed,
      remainingSeconds: value.completed ? 0 : estimate
    };
    listener(event);
  };
}

function claimTarget(target: S3Target, options: TransferOptions, destination?: string): number {
  return destination === undefined
    ? TransferScheduler.claimUpload(options, target.endpoint, target.bucket, target.objectKey)
    : TransferScheduler.claimDownload(options, destination);
}

// 队列统一处理撤回、关闭和释放后的结果，客户端只向外转发执行与续签，避免撤回时误报 failed。
function forwardAttempt(listener?: StateListener): StateListener | undefined {
  if (listener === undefined) return undefined;
  return (state: TransferState): void => {
    if (state === 'running' || state === 'retrying') reportState(listener, state);
  };
}

interface QueueEntry {
  options: TransferOptions;
  ticket: number;
  reason?: string;
  result?: Promise<TransferProgress>;
}

/**
 * 使用 new TransferQueue() 创建内存队列。每个队列独享一个 TransferClient，按入队顺序启动任务。
 * 名额与其他实例共享，由 TransferScheduler 统一分配。某个方向已满时，另一方向仍可利用剩余名额。
 * 每个任务以目录、scope 和任务 ID 去重。重复排队或重复运行时以 FT_BUSY 拒绝。
 * 等待中的任务不写入数据库，进程退出后由宿主重新提交。已经开始的任务使用原有持久化断点。
 * 进度回调包含平均速度和预计剩余时间，成功仍以 completed 为准。
 */
export class TransferQueue {
  private readonly client: TransferClient = new TransferClient();
  private readonly entries: QueueEntry[] = [];
  private scans: number = 0;
  private closing?: Promise<void>;
  private drained?: () => void;

  /**
   * 排队上传。凭证过期后由内置客户端按任务续签一次，续签期间保留并发名额。
   * @param target 目标和临时凭证，入队时复制。
   * @param fd 宿主须保持源描述符打开且文件不变，直到返回的 Promise 结束，包含排队期间。
   * @param options 分片传输参数，maxParts 必须为 0。
   * @param renew 提供同一目标新授权的回调，需设置超时，回调内请勿等待队列关闭。
   * @param onProgress 可选进度回调，抛出的同步异常不影响任务。
   * @param onStateChange 可选单文件状态回调。撤回时通知 canceled，关闭等待任务时通知 closed。
   * @returns 上传结果。排队期间被移除时以 FT_CANCELED 拒绝，队列已关闭时以 FT_CLOSED 拒绝。
   */
  upload(target: S3Target, fd: number, options: TransferOptions,
    renew: () => Promise<S3Target>, onProgress?: (progress: TransferQueueProgress) => void,
    onStateChange?: (state: TransferState) => void): Promise<TransferProgress> {
    return this.enqueue(credentials, target, options, undefined, renew, onProgress, onStateChange,
      (saved: S3Target, config: TransferOptions) =>
        this.client.upload(saved, fd, config, renew, onProgress === undefined ? undefined : measureProgress(onProgress),
          forwardAttempt(onStateChange)));
  }

  /**
   * 排队下载，复用已有断点。仅成功发布后目标文件可用。
   * @param target 存储目标和临时凭证，入队时复制。
   * @param destination 任务目录中的目标文件名，续传时沿用原文件名。
   * @param options 分片传输参数，maxParts 必须为 0。
   * @param renew 提供同一目标新授权的回调，需设置超时，回调内请勿等待队列关闭。
   * @param onProgress 可选进度回调，抛出的同步异常不影响任务。
   * @param onStateChange 可选单文件状态回调。撤回时通知 canceled，关闭等待任务时通知 closed。
   * @returns 下载结果。排队期间被移除时以 FT_CANCELED 拒绝，队列已关闭时以 FT_CLOSED 拒绝。
   */
  download(target: S3Target, destination: string, options: TransferOptions,
    renew: () => Promise<S3Target>, onProgress?: (progress: TransferQueueProgress) => void,
    onStateChange?: (state: TransferState) => void): Promise<TransferProgress> {
    return this.enqueue(credentials, target, options, destination, renew, onProgress, onStateChange,
      (saved: S3Target, config: TransferOptions) =>
        this.client.download(saved, destination, config, renew, onProgress === undefined ? undefined : measureProgress(onProgress),
          forwardAttempt(onStateChange)));
  }

  /**
   * 排队下载预签名对象，与其他下载按目标文件名互斥。
   * @param target 原始 GET 授权和稳定资源标识。
   * @param destination 私有目录内的新文件名。
   * @param options 任务参数，maxParts 为 0。
   * @param renew 同一资源的续签回调，最多调用一次。
   * @param onProgress 可选进度、速度和剩余时间回调。
   * @param onStateChange 可选单任务状态通知。
   * @returns 成功后返回下载结果，排队撤回时以 FT_CANCELED 拒绝。
   */
  downloadByUrl(target: PresignedTarget, destination: string, options: TransferOptions,
    renew: () => Promise<PresignedTarget>, onProgress?: (progress: TransferQueueProgress) => void,
    onStateChange?: (state: TransferState) => void): Promise<TransferProgress> {
    return this.enqueue(presigned, target, options, destination, renew, onProgress, onStateChange,
      (saved: PresignedTarget, config: TransferOptions) =>
        this.client.downloadByUrl(saved, destination, config, renew, onProgress === undefined ? undefined : measureProgress(onProgress),
          forwardAttempt(onStateChange)));
  }

  /**
   * 仅撤回尚未启动的排队请求，保留已有断点和任务意图。取消持久化任务另用 TransferStore.cancel。
   * @param directory 任务目录。
   * @param scope 任务所属的隔离范围标识。
   * @param taskId 要撤回的任务 ID。
   * @returns 成功撤回返回 true，同时原调用以 FT_CANCELED 拒绝。已启动或不存在时返回 false。
   */
  async cancelQueued(directory: string, scope: string, taskId: string): Promise<boolean> {
    this.requireOpen();
    const match = this.entries.find((entry: QueueEntry) =>
      entry.options.directory === directory && entry.options.scope === scope && entry.options.taskId === taskId);
    if (!match || !TransferScheduler.withdraw(match.ticket)) return false;
    match.reason = 'FT_CANCELED';
    // 等待原生就绪通知退出并释放实例，保证返回时可重新提交相同任务。
    if (match.result) await match.result.catch(() => {});
    return true;
  }

  /**
   * 进程重启后筛选可继续的任务，不改变任务意图，不发起网络请求。宿主重新取得凭证和文件后调用 upload 或 download。
   * 暂停、取消、成功及本队列已接收的任务不返回。合并结果未知的上传需另行 verifyUpload，待发布下载可继续。
   * @param directory 已有任务库的应用私有目录。
   * @param scope 当前账号的隔离范围标识。
   * @returns 按任务 ID 排序的候选快照。查询不会锁定任务，真正启动时 SDK 会再次检查状态和资源身份。
   */
  async recoverable(directory: string, scope: string): Promise<TransferSnapshot[]> {
    this.requireOpen();
    ++this.scans;
    try {
      const ids = await TransferStore.unfinished(directory, scope);
      this.requireOpen();
      const rows: TransferSnapshot[] = [];
      for (const id of ids) {
        if (this.contains(directory, scope, id)) continue;
        const row = await TransferStore.get(directory, scope, id);
        this.requireOpen();
        if (row.taskId !== id) throw new Error('FT_STORAGE_ERROR');
        if (row.intent === 'run' && !row.pendingAck &&
          (row.phase === 'active' || (row.phase === 'finalizing' && row.direction === 'download'))) {
          rows.push(row);
        }
      }
      // 读取其他任务时宿主可能已经提交了前面读到的候选项。
      return rows.filter((row: TransferSnapshot) => !this.contains(directory, scope, row.taskId));
    } finally {
      --this.scans;
      this.signalDrain();
    }
  }

  /**
   * 拒绝新请求，排队中的任务以 FT_CLOSED 拒绝。已启动的传输遵循 TransferClient.close 语义。
   * @returns 在途调用和任务查询结束后完成。重复关闭返回相同的 Promise。
   */
  close(): Promise<void> {
    if (this.closing === undefined) {
      this.closing = this.client.close().then(() => new Promise<void>((resolve) => {
        this.drained = () => resolve();
        this.signalDrain();
      }));
      // 撤回队首会立即唤醒后面的轻量任务。从队尾撤回，防止关闭时给本队列新任务分配名额。
      for (let i = this.entries.length - 1; i >= 0; --i) {
        const entry = this.entries[i];
        if (TransferScheduler.withdraw(entry.ticket)) entry.reason = 'FT_CLOSED';
      }
    }
    return this.closing;
  }

  private signalDrain(): void {
    if (this.drained !== undefined && this.entries.length === 0 && this.scans === 0) {
      this.drained();
      this.drained = undefined;
    }
  }

  private requireOpen(): void {
    if (this.closing !== undefined) throw new Error('FT_CLOSED');
  }

  private contains(directory: string, scope: string, taskId: string): boolean {
    const same = (item: TransferOptions): boolean =>
      item.directory === directory && item.scope === scope && item.taskId === taskId;
    return this.entries.some((entry: QueueEntry) => same(entry.options));
  }

  private enqueue<T>(auth: Authorization<T>, target: T, options: TransferOptions, destination: string | undefined,
    renew: () => Promise<T>, onProgress: ((progress: TransferQueueProgress) => void) | undefined,
    onStateChange: StateListener | undefined,
    start: (saved: T, config: TransferOptions) => Promise<TransferProgress>): Promise<TransferProgress> {
    if (onStateChange !== undefined && typeof onStateChange !== 'function') return Promise.reject(new Error('FT_INVALID'));
    const pending = observeResult(this.run(auth, target, options, destination, renew, onProgress, onStateChange, start), onStateChange);
    // 批量关闭时宿主可能仍在等待前一个任务，保留原 Promise 的拒绝语义。
    pending.catch(() => {});
    return pending;
  }

  private async run<T>(auth: Authorization<T>, target: T, options: TransferOptions, destination: string | undefined,
    renew: () => Promise<T>, onProgress: ((progress: TransferQueueProgress) => void) | undefined,
    onStateChange: StateListener | undefined,
    start: (saved: T, config: TransferOptions) => Promise<TransferProgress>): Promise<TransferProgress> {
    this.requireOpen();
    let saved: T;
    let config: TransferOptions;
    try {
      saved = auth.copy(target);
      config = copyOptions(options);
    } catch {
      throw new Error('FT_INVALID');
    }
    this.requireOpen();
    if (typeof renew !== 'function' || (onProgress !== undefined && typeof onProgress !== 'function') ||
      config.maxParts !== 0 || config.ticket !== undefined || !validConcurrency(config.concurrency)) {
      throw new Error('FT_INVALID');
    }
    const ticket = auth.claim(saved, config, destination);
    const entry: QueueEntry = { options: config, ticket: ticket };
    this.entries.push(entry);
    try {
      const queued = TransferScheduler.enqueue(ticket);
      entry.result = start(saved, copyOptions(config, ticket));
      // 先保存排队操作并注册原生就绪通知，回调内即可安全撤回或关闭。
      if (queued) reportState(onStateChange, 'queued');
      return await entry.result;
    } catch (error) {
      if (entry.reason !== undefined) throw new Error(entry.reason);
      throw error instanceof Error ? error : new Error('FT_INTERNAL');
    } finally {
      this.entries.splice(this.entries.indexOf(entry), 1);
      TransferScheduler.release(ticket);
      this.signalDrain();
    }
  }
}

/**
 * 进程级原生调度器。所有分片任务、队列和桥接实例共享限制。常规使用只需 configure 和 stats，
 * 需要自行管理工作线程或跨语言控制时，按 claim、enqueue、ready、执行、finish、release 的顺序使用。
 */
export class TransferScheduler {
  /**
   * 在创建任务前配置并发预算。仍有任务实例时返回 FT_BUSY。
   * @param files 同时执行的文件数上限，1 至 8，默认 2。
   * @param parts 每个文件的分片并发上限，1 至 4，默认 2。
   * @param requests 全进程分片名额上限，1 至 32，默认 2。
   * @param uploads 同时上传的文件数上限，1 至 8，省略时沿用 files。
   * @param downloads 同时下载的文件数上限，1 至 8，省略时沿用 files。
   */
  static configure(files: number = 2, parts: number = 2, requests: number = 2,
    uploads: number = files, downloads: number = files): void {
    s3.configure(files, parts, requests, uploads, downloads);
  }

  /**
   * 获取同一时刻的全局调度统计。
   * @returns 运行数、等待数及分片名额占用。
   */
  static stats(): TransferStats {
    return s3.stats();
  }

  /**
   * 占用任务和远端写入目标，直至调用 release。不同 scope 也不能同时写同一对象。
   * @param options 传输参数，不含 ticket。
   * @param endpoint 远端地址。
   * @param bucket 存储桶。
   * @param objectKey 目标对象原始键。
   * @returns 仅在本进程有效的实例编号。任务重复返回 FT_BUSY，写目标冲突返回 FT_CONFLICT。
   */
  static claimUpload(options: TransferOptions, endpoint: string, bucket: string, objectKey: string): number {
    return s3.claim(options, 'upload', endpoint, bucket, objectKey);
  }

  /**
   * 为单次 PUT 占用实例和写入目标。enqueue、ready 后将 ticket 传给 UrlUpload.uploadByUrl。
   * @param options 任务身份及调度参数，不含 ticket。
   * @param url 已编码的地址，调度器只需协议、主机及路径，无需签名查询参数。
   * @returns 仅在本进程有效的实例编号。原调用结束后使用 release 释放。
   */
  static claimUrlUpload(options: TransferOptions, url: string): number {
    return s3.claim(options, 'putUrl', url);
  }

  /**
   * 请求取消已获准的预签名 PUT。仍在排队时请调用 withdraw。
   * @param ticket 已获准的单次 PUT 实例编号。
   * @returns 仅表示已接收请求，实际结果取决于原上传 Promise。
   */
  static cancelUrlUpload(ticket: number): boolean {
    return s3.cancelUrlUpload(ticket);
  }

  /**
   * 占用任务和本地写入目标，直至调用 release。
   * @param options 传输参数，不含 ticket。
   * @param destination 任务目录内的单个文件名。
   * @returns 仅在本进程有效的实例编号。
   */
  static claimDownload(options: TransferOptions, destination: string): number {
    return s3.claim(options, 'download', destination);
  }

  /**
   * 申请全局文件、方向与分片名额。同方向按入队顺序分配。
   * @param ticket 已创建的实例编号。
   * @returns 当前任务在本次入队时需要等待返回 true，立即获准返回 false。两种情况均须再调用 ready。
   */
  static enqueue(ticket: number): boolean {
    return s3.enqueue(ticket);
  }

  /**
   * 每轮入队后调用一次，不会占用传输线程。
   * @param ticket 已入队的实例编号。
   * @returns 获准后完成，随后在 ResumableTransfer 的 options 中传入同一 ticket。
   */
  static ready(ticket: number): Promise<void> {
    return s3.ready(ticket);
  }

  /**
   * 仅撤回仍在等待的申请，实例与目标保留。
   * @param ticket 已入队的实例编号。
   * @returns 撤回成功返回 true。已执行的分片任务通过任务库控制，单次 PUT 使用 cancelUrlUpload。
   */
  static withdraw(ticket: number): boolean {
    return s3.withdraw(ticket);
  }

  /**
   * 本轮传输退出后归还名额，保留任务与写入目标。
   * @param ticket 实例编号。
   */
  static finish(ticket: number): void {
    s3.finish(ticket);
  }

  /**
   * 销毁实例，释放名额和写入目标。必须等待原生网络调用退出。
   * @param ticket 实例编号。
   */
  static release(ticket: number): void {
    s3.release(ticket);
  }
}

/** 一次托管任务的生命周期。每个控制命令独立完成，暂停不会结束 result。 */
export interface ManagedTask {
  /** 待办日志已经落盘，任务已入队或恢复为暂停。 */
  readonly ready: Promise<void>;
  /** 最终传输结果。取消、关闭未执行任务分别以 FT_CANCELED、FT_CLOSED 拒绝。 */
  readonly result: Promise<TransferProgress>;
  /** 暂停等待或在途任务，保留已确认的断点和写入目标。 */
  readonly pause: () => Promise<void>;
  /** 以原参数重新排队。 */
  readonly resume: () => Promise<void>;
  /** 终止任务，清理未完成的分片和待办标记。 */
  readonly cancel: () => Promise<void>;
  /** 撤回未执行的申请并保留日志，已经获准的任务等待传输结束。 */
  readonly close: () => Promise<void>;
}

/**
 * 内置等待队列与任务句柄。宿主负责提供可用授权以及原始文件。日志不保存凭证或文件内容。
 * 调用失败后用 list 查看待办记录，重新提供与原任务一致的参数并传入 restore 为 true。
 */
export class TransferManager {
  /**
   * 创建或接管一个分片上传。
   * @param target 目标及有效的临时授权。
   * @param fd 原始文件描述符，排队和暂停期间均需保持打开，直到 result 结束。
   * @param options 任务参数，maxParts 为 0，不传 ticket。
   * @param onProgress 可选进度回调。
   * @param restore 是否接管 list 中的任务。
   * @param onStateChange 可选单文件状态回调。恢复已暂停的任务时先通知 paused，恢复传输时重新参与调度。
   * @returns 可暂停、恢复、取消和关闭的实例。
   */
  static upload(target: S3Target, fd: number, options: TransferOptions,
    onProgress?: (progress: TransferProgress) => void, restore: boolean = false,
    onStateChange?: (state: TransferState) => void): ManagedTask {
    return new ManagedSession(credentials, options, onStateChange).open(target, fd, undefined, onProgress, restore);
  }

  /**
   * 创建或接管一个分段下载。
   * @param target 目标及有效的临时授权。
   * @param destination 私有任务目录内的单个目标文件名。
   * @param options 任务参数，maxParts 为 0，不传 ticket。
   * @param onProgress 可选进度回调。
   * @param restore 是否接管 list 中的任务。
   * @param onStateChange 可选单文件状态回调。恢复已暂停的任务时先通知 paused，恢复传输时重新参与调度。
   * @returns 可暂停、恢复、取消和关闭的实例。
   */
  static download(target: S3Target, destination: string, options: TransferOptions,
    onProgress?: (progress: TransferProgress) => void, restore: boolean = false,
    onStateChange?: (state: TransferState) => void): ManagedTask {
    if (typeof destination !== 'string') throw new Error('FT_INVALID');
    return new ManagedSession(credentials, options, onStateChange).open(target, -1, destination, onProgress, restore);
  }

  /**
   * 创建或接管预签名下载。待办日志只保存任务信息，重启后需重新提供授权。
   * @param target 原始 GET 链接和稳定资源标识。
   * @param destination 目标文件名，续传时保持一致。
   * @param options 任务参数，maxParts 为 0，不传 ticket。
   * @param onProgress 可选进度回调。
   * @param restore 是否恢复同一账号、任务和资源。
   * @param onStateChange 可选单文件状态回调。
   * @returns 可暂停、恢复、取消及关闭的实例。过期失败后可提供新链接并传入 restore。
   */
  static downloadByUrl(target: PresignedTarget, destination: string, options: TransferOptions,
    onProgress?: (progress: TransferProgress) => void, restore: boolean = false,
    onStateChange?: (state: TransferState) => void): ManagedTask {
    if (typeof destination !== 'string') throw new Error('FT_INVALID');
    return new ManagedSession(presigned, options, onStateChange).open(target, -1, destination, onProgress, restore);
  }

  /**
   * 查询当前待办日志，包括未开始的等待任务。
   * @param directory 私有任务目录。
   * @param scope 任务所属隔离范围。
   * @returns 按首次入队顺序列出任务，不自动发起请求。
   */
  static list(directory: string, scope: string): Promise<QueueRecord[]> {
    return TransferStore.queueList(directory, scope);
  }
}

// 控制命令只等待前一条命令。网络调用不在同一个 Promise 链上，否则传输中无法暂停。
class ManagedSession<T> {
  private readonly auth: Authorization<T>;
  private readonly options: TransferOptions;
  private ticket: number = 0;
  private paused: boolean = false;
  private stored: boolean = false;
  private closing: boolean = false;
  private target?: T;
  private fd: number = -1;
  private destination?: string;
  private progress?: (value: TransferProgress) => void;
  private current?: Promise<TransferProgress>;
  private first?: Promise<void>;
  private tail: Promise<void> = Promise.resolve();
  private resolve?: (result: TransferProgress) => void;
  private reject?: (error: Error) => void;
  private readonly result: Promise<TransferProgress> = new Promise<TransferProgress>((resolve, reject) => {
    this.resolve = resolve;
    this.reject = reject;
  });

  private onStateChange?: StateListener;
  private lastState?: TransferState;

  constructor(auth: Authorization<T>, options: TransferOptions, onStateChange?: StateListener) {
    this.auth = auth;
    if (onStateChange !== undefined && typeof onStateChange !== 'function') throw new Error('FT_INVALID');
    this.onStateChange = onStateChange;
    this.options = copyOptions(options);
    if (this.options.maxParts !== 0 || !validConcurrency(this.options.concurrency) || options.ticket !== undefined) throw new Error('FT_INVALID');
  }

  private state(value: TransferState): void {
    if (value === this.lastState) return;
    this.lastState = value;
    reportState(this.onStateChange, value);
  }

  open(target: T, fd: number, destination: string | undefined,
    progress: ((value: TransferProgress) => void) | undefined, restore: boolean): ManagedTask {
    if (typeof restore !== 'boolean' || (progress !== undefined && typeof progress !== 'function') ||
      (destination === undefined && (!Number.isInteger(fd) || fd < 0))) throw new Error('FT_INVALID');
    try {
      this.target = this.auth.copy(target);
    } catch {
      throw new Error('FT_INVALID');
    }
    this.fd = fd;
    this.destination = destination;
    this.progress = progress;
    this.result.catch(() => {});
    const ready = this.register(restore).catch((error: Error) => {
      this.end(error);
      throw error;
    });
    this.tail = ready.catch(() => {});
    return {
      ready: ready, result: this.result,
      pause: () => this.serial(() => this.stop(false)),
      resume: () => this.serial(() => this.restart()),
      cancel: () => this.serial(() => this.stop(true)),
      close: () => this.close()
    };
  }

  private serial(action: () => Promise<void>): Promise<void> {
    const command = this.tail.then(action);
    this.tail = command.catch(() => {});
    return command;
  }

  private async register(restore: boolean): Promise<void> {
    const o = this.options;
    const t = this.target;
    if (!t) throw new Error('FT_CLOSED');
    const direction = this.destination === undefined ? 'upload' : 'download';
    this.ticket = this.auth.claim(t, o, this.destination);
    if (!restore) {
      await TransferStore.queueAdd(o.directory, o.scope, o.taskId, direction, false);
    } else {
      const rows = await TransferStore.queueList(o.directory, o.scope);
      const row = rows.find((item: QueueRecord) => item.taskId === o.taskId);
      if (!row) throw new Error('FT_NOT_FOUND');
      if (row.direction !== direction) throw new Error('FT_CONFLICT');
      this.paused = row.paused;
      try {
        const state = await TransferStore.get(o.directory, o.scope, o.taskId);
        if (state.direction !== direction || state.intent === 'cancel' || state.phase === 'succeeded') {
          throw new Error('FT_CONFLICT');
        }
        if (state.direction === 'upload' && state.phase === 'finalizing') throw new Error('FT_UNCERTAIN');
        this.stored = true;
        this.paused = this.paused || state.intent === 'pause';
      } catch (error) {
        // 排队期间进程退出时，可能只有等待日志，还未建立断点。
        if ((error as Error).message !== 'FT_NOT_FOUND') throw error as Error;
      }
      if (this.paused && !row.paused) await TransferStore.queuePause(o.directory, o.scope, o.taskId, true);
    }
    if (this.paused) this.state('paused');
    else this.start();
  }

  private start(): void {
    const o = this.options;
    const queued = TransferScheduler.enqueue(this.ticket);
    let signal: () => void = () => {};
    this.first = new Promise<void>((resolve) => { signal = () => resolve(); });
    const attempt = this.execute(signal);
    this.current = attempt;
    attempt.then(signal, signal);
    if (queued) this.state('queued');
    // 旧执行轮次的完成回调可能晚于恢复命令。只允许当前轮次结束这个任务。
    attempt.then((value: TransferProgress) => this.serial(async () => {
      if (this.current !== attempt) return;
      try {
        await TransferStore.queueRemove(o.directory, o.scope, o.taskId);
        this.end(undefined, value);
      } catch (error) {
        this.end(error as Error);
      }
    }), (error: Error) => this.serial(async () => {
      if (this.current === attempt) this.end(error);
    }));
  }

  private async execute(signal: () => void): Promise<TransferProgress> {
    try {
      await TransferScheduler.ready(this.ticket);
      this.state('running');
      const target = this.target;
      if (!target) throw new Error('FT_CLOSED');
      const o = this.options;
      const config: TransferOptions = {
        directory: o.directory, scope: o.scope, taskId: o.taskId, partBytes: o.partBytes,
        concurrency: o.concurrency, maxParts: 0, ticket: this.ticket
      };
      const report = (value: TransferProgress): void => {
        this.stored = true;
        signal();
        if (this.progress !== undefined) this.progress(value);
      };
      return await this.auth.send(target, this.fd, this.destination, config, report);
    } finally {
      TransferScheduler.finish(this.ticket);
    }
  }

  private async stop(cancel: boolean): Promise<void> {
    const o = this.options;
    const target = this.target;
    if (!target || this.closing) throw new Error('FT_CLOSED');
    const pending = this.current;
    const withdrawn = pending !== undefined && TransferScheduler.withdraw(this.ticket);
    if (this.stored || (pending && !withdrawn)) {
      const control = cancel ? TransferStore.cancel : TransferStore.pause;
      try {
        await control(o.directory, o.scope, o.taskId);
      } catch (error) {
        if (withdrawn) this.end(error as Error);
        if (withdrawn || !pending || (error as Error).message !== 'FT_NOT_FOUND') throw error as Error;
        // 已获准但还在计算指纹。等待第一个断点或调用结束后重试一次，不轮询数据库。
        await this.first;
        await control(o.directory, o.scope, o.taskId);
      }
      this.stored = true;
    }
    this.current = undefined;
    if (pending) await pending.catch(() => {});
    this.paused = true;
    if (!cancel) {
      await TransferStore.queuePause(o.directory, o.scope, o.taskId, true);
      this.state('paused');
      return;
    }
    try {
      if (this.stored) await this.auth.cleanup(target, o);
      await TransferStore.queueRemove(o.directory, o.scope, o.taskId);
    } catch (error) {
      this.end(error as Error);
      throw error as Error;
    }
    this.end(new Error('FT_CANCELED'));
  }

  private async restart(): Promise<void> {
    if (!this.target || this.closing) throw new Error('FT_CLOSED');
    if (!this.paused) return;
    const o = this.options;
    if (this.stored) await TransferStore.resume(o.directory, o.scope, o.taskId);
    await TransferStore.queuePause(o.directory, o.scope, o.taskId, false);
    this.start();
    this.paused = false;
  }

  private close(): Promise<void> {
    return this.serial(async () => {
      if (!this.target || this.closing) return;
      this.closing = true;
      const pending = this.current;
      if (pending && !TransferScheduler.withdraw(this.ticket)) return;
      this.current = undefined;
      if (pending) await pending.catch(() => {});
      this.end(new Error('FT_CLOSED'));
    }).then(() => this.result.then(() => {}, () => {}));
  }

  private end(error?: Error, value?: TransferProgress): void {
    this.current = undefined;
    this.target = undefined;
    this.progress = undefined;
    this.fd = -1;
    if (this.ticket) TransferScheduler.release(this.ticket);
    this.ticket = 0;
    if (value) this.state(value.completed ? 'completed' : 'partial');
    else if (error) this.state(failureState(error));
    this.onStateChange = undefined;
    if (value && this.resolve) this.resolve(value);
    else if (error && this.reject) this.reject(error);
  }
}

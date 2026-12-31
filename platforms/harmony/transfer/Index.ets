import certManager from '@ohos.security.certManager';
import systemDateTime from '@ohos.systemDateTime';
import native, { TransferSnapshot } from 'libftcore.so';
import s3, { S3Target, S3Result, SmallObjectProgress, TransferOptions, TransferProgress, TransferProgressEvent } from 'libfts3.so';
export { TransferSnapshot, S3Target, S3Result, SmallObjectProgress, TransferOptions, TransferProgress, TransferProgressEvent };

// 只使用系统信任的 CA 目录，调用方无法通过传输参数关闭证书校验。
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
    return observeSmall(() => s3.put(target, fd, systemCA()), onProgress);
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
    return observeSmall(() => s3.get(target, fd, expectedETag, systemCA()), onProgress);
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
   * @returns Promise 返回本次调用结束时的进度。已过期的凭证会导致 FT_EXPIRED，源文件变化会导致 FT_CHANGED。
   */
  static upload(target: S3Target, fd: number, options: TransferOptions,
    onProgress?: (progress: TransferProgress) => void): Promise<TransferProgress> {
    return s3.upload(target, fd, options, systemCA(), onProgress);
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
    return s3.verifyUpload(target, fd, options, systemCA());
  }

  /**
   * 分段下载并持久化已确认区间，完成后将文件发布到 options.directory 下。
   * @param target 目标对象及允许查询元数据和分段读取的临时凭证。
   * @param destination 尚不存在的单个文件名，最多 255 个 UTF-8 字节。不能含路径分隔符或控制字符，
   * 不能为单点、双点或以 .ft- 开头。续传时使用原文件名。
   * @param options 持久化任务标识、分片大小、并发数及本次调用的片数上限。
   * @param onProgress 可选回调。transferredBytes 含在途字节，confirmedBytes 只含已确认的分片。同步异常不改变传输结果，Promise 结束后不再调用。
   * @returns Promise 返回本次调用结束时的进度。对象版本变化时以 FT_CHANGED 拒绝，目标已存在时以
   * FT_CONFLICT 拒绝，参数不合法时以 FT_INVALID 拒绝。
   */
  static download(target: S3Target, destination: string, options: TransferOptions,
    onProgress?: (progress: TransferProgress) => void): Promise<TransferProgress> {
    return s3.download(target, destination, options, systemCA(), onProgress);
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
    return s3.cleanup(target, options, systemCA());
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

function copyOptions(options: TransferOptions): TransferOptions {
  return {
    directory: options.directory,
    scope: options.scope,
    taskId: options.taskId,
    partBytes: options.partBytes,
    concurrency: options.concurrency,
    maxParts: options.maxParts
  };
}

/**
 * 使用 new TransferClient() 创建客户端。每个实例最多执行两个任务，所有任务预留的 concurrency 之和不超过 2。
 * 同一目录、scope 和任务 ID 标识同一任务。重复提交或超出并发上限时以 FT_BUSY 拒绝，不排队。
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
   * @returns Promise 返回最后一次原生调用的进度。客户端已关闭或关闭后无法继续续签、重试时以 FT_CLOSED 拒绝。
   */
  async upload(target: S3Target, fd: number, options: TransferOptions,
    renew: () => Promise<S3Target>, onProgress?: (progress: TransferProgress) => void): Promise<TransferProgress> {
    if (onProgress !== undefined && typeof onProgress !== 'function') throw new Error('FT_INVALID');
    const report = this.observe('upload', onProgress);
    return this.transfer(target, options, renew, (current: S3Target, saved: TransferOptions) =>
      ResumableTransfer.upload(current, fd, saved, (progress: TransferProgress) => report(saved, progress)));
  }

  /**
   * 下载或继续下载对象，验证所有分段后在任务目录中发布文件。
   * @param target 目标对象和临时读取凭证。
   * @param destination 任务目录下尚不存在的单个文件名，续传时使用原文件名。
   * @param options 任务标识和调度参数。maxParts 必须为 0，否则以 FT_INVALID 拒绝。
   * @param renew 返回同一存储目标及新临时凭证的异步回调。回调内请勿等待此实例关闭。
   * @param onProgress 可选的单任务回调。包含在途进度，续签时不会重复通知相同起点。
   * @returns Promise 返回最后一次原生调用的进度。客户端已关闭或关闭后无法继续续签、重试时以 FT_CLOSED 拒绝。
   */
  async download(target: S3Target, destination: string, options: TransferOptions,
    renew: () => Promise<S3Target>, onProgress?: (progress: TransferProgress) => void): Promise<TransferProgress> {
    if (onProgress !== undefined && typeof onProgress !== 'function') throw new Error('FT_INVALID');
    const report = this.observe('download', onProgress);
    return this.transfer(target, options, renew, (current: S3Target, saved: TransferOptions) =>
      ResumableTransfer.download(current, destination, saved, (progress: TransferProgress) => report(saved, progress)));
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
    let slots = options.concurrency;
    if (options.maxParts !== 0 || (slots !== 1 && slots !== 2)) {
      throw new Error('FT_INVALID');
    }
    for (const task of this.active) {
      if (task.directory === options.directory && task.scope === options.scope && task.taskId === options.taskId) {
        throw new Error('FT_BUSY');
      }
      slots += task.concurrency;
    }
    if (slots > 2) {
      throw new Error('FT_BUSY');
    }
    this.active.push(options);
  }

  private async transfer(target: S3Target, options: TransferOptions, renew: () => Promise<S3Target>,
    send: (current: S3Target, saved: TransferOptions) => Promise<TransferProgress>): Promise<TransferProgress> {
    this.requireOpen();
    let original: S3Target;
    let saved: TransferOptions;
    try {
      original = copyTarget(target);
      saved = copyOptions(options);
    } catch {
      throw new Error('FT_INVALID');
    }
    if (typeof renew !== 'function') {
      throw new Error('FT_INVALID');
    }
    this.reserve(saved);
    try {
      try {
        return await send(original, saved);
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
      let next: S3Target;
      try {
        next = copyTarget(await renew());
      } catch {
        // 宿主异常和返回值的属性访问器可能携带凭证，不向调用方转发原始异常。
        throw new Error('FT_EXPIRED');
      }
      this.requireOpen();
      if (next.endpoint !== original.endpoint || next.region !== original.region ||
        next.bucket !== original.bucket || next.objectKey !== original.objectKey) {
        throw new Error('FT_CHANGED');
      }
      // 第二次过期直接返回给宿主，等待重试完成再释放名额。
      return await send(next, saved);
    } finally {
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

interface QueueEntry {
  options: TransferOptions;
  start: () => Promise<TransferProgress>;
  resolve: (value: TransferProgress) => void;
  reject: (error: Error) => void;
}

/**
 * 使用 new TransferQueue() 创建内存队列。每个队列独享一个 TransferClient，按入队顺序启动任务。
 * 按 concurrency 占用 1 或 2 个名额，总计最多 2 个。队首需要两个名额时，后续任务不能插队。
 * 每个任务以目录、scope 和任务 ID 去重。重复排队或重复运行时以 FT_BUSY 拒绝。
 * 等待中的任务不写入数据库，进程退出后由宿主重新提交。已经开始的任务使用原有持久化断点。
 * 进度回调包含平均速度和预计剩余时间，成功仍以 completed 为准。
 */
export class TransferQueue {
  private readonly client: TransferClient = new TransferClient();
  private readonly waiting: QueueEntry[] = [];
  private readonly active: TransferOptions[] = [];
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
   * @returns 上传结果。排队期间被移除时以 FT_CANCELED 拒绝，队列已关闭时以 FT_CLOSED 拒绝。
   */
  upload(target: S3Target, fd: number, options: TransferOptions,
    renew: () => Promise<S3Target>, onProgress?: (progress: TransferQueueProgress) => void): Promise<TransferProgress> {
    return this.enqueue(target, options, renew, onProgress, (saved: S3Target, config: TransferOptions) =>
      this.client.upload(saved, fd, config, renew, onProgress === undefined ? undefined : measureProgress(onProgress)));
  }

  /**
   * 排队下载，复用已有断点。仅成功发布后目标文件可用。
   * @param target 存储目标和临时凭证，入队时复制。
   * @param destination 任务目录中的目标文件名，续传时沿用原文件名。
   * @param options 分片传输参数，maxParts 必须为 0。
   * @param renew 提供同一目标新授权的回调，需设置超时，回调内请勿等待队列关闭。
   * @param onProgress 可选进度回调，抛出的同步异常不影响任务。
   * @returns 下载结果。排队期间被移除时以 FT_CANCELED 拒绝，队列已关闭时以 FT_CLOSED 拒绝。
   */
  download(target: S3Target, destination: string, options: TransferOptions,
    renew: () => Promise<S3Target>, onProgress?: (progress: TransferQueueProgress) => void): Promise<TransferProgress> {
    return this.enqueue(target, options, renew, onProgress, (saved: S3Target, config: TransferOptions) =>
      this.client.download(saved, destination, config, renew,
        onProgress === undefined ? undefined : measureProgress(onProgress)));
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
    const index = this.waiting.findIndex((entry: QueueEntry) =>
      entry.options.directory === directory && entry.options.scope === scope && entry.options.taskId === taskId);
    if (index < 0) return false;
    const removed = this.waiting.splice(index, 1)[0];
    removed.reject(new Error('FT_CANCELED'));
    this.dispatch();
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
      for (const entry of this.waiting) entry.reject(new Error('FT_CLOSED'));
      this.waiting.length = 0;
    }
    return this.closing;
  }

  private signalDrain(): void {
    if (this.drained !== undefined && this.active.length === 0 && this.scans === 0) {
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
    return this.active.some(same) || this.waiting.some((entry: QueueEntry) => same(entry.options));
  }

  private enqueue(target: S3Target, options: TransferOptions, renew: () => Promise<S3Target>,
    onProgress: ((progress: TransferQueueProgress) => void) | undefined,
    start: (saved: S3Target, config: TransferOptions) => Promise<TransferProgress>): Promise<TransferProgress> {
    const pending = new Promise<TransferProgress>((resolve, reject) => {
      this.requireOpen();
      let saved: S3Target;
      let config: TransferOptions;
      try {
        saved = copyTarget(target);
        config = copyOptions(options);
      } catch {
        throw new Error('FT_INVALID');
      }
      // 读取宿主属性时可能发生同步重入，入队前再次检查关闭状态。
      this.requireOpen();
      if (typeof renew !== 'function' || (onProgress !== undefined && typeof onProgress !== 'function') ||
        config.maxParts !== 0 || (config.concurrency !== 1 && config.concurrency !== 2)) {
        throw new Error('FT_INVALID');
      }
      if (this.contains(config.directory, config.scope, config.taskId)) throw new Error('FT_BUSY');
      const entry: QueueEntry = { options: config, start: () => start(saved, config), resolve, reject };
      this.waiting.push(entry);
      this.dispatch();
    });
    // 批量关闭或撤回时宿主可能仍在等待前一个任务。保留原 Promise 的拒绝语义，同时避免未处理的拒绝。
    pending.catch(() => {});
    return pending;
  }

  private dispatch(): void {
    while (this.closing === undefined && this.waiting.length > 0) {
      const next = this.waiting[0];
      let slots = next.options.concurrency;
      for (const running of this.active) slots += running.concurrency;
      if (slots > 2) return;
      this.waiting.shift();
      this.active.push(next.options);
      this.run(next);
    }
  }

  private async run(entry: QueueEntry): Promise<void> {
    try {
      entry.resolve(await entry.start());
    } catch (error) {
      entry.reject(error instanceof Error ? error : new Error('FT_INTERNAL'));
    } finally {
      this.active.splice(this.active.indexOf(entry.options), 1);
      this.dispatch();
      this.signalDrain();
    }
  }
}

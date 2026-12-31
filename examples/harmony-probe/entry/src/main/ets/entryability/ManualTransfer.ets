import { util } from '@kit.ArkTS';
import { fileIo } from '@kit.CoreFileKit';
import certManager from '@ohos.security.certManager';
import { ResumableTransfer, S3Target, TransferOptions, TransferProgress, TransferQueue,
  TransferQueueProgress, TransferStore } from 'aws-s3-file-transfer';
import s3probe from 'libs3probe.so';

const MIB = 1024 * 1024;
const PART = 5 * MIB;
const SCOPE = 'manual';
const COPY = 'download.bin';
const CONNECT = '请用 USB 连接 Mac，双击「启动传输验证.command」后重试。';
const PLAY_CONNECT = '未能连接 MinIO Play 或获得临时授权，请检查手机网络和系统时间后重试。';
const PLAY_CLEANUP = '清理未完成，文件可能仍然公开。请检查网络后点「重试清理」。';

/** 仅向页面发送显示信息。文件 URI、内容摘要、临时授权和下载路径都不进入页面状态或日志。 */
export interface ManualState {
  usePlay: boolean;
  cleanupPending: boolean;
  name: string;
  selected: boolean;
  uploaded: boolean;
  verified: boolean;
  busy: boolean;
  downloading: boolean;
  uncertain: boolean;
  total: number;
  sent: number;
  received: number;
  speed: number | null;
  remaining: number | null;
  status: string;
  error: string;
}

export function initialManualState(usePlay: boolean = true): ManualState {
  return {
    usePlay: usePlay, cleanupPending: false, name: '', selected: false, uploaded: false, verified: false,
    busy: false, downloading: false,
    uncertain: false, total: 0, sent: 0, received: 0, speed: null, remaining: null, status: '等待选择文件', error: ''
  };
}

// 示例文件只写进本轮私有目录，分块写入避免一次占用整个文件大小的内存。
async function sample(path: string): Promise<void> {
  const file = await fileIo.open(path, fileIo.OpenMode.CREATE | fileIo.OpenMode.WRITE_ONLY);
  try {
    const block = new Uint8Array(MIB);
    for (let index = 0; index < 13; ++index) {
      block.fill(index + 1);
      if (await fileIo.write(file.fd, block.buffer) !== MIB) throw new Error('FT_FILE_ERROR');
    }
  } finally {
    await fileIo.close(file);
  }
}

async function fingerprint(fd: number, length: number): Promise<string> {
  const result = await s3probe.probe(fd);
  if (!/^[0-9]+#[a-f0-9]{64}$/.test(result) || result.split('#')[0] !== length.toString()) {
    throw new Error('FT_FILE_ERROR');
  }
  return result;
}

// 测试服务的建桶、临时授权和清理与 HAR 传输使用同一系统 CA。无法验证证书时停止。
function systemCA(): string {
  if (canIUse('SystemCapability.Security.CertificateManager') &&
    typeof certManager.getCertificateStorePath === 'function') {
    const path = certManager.getCertificateStorePath({ certType: certManager.CertType.CA_CERT_SYSTEM });
    if (path.length > 0) return path;
  }
  throw new Error('MANUAL_CONNECT');
}

// 只展示 SDK 定义的错误码，绝不回显系统异常中可能含有的 URI、授权或服务端响应。
const KNOWN_CODES: string[] = ['FT_INVALID', 'FT_NOT_FOUND', 'FT_CONFLICT', 'FT_STORAGE_ERROR', 'FT_OUT_OF_MEMORY',
  'FT_INTERNAL', 'FT_TOO_LARGE', 'FT_S3_FAILED', 'FT_FILE_ERROR', 'FT_EXPIRED', 'FT_CHANGED', 'FT_UNCERTAIN',
  'FT_BUSY', 'FT_CLOSED', 'FT_CANCELED'];

function explain(code: string, usePlay: boolean): string {
  return (KNOWN_CODES.includes(code) ? code + ' · ' : '') + advice(code, usePlay);
}

function advice(code: string, usePlay: boolean): string {
  if (code === 'MANUAL_CONNECT') return usePlay ? PLAY_CONNECT : CONNECT;
  if (code === 'FT_CHANGED') return '文件或远端对象已改变，请清理并重新选择。';
  if (code === 'FT_UNCERTAIN') return '合并结果未知，请核实上传结果。核实会完整读取远端对象。';
  if (code === 'FT_NOT_FOUND') return '未找到远端文件，请清理后重新上传。';
  if (code === 'FT_STORAGE_ERROR') return '无法保存断点，请检查设备可用空间。';
  if (code === 'FT_FILE_ERROR') return '请检查文件访问权限与设备可用空间。';
  if (code === 'FT_S3_FAILED') return '请求未完成，请检查连接后重试，已确认的分片会保留。';
  if (code === 'FT_EXPIRED') return '临时授权已过期，请重试以重新获取。';
  if (code === 'MANUAL_MISMATCH') return '下载内容与原文件不一致，请清理后重新验证。';
  return usePlay ? '请检查手机网络、文件授权和可用空间后重试。' : '请检查 USB 连接、文件授权和可用空间后重试。';
}

/**
 * 一次手动验证对应一个随机对象和私有目录。只有显式 upload() 会开始传输。
 * 原诊断页保存的 URI 不参与本流程。进程内重试复用本轮断点，不持久化用户授权。
 */
export class ManualTransfer {
  private view: ManualState = initialManualState();
  private directory: string = '';
  private run: string = '';
  private source: string = '';
  private identity: string = '';
  private remote: boolean = false;
  private downloaded: boolean = false;
  private disposed: boolean = false;
  private filesDir: string;
  private listener: (state: ManualState) => void;

  constructor(filesDir: string, listener: (state: ManualState) => void) {
    this.filesDir = filesDir;
    this.listener = listener;
  }

  /** 只允许在选取文件前切换。重置保留上次明确选择的服务，不在失败后自动换端点。 */
  setPublic(enabled: boolean): void {
    if (this.disposed || this.view.busy || this.view.selected || this.view.usePlay === enabled) return;
    this.view = initialManualState(enabled);
    this.emit();
  }

  // 首次上传经明确点击后才申请创建随机桶。续签、下载和清理都不能隐式建桶。
  private async grant(firstUpload: boolean = false): Promise<S3Target> {
    const play = this.view.usePlay;
    const create = firstUpload && !this.remote;
    try {
      const auth = play ? await s3probe.playGrant(this.run, create, systemCA()) : await s3probe.manualGrant();
      const expiration = Math.floor(Date.parse(auth.expiration) / 1000);
      if (!(expiration > Date.now() / 1000)) throw new Error('FT_EXPIRED');
      // 只在本轮建桶得到肯定答复后授予清理权。建桶冲突或授权失败均不得删除同名桶。
      if (create) this.remote = true;
      return {
        endpoint: play ? 'https://play.min.io' : 'http://127.0.0.1:19640', region: 'us-east-1',
        bucket: play ? 'ft-' + this.run : 'ft-harmony-test', objectKey: this.run + '/data',
        accessKeyId: auth.accessKeyId, secretAccessKey: auth.secretAccessKey,
        sessionToken: auth.sessionToken, expirationUnixSeconds: expiration
      };
    } catch {
      throw new Error('MANUAL_CONNECT');
    }
  }

  private emit(): void {
    if (this.disposed) return;
    // 每次派发独立快照，避免 UI 观察器修改控制器的任务状态。
    const s = this.view;
    this.listener({
      usePlay: s.usePlay, cleanupPending: s.cleanupPending, name: s.name, selected: s.selected,
      uploaded: s.uploaded, verified: s.verified, busy: s.busy,
      downloading: s.downloading, uncertain: s.uncertain, total: s.total, sent: s.sent, received: s.received,
      speed: s.speed, remaining: s.remaining, status: s.status, error: s.error
    });
  }

  private start(status: string): void {
    this.view.busy = true;
    this.view.error = '';
    this.view.status = status;
    this.emit();
  }

  private finish(): void {
    this.view.busy = false;
    if (this.disposed) {
      this.cleanup();
    } else {
      this.emit();
    }
  }

  /** 系统选择器只将本次授权的只读 URI 传入此处。选择过程不请求网络。 */
  async select(uri: string): Promise<void> {
    if (uri.length > 0) await this.prepare(uri);
  }

  async generate(): Promise<void> {
    await this.prepare('');
  }

  private async prepare(uri: string): Promise<void> {
    if (this.disposed || this.view.busy || this.view.selected) return;
    this.start(uri.length > 0 ? '正在检查文件' : '正在生成示例');
    try {
      this.run = util.generateRandomUUID(true).replace(/-/g, '').toLowerCase();
      if (!/^[a-f0-9]{32}$/.test(this.run)) throw new Error('MANUAL_ID');
      const dir = this.filesDir + '/manual-' + this.run;
      await fileIo.mkdir(dir);
      this.directory = dir;
      this.source = uri.length > 0 ? uri : dir + '/sample.bin';
      if (!uri.length) await sample(this.source);
      const file = await fileIo.open(this.source, fileIo.OpenMode.READ_ONLY);
      try {
        const stat = await fileIo.stat(file.fd);
        if (!stat.isFile() || stat.size <= 0) throw new Error('MANUAL_EMPTY');
        if (stat.size > 10000 * PART) throw new Error('FT_TOO_LARGE');
        this.identity = await fingerprint(file.fd, stat.size);
        this.view.name = uri.length > 0 ? file.name : '示例文件.bin';
        this.view.total = stat.size;
      } finally {
        await fileIo.close(file);
      }
      this.view.selected = true;
      this.view.status = '准备上传';
    } catch (error) {
      this.view.status = '文件准备失败';
      this.view.error = (error as Error).message === 'FT_TOO_LARGE' ? '文件超过 10,000 个 5 MiB 分片。' :
        '请选择非空、可随机读取的本地文件，并检查存储空间。';
      await this.cleanup();
    } finally {
      this.finish();
    }
  }

  private options(up: boolean): TransferOptions {
    // 公网下载缩短单次 Range 请求，按文件总长度向上取整，分段数不超过 10,000。
    const part = !up && this.view.usePlay ? Math.max(256 * 1024, Math.ceil(this.view.total / 10000)) : PART;
    return { directory: this.directory, scope: SCOPE, taskId: this.run + (up ? '-up' : '-down'),
      partBytes: part, concurrency: 2, maxParts: 0 };
  }

  private progress(up: boolean, p: TransferQueueProgress): void {
    if (this.disposed) return;
    const bytes = Number(p.transferredBytes);
    if (up) this.view.sent = bytes;
    else this.view.received = bytes;
    this.view.speed = p.bytesPerSecond;
    this.view.remaining = p.remainingSeconds;
    // 实时字节可能已达总量。等最后一片确认后，再显示合并或发布状态。
    if (p.confirmedBytes === p.totalBytes) {
      this.view.status = up ? '正在确认上传结果' : '正在保存下载文件';
    } else {
      this.view.status = up ? '上传中' : '下载中';
    }
    this.emit();
  }

  async upload(): Promise<void> {
    if (!this.view.selected || this.view.uploaded || this.view.busy || this.view.cleanupPending || this.disposed) return;
    this.start('正在核对原文件');
    const queue = new TransferQueue();
    try {
      const file = await fileIo.open(this.source, fileIo.OpenMode.READ_ONLY);
      try {
        if (await fingerprint(file.fd, this.view.total) !== this.identity) throw new Error('FT_CHANGED');
        if (this.disposed) return;
        this.start(this.view.usePlay ? '正在连接 MinIO Play' : '正在连接 Mac');
        const target = await this.grant(true);
        if (this.disposed) return;
        const options = this.options(true);
        let result: TransferProgress;
        if (this.view.uncertain) {
          // 合并结果未知时只读核验用户选中的同一文件，不重放合并。
          this.start('正在核实远端内容');
          result = await ResumableTransfer.verifyUpload(target, file.fd, options);
        } else {
          this.start('正在准备分片');
          result = await queue.upload(target, file.fd, options, () => this.grant(),
            (p: TransferQueueProgress): void => { this.progress(true, p); });
        }
        if (!result.completed || Number(result.confirmedBytes) !== this.view.total) throw new Error('FT_CHANGED');
        this.view.uncertain = false;
        this.view.sent = this.view.total;
        this.view.uploaded = true;
        this.view.status = '上传成功';
      } finally {
        // 原始描述符必须在整个排队和传输过程中保持打开。
        await fileIo.close(file);
      }
    } catch (error) {
      const code = (error as Error).message;
      if (code === 'FT_UNCERTAIN') this.view.uncertain = true;
      this.view.status = this.view.uncertain ? '上传待核实' : '上传失败';
      this.view.error = explain(code, this.view.usePlay);
    } finally {
      await queue.close();
      this.finish();
    }
  }

  async download(): Promise<void> {
    if (!this.view.uploaded || this.view.verified || this.view.busy || this.view.cleanupPending || this.disposed) return;
    this.view.downloading = true;
    this.view.speed = null;
    this.view.remaining = null;
    this.start(this.view.usePlay ? '正在连接 MinIO Play' : '正在连接 Mac');
    const queue = new TransferQueue();
    try {
      if (!this.downloaded) {
        const target = await this.grant();
        if (this.disposed) return;
        this.start('正在准备下载');
        const result = await queue.download(target, COPY, this.options(false), () => this.grant(),
          (p: TransferQueueProgress): void => { this.progress(false, p); });
        if (!result.completed || Number(result.confirmedBytes) !== this.view.total) throw new Error('FT_CHANGED');
        this.downloaded = true;
        this.view.received = this.view.total;
      }
      this.start('正在校验 SHA-256');
      const file = await fileIo.open(this.directory + '/' + COPY, fileIo.OpenMode.READ_ONLY);
      try {
        if (await fingerprint(file.fd, this.view.total) !== this.identity) throw new Error('MANUAL_MISMATCH');
      } finally {
        await fileIo.close(file);
      }
      for (const id of [this.options(true).taskId, this.options(false).taskId]) {
        await TransferStore.acknowledge(this.directory, SCOPE, id);
      }
      this.start('校验通过，正在清理');
      this.view.verified = true;
      const ok = await this.cleanup();
      this.view.status = 'SHA-256 校验通过';
      if (!ok) {
        this.view.cleanupPending = this.view.usePlay;
        this.view.error = this.view.usePlay ? PLAY_CLEANUP : '清理未完成，请检查 USB 连接后点「清理并重置」。';
      }
    } catch (error) {
      this.view.status = this.downloaded ? '校验失败' : '下载失败';
      this.view.error = explain((error as Error).message, this.view.usePlay);
    } finally {
      await queue.close();
      this.finish();
    }
  }

  // 只清理本轮创建的随机目录和对象。原文件永远不是清理目标。
  private async cleanup(): Promise<boolean> {
    this.source = '';
    this.identity = '';
    let clean = true;
    if (this.remote) {
      if (!this.view.uploaded && !this.view.uncertain && this.directory.length > 0) {
        try {
          const up = this.options(true);
          const ids = await TransferStore.unfinished(this.directory, SCOPE);
          if (ids.includes(up.taskId)) {
            await TransferStore.cancel(this.directory, SCOPE, up.taskId);
            await ResumableTransfer.cleanup(await this.grant(), up);
          }
        } catch {
          // 未能中止上传时保留本轮任务库以便重试，避免丢失 uploadId。
          if (this.view.usePlay) return false;
          clean = false;
        }
      }
      try {
        const result = this.view.usePlay ? await s3probe.playDelete(this.run, systemCA()) :
          await s3probe.manualDelete(this.run);
        this.remote = result !== 'OK';
      } catch {
        this.remote = true;
      }
    }
    if (this.directory.length > 0) {
      try {
        await fileIo.rmdir(this.directory);
        this.directory = '';
      } catch {
        clean = false;
      }
    }
    return clean && !this.remote;
  }

  async reset(): Promise<void> {
    if (this.disposed || this.view.busy) return;
    this.start('正在清理');
    const ok = await this.cleanup();
    if (!ok && this.view.usePlay && this.view.selected) {
      // 删除确认前锁定对象、服务和随机标识。重试只会继续清理，不能再次上传。
      this.view.cleanupPending = true;
      this.view.status = '等待清理';
      this.view.error = PLAY_CLEANUP;
      this.finish();
      return;
    }
    this.view = initialManualState(this.view.usePlay);
    this.downloaded = false;
    this.remote = false;
    this.run = '';
    if (!ok) this.view.error = this.view.usePlay ? '部分清理未完成，测试数据可能仍公开保留在 MinIO Play。' :
      '部分清理未完成，请结束 Mac 临时服务并检查应用存储。';
    this.finish();
  }

  /** 页面销毁后不再发送 UI 回调。在途操作退出后才清理，防止提前关闭文件或删除断点。 */
  dispose(): void {
    if (this.disposed) return;
    this.disposed = true;
    if (!this.view.busy) this.cleanup();
  }
}

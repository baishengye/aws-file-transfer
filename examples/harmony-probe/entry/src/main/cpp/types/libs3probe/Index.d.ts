// 返回“字节数#sha256”或诊断码。调用期间保持 fd 有效，禁止记录摘要。
export const probe: (fd: number) => Promise<string>;
export const storage: (filesDir: string, resume: boolean) => Promise<string>;
export const health: (systemCAPath: string) => Promise<string>;
export const verify: (filesDir: string, run: string, stage: string) => Promise<string>;

// 授权仅在内存中使用。手动传输不创建合成的源文件或下载文件。
interface ManualGrant {
  accessKeyId: string;
  secretAccessKey: string;
  sessionToken: string;
  expiration: string;
}

// 两个文件描述符交给 ArkTS 后由调用方关闭。
interface SmallFixture extends ManualGrant {
  source: number;
  destination: number;
}

export const manualGrant: () => Promise<ManualGrant>;
// 仅清除本轮随机对象，服务端确认删除后返回 OK。
export const manualDelete: (run: string) => Promise<string>;
// 仅用户点击后才向 MinIO Play 申请授权。首次上传为随机轮次建桶，续签复用同一桶。
export const playGrant: (run: string, createBucket: boolean, caPath: string) => Promise<ManualGrant>;
export const playDelete: (run: string, caPath: string) => Promise<string>;
export const prepareSmall: (filesDir: string, run: string) => Promise<SmallFixture>;
// 使用同一轮次标识跨进程重建相同的 13 MiB 合成内容，仅用于 HAR 分片验证。
export const prepareMultipart: (filesDir: string, run: string) => Promise<SmallFixture>;

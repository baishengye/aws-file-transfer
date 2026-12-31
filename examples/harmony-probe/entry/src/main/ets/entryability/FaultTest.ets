import { fileIo } from '@kit.CoreFileKit';
import { ResumableTransfer, S3Target, TransferClient, TransferOptions, TransferProgress, TransferProgressEvent, TransferState,
  TransferStore } from 'aws-s3-file-transfer';
import s3probe from 'libs3probe.so';
import { compareFiles, inFlightUpdate } from './MultipartTest';

const TOTAL = 13 * 1024 * 1024;
const CODES: string[] = ['FT_BUSY', 'FT_CLOSED', 'FT_INVALID', 'FT_S3_FAILED', 'FT_CHANGED',
  'FT_EXPIRED', 'FT_CONFLICT', 'FT_FILE_ERROR', 'FT_STORAGE_ERROR', 'FT_NOT_FOUND'];

// 只使用本机隔离实例签发的一次性凭证。19641 只用于模拟异常响应，不能代表真实服务端授权策略。
async function grant(filesDir: string, run: string, route: string): Promise<S3Target> {
  const fixture = await s3probe.prepareSmall(filesDir, run);
  try {
    return {
      endpoint: 'http://127.0.0.1:19641',
      region: 'us-east-1',
      bucket: 'ft-harmony-test',
      objectKey: run + '/' + route,
      accessKeyId: fixture.accessKeyId,
      secretAccessKey: fixture.secretAccessKey,
      sessionToken: fixture.sessionToken,
      expirationUnixSeconds: Math.floor(Date.parse(fixture.expiration) / 1000)
    };
  } finally {
    try {
      fileIo.closeSync(fixture.source);
    } finally {
      fileIo.closeSync(fixture.destination);
    }
  }
}

function options(directory: string, run: string, route: string, slots: number): TransferOptions {
  return { directory, scope: 'a', taskId: run + '-' + route, partBytes: 5 * 1024 * 1024,
    concurrency: slots, maxParts: 0 };
}

async function rejected(operation: Promise<TransferProgress>): Promise<string> {
  try {
    await operation;
    return '';
  } catch (error) {
    const code = (error as Error).message;
    return CODES.includes(code) ? code : 'unknown';
  }
}

async function uncommitted(plan: TransferOptions, name: string): Promise<boolean> {
  const row = await TransferStore.get(plan.directory, plan.scope, plan.taskId);
  return row.confirmedBytes === '0' && row.phase === 'active' && !row.pendingAck &&
    !fileIo.listFileSync(plan.directory).includes(name);
}

async function runFaults(client: TransferClient, source: number, filesDir: string, run: string): Promise<string> {
  const directory = filesDir + '/verify-' + run + '.part.mp';
  let refreshes = 0;
  const expired = await grant(filesDir, run, 'expired');
  const renew = async (): Promise<S3Target> => {
    ++refreshes;
    // 本地服务短时间内签出的两份授权可能有相同的会话令牌。仅在诊断夹具中跨秒签发，
    // 仍只调用一次凭证提供者，且在内存中核对令牌确实已更换。
    await new Promise<void>((resolve) => {
      setTimeout(() => resolve(), 1100);
    });
    const fresh = await grant(filesDir, run, 'expired');
    if (fresh.sessionToken === expired.sessionToken) throw new Error('FT_EXPIRED');
    return fresh;
  };
  // 异常 HTTP 200 与普通拒绝均不能提交回执或触发续签。故障后取消任务并检验清理路径。
  for (const route of ['ignored', 'denied']) {
    const target = await grant(filesDir, run, route);
    const plan = options(directory, run, route, 1);
    const name = route + '.bin';
    const code = await rejected(client.download(target, name, plan, renew));
    if (code !== 'FT_S3_FAILED' || refreshes !== 0 || !(await uncommitted(plan, name))) {
      return 'FAIL step=fault_' + route + '_' + code;
    }
    await TransferStore.cancel(directory, plan.scope, plan.taskId);
    await ResumableTransfer.cleanup(target, plan);
  }

  // 两个并发的 Range 请求共用已失效的授权。旧请求都退出后，宿主仅收到一次续签请求。
  const paired = options(directory, run, 'expired', 2);
  const notifications: TransferProgressEvent[] = [];
  const direct: TransferProgress[] = [];
  const unsubscribe = client.subscribe((event: TransferProgressEvent): void => {
    notifications.push(event);
  });
  const states: string[] = [];
  const active = client.download(expired, 'renewed.bin', paired, renew,
    (value: TransferProgress): void => { direct.push(value); },
    (state: TransferState): void => { states.push(state); });
  // 客户端可并发处理不同任务。重复提交同一任务才会触发 FT_BUSY，换目标文件也不能绕开。
  const competing = await rejected(client.download(expired, 'duplicate.bin', paired, renew));
  const conflict = await rejected(client.download(expired, 'renewed.bin', options(directory, run, 'extra', 1), renew));
  if (conflict !== 'FT_CONFLICT') return 'FAIL step=fault_conflict';
  const renewed = await active;
  if (states.join(',') !== 'running,retrying,running,completed') return 'FAIL step=fault_states';
  // 记录实际通知数，包含分片内的进度，退订后两条通道都不能再收到通知。
  const delivered = notifications.length;
  unsubscribe();
  unsubscribe();
  // 两个请求都遇到过期时，重新打开任务不应重复通知相同的起点。
  const expected: string[] = ['0', '5242880', '10485760', '13631488', '13631488'];
  if (notifications.length !== direct.length) return 'FAIL step=fault_events error=' + notifications.length;
  let confirmed = 0;
  for (let i = 0; i < notifications.length; ++i) {
    const event = notifications[i];
    const progress = event.progress;
    if (event.scope !== paired.scope || event.taskId !== paired.taskId || event.direction !== 'download' ||
      progress.confirmedBytes !== direct[i].confirmedBytes || progress.transferredBytes !== direct[i].transferredBytes ||
      progress.completed !== direct[i].completed) return 'FAIL step=fault_event_order';
    // 实时进度也要送达两种订阅，只按起点、整片确认和最终完成检查固定序列。
    if (i > 0 && inFlightUpdate(direct[i - 1], direct[i])) continue;
    if (progress.confirmedBytes !== expected[confirmed] ||
      progress.completed !== (confirmed === expected.length - 1)) return 'FAIL step=fault_event_order';
    ++confirmed;
  }
  if (confirmed !== expected.length) return 'FAIL step=fault_events error=' + confirmed;
  if (competing !== 'FT_BUSY' || refreshes !== 1 || !renewed.completed || renewed.transferredParts !== 3 ||
    (await compareFiles(source, directory, 'renewed.bin')) !== TOTAL) return 'FAIL step=fault_renew';
  await TransferStore.acknowledge(directory, paired.scope, paired.taskId);

  // 首次响应仅收到 64 KiB，宿主只提交一次。SDK 必须自行恢复，服务端再核对实际请求数。
  const drop = await grant(filesDir, run, 'drop');
  const plan = options(directory, run, 'drop', 1);
  const activeDownload = client.download(drop, 'recovered.bin', plan, renew);
  const draining = client.close();
  const recovered = await activeDownload;
  await draining;
  await client.close();
  const closed = await rejected(client.download(drop, 'recovered.bin', plan, renew));
  if (closed !== 'FT_CLOSED' || refreshes !== 1 || !recovered.completed || recovered.transferredParts !== 3) {
    return 'FAIL step=fault_close';
  }
  const verified = await compareFiles(source, directory, 'recovered.bin');
  if (verified !== TOTAL) return 'FAIL step=fault_digest';
  await TransferStore.acknowledge(directory, plan.scope, plan.taskId);
  if ((await TransferStore.pending(directory, plan.scope)).length) return 'FAIL step=fault_ack';

  if (notifications.length !== delivered || direct.length !== delivered) return 'FAIL step=fault_late';
  // 运行器另外对照服务端六项请求计数，缺少任一种故障都不计为通过。
  return 'PASS ignored=1 expired=2 denied=1 drop=1 recovered=' + recovered.transferredParts +
    ' renewed=' + renewed.transferredParts + ' refreshes=' + refreshes +
    ' verified=' + verified + ' busy=1 closed=1 sts=1 progress=1 unsubscribed=1';
}

export async function faultTest(filesDir: string, run: string): Promise<string> {
  const client = new TransferClient();
  const data = await s3probe.prepareMultipart(filesDir, run);
  try {
    return await runFaults(client, data.source, filesDir, run);
  } catch (error) {
    const code = (error as Error).message;
    return 'FAIL step=fault_client' + (CODES.includes(code) ? '_' + code : '');
  } finally {
    await client.close();
    try {
      fileIo.closeSync(data.source);
    } finally {
      fileIo.closeSync(data.destination);
    }
  }
}

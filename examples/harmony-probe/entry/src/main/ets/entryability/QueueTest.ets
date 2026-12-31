import { fileIo } from '@kit.CoreFileKit';
import { S3Target, TransferOptions, TransferProgress, TransferQueue,
  TransferQueueProgress, TransferState, TransferStore, TransferManager, TransferScheduler } from 'aws-s3-file-transfer';
import { compareFiles, multipartTest } from './MultipartTest';
import s3probe from 'libs3probe.so';

const PART = 5242880;
const SIZE = 13631488;
const SCOPE = 'a';

function plan(directory: string, id: string, concurrency: number = 2): TransferOptions {
  return { directory, scope: SCOPE, taskId: id, partBytes: PART, concurrency: concurrency, maxParts: 0 };
}

async function canceled(task: Promise<TransferProgress>): Promise<boolean> {
  try {
    await task;
    return false;
  } catch (error) {
    return (error as Error).message === 'FT_CANCELED';
  }
}

// 只校验有可用采样区间的估算。首帧的已确认量可能来自上次进程，不能据此推算速度。
function checkMeter(samples: TransferQueueProgress[], start: number): boolean {
  if (samples.length < 3 || samples[0].confirmedBytes !== start.toString() ||
    samples[0].bytesPerSecond !== null || samples[0].remainingSeconds !== null) return false;
  const last = samples[samples.length - 1];
  if (!last.completed || last.confirmedBytes !== SIZE.toString() || last.transferredBytes !== last.confirmedBytes ||
    last.remainingSeconds !== 0) return false;
  return samples.some((p: TransferQueueProgress): boolean => Number(p.transferredBytes) > start &&
    Number(p.transferredBytes) < SIZE && p.bytesPerSecond !== null && p.bytesPerSecond > 0 &&
    p.remainingSeconds !== null && p.remainingSeconds > 0);
}

// 用真实 SDK 申请名额和接收就绪通知，不创建网络请求。验证 8 个文件、每个 4 片和独立方向上限。
async function checkLimits(directory: string, run: string): Promise<boolean> {
  const jobs: number[] = [];
  const add = (upload: boolean): number => {
    const id = run + '-budget-' + jobs.length;
    const options = plan(directory, id, 4);
    const ticket = upload
      ? TransferScheduler.claimUpload(options, 'https://storage.invalid', 'queue-test', id)
      : TransferScheduler.claimDownload(options, id + '.bin');
    jobs.push(ticket);
    TransferScheduler.enqueue(ticket);
    return ticket;
  };
  const drain = (): void => {
    for (let i = jobs.length - 1; i >= 0; --i) TransferScheduler.release(jobs[i]);
    jobs.length = 0;
  };
  try {
    TransferScheduler.configure(8, 4, 32);
    for (let i = 0; i < 9; ++i) add(i % 2 === 0);
    const maximum = TransferScheduler.stats();
    if (maximum.running !== 8 || maximum.waiting !== 1 || maximum.reservedRequests !== 32) return false;
    TransferScheduler.finish(jobs[0]);
    await TransferScheduler.ready(jobs[8]);
    drain();

    TransferScheduler.configure(8, 4, 32, 1, 2);
    const first = add(true);
    const second = add(true);
    add(false);
    add(false);
    const last = add(false);
    const split = TransferScheduler.stats();
    if (split.running !== 3 || split.waiting !== 2 || split.reservedRequests !== 12) return false;
    if (!TransferScheduler.withdraw(last)) return false;
    TransferScheduler.finish(first);
    await TransferScheduler.ready(second);
    drain();

    TransferScheduler.configure();
    add(true);
    add(false);
    const defaults = TransferScheduler.stats();
    return defaults.running === 1 && defaults.waiting === 1 && defaults.reservedRequests === 2;
  } finally {
    drain();
    TransferScheduler.configure();
  }
}

// 独占唯一名额，不靠网络速度或延时制造等待。测试对象与凭证均为占位值，不应发起 HTTP 请求。
// qseed 留下一个等待和一个暂停任务，由运行器强停应用。qrun 重新打开日志并显式恢复、取消。
async function verifyWaiting(directory: string, run: string, restore: boolean): Promise<boolean> {
  const target: S3Target = {
    endpoint: 'https://storage.invalid', region: 'us-east-1', bucket: 'queue-test', objectKey: run + '/waiting',
    accessKeyId: 'dummy', secretAccessKey: 'dummy', sessionToken: 'dummy', expirationUnixSeconds: 1
  };
  const a = plan(directory, run + '-waiting');
  const b = plan(directory, run + '-paused');
  if (TransferScheduler.stats().running !== 0 || TransferScheduler.stats().waiting !== 0) return false;
  const rows = await TransferManager.list(directory, SCOPE);
  if (restore) {
    if (rows.length !== 2 || rows[0].taskId !== a.taskId || rows[0].paused ||
      rows[1].taskId !== b.taskId || !rows[1].paused || rows[1].direction !== 'download') return false;
  } else if (rows.length !== 0) return false;
  TransferScheduler.configure(1, 1, 1);
  const blocker = TransferScheduler.claimDownload(plan(directory, run + '-block'), 'block.bin');
  TransferScheduler.enqueue(blocker);
  await TransferScheduler.ready(blocker);
  const waitingEvents: string[] = [];
  const pausedEvents: string[] = [];
  const waiting = TransferManager.download(target, 'waiting.bin', a, undefined, restore,
    (s: TransferState): void => { waitingEvents.push(s); });
  await waiting.ready;
  const paused = TransferManager.download(target, 'paused.bin', b, undefined, restore,
    (s: TransferState): void => { pausedEvents.push(s); });
  await paused.ready;
  if (!restore) await paused.pause();
  if (waitingEvents.join(',') !== 'queued' ||
    pausedEvents.join(',') !== (restore ? 'paused' : 'queued,paused')) return false;
  const stats = TransferScheduler.stats();
  if (stats.running !== 1 || stats.reservedRequests !== 1 || stats.waiting !== 1) return false;
  // 暂停归还并发名额，但不允许另一个任务接管同一个写入目标。
  const collision = TransferManager.download(target, 'paused.bin', plan(directory, run + '-collision'));
  try {
    await collision.ready;
    return false;
  } catch (error) {
    if ((error as Error).message !== 'FT_CONFLICT') return false;
  }
  if (!restore) return true;
  await paused.resume();
  if (TransferScheduler.stats().waiting !== 2) return false;
  await waiting.cancel();
  await paused.cancel();
  if (!await canceled(waiting.result) || !await canceled(paused.result)) return false;
  if (waitingEvents.join(',') !== 'queued,canceled' ||
    pausedEvents.join(',') !== 'paused,queued,canceled') return false;
  TransferScheduler.release(blocker);
  TransferScheduler.configure(2, 2, 2);
  return (await TransferManager.list(directory, SCOPE)).length === 0 &&
    TransferScheduler.stats().reservedRequests === 0 &&
    !fileIo.listFileSync(directory).some((name: string) => name === 'waiting.bin' || name === 'paused.bin');
}

async function exercise(queue: TransferQueue, filesDir: string, run: string, directory: string): Promise<string> {
  const up = plan(directory, run + '-up');
  const down = plan(directory, run + '-down');
  const skip = plan(directory, run + '-skip');
  const jobs = await queue.recoverable(directory, SCOPE);
  if (jobs.length !== 1 || jobs[0].taskId !== up.taskId || jobs[0].confirmedBytes !== PART.toString() ||
    jobs[0].intent !== 'run' || (await queue.recoverable(directory, 'other')).length > 0) {
    return 'FAIL step=queue_reopen';
  }
  // 新进程从临时测试服务重新取授权，重开同一内容。原描述符保持到所有进行中的任务退出。
  const fixture = await s3probe.prepareMultipart(filesDir, run);
  try {
    const target: S3Target = {
      endpoint: 'http://127.0.0.1:19640', region: 'us-east-1', bucket: 'ft-harmony-test', objectKey: run + '/data',
      accessKeyId: fixture.accessKeyId, secretAccessKey: fixture.secretAccessKey, sessionToken: fixture.sessionToken,
      expirationUnixSeconds: Math.floor(Date.parse(fixture.expiration) / 1000)
    };
    const renew = async (): Promise<S3Target> => { throw new Error('FT_EXPIRED'); };
    const uploads: TransferQueueProgress[] = [];
    const downloads: TransferQueueProgress[] = [];
    const upStates: string[] = [];
    const downStates: string[] = [];
    const skipStates: string[] = [];
    let overlapped = false;
    // 续传只剩两片，在快速本地服务上两片同时发完可能没有中间速度样本。
    // 保留每个任务请求的并发 2，限制总名额为 1。验证原生限额生效，并确保有非末片的进度可核验。
    TransferScheduler.configure(2, 2, 1);
    const sending = queue.upload(target, fixture.source, up, renew,
      (p: TransferQueueProgress): void => {
        if (upStates.join(',') !== 'running') overlapped = true;
        uploads.push(p);
      }, (s: TransferState): void => { upStates.push(s); });
    const receiving = queue.download(target, 'download.bin', down, renew, (p: TransferQueueProgress): void => {
      if (uploads.length === 0 || !uploads[uploads.length - 1].completed) overlapped = true;
      if (downStates.join(',') !== 'queued,running') overlapped = true;
      downloads.push(p);
    }, (s: TransferState): void => { downStates.push(s); });
    const removed = canceled(queue.download(target, 'cancel.bin', skip, renew, undefined,
      (s: TransferState): void => { skipStates.push(s); }));
    const work = Promise.all([sending, receiving]);
    const state = TransferScheduler.stats();
    const stopped = queue.cancelQueued(directory, SCOPE, skip.taskId);
    const results = await work;
    if (!await stopped || !await removed || fileIo.listFileSync(directory).includes('cancel.bin')) {
      return 'FAIL step=queue_cancel';
    }
    // 每个文件独立校验。获得名额才允许进度，等待中撤回的文件不能触发 running。
    if (upStates.join(',') !== 'running,completed' || downStates.join(',') !== 'queued,running,completed' ||
      skipStates.join(',') !== 'queued,canceled') return 'FAIL step=queue_states';
    if (state.running !== 1 || state.waiting !== 2 || state.reservedRequests !== 1) return 'FAIL step=queue_slots';
    if (overlapped || !results[0].completed || results[0].reusedParts !== 1 || results[0].transferredParts !== 2 ||
      !results[1].completed || results[1].transferredParts !== 3) return 'FAIL step=queue_order';
    if (!checkMeter(uploads, PART)) return 'FAIL step=queue_meter_up';
    if (!checkMeter(downloads, 0)) return 'FAIL step=queue_meter_down';
    const bytes = await compareFiles(fixture.source, directory);
    if (bytes !== SIZE || (await queue.recoverable(directory, SCOPE)).length !== 0) return 'FAIL step=queue_compare';
    const ids = await TransferStore.pending(directory, SCOPE);
    if (ids.length !== 2 || !ids.includes(up.taskId) || !ids.includes(down.taskId)) return 'FAIL step=queue_results';
    for (const id of ids) await TransferStore.acknowledge(directory, SCOPE, id);
    if ((await TransferStore.pending(directory, SCOPE)).length !== 0) return 'FAIL step=queue_ack';
    return 'PASS queued=2 canceled=1 reused=1 meters=2 verified=' + bytes + ' ack=2';
  } finally {
    await queue.close();
    try {
      fileIo.closeSync(fixture.source);
    } finally {
      fileIo.closeSync(fixture.destination);
    }
  }
}

export async function queueTest(filesDir: string, run: string, phase: string): Promise<string> {
  const directory = filesDir + '/verify-' + run + '.part.mp';
  const queue = new TransferQueue();
  try {
    if (phase === 'qseed') {
      const result = await multipartTest(filesDir, run, 'mpup1');
      if (!result.startsWith('PASS ')) return result;
      if ((await queue.recoverable(directory, SCOPE)).length !== 0) return 'FAIL step=queue_paused';
      // 仅恢复执行意图，等待运行器强停。下一进程应能找回同一任务及首片回执。
      await TransferStore.resume(directory, SCOPE, run + '-up');
      if (!await verifyWaiting(directory, run, false)) return 'FAIL step=queue_seed';
      return 'PASS paused=1 resumed=1 bytes=5242880';
    }
    if (!await checkLimits(directory, run)) return 'FAIL step=queue_limits';
    if (!await verifyWaiting(directory, run, true)) return 'FAIL step=queue_restore';
    return await exercise(queue, filesDir, run, directory);
  } catch {
    return 'FAIL step=queue_operation';
  } finally {
    await queue.close();
  }
}

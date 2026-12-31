import { fileIo } from '@kit.CoreFileKit';
import { S3Target, TransferOptions, TransferProgress, TransferQueue,
  TransferQueueProgress, TransferStore } from 'aws-s3-file-transfer';
import { compareFiles, multipartTest } from './MultipartTest';
import s3probe from 'libs3probe.so';

const PART = 5242880;
const SIZE = 13631488;
const SCOPE = 'a';

function plan(directory: string, id: string): TransferOptions {
  return { directory, scope: SCOPE, taskId: id, partBytes: PART, concurrency: 2, maxParts: 0 };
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
    let overlapped = false;
    // 上传用满两个并发名额。已排队的下载必须等到合并成功才能启动，第三个任务在启动前取消。
    const sending = queue.upload(target, fixture.source, up, renew,
      (p: TransferQueueProgress): void => { uploads.push(p); });
    const receiving = queue.download(target, 'download.bin', down, renew, (p: TransferQueueProgress): void => {
      if (uploads.length === 0 || !uploads[uploads.length - 1].completed) overlapped = true;
      downloads.push(p);
    });
    const removed = canceled(queue.download(target, 'cancel.bin', skip, renew));
    const work = Promise.all([sending, receiving]);
    const stopped = queue.cancelQueued(directory, SCOPE, skip.taskId);
    const results = await work;
    if (!await stopped || !await removed || fileIo.listFileSync(directory).includes('cancel.bin')) {
      return 'FAIL step=queue_cancel';
    }
    if (overlapped || !results[0].completed || results[0].reusedParts !== 1 || results[0].transferredParts !== 2 ||
      !results[1].completed || results[1].transferredParts !== 3) return 'FAIL step=queue_order';
    if (!checkMeter(uploads, PART) || !checkMeter(downloads, 0)) return 'FAIL step=queue_meter';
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
      return 'PASS paused=1 resumed=1 bytes=5242880';
    }
    return await exercise(queue, filesDir, run, directory);
  } catch {
    return 'FAIL step=queue_operation';
  } finally {
    await queue.close();
  }
}

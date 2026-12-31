import { hilog } from '@kit.PerformanceAnalysisKit';
import systemDateTime from '@ohos.systemDateTime';
import { fileIo } from '@kit.CoreFileKit';
import { ResumableTransfer, S3Target, TransferOptions, TransferProgress, TransferSnapshot,
  TransferStore } from 'aws-s3-file-transfer';
import s3probe from 'libs3probe.so';

const PART_BYTES = 5 * 1024 * 1024;
const TOTAL_BYTES = 13 * 1024 * 1024;
const DESTINATION = 'download.bin';
const SCOPE = 'a';

// 原生接口仅允许输出固定的错误码。系统异常、凭证、文件路径和摘要均不写入诊断日志。
const SDK_ERRORS: string[] = ['FT_INVALID', 'FT_NOT_FOUND', 'FT_CONFLICT', 'FT_STORAGE_ERROR',
  'FT_OUT_OF_MEMORY', 'FT_INTERNAL', 'FT_TOO_LARGE', 'FT_S3_FAILED', 'FT_FILE_ERROR', 'FT_EXPIRED',
  'FT_CHANGED', 'FT_UNCERTAIN', 'FT_BUSY'];

function validProgress(progress: TransferProgress, resume: boolean): boolean {
  return progress.totalBytes === TOTAL_BYTES.toString() && progress.transferredBytes === progress.confirmedBytes &&
    progress.confirmedBytes === (resume ? TOTAL_BYTES : PART_BYTES).toString() &&
    progress.transferredParts === (resume ? 2 : 1) && progress.reusedParts === (resume ? 1 : 0) &&
    progress.completed === resume && progress.peakInFlight === (resume ? 2 : 1) &&
    (resume ? progress.etag.length > 0 : progress.etag === '');
}

// 网络缓冲时允许补报相同字节数。此处只统计确认点和最终完成。
export function inFlightUpdate(previous: TransferProgress | undefined, current: TransferProgress): boolean {
  return previous !== undefined && !previous.completed && !current.completed &&
    current.confirmedBytes === previous.confirmedBytes && current.transferredParts === previous.transferredParts;
}

// 末片入库和成功发布是两个不同事件。重启恢复后第一条通知应当保留首片的进度。
function validEvent(event: TransferProgress, resume: boolean, index: number): boolean {
  const expected = resume ? [PART_BYTES, PART_BYTES * 2, TOTAL_BYTES, TOTAL_BYTES] : [0, PART_BYTES];
  const done = resume && index === expected.length - 1;
  return index < expected.length && event.totalBytes === TOTAL_BYTES.toString() &&
    event.confirmedBytes === expected[index].toString() && event.reusedParts === (resume ? 1 : 0) &&
    event.transferredParts === (done ? index - 1 : index) && event.completed === done &&
    (done ? event.etag.length > 0 : event.etag === '');
}

function validEvents(events: TransferProgress[], resume: boolean, result: TransferProgress): boolean {
  return events.length === (resume ? 4 : 2) && events[events.length - 1].etag === result.etag &&
    events.every((event: TransferProgress, index: number) => validEvent(event, resume, index));
}

function validSnapshot(row: TransferSnapshot, id: string, upload: boolean, complete: boolean,
  pending: boolean, result: string): boolean {
  return row.taskId === id && row.direction === (upload ? 'upload' : 'download') &&
    row.phase === (complete ? 'succeeded' : 'active') && row.pendingAck === pending &&
    row.totalBytes === TOTAL_BYTES.toString() && row.resultId === result &&
    row.confirmedBytes === (complete ? TOTAL_BYTES : PART_BYTES).toString();
}

// 比较两个完整文件的长度和 SHA-256。探针借用 fd，异步读取完成后才允许关闭。
export async function compareFiles(source: number, directory: string, name: string = DESTINATION): Promise<number> {
  const file = fileIo.openSync(directory + '/' + name, fileIo.OpenMode.READ_ONLY);
  try {
    const before = await s3probe.probe(source);
    const after = await s3probe.probe(file.fd);
    if (before !== after || !/^[0-9]+#[0-9a-f]{64}$/.test(before)) {
      return 0;
    }
    return Number(before.split('#')[0]);
  } finally {
    fileIo.closeSync(file);
  }
}

// 两个成功记录必须同时存在，且上传结果与下载时读到的对象版本一致。逐个确认后回读持久化状态。
async function confirmTasks(directory: string, run: string, etag: string): Promise<number> {
  const tasks = await TransferStore.pending(directory, SCOPE);
  if (tasks.length !== 2 || !tasks.includes(run + '-up') || !tasks.includes(run + '-down')) {
    return 0;
  }
  for (const id of tasks) {
    const upload = id === run + '-up';
    const row = await TransferStore.get(directory, SCOPE, id);
    if (!validSnapshot(row, id, upload, true, true, upload ? etag : DESTINATION)) {
      return 0;
    }
  }
  let confirmed = 0;
  for (const id of tasks) {
    const upload = id === run + '-up';
    await TransferStore.acknowledge(directory, SCOPE, id);
    const row = await TransferStore.get(directory, SCOPE, id);
    if (!validSnapshot(row, id, upload, true, false, upload ? etag : DESTINATION)) {
      return 0;
    }
    ++confirmed;
  }
  return (await TransferStore.pending(directory, SCOPE)).length === 0 ? confirmed : 0;
}

// 分别创建未完成的上传和下载，验证意图与清理可以分开执行。中止上传不应删除已有对象。
async function controls(target: S3Target, source: number, directory: string, run: string,
  filesDir: string): Promise<string> {
  let paused = 0;
  let resumed = 0;
  let canceled = 0;
  let cleaned = 0;
  for (const upload of [true, false]) {
    const id = run + (upload ? '-cancel-up' : '-cancel-down');
    const plan: TransferOptions = { directory, scope: SCOPE, taskId: id, partBytes: PART_BYTES,
      concurrency: 1, maxParts: 1 };
    const progress = upload ? await ResumableTransfer.upload(target, source, plan) :
      await ResumableTransfer.download(target, 'cancel.bin', plan);
    if (!validProgress(progress, false)) return 'FAIL step=control_start';
    await TransferStore.pause(directory, SCOPE, id);
    const saved = await TransferStore.get(directory, SCOPE, id);
    if (saved.intent !== 'pause' || saved.confirmedBytes !== PART_BYTES.toString()) return 'FAIL step=control_pause';
    ++paused;
    try {
      if (upload) await ResumableTransfer.upload(target, source, plan);
      else await ResumableTransfer.download(target, 'cancel.bin', plan);
      return 'FAIL step=control_restart';
    } catch (error) {
      if ((error as Error).message !== 'FT_CONFLICT') return 'FAIL step=control_conflict';
    }
    await TransferStore.resume(directory, SCOPE, id);
    if ((await TransferStore.get(directory, SCOPE, id)).intent !== 'run') return 'FAIL step=control_resume';
    ++resumed;
    await TransferStore.cancel(directory, SCOPE, id);
    if ((await TransferStore.get(directory, SCOPE, id)).intent !== 'cancel') return 'FAIL step=control_cancel';
    const unfinished = await TransferStore.unfinished(directory, SCOPE);
    if (unfinished.length !== 1 || unfinished[0] !== id) return 'FAIL step=control_missing';
    ++canceled;
    try {
      await TransferStore.resume(directory, SCOPE, id);
      return 'FAIL step=control_canceled';
    } catch (error) {
      if ((error as Error).message !== 'FT_CONFLICT') return 'FAIL step=control_restore';
    }
    await ResumableTransfer.cleanup(target, plan);
    await ResumableTransfer.cleanup(target, plan);
    if ((await TransferStore.unfinished(directory, SCOPE)).length) return 'FAIL step=control_not_clean';
    const names = fileIo.listFileSync(directory);
    if (names.some((name: string) => name.endsWith('.part')) || names.includes('cancel.bin')) {
      return 'FAIL step=control_cleanup';
    }
    ++cleaned;
  }
  const verified = await compareFiles(source, directory);
  if (verified !== TOTAL_BYTES) return 'FAIL step=control_overwrite';
  // 使用独立对象键。让真实 S3 合并成功，但拒绝 SDK 的本地成功事务，之后强停应用。
  if (await s3probe.verify(filesDir, run, 'armfinish') !== 'PASS') return 'FAIL step=control_trigger';
  let uncertain = 0;
  try {
    const isolated: S3Target = {
      endpoint: target.endpoint, region: target.region, bucket: target.bucket, objectKey: run + '/data-verify',
      accessKeyId: target.accessKeyId, secretAccessKey: target.secretAccessKey, sessionToken: target.sessionToken,
      expirationUnixSeconds: target.expirationUnixSeconds
    };
    await ResumableTransfer.upload(isolated, source, verifyPlan(directory, run));
  } catch (error) {
    if ((error as Error).message === 'FT_UNCERTAIN') ++uncertain;
  } finally {
    if (await s3probe.verify(filesDir, run, 'disarmfinish') !== 'PASS') throw new Error('FT_STORAGE_ERROR');
  }
  if (uncertain !== 1) return 'FAIL step=control_uncertain';
  return 'PASS paused=' + paused + ' resumed=' + resumed + ' canceled=' + canceled + ' cleaned=' + cleaned +
    ' protected=1 uncertain=' + uncertain + ' sts=1';
}

function verifyPlan(directory: string, run: string): TransferOptions {
  return { directory, scope: SCOPE, taskId: run + '-check', partBytes: PART_BYTES, concurrency: 1, maxParts: 0 };
}

async function verifyPending(target: S3Target, source: number, directory: string, run: string): Promise<string> {
  const plan = verifyPlan(directory, run);
  const ids = await TransferStore.unfinished(directory, SCOPE);
  if (ids.length !== 1 || ids[0] !== plan.taskId) return 'FAIL step=verify_list';
  const saved = await TransferStore.get(directory, SCOPE, plan.taskId);
  if (saved.phase !== 'finalizing' || saved.pendingAck || saved.confirmedBytes !== TOTAL_BYTES.toString()) {
    return 'FAIL step=verify_saved';
  }
  const progress = await ResumableTransfer.verifyUpload(target, source, plan);
  const confirmed = await TransferStore.get(directory, SCOPE, plan.taskId);
  if (!progress.completed || !validSnapshot(confirmed, plan.taskId, true, true, true, progress.etag) ||
    (await TransferStore.unfinished(directory, SCOPE)).length) return 'FAIL step=verify_result';
  await TransferStore.acknowledge(directory, SCOPE, plan.taskId);
  if ((await TransferStore.pending(directory, SCOPE)).length) return 'FAIL step=verify_ack';
  return 'PASS reused=' + progress.reusedParts + ' sent=' + progress.transferredParts +
    ' verified=' + progress.confirmedBytes + ' ack=1 sts=1';
}

// 运行器在各个阶段之间重启应用。每次重建同一份合成数据并申请新的临时凭证，唯有任务目录跨进程保留。
export async function multipartTest(filesDir: string, run: string, phase: string,
  record?: (index: number) => void): Promise<string> {
  const upload = phase === 'mpup1' || phase === 'mpup2';
  const resume = phase === 'mpup2' || phase === 'mpdown2';
  const options: TransferOptions = {
    directory: filesDir + '/verify-' + run + '.part.mp',
    scope: SCOPE,
    taskId: run + (upload ? '-up' : '-down'),
    partBytes: PART_BYTES,
    concurrency: resume ? 2 : 1,
    maxParts: resume ? 0 : 1
  };
  let step = 'mp_directory';
  try {
    if (phase === 'mpup1') {
      fileIo.mkdirSync(options.directory);
    }
    if (resume) {
      step = 'mp_reopen';
      const tasks = await TransferStore.unfinished(options.directory, SCOPE);
      if (tasks.length !== 1 || tasks[0] !== options.taskId) return 'FAIL step=mp_unfinished';
      const saved = await TransferStore.get(options.directory, SCOPE, options.taskId);
      if (saved.intent !== 'pause' || !validSnapshot(saved, options.taskId, upload, false, false, '')) {
        return 'FAIL step=mp_reopen';
      }
      if (record !== undefined) record(upload ? 4 : 12);
      await TransferStore.resume(options.directory, SCOPE, options.taskId);
    }
    step = 'mp_fixture';
    const fixture = await s3probe.prepareMultipart(filesDir, run);
    try {
      step = 'mp_sts';
      const target: S3Target = {
        endpoint: 'http://127.0.0.1:19640',
        region: 'us-east-1',
        bucket: 'ft-harmony-test',
        objectKey: run + (phase === 'mpverify' ? '/data-verify' : '/data'),
        accessKeyId: fixture.accessKeyId,
        secretAccessKey: fixture.secretAccessKey,
        sessionToken: fixture.sessionToken,
        expirationUnixSeconds: Math.floor(Date.parse(fixture.expiration) / 1000)
      };
      const sts = target.accessKeyId.length > 0 && target.secretAccessKey.length > 0 &&
        target.sessionToken.length > 0 && target.expirationUnixSeconds > Date.now() / 1000;
      if (!sts) {
        return 'FAIL step=mp_sts';
      }
      if (phase === 'mpcontrol') {
        step = 'mp_control';
        return await controls(target, fixture.source, options.directory, run, filesDir);
      }
      if (phase === 'mpverify') {
        step = 'mp_verify';
        return await verifyPending(target, fixture.source, options.directory, run);
      }
      step = upload ? 'mp_upload' : 'mp_download';
      const events: TransferProgress[] = [];
      let previous: TransferProgress | undefined = undefined;
      const startMs = systemDateTime.getUptime(systemDateTime.TimeType.STARTUP);
      let settled = false;
      let late = false;
      const observe = (value: TransferProgress): void => {
        if (settled) late = true;
        // 回放记录只保存起点、整片确认和完成。并发时，已确认一片的同时另一片仍可在途。
        const intermediate = inFlightUpdate(previous, value);
        previous = value;
        if (intermediate) {
          // 仅记录自动回归合成文件的首片样本，单独统计实时事件，保留原有断点回执格式。
          if (!resume && record === undefined && value.confirmedBytes === '0') {
            const elapsed = systemDateTime.getUptime(systemDateTime.TimeType.STARTUP) - startMs;
            hilog.info(0, 'FTLive', '%{public}s %{public}s %{public}s %{public}s',
              run, phase, elapsed.toString(), value.transferredBytes);
          }
          return;
        }
        events.push(value);
        // 演示只展示已经核对过字节数、分片数与完成标记的真实通知。
        if (record !== undefined && !settled && validEvent(value, resume, events.length - 1)) {
          const start = upload ? (resume ? 5 : 1) : (resume ? 13 : 9);
          record(start + events.length - 1);
        }
        // 一次订阅异常不应打断传输，也不能阻止后续回调或 Promise 完成。
        if (record === undefined && events.length === 1) throw new Error('observer_test');
      };
      const progress = upload ? await ResumableTransfer.upload(target, fixture.source, options, observe) :
        await ResumableTransfer.download(target, DESTINATION, options, observe);
      settled = true;
      if (!validEvents(events, resume, progress)) return 'FAIL step=mp_events error=' + events.length;
      if (!validProgress(progress, resume)) {
        return 'FAIL step=mp_progress';
      }
      step = 'mp_snapshot';
      const row = await TransferStore.get(options.directory, SCOPE, options.taskId);
      const result = resume ? (upload ? progress.etag : DESTINATION) : '';
      if (!validSnapshot(row, options.taskId, upload, resume, resume, result)) {
        return 'FAIL step=mp_snapshot';
      }
      if (!resume) {
        step = 'mp_pause';
        await TransferStore.pause(options.directory, SCOPE, options.taskId);
        if (record !== undefined) {
          const paused = await TransferStore.get(options.directory, SCOPE, options.taskId);
          if (paused.intent !== 'pause' || !validSnapshot(paused, options.taskId, upload, false, false, '')) {
            return 'FAIL step=mp_pause';
          }
        }
      }
      let report = 'PASS bytes=' + progress.confirmedBytes + ' sent=' + progress.transferredParts +
        ' reused=' + progress.reusedParts + ' complete=' + Number(progress.completed) +
        ' peak=' + progress.peakInFlight + ' sts=' + Number(sts);
      if (phase === 'mpdown1') {
        // 第一段虽已落盘，最终文件名仍不能对宿主可见。
        step = 'mp_publish';
        if (fileIo.listFileSync(options.directory).includes(DESTINATION)) {
          return 'FAIL step=mp_publish';
        }
      }
      if (!resume && record !== undefined) record(upload ? 3 : 11);
      if (phase === 'mpdown2') {
        step = 'mp_compare';
        const verified = await compareFiles(fixture.source, options.directory);
        if (verified !== TOTAL_BYTES) {
          return 'FAIL step=mp_compare';
        }
        if (record !== undefined) record(17);
        step = 'mp_ack';
        const confirmed = await confirmTasks(options.directory, run, progress.etag);
        if (confirmed !== 2) {
          return 'FAIL step=mp_ack';
        }
        if (record !== undefined) record(18);
        report += ' verified=' + verified + ' ack=' + confirmed;
      }
      step = 'mp_close';
      if (late || !validEvents(events, resume, progress)) return 'FAIL step=mp_late';
      report += ' callbacks=' + events.length + ' initial=' + events[0].confirmedBytes;
      if (resume) report += ' final=' + Number(events[events.length - 1].completed);
      return report;
    } finally {
      // 下载目标由 HAR 自行创建，合成数据夹具移交的两个描述符仍由调用方关闭。
      try {
        fileIo.closeSync(fixture.source);
      } finally {
        fileIo.closeSync(fixture.destination);
      }
    }
  } catch (error) {
    const code = (error as Error).message;
    return 'FAIL step=' + step + (SDK_ERRORS.includes(code) ? '_' + code : '');
  }
}

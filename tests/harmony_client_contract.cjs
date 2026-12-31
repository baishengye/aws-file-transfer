'use strict';

const assert = require('node:assert/strict');
const { readFileSync } = require('node:fs');
const { test } = require('node:test');
const { compileFunction } = require('node:vm');
const ts = require(process.argv[2]);
const entry = process.argv[3];

// 在内存中转译 HAR 入口，保留 TransferClient 到 ResumableTransfer 的实际调用路径。
const compiled = ts.transpileModule(readFileSync(entry, 'utf8'), {
  fileName: entry,
  compilerOptions: { target: ts.ScriptTarget.ES2020, module: ts.ModuleKind.CommonJS },
  reportDiagnostics: true,
});
assert.deepEqual(compiled.diagnostics.map(diagnostic => diagnostic.messageText), []);
const loadEntry = compileFunction(compiled.outputText, ['exports', 'require', 'canIUse'], { filename: entry });

const target = Object.freeze({
  endpoint: 'https://storage.invalid', region: 'test-region', bucket: 'test-bucket', objectKey: 'sample',
  accessKeyId: 'synthetic', secretAccessKey: 'synthetic-key', sessionToken: 'first', expirationUnixSeconds: 1,
});
const fresh = Object.freeze({ ...target, sessionToken: 'second', expirationUnixSeconds: 2 });
const options = Object.freeze({
  directory: '/sandbox', scope: 'a', taskId: 'one', partBytes: 5 * 1024 * 1024, concurrency: 1, maxParts: 0,
});
const other = Object.freeze({ ...options, taskId: 'two' });
const result = Object.freeze({ completed: true });
const renew = async () => fresh;
const expired = async () => { throw new Error('FT_EXPIRED'); };
const nextTurn = () => new Promise(resolve => setImmediate(resolve));
const rejects = (promise, code) => assert.rejects(promise, error => error instanceof Error && error.message === code);

// 用手动完成的 Promise 定位关闭时机，避免依赖真实网络速度或定时休眠。
function deferred() {
  let resolve;
  let reject;
  const promise = new Promise((ok, fail) => { resolve = ok; reject = fail; });
  return { promise, resolve, reject };
}

function fixture(execute, store = {}, clock = () => 0) {
  const calls = [];
  const s3 = {};
  for (const operation of ['upload', 'download', 'put', 'get']) {
    s3[operation] = async (current, operand, saved, _ca, onProgress) => {
      calls.push({ operation, current, operand, saved });
      return execute(calls.length, onProgress);
    };
  }
  // 仅提供入口需要的本地替身。新增依赖时必须显式指定，避免误用系统模块。
  const modules = new Map([
    ['libfts3.so', s3],
    ['libftcore.so', store],
    ['@ohos.systemDateTime', { TimeType: { STARTUP: 0 }, getUptime: clock }],
    ['@ohos.security.certManager', { CertType: { CA_CERT_SYSTEM: 1 }, getCertificateStorePath: () => '/ca' }],
  ]);
  const api = {};
  loadEntry(api, name => {
    assert.ok(modules.has(name), '发现未模拟的依赖');
    return { default: modules.get(name) };
  }, () => true);
  return { client: new api.TransferClient(), queue: new api.TransferQueue(), small: api.SmallObjectTransfer, calls };
}

test('整文件上传下载按实际确认通知开始和完成，空对象成功，异常不误报', async () => {
  const { small } = fixture(attempt => {
    if (attempt === 2) throw new Error('FT_CHANGED');
    return { bytes: 0, etag: '"empty"', httpStatus: 200 };
  });
  const events = [];
  const track = event => {
    events.push([event.totalBytes, event.confirmedBytes, event.completed]);
    throw new Error('subscriber');
  };
  const uploaded = await small.put(target, 1, track);
  await rejects(small.get(target, 2, '"old"', track), 'FT_CHANGED');
  await small.get(target, 2, uploaded.etag, track);
  const start = [null, '0', false], done = ['0', '0', true];
  assert.deepEqual(events, [start, done, start, start, done]);
});

test('续签不重复累计已提交进度，满字节与最终成功是两次不同的通知', async () => {
  for (const operation of ['upload', 'download']) {
    const { client } = fixture((attempt, report) => {
      if (attempt === 1) report({ confirmedBytes: '0', completed: false });
      report({ confirmedBytes: '5', completed: false });
      if (attempt === 1) throw new Error('FT_EXPIRED');
      report({ confirmedBytes: '13', completed: false });
      report({ confirmedBytes: '13', completed: true });
      return result;
    });
    const events = [], direct = [];
    const listener = event => events.push([event.taskId, event.direction, event.scope, event.progress.confirmedBytes]);
    const remove = client.subscribe(listener);
    const detach = client.subscribe(listener);
    client.subscribe(() => { throw new Error('ignored'); });
    detach();
    detach();
    await client[operation](target, operation === 'upload' ? 4 : 'file', options, renew, event => {
      direct.push([event.confirmedBytes, event.completed]);
      throw new Error('ignored');
    });
    assert.deepEqual(direct, [['0', false], ['5', false], ['13', false], ['13', true]]);
    assert.deepEqual(events, direct.map(([bytes]) => ['one', operation, 'a', bytes]));
    remove();
    await client[operation](target, operation === 'upload' ? 4 : 'file', options, renew);
    assert.equal(events.length, 4);
    await client.close();
    assert.throws(() => client.subscribe(listener), /FT_CLOSED/);
  }
});

test('回调内退订或关闭立即生效，在途任务仍可排空', async () => {
  const trace = [];
  const { client } = fixture((_attempt, report) => {
    report({ confirmedBytes: '0', completed: false });
    report({ confirmedBytes: '5', completed: false });
    report({ confirmedBytes: '13', completed: true });
    return result;
  });
  client.subscribe(event => {
    trace.push(event.progress.confirmedBytes);
    remove();
    if (trace.length === 2) client.close();
  });
  const remove = client.subscribe(() => trace.push('stale'));
  assert.equal(await client.download(target, 'file', options, renew), result);
  assert.deepEqual(trace, ['0', '5']);
  await client.close();
});

test('仅接收完整任务，按任务标识去重并限制并发总量', async () => {
  const gate = deferred();
  const { client, calls } = fixture(() => gate.promise);
  for (const patch of [{ maxParts: 1 }, { maxParts: -1 }, { concurrency: 0 }, { concurrency: 1.5 }, { concurrency: 3 }]) {
    await rejects(client.upload(target, 1, { ...options, ...patch }, renew), 'FT_INVALID');
  }
  const first = client.upload(target, 1, options, renew);
  await rejects(client.download(target, 'file', { ...options }, renew), 'FT_BUSY');
  await rejects(client.upload(target, 2, { ...other, concurrency: 2 }, renew), 'FT_BUSY');
  const second = client.download(target, 'file', other, renew);
  await rejects(client.upload(target, 3, { ...options, taskId: 'three' }, renew), 'FT_BUSY');
  assert.equal(calls.length, 2);
  gate.resolve(result);
  assert.deepEqual(await Promise.all([first, second]), [result, result]);
  assert.equal(await client.upload(target, 1, { ...options, concurrency: 2 }, renew), result);
  assert.equal(calls.length, 3);
});

test('续签期间保留名额，重试只使用调用时的参数快照和新凭证', async () => {
  const gate = deferred();
  const { client, calls } = fixture(n => n === 1 ? expired() : result);
  const input = { ...target };
  const config = { ...options };
  const pending = client.download(input, 'file.bin', config, () => gate.promise);
  Object.assign(input, { endpoint: 'changed', objectKey: 'changed', sessionToken: 'changed' });
  Object.assign(config, { directory: '/changed', taskId: 'changed', maxParts: 1, concurrency: 2 });
  await nextTurn();
  await rejects(client.upload(target, 1, options, renew), 'FT_BUSY');
  gate.resolve(fresh);
  assert.equal(await pending, result);
  assert.deepEqual(calls, [target, fresh].map(current => ({
    operation: 'download', current, operand: 'file.bin', saved: options,
  })));
});

test('两个并发名额的任务连续过期也只续签一次，其他错误不触发续签', async () => {
  let renewals = 0;
  const refresh = async () => { ++renewals; return fresh; };
  const { client, calls } = fixture(expired);
  await rejects(client.upload(target, 8, { ...options, concurrency: 2 }, refresh), 'FT_EXPIRED');
  assert.equal(renewals, 1);
  assert.equal(calls.length, 2);
  for (const code of ['FT_S3_FAILED', 'FT_UNCERTAIN', 'FT_CHANGED', 'FT_BUSY', 'FT_INVALID']) {
    const failed = fixture(async () => { throw new Error(code); });
    await rejects(failed.client.download(target, 'file', options, refresh), code);
    assert.equal(failed.calls.length, 1);
  }
  assert.equal(renewals, 1);
});

test('续签不得改变目标的任一字段', async () => {
  const { client, calls } = fixture(expired);
  for (const field of ['endpoint', 'region', 'bucket', 'objectKey']) {
    await rejects(client.upload(target, 7, options, async () => ({ ...fresh, [field]: 'different' })), 'FT_CHANGED');
  }
  assert.equal(calls.length, 4);
});

test('屏蔽宿主回调和凭证属性访问器抛出的异常', async () => {
  const { client, calls } = fixture(expired);
  const fail = () => { throw new Error('synthetic-private-message'); };
  for (const refresh of [fail, async () => fail(), async () => ({ ...fresh, get sessionToken() { return fail(); } })]) {
    await assert.rejects(client.upload(target, 5, options, refresh), error => {
      assert.equal(error.message, 'FT_EXPIRED');
      assert.equal(error.cause, undefined);
      assert.doesNotMatch(error.stack, /synthetic-private-message/);
      return true;
    });
  }
  assert.equal(calls.length, 3);
});

test('关闭等待所有在途任务，禁止新任务和新的续签，重复关闭复用同一结果', async () => {
  const first = deferred();
  const last = deferred();
  const { client, calls } = fixture(n => n === 1 ? first.promise : last.promise);
  let renewals = 0;
  const upload = client.upload(target, 1, options, renew);
  const download = client.download(target, 'file', other, async () => { ++renewals; return fresh; });
  const closing = client.close();
  assert.equal(client.close(), closing);
  let closed = false;
  closing.then(() => { closed = true; });
  await rejects(client.upload(target, 2, other, renew), 'FT_CLOSED');
  first.resolve(result);
  assert.equal(await upload, result);
  await nextTurn();
  assert.equal(closed, false);
  last.reject(new Error('FT_EXPIRED'));
  await rejects(download, 'FT_CLOSED');
  await closing;
  assert.equal(renewals, 0);
  assert.equal(calls.length, 2);
  await rejects(client.download(target, 'file', other, renew), 'FT_CLOSED');
});

test('关闭等待已进入的续签回调，回调返回后不再重试', async () => {
  const gate = deferred();
  const { client, calls } = fixture(expired);
  let entered = false;
  const request = client.upload(target, 3, options, () => { entered = true; return gate.promise; });
  await nextTurn();
  assert.equal(entered, true);
  let closed = false;
  const closing = client.close().then(() => { closed = true; });
  await nextTurn();
  assert.equal(closed, false);
  gate.resolve(fresh);
  await rejects(request, 'FT_CLOSED');
  await closing;
  assert.equal(calls.length, 1);
});

test('关闭等待已经开始的重试，原上传描述符保持不变', async () => {
  const gate = deferred();
  const { client, calls } = fixture(n => n === 1 ? expired() : gate.promise);
  const request = client.upload(target, 15, { ...options, concurrency: 2 }, renew);
  await nextTurn();
  assert.deepEqual(calls.map(call => call.operand), [15, 15]);
  await rejects(client.upload(target, 16, other, renew), 'FT_BUSY');
  let closed = false;
  const closing = client.close().then(() => { closed = true; });
  await nextTurn();
  assert.equal(closed, false);
  gate.resolve(result);
  assert.equal(await request, result);
  await closing;
});

const third = Object.freeze({ ...options, taskId: 'three' });
const pair = Object.freeze({ ...other, concurrency: 2 });

test('队首占两个名额时后续单片任务不能插队，等待和运行中的任务均按目录、账号和 ID 去重', async () => {
  const gates = [deferred(), deferred(), deferred()];
  const { queue, calls } = fixture(n => gates[n - 1].promise);
  const first = queue.upload(target, 1, options, renew);
  const current = { ...target };
  const saved = { ...pair };
  const second = queue.download(current, 'second.bin', saved, renew);
  const last = queue.upload(target, 3, third, renew);
  Object.assign(current, { sessionToken: 'changed', objectKey: 'changed' });
  Object.assign(saved, { taskId: 'changed', concurrency: 1 });
  await rejects(queue.download(target, 'first.bin', options, renew), 'FT_BUSY');
  await rejects(queue.upload(target, 1, other, renew), 'FT_BUSY');
  assert.deepEqual(calls.map(call => call.saved.taskId), ['one']);
  gates[0].resolve(result);
  await first;
  assert.deepEqual(calls.map(call => call.saved.taskId), ['one', 'two']);
  assert.deepEqual(calls[1].saved, pair);
  assert.deepEqual(calls[1].current, target);
  gates[1].reject(new Error('FT_CHANGED'));
  await rejects(second, 'FT_CHANGED');
  assert.deepEqual(calls.map(call => call.saved.taskId), ['one', 'two', 'three']);
  gates[2].resolve(result);
  assert.equal(await last, result);
  await queue.close();
});

test('撤回队首后立即补位，同一任务 ID 可在其他 scope 和目录运行，撤回不会改变任务库', async () => {
  const gate = deferred();
  const { queue, calls } = fixture(() => gate.promise);
  const first = queue.upload(target, 1, options, renew);
  const both = queue.download(target, 'second.bin', pair, renew);
  const last = queue.download(target, 'third.bin', { ...options, scope: 'b' }, renew);
  const another = queue.upload(target, 4, { ...options, directory: '/other' }, renew);
  assert.equal(await queue.cancelQueued('/sandbox', 'a', 'one'), false);
  assert.equal(await queue.cancelQueued('/sandbox', 'b', 'two'), false);
  assert.equal(await queue.cancelQueued('/elsewhere', 'a', 'two'), false);
  assert.equal(calls.length, 1);
  assert.equal(await queue.cancelQueued('/sandbox', 'a', 'two'), true);
  assert.equal(await queue.cancelQueued('/sandbox', 'a', 'two'), false);
  assert.deepEqual(calls.map(call => call.saved.scope), ['a', 'b']);
  await nextTurn(); // 宿主稍后才等待被撤回的 Promise，不应触发未处理的拒绝。
  await rejects(both, 'FT_CANCELED');
  gate.resolve(result);
  await Promise.all([first, last, another]);
  assert.equal(calls.length, 3);
  assert.equal(calls[2].saved.directory, '/other');
  await queue.close();
});

test('队列关闭立即拒绝等待项，停止后续续签和回调，等待运行中任务结束', async () => {
  const gate = deferred();
  let events = 0;
  const { queue, calls } = fixture(async (_n, report) => {
    await gate.promise;
    report({ confirmedBytes: '0', totalBytes: '13', completed: false });
    throw new Error('FT_EXPIRED');
  });
  let refresh = 0;
  const first = queue.download(target, 'sample.bin', pair, async () => {
    ++refresh;
    return fresh;
  }, () => { ++events; });
  const waits = [options, third].map((config, index) => queue.upload(target, index, config, renew));
  const done = queue.close();
  let closed = false;
  done.then(() => { closed = true; });
  assert.equal(queue.close(), done);
  await nextTurn();
  assert.equal(closed, false);
  for (const wait of waits) await rejects(wait, 'FT_CLOSED');
  await rejects(queue.upload(target, 7, options, renew), 'FT_CLOSED');
  await rejects(queue.cancelQueued('/sandbox', 'a', 'one'), 'FT_CLOSED');
  await rejects(queue.recoverable('/sandbox', 'a'), 'FT_CLOSED');
  gate.resolve();
  await rejects(first, 'FT_CLOSED');
  await done;
  assert.deepEqual([closed, calls.length, refresh, events], [true, 1, 0, 0]);
});

test('队列续签仍占名额，回调中关闭队列不会再调度后续任务', async () => {
  const gate = deferred();
  let closing;
  const { queue, calls } = fixture((n, report) => {
    if (n === 1) return expired();
    report({ confirmedBytes: '5', totalBytes: '13', completed: false });
    return result;
  });
  const first = queue.upload(target, 1, pair, () => gate.promise, () => { closing = queue.close(); });
  const second = queue.download(target, 'sample.bin', third, renew);
  await nextTurn();
  assert.equal(calls.length, 1);
  gate.resolve(fresh);
  assert.equal(await first, result);
  await rejects(second, 'FT_CLOSED');
  await closing;
  assert.equal(calls.length, 2);
  assert.deepEqual(calls[1].current, fresh);
});

test('队列拒绝不合规的参数与宿主属性异常，读取参数时关闭不会留下悬空项', async () => {
  const { queue, calls } = fixture(() => result);
  for (const patch of [{ maxParts: 1 }, { maxParts: -1 }, { concurrency: 0 }, { concurrency: 1.5 }, { concurrency: 3 }]) {
    await rejects(queue.upload(target, 1, { ...options, ...patch }, renew), 'FT_INVALID');
  }
  await rejects(queue.download(target, 'sample.bin', options, null), 'FT_INVALID');
  await rejects(queue.download(target, 'sample.bin', options, renew, true), 'FT_INVALID');
  const bad = { ...target, get sessionToken() { throw new Error('private'); } };
  await rejects(queue.upload(bad, 1, options, renew), 'FT_INVALID');
  const close = { ...options, get taskId() { queue.close(); return 'one'; } };
  await rejects(queue.upload(target, 1, close, renew), 'FT_CLOSED');
  assert.equal(calls.length, 0);
});

test('分片内约 200 毫秒的进度通过客户端和队列，确认同一字节数仍回调，重试回退重置速度', async () => {
  const frames = [
    [0, 5, 5], [200, 5, 6], [400, 5, 8], [400, 5, 8], [600, 5, 5],
    [800, 5, 10], [850, 10, 10], [1000, 10, 13], [1050, 13, 13], [1200, 13, 13, true],
  ];
  const expected = frames.filter((_, i) => i !== 3)
    .map(([, saved, live, done]) => [String(saved), String(live), !!done]);
  for (const operation of ['upload', 'download']) {
    let millis = 0;
    const { client, queue } = fixture((_, report) => {
      for (const [time, saved, live, completed = false] of frames) {
        millis = time;
        report({ totalBytes: '13', confirmedBytes: String(saved), transferredBytes: String(live), completed,
          transferredParts: Number(saved > 5), reusedParts: 1, etag: completed ? '"done"' : '', peakInFlight: 1 });
      }
      return result;
    }, {}, () => millis);
    const operand = operation === 'upload' ? 5 : 'file';
    const observed = [];
    client.subscribe(({ progress: p }) => observed.push([p.confirmedBytes, p.transferredBytes, p.completed]));
    await client[operation](target, operand, options, renew);
    assert.deepEqual(observed, expected);
    const samples = [];
    await queue[operation](target, operand, options, renew, p => samples.push(p));
    assert.deepEqual(samples.map(p => [p.confirmedBytes, p.transferredBytes, p.completed]), expected);
    assert.equal(samples[1].bytesPerSecond, 5);
    assert.equal(samples[1].remainingSeconds, 2);
    assert.equal(samples[3].bytesPerSecond, null);
    assert.equal(samples[4].bytesPerSecond, 25);
    assert.equal(samples[6].remainingSeconds, null);
    assert.equal(samples.at(-1).remainingSeconds, 0);
    await queue.close();
    await client.close();
  }
});

test('速度按本轮新确认量和单调时间计算，恢复、核验回退、重复进度及等待发布分别处理', async () => {
  for (const operation of ['upload', 'download']) {
    let millis = 0;
    const { queue } = fixture((n, report) => {
      function emit(at, confirmed, completed = false) {
        millis = at;
        report({ totalBytes: '23', confirmedBytes: String(confirmed), completed,
          transferredParts: 1, reusedParts: 1, etag: completed ? '"ok"' : '', peakInFlight: 2 });
      }
      if (n === 1) {
        emit(100, 5);
        emit(1100, 10);
        emit(2100, 17);
        throw new Error('FT_EXPIRED');
      }
      emit(2300, 17);
      emit(2400, 8);
      emit(3400, 13);
      emit(5400, 23);
      emit(5400, 23, true);
      return result;
    }, {}, () => millis);
    const samples = [];
    const observed = await queue[operation](target, operation === 'upload' ? 5 : 'file', pair, renew, value => {
      samples.push([value.confirmedBytes, value.bytesPerSecond, value.remainingSeconds, value.completed]);
      throw new Error('host');
    });
    assert.equal(observed, result);
    assert.deepEqual(samples, [
      ['5', null, null, false], ['10', 5, 3, false], ['17', 6, 1, false], ['8', null, null, false],
      ['13', 5, 2, false], ['23', 5, null, false], ['23', 5, 0, true],
    ]);
    await queue.close();
  }
});

test('同毫秒和系统时钟不可用时照常报告进度，不会出现无限大速度或虚假的完成时间', async () => {
  // 单次事件的去重和速度估算读取同一时刻，避免假时钟按读取次数前进。
  let tick = 0;
  const { queue } = fixture((_n, report) => {
    for (const [at, bytes] of [[100, '0'], [100, '1'], [-1, '2'], [2000, '3'], [3000, '5']]) {
      tick = at;
      report({ totalBytes: '5', confirmedBytes: bytes, completed: bytes === '5' });
    }
    return result;
  }, {}, () => {
    if (tick < 0) throw new Error('clock');
    return tick;
  });
  const events = [];
  await queue.upload(target, 5, options, renew, value => {
    events.push([value.bytesPerSecond, value.remainingSeconds]);
  });
  assert.deepEqual(events, [[null, null], [null, null], [null, null], [null, null], [2, 0]]);
  await queue.close();
});

test('重启查询只列出本账号可安全重试的任务，跳过暂停、取消、待确认及结果未知的上传', async () => {
  const requests = [];
  const rows = {
    one: {}, two: {}, held: { intent: 'pause' }, canceled: { intent: 'cancel' },
    done: { phase: 'succeeded' }, pending: { pendingAck: true },
    verify: { phase: 'finalizing' }, publish: { phase: 'finalizing', direction: 'download' },
    upload: {}, download: { direction: 'download' },
  };
  const store = {
    unfinished: async (dir, scope) => {
      assert.deepEqual([dir, scope], ['/sandbox', 'a']);
      return Object.keys(rows).sort();
    },
    get: async (dir, scope, taskId) => {
      assert.deepEqual([dir, scope], ['/sandbox', 'a']);
      requests.push(taskId);
      return { taskId, intent: 'run', phase: 'active', pendingAck: false, direction: 'upload', ...rows[taskId] };
    },
  };
  const gate = deferred();
  const { queue, calls } = fixture(() => gate.promise, store);
  const first = queue.upload(target, 1, pair, renew);
  const waiting = queue.upload(target, 2, options, renew);
  const candidates = await queue.recoverable('/sandbox', 'a');
  assert.deepEqual(candidates.map(row => row.taskId), ['download', 'publish', 'upload']);
  assert.ok(!requests.includes('one') && !requests.includes('two'));
  assert.equal(calls.length, 1);
  gate.resolve(result);
  await Promise.all([first, waiting]);
  await queue.close();
});

test('扫描期间补入的任务不重复返回，关闭队列会等待当前读取并抑制后续查询', async () => {
  const scanning = deferred(), transfer = deferred();
  let count = 0;
  const store = {
    unfinished: async () => ['one', 'two'],
    get: async (_dir, _scope, taskId) => {
      if (++count === 2) await scanning.promise;
      return { taskId, intent: 'run', phase: 'active', pendingAck: false, direction: 'upload' };
    },
  };
  const { queue } = fixture(() => transfer.promise, store);
  const read = queue.recoverable('/sandbox', 'a');
  await nextTurn();
  const pending = queue.upload(target, 2, options, renew);
  scanning.resolve();
  assert.deepEqual((await read).map(row => row.taskId), ['two']);
  transfer.resolve(result);
  await pending;
  const gate = deferred();
  store.get = async () => { ++count; return gate.promise; };
  const scan = queue.recoverable('/sandbox', 'a');
  await nextTurn();
  const closing = queue.close();
  let finished = false;
  closing.then(() => { finished = true; });
  await nextTurn();
  assert.equal(finished, false);
  gate.resolve({ taskId: 'one', phase: 'active', direction: 'upload', intent: 'run' });
  await rejects(scan, 'FT_CLOSED');
  await closing;
  assert.deepEqual([finished, count], [true, 3]);
});

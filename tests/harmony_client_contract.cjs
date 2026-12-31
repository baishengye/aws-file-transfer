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
const signed = Object.freeze({ url: 'https://a.invalid/a%2Fb?sig=one%2Btwo&x=1&x=2', resourceId: 'document-2' });
const replacement = Object.freeze({ ...signed, url: 'https://cdn.invalid/new?sig=reissued' });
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

// 模拟一次性就绪通知，验证旧客户端和队列交给同一原生调度器，不在 ArkTS 另设等待队列。
function scheduler() {
  const tickets = new Map();
  let sequence = 0, reserved = 0;
  let files = 2, parts = 2, requests = 2;
  const caps = { upload: 2, download: 2 };
  const active = { upload: 0, download: 0 };
  function dispatch() {
    for (const item of tickets.values()) {
      if (item.running || !item.signal) continue;
      if (active.upload + active.download >= files) return;
      if (active[item.direction] >= caps[item.direction]) continue;
      if (reserved + item.slots > requests) return;
      active[item.direction]++;
      reserved += item.slots;
      item.running = true;
      item.signal.resolve();
    }
  }
  return {
    configure(f, p, r, u, d) {
      if (tickets.size) throw Error('FT_BUSY');
      files = f; parts = p; requests = r;
      caps.upload = u; caps.download = d;
    },
    claim({ directory, scope, taskId, concurrency }, direction, ...fields) {
      const id = JSON.stringify([directory, scope, taskId]);
      const output = JSON.stringify([direction, direction === 'download' ? directory : '', ...fields]);
      if ([...tickets.values()].some(item => item.id === id)) throw Error('FT_BUSY');
      if ([...tickets.values()].some(item => item.output === output)) throw Error('FT_CONFLICT');
      tickets.set(++sequence, { id, output, direction, slots: Math.min(concurrency, parts, requests) });
      return sequence;
    },
    enqueue(ticket) {
      tickets.get(ticket).signal = deferred();
      dispatch();
      return !tickets.get(ticket).running;
    },
    ready(ticket) { return tickets.get(ticket).signal.promise; },
    withdraw(ticket) {
      const item = tickets.get(ticket);
      if (item.running || !item.signal) return false;
      item.signal.reject(Error('FT_CONFLICT'));
      item.signal = undefined;
      dispatch();
      return true;
    },
    release(ticket) {
      const item = tickets.get(ticket);
      if (item.running) { reserved -= item.slots; active[item.direction]--; }
      tickets.delete(ticket);
      dispatch();
    },
    stats() {
      const running = [...tickets.values()].filter(item => item.running).length;
      return { running, waiting: tickets.size - running, reservedRequests: reserved };
    },
  };
}

function fixture(execute, store = {}, clock = () => 0, certificateStore = () => '/ca') {
  const calls = [];
  const s3 = scheduler();
  for (const operation of ['upload', 'download', 'downloadByUrl', 'put', 'get']) {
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
    ['@ohos.security.certManager', { CertType: { CA_CERT_SYSTEM: 1 }, getCertificateStorePath: certificateStore }],
  ]);
  const api = {};
  loadEntry(api, name => {
    assert.ok(modules.has(name), '发现未模拟的依赖');
    return { default: modules.get(name) };
  }, () => true);
  return { client: new api.TransferClient(), queue: new api.TransferQueue(), small: api.SmallObjectTransfer,
    calls, api, s3 };
}

test('明确指定 HTTP 时不读取系统 CA，HTTPS 仅使用系统目录且不能自动降级', async () => {
  let reads = 0, unavailable = false;
  const { api, small, s3 } = fixture(() => result, {}, () => 0, () => {
    reads++;
    if (unavailable) throw Error('no certificate store');
    return '/ca';
  });
  const plain = { ...target, endpoint: 'http://192.168.1.10:9000' };
  const methods = ['put', 'get', 'upload', 'download', 'verifyUpload', 'cleanup'];
  const seen = [];
  for (const method of methods) {
    // 模拟 N-API 在复制端点后才按需调用证书目录提供者，记录所有传输入口。
    s3[method] = async (current, ...args) => {
      seen.push(current.endpoint);
      const ca = args[method === 'put' || method === 'cleanup' ? 1 : 2];
      assert.equal(typeof ca, 'function');
      if (current.endpoint.startsWith('https://') && ca() !== '/ca') throw Error('FT_INVALID');
      return result;
    };
  }
  await small.put(plain, 1);
  await small.get(plain, 2, '"tag"');
  const resumable = api.ResumableTransfer;
  await resumable.upload(plain, 1, options);
  await resumable.download(plain, 'sample.bin', options);
  await resumable.verifyUpload(plain, 1, options);
  await resumable.cleanup(plain, options);
  assert.equal(reads, 0);
  assert.deepEqual(seen, methods.map(() => plain.endpoint));
  await small.put(target, 1);
  unavailable = true;
  await rejects(resumable.download(target, 'sample.bin', options), 'FT_INVALID');
  assert.equal(reads, 2);
  assert.deepEqual(seen.slice(methods.length), [target.endpoint, target.endpoint]);
});

test('续签不得把 HTTPS 端点替换为同主机的 HTTP', async () => {
  const { client, calls } = fixture(expired);
  await rejects(client.upload(target, 7, options,
    async () => ({ ...fresh, endpoint: 'http://storage.invalid' })), 'FT_CHANGED');
  assert.equal(calls.length, 1);
});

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
  for (const patch of [{ maxParts: 1 }, { maxParts: -1 }, { concurrency: 0 }, { concurrency: 1.5 }, { concurrency: 5 }]) {
    await rejects(client.upload(target, 1, { ...options, ...patch }, renew), 'FT_INVALID');
  }
  const first = client.upload(target, 1, options, renew);
  await rejects(client.download(target, 'file', { ...options }, renew), 'FT_BUSY');
  await rejects(client.upload(target, 2, { ...other, concurrency: 2 }, renew), 'FT_CONFLICT');
  const second = client.download(target, 'file', other, renew);
  const waiting = client.upload({ ...target, objectKey: 'three' }, 3, { ...options, taskId: 'three' }, renew);
  await nextTurn();
  assert.equal(calls.length, 2);
  gate.resolve(result);
  assert.deepEqual(await Promise.all([first, second, waiting]), [result, result, result]);
  assert.equal(await client.upload(target, 1, { ...options, concurrency: 4 }, renew), result);
  assert.equal(calls.length, 4);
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
    operation: 'download', current, operand: 'file.bin', saved: { ...options, ticket: 1 },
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
  await rejects(client.upload(target, 16, other, renew), 'FT_CONFLICT');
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
  const last = queue.upload({ ...target, objectKey: 'third' }, 3, third, renew);
  Object.assign(current, { sessionToken: 'changed', objectKey: 'changed' });
  Object.assign(saved, { taskId: 'changed', concurrency: 1 });
  await rejects(queue.download(target, 'first.bin', options, renew), 'FT_BUSY');
  await rejects(queue.upload(target, 1, other, renew), 'FT_BUSY');
  assert.deepEqual(calls.map(call => call.saved.taskId), ['one']);
  gates[0].resolve(result);
  await first;
  assert.deepEqual(calls.map(call => call.saved.taskId), ['one', 'two']);
  assert.deepEqual(calls[1].saved, { ...pair, ticket: 2 });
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
  const another = queue.upload({ ...target, objectKey: 'other' }, 4, { ...options, directory: '/other' }, renew);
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
  const waits = [options, third].map((config, index) => queue.upload({ ...target, objectKey: config.taskId }, index, config, renew));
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
  for (const patch of [{ maxParts: 1 }, { maxParts: -1 }, { concurrency: 0 }, { concurrency: 1.5 }, { concurrency: 5 }]) {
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
  const waiting = queue.upload({ ...target, objectKey: 'other' }, 2, options, renew);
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

// 等待、撤回与进度信号均由测试显式控制。预算算法由共享 C++ 测试覆盖。
function managedFixture(execute) {
  const journal = new Map(), tasks = new Map(), tickets = new Map(), controls = [];
  let next = 0;
  const store = {
    async queueList() { return [...journal.values()] },
    async queueAdd(_dir, _scope, taskId, direction, paused) {
      if (journal.has(taskId)) throw Error('FT_BUSY')
      journal.set(taskId, { taskId, direction, paused })
    },
    async queuePause(_dir, _scope, id, paused) { journal.get(id).paused = paused },
    async queueRemove(_dir, _scope, id) { journal.delete(id) },
    async get(_dir, _scope, id) {
      if (!tasks.has(id)) throw Error('FT_NOT_FOUND')
      return tasks.get(id)
    }
  }
  for (const name of ['pause', 'resume', 'cancel']) {
    store[name] = async (_dir, _scope, id) => {
      if (!tasks.has(id)) throw Error('FT_NOT_FOUND')
      controls.push(name)
      tasks.get(id).intent = name === 'resume' ? 'run' : name
    }
  }
  const { api, s3, calls } = fixture(execute, store);
  Object.assign(s3, {
    claim(config, direction, ...target) {
      if ([...tickets.values()].some(t => t.config.taskId === config.taskId)) throw Error('FT_BUSY')
      tickets.set(++next, { config, direction, target })
      return next
    },
    enqueue(ticket) { tickets.get(ticket).pending = deferred(); return true },
    ready(ticket) { return tickets.get(ticket).pending.promise },
    finish(ticket) { tickets.get(ticket).pending = undefined; tickets.get(ticket).running = false },
    withdraw(ticket) {
      const t = tickets.get(ticket)
      if (!t.pending || t.running) return false
      t.pending.reject(Error('FT_CONFLICT'))
      return true
    },
    release(ticket) { assert.equal(tickets.delete(ticket), true) },
    async cleanup() { controls.push('cleanup') },
    async cleanupByUrl(resourceId, config) { controls.push(['cleanupByUrl', resourceId, config.taskId]) },
  })
  function admit(ticket) {
    const t = tickets.get(ticket)
    t.running = true
    t.pending.resolve()
  }
  return { manager: api.TransferManager, journal, tasks, tickets, controls, calls, admit }
}

test('托管上传等待时暂停、关闭并重启接管，保留写入目标，日志不含凭证', async () => {
  const { manager, calls, controls, tickets, admit } = managedFixture(async () => result)
  const first = manager.upload(target, 1, options)
  await first.ready
  assert.deepEqual(tickets.get(1).target, [target.endpoint, target.bucket, target.objectKey])
  const duplicate = manager.upload(target, 1, options)
  await rejects(duplicate.ready, 'FT_BUSY')
  await rejects(duplicate.result, 'FT_BUSY')
  await first.pause()
  assert.equal(tickets.size, 1)
  await first.close()
  await rejects(first.result, 'FT_CLOSED')
  assert.equal(tickets.size, 0)
  assert.deepEqual(await manager.list(options.directory, options.scope),
    [{ taskId: 'one', direction: 'upload', paused: true }])
  const restored = manager.upload(fresh, 2, options, undefined, true)
  await restored.ready
  assert.equal(tickets.get(2).pending, undefined)
  await restored.resume()
  admit(2)
  assert.equal(await restored.result, result)
  assert.deepEqual(calls.map(x => [x.current, x.operand, x.saved.ticket]), [[fresh, 2, 2]])
  assert.deepEqual(controls, [])
  assert.deepEqual(await manager.list(options.directory, options.scope), [])
  assert.equal(tickets.size, 0)
})

test('托管下载取消未运行的任务，关闭保留的任务防止重启后盲目重试', async () => {
  const { manager, journal, tasks, calls, controls, tickets } = managedFixture(async () => result)
  const first = manager.download(target, 'a.bin', options)
  const second = manager.upload(target, 1, other)
  await Promise.all([first.ready, second.ready])
  assert.deepEqual([...journal.keys()], ['one', 'two'])
  await first.cancel()
  await rejects(first.result, 'FT_CANCELED')
  await second.close()
  await rejects(second.result, 'FT_CLOSED')
  assert.deepEqual([...journal.keys()], ['two'])
  tasks.set('two', { phase: 'finalizing', direction: 'upload', intent: 'run' })
  const uncertain = manager.upload(target, 3, other, undefined, true)
  await rejects(uncertain.ready, 'FT_UNCERTAIN')
  await rejects(uncertain.result, 'FT_UNCERTAIN')
  assert.deepEqual([calls, controls, tickets.size], [[], [], 0])
})

test('获得名额后等待首个断点，暂停不结束实例，恢复后取消会执行清理', async () => {
  const first = deferred(), second = deferred(), events = []
  let notify
  const { manager, tasks, journal, controls, calls, tickets, admit } = managedFixture((attempt, report) => {
    notify = report
    return attempt === 1 ? first.promise : second.promise
  })
  const states = []
  const task = manager.download(target, 'file', options, value => events.push(value), false, state => states.push(state))
  await task.ready
  admit(1)
  await nextTurn()
  const pausing = task.pause()
  await nextTurn()
  assert.deepEqual(controls, [])
  tasks.set('one', { direction: 'download', phase: 'active', intent: 'run' })
  notify({ confirmedBytes: '0' })
  await nextTurn()
  assert.deepEqual(controls, ['pause'])
  first.reject(Error('FT_CONFLICT'))
  await pausing
  assert.equal(journal.get('one').paused, true)
  await task.resume()
  admit(1)
  await nextTurn()
  const canceling = task.cancel()
  await nextTurn()
  second.reject(Error('FT_CONFLICT'))
  await canceling
  await rejects(task.result, 'FT_CANCELED')
  assert.deepEqual(calls.map(call => call.saved.ticket), [1, 1])
  assert.deepEqual(controls, ['pause', 'resume', 'cancel', 'cleanup'])
  assert.deepEqual(events, [{ confirmedBytes: '0' }])
  assert.deepEqual(states, ['queued', 'running', 'paused', 'queued', 'running', 'canceled'])
  assert.deepEqual([tickets.size, journal.size], [0, 0])
})

test('不同内存队列共享原生名额，尚在等待也拒绝其他实例写同一目标', async () => {
  const gate = deferred();
  const { api, queue, client, calls } = fixture(() => gate.promise);
  const another = new api.TransferQueue();
  const first = queue.upload(target, 1, pair, renew);
  const waiting = another.download(target, 'sample.bin', options, renew);
  assert.deepEqual(api.TransferScheduler.stats(), { running: 1, waiting: 1, reservedRequests: 2 });
  await rejects(client.download(target, 'sample.bin', third, renew), 'FT_CONFLICT');
  await rejects(another.upload(target, 3, third, renew), 'FT_CONFLICT');
  assert.equal(calls.length, 1);
  assert.equal(await queue.cancelQueued('/sandbox', 'a', 'one'), false);
  assert.equal(await another.cancelQueued('/sandbox', 'a', 'one'), true);
  await rejects(waiting, 'FT_CANCELED');
  gate.resolve(result);
  await first;
  assert.deepEqual(api.TransferScheduler.stats(), { running: 0, waiting: 0, reservedRequests: 0 });
});

test('关闭时撤回双名额队首不会放行本队列的后续任务', async () => {
  const gate = deferred()
  const { queue, calls } = fixture(() => gate.promise)
  const active = queue.upload(target, 1, options, renew)
  const head = queue.download(target, 'two.bin', pair, renew)
  const last = queue.download(target, 'last.bin', third, renew)
  const closed = queue.close()
  await nextTurn()
  assert.equal(calls.length, 1)
  gate.resolve(result)
  await Promise.all([active, rejects(head, 'FT_CLOSED'), rejects(last, 'FT_CLOSED'), closed])
})

test('客户端与队列均使用全局 8 文件、32 分片预算，支持 1 至 4 片的并发请求', async () => {
  const gate = deferred()
  const { api, client, queue, calls } = fixture(() => gate.promise)
  api.TransferScheduler.configure(8, 4, 32)
  const jobs = []
  for (let i = 0; i < 9; ++i) {
    const config = { ...options, taskId: String(i), concurrency: 4 }
    jobs.push((i % 2 ? client : queue).download(target, 'file-' + i, config, renew))
  }
  await nextTurn()
  assert.equal(calls.length, 8)
  assert.deepEqual(api.TransferScheduler.stats(), { running: 8, waiting: 1, reservedRequests: 32 })
  assert.throws(() => api.TransferScheduler.configure(), /FT_BUSY/)
  gate.resolve(result)
  await Promise.all(jobs)
  assert.equal(calls.length, 9)
  assert.deepEqual(api.TransferScheduler.stats(), { running: 0, waiting: 0, reservedRequests: 0 })
})

test('上传方向满额时下载可以继续，三参数与默认值可用', async () => {
  const gate = deferred()
  const { api, client, queue, calls } = fixture(() => gate.promise)
  api.TransferScheduler.configure(8, 4, 32, 1, 2)
  const first = client.upload(target, 1, { ...options, concurrency: 4 }, renew)
  const second = queue.upload({ ...target, objectKey: 'second' }, 2, { ...other, concurrency: 3 }, renew)
  const third = client.download(target, 'third', { ...options, taskId: 'three', concurrency: 3 }, renew)
  await nextTurn()
  assert.deepEqual(calls.map(x => x.operation), ['upload', 'download'])
  assert.deepEqual(api.TransferScheduler.stats(), { running: 2, waiting: 1, reservedRequests: 7 })
  gate.resolve(result)
  await Promise.all([first, second, third])
  api.TransferScheduler.configure()
  assert.equal(await queue.upload(target, 1, { ...options, concurrency: 3 }, renew), result)
})

test('单文件立即获准时跳过 queued，续签前后依次发送 retrying 和 running，进度与状态相互独立', async () => {
  for (const which of ['client', 'queue']) {
    for (const method of ['upload', 'download']) {
      const events = []
      const env = fixture(async (attempt, progress) => {
        progress({ transferredBytes: String(attempt), confirmedBytes: '0', completed: false })
        if (attempt === 1) return expired()
        return result
      })
      const job = env[which][method](target, method === 'upload' ? 8 : 'file.bin', options, async () => {
        events.push('renew')
        return fresh
      }, e => events.push('progress-' + e.transferredBytes), state => {
        events.push(state)
        if (state === 'completed') events.push(env.api.TransferScheduler.stats().running)
        throw Error('不影响传输')
      })
      assert.equal(await job, result)
      assert.deepEqual(events, ['running', 'progress-1', 'retrying', 'renew', 'running', 'progress-2', 'completed', 0])
      await env[which].close()
    }
  }
})

test('按文件报告实际排队，上传受方向上限阻挡时下载先执行，获得名额后才转入 running', async () => {
  const gate = deferred()
  const { api, client, queue } = fixture(() => gate.promise)
  api.TransferScheduler.configure(8, 4, 32, 1, 2)
  const active = client.upload(target, 1, options, renew)
  const pendingEvents = [], immediateEvents = [], duplicateEvents = []
  const pending = queue.upload({ ...target, objectKey: 'another' }, 2, other, renew, undefined, s => pendingEvents.push(s))
  const immediate = client.download(target, 'other.bin', third, renew, undefined, s => immediateEvents.push(s))
  await rejects(queue.download(target, 'dup.bin', other, renew, undefined, s => duplicateEvents.push(s)), 'FT_BUSY')
  assert.deepEqual([pendingEvents, immediateEvents, duplicateEvents], [['queued'], ['running'], ['failed']])
  gate.resolve(result)
  await Promise.all([active, pending, immediate])
  assert.deepEqual(pendingEvents, ['queued', 'running', 'completed'])
  assert.deepEqual(immediateEvents, ['running', 'completed'])
})

test('队列等待通知中同步撤回或关闭，不会迟到运行或误报执行失败', async () => {
  for (const action of ['cancel', 'close']) {
    const gate = deferred(), events = []
    const { client, queue, calls } = fixture(() => gate.promise)
    const blocker = client.upload(target, 1, pair, renew)
    let stop
    const pending = queue.download(target, 'out', options, renew, undefined, state => {
      events.push(state)
      if (state === 'queued') {
        stop = action === 'close' ? queue.close() : queue.cancelQueued(options.directory, options.scope, options.taskId)
      }
    })
    await rejects(pending, action === 'close' ? 'FT_CLOSED' : 'FT_CANCELED')
    assert.equal(await stop, action === 'close' ? undefined : true)
    gate.resolve(result)
    await blocker
    assert.equal(calls.length, 1)
    assert.deepEqual(events, ['queued', action === 'close' ? 'closed' : 'canceled'])
  }
})

test('续签失败只有一个 failed，重试通知中关闭客户端后不再调用 renew', async () => {
  for (const closing of [false, true]) {
    const events = []
    const { client } = fixture(expired)
    let count = 0
    const promise = client.upload(target, 2, options, async () => {
      ++count
      throw Error('凭证内容不能出现在状态里')
    }, undefined, state => {
      events.push(state)
      if (closing && state === 'retrying') client.close()
    })
    await rejects(promise, closing ? 'FT_CLOSED' : 'FT_EXPIRED')
    assert.equal(count, closing ? 0 : 1)
    assert.deepEqual(events, ['running', 'retrying', closing ? 'closed' : 'failed'])
  }
})

test('托管任务按顺序报告重入暂停、恢复待办、撤回和关闭，回调异常不影响状态机', async () => {
  const { manager, tickets, admit } = managedFixture(async () => result)
  const first = [], second = [], third = []
  let paused
  const task = manager.upload(target, 1, options, undefined, false, state => {
    first.push(state)
    if (state === 'queued') paused = task.pause()
    throw Error('忽略观察者异常')
  })
  await task.ready
  await paused
  await task.pause()
  await task.close()
  await rejects(task.result, 'FT_CLOSED')
  assert.deepEqual(first, ['queued', 'paused', 'closed'])
  const resumed = manager.upload(fresh, 2, options, undefined, true, state => {
    second.push(state)
    if (state === 'completed') second.push(tickets.size)
  })
  await resumed.ready
  assert.deepEqual(second, ['paused'])
  await resumed.resume()
  admit(2)
  await resumed.result
  assert.deepEqual(second, ['paused', 'queued', 'running', 'completed', 0])
  const waiting = manager.download(target, 'sample.bin', other, undefined, false, state => third.push(state))
  await waiting.ready
  await waiting.cancel()
  await rejects(waiting.result, 'FT_CANCELED')
  assert.deepEqual(third, ['queued', 'canceled'])
})

test('直接分批传输由原生准入回调区分等待和运行，本轮片数用尽时返回 partial', async () => {
  const { api, s3 } = fixture(async () => result)
  const events = []
  const partial = { completed: false }
  s3.upload = async (_target, _fd, _options, _ca, progress, admission) => {
    admission(true)
    await nextTurn()
    admission(false)
    progress(partial)
    return partial
  }
  s3.download = async (_target, _name, _options, _ca, progress, admission) => {
    admission(false)
    progress(result)
    return result
  }
  const listener = state => events.push(state)
  const progress = () => events.push('progress')
  await api.ResumableTransfer.upload(target, 1, { ...options, maxParts: 1 }, progress, listener)
  await api.ResumableTransfer.download(target, 'file', other, progress, listener)
  assert.deepEqual(events, ['queued', 'running', 'progress', 'partial', 'running', 'progress', 'completed'])
  await rejects(api.ResumableTransfer.download(target, 'file', other, progress, 42), 'FT_INVALID')
})


test('预签名下载透传原 URL，过期续签仅换链接，复用同一票据并继续回调', async () => {
  for (const which of ['client', 'queue']) {
    const states = [], progress = []
    const env = fixture(async (attempt, notify) => {
      notify({ transferredBytes: String(attempt), confirmedBytes: '0', completed: false })
      if (attempt === 1) return expired()
      return result
    })
    const initial = { ...signed }
    const job = env[which].downloadByUrl(initial, 'sample.bin', options, async () => replacement,
      event => progress.push(event.transferredBytes), state => states.push(state))
    initial.url = 'https://unrelated.invalid/'
    assert.equal(await job, result)
    assert.deepEqual(states, ['running', 'retrying', 'running', 'completed'])
    assert.deepEqual(progress, ['1', '2'])
    assert.deepEqual(env.calls.map(c => [c.operation, c.current, c.operand, c.saved.ticket]),
      [signed, replacement].map(t => ['downloadByUrl', t, 'sample.bin', 1]))
    await env[which].close()
  }
})

test('预签名续签拒绝变更资源或降低协议，隐藏服务端异常，最多一次续签', async () => {
  const cases = [
    [async () => ({ ...signed, resourceId: 'another' }), 'FT_CHANGED', 1],
    [async () => ({ ...signed, url: 'http://a.invalid/b' }), 'FT_CHANGED', 1],
    [async () => { throw Error(signed.url) }, 'FT_EXPIRED', 1],
    [async () => replacement, 'FT_EXPIRED', 2]
  ]
  for (const [refresh, code, attempts] of cases) {
    const { client, calls, api } = fixture(expired)
    await rejects(client.downloadByUrl(signed, 'sample.bin', options, refresh), code)
    assert.equal(calls.length, attempts)
    assert.equal(api.TransferScheduler.stats().running, 0)
  }
})

test('等待预签名下载时同名普通下载也被拦截，撤回后不续签、不联网', async () => {
  const gate = deferred()
  const { client, queue, calls } = fixture(() => gate.promise)
  const first = queue.upload(target, 1, pair, renew)
  const waiting = queue.downloadByUrl(signed, 'sample.bin', options, async () => assert.fail())
  await rejects(client.download(target, 'sample.bin', third, renew), 'FT_CONFLICT')
  assert.equal(await queue.cancelQueued(options.directory, options.scope, options.taskId), true)
  await rejects(waiting, 'FT_CANCELED')
  gate.resolve(result)
  await first
  assert.deepEqual(calls.map(item => item.operation), ['upload'])
})

test('托管预签名下载只记录任务和方向，暂停后重建实例再取消只按资源标识清理', async () => {
  const { manager, controls, calls, tickets, journal, tasks } = managedFixture(() => assert.fail())
  const first = manager.downloadByUrl(signed, 'file', options)
  await first.ready
  assert.deepEqual(tickets.get(1).target, ['file'])
  assert.deepEqual(journal.get('one'), { taskId: 'one', direction: 'download', paused: false })
  await first.pause()
  await first.close()
  await rejects(first.result, 'FT_CLOSED')
  tasks.set('one', { direction: 'download', phase: 'active', intent: 'pause' })
  const restored = manager.downloadByUrl(replacement, 'file', options, undefined, true)
  await restored.ready
  await restored.cancel()
  await rejects(restored.result, 'FT_CANCELED')
  assert.deepEqual(controls, ['cancel', ['cleanupByUrl', signed.resourceId, 'one']])
  assert.deepEqual([calls.length, journal.size, tickets.size], [0, 0, 0])
})

test('单次 URL 上传仅转发 PUT 授权，按就绪、进度和取消结果通知调用方', async () => {
  const { api, s3 } = fixture(() => assert.fail('不能调用分片 API'));
  const grant = { url: signed.url, headers: ['Content-Type', 'application/pdf'] };
  const calls = [];
  s3.claim = (opts, op, path) => {
    assert.deepEqual([opts, op, path], [options, 'putUrl', signed.url.split('?')[0]]);
    return 23;
  };
  s3.cancelUrlUpload = ticket => {
    assert.equal(ticket, 23);
    return true;
  };
  s3.uploadByUrl = async (current, fd, opts, ca, report, admit) => {
    assert.deepEqual([current, fd, opts, ca()], [grant, 8, { ...options, ticket: 23 }, '/ca']);
    admit(false);
    report({ transferredBytes: '5', confirmedBytes: '0', completed: false });
    throw Error('FT_CANCELED');
  };
  const ticket = api.TransferScheduler.claimUrlUpload(options, signed.url.split('?')[0]);
  await rejects(api.UrlUpload.uploadByUrl(grant, 8, { ...options, ticket }, p => {
    calls.push([p.transferredBytes, p.confirmedBytes, api.TransferScheduler.cancelUrlUpload(ticket)]);
  }, state => calls.push(state)), 'FT_CANCELED');
  assert.deepEqual(calls, ['running', ['5', '0', true], 'canceled']);
});

"""离线模拟 UIAbility 生命周期与异步回调，真机调度能力需由 background 阶段另测。"""
import os
from pathlib import Path
import subprocess
import unittest


ROOT = Path(__file__).resolve().parents[1]


class BackgroundTests(unittest.TestCase):
    def test_lifecycle_contract(self):
        studio = Path(os.getenv("DEVECO_CONTENTS", "/Applications/DevEco-Studio.app/Contents"))
        node = studio / "tools/node/bin/node"
        loader = Path(os.getenv("DEVECO_SDK_HOME", studio / "sdk")) / "default/openharmony/ets/build-tools/ets-loader"
        if not os.access(node, os.X_OK) or not (loader / "node_modules/typescript/lib/typescript.js").is_file():
            self.skipTest("未找到 DevEco 提供的 Node 或 TypeScript")
        result = subprocess.run(
            [node, "--unhandled-rejections=strict", "-", loader.resolve()], cwd=ROOT,
            text=True, input=CONTRACT, capture_output=True, timeout=30,
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertRegex(result.stdout, r"(?m)^# pass [1-9]\d*$")


CONTRACT = r"""
const assert = require('node:assert/strict');
const {test} = require('node:test');
const ts = require(process.argv[2] + '/node_modules/typescript/lib/typescript.js');
const name = 'examples/harmony-probe/entry/src/main/ets/entryability/BackgroundTest.ets';
const src = require('node:fs').readFileSync(name, 'utf8');
const ast = ts.createSourceFile(name, src, ts.ScriptTarget.Latest, true, ts.ScriptKind.ETS);
assert.deepEqual(ast.parseDiagnostics.map(x => x.messageText), []);
const js = ts.transpileModule(src, {compilerOptions: {
  module: ts.ModuleKind.CommonJS, target: ts.ScriptTarget.ES2020
}}).outputText;
const load = require('node:vm').compileFunction(js, ['exports', 'require', 'setTimeout', 'clearTimeout', 'Date']);
const run = 'a'.repeat(32);
const phases = {mpup1:[1,3], mpup2:[4,8], mpdown1:[9,11], mpdown2:[12,18]};

async function exercise(mode) {
  let bg, requested = false, moved = false;
  let requests = 0, releases = 0, expire, now = 1000;
  const backgroundTaskManager = {
    requestSuspendDelay(reason, callback) {
      assert.ok(reason && !requested && !moved);
      ++requests;
      if (mode === 'quotaDenied') throw Error('sensitive');
      expire = callback;
      if (mode === 'synchronous') expire();
      return {requestId:mode === 'invalid' ? -1 : 83, actualDelayTime:mode === 'zero' ? 0 : 30000};
    },
    cancelSuspendDelay(id) {
      assert.equal(id, 83);
      ++releases;
      if (mode === 'releaseFailure') throw Error('sensitive');
    }
  };
  const calls = [], api = {}, timers = new Set();
  const set = (fn, ms) => {
    const id = setTimeout(() => { timers.delete(id); fn(); }, ms === 400 ? 0 : 30);
    timers.add(id);
    return id;
  };
  const clear = id => { timers.delete(id); clearTimeout(id); };
  const multipartTest = async (dir, id, phase, emit) => {
    assert.equal(dir, '/sandbox');
    assert.equal(id, run);
    assert.ok(moved && requested);
    calls.push(phase);
    const [first, last] = phases[phase];
    for (let n = first; n <= last; ++n) {
      if (n === 5 && mode === 'returned') { bg.onForeground(); bg.onBackground(); }
      if (n === 5 && mode === 'expired') { expire(); assert.equal(releases, 1); }
      if (n === 9 && mode === 'clock') now += 30000;
      if (n === 18 && mode === 'late') expire();
      if (n === 6 && mode === 'throw') throw Error('sensitive');
      if (n === 10 && mode === 'lost') continue;
      if (n === 12 && mode === 'failed') return 'FAIL step=mp_reopen';
      emit(n);
    }
    return 'PASS mock';
  };
  load(api, () => ({multipartTest, backgroundTaskManager}), set, clear, { now: () => now });
  bg = new api.BackgroundTest();
  const ctx = { filesDir: '/sandbox', moveAbilityToBackground() {
    const notify = () => { moved = true; bg.onBackground(); };
    if (mode === 'denied') throw Error('sensitive');
    if (mode === 'before') setTimeout(notify, 1);
    else if (mode !== 'timeout') notify();
    if (mode === 'rejected') return Promise.reject(Error('sensitive'));
    if (mode === 'stalled') return new Promise(() => {});
    return Promise.resolve().then(() => { requested = true; });
  }};
  if (mode === 'before') bg.onForeground();
  const pending = bg.run(ctx, run);
  if (mode !== 'before' && mode !== 'noinit') bg.onForeground();
  const value = await pending;
  assert.equal(timers.size, 0);
  assert.equal(await bg.run(ctx, run), 'FAIL step=bg_input');
  assert.equal(requests, mode === 'noinit' ? 0 : 1);
  assert.equal(releases, ['noinit','quotaDenied','invalid'].includes(mode) ? 0 : 1);
  return {calls, value};
}

test('后台通知早于或晚于切换请求完成时均需等待两者，然后执行全部传输', async () => {
  for (const mode of ['before','after']) {
    assert.deepEqual(await exercise(mode), {calls:Object.keys(phases),
      value:'PASS background=1 callbacks=12 verified=13631488 ack=2'});
  }
});

test('未进入前台、切换失败、通知缺失、调用超时均不得发起传输', async () => {
  assert.deepEqual(await exercise('noinit'), {calls:[], value:'FAIL step=bg_foreground'});
  for (const mode of ['denied','rejected','timeout','stalled']) {
    assert.deepEqual(await exercise(mode), {calls:[], value:'FAIL step=bg_switch'});
  }
});

test('短暂回前台、事件缺失、传输失败即停止后续阶段', async () => {
  assert.deepEqual(await exercise('returned'), {calls:['mpup1','mpup2'], value:'FAIL step=bg_interrupted'});
  assert.deepEqual(await exercise('lost'), {calls:['mpup1','mpup2','mpdown1'], value:'FAIL step=bg_events'});
  assert.equal((await exercise('failed')).value, 'FAIL step=mp_reopen');
});

test('申请拒绝、无效请求或无可用时间不得开始，过期后不再发起新阶段', async () => {
  for (const mode of ['quotaDenied','invalid','zero']) {
    assert.deepEqual(await exercise(mode), {calls:[], value:'FAIL step=bg_quota'});
  }
  assert.deepEqual(await exercise('synchronous'), {calls:[], value:'FAIL step=bg_expired'});
  assert.deepEqual(await exercise('expired'), {calls:['mpup1','mpup2'], value:'FAIL step=bg_expired'});
  assert.deepEqual(await exercise('clock'), {calls:['mpup1','mpup2','mpdown1'], value:'FAIL step=bg_expired'});
  assert.equal((await exercise('late')).value, 'FAIL step=bg_expired');
});

test('正常、异常和超时路径至多释放一次，释放失败不能报告成功', async () => {
  assert.equal((await exercise('throw')).value, 'FAIL step=bg_worker');
  assert.deepEqual(await exercise('releaseFailure'), {calls:Object.keys(phases), value:'FAIL step=bg_release'});
});
"""


if __name__ == "__main__":
    unittest.main()

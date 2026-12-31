"""离线检查 Harmony 演示记录、跨进程阶段衔接与组件回放。"""
import os
from pathlib import Path
import subprocess
import unittest


ROOT = Path(__file__).resolve().parents[1]


class HarmonyFlowTests(unittest.TestCase):
    def test_flow_contract(self):
        studio = Path(os.getenv("DEVECO_CONTENTS", "/Applications/DevEco-Studio.app/Contents"))
        loader = Path(os.getenv("DEVECO_SDK_HOME", studio / "sdk")) / "default/openharmony/ets/build-tools/ets-loader"
        node = studio / "tools/node/bin/node"
        if not node.is_file() or not os.access(node, os.X_OK):
            self.skipTest("未找到 DevEco 自带的 Node，请检查 DEVECO_CONTENTS")
        if not (loader / "node_modules/typescript/lib/typescript.js").is_file():
            self.skipTest("未找到 DevEco 自带的 TypeScript，请检查 DEVECO_SDK_HOME")
        result = subprocess.run(
            [node, "--unhandled-rejections=strict", "-", loader.resolve()], cwd=ROOT,
            input=CONTRACT, text=True, capture_output=True, timeout=30,
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertRegex(result.stdout, r"(?m)^# pass [1-9]\d*$", "Node 未报告任何通过的演示用例")


CONTRACT = r"""
const assert = require('node:assert/strict');
const { test } = require('node:test');
const { readFileSync } = require('node:fs');
const { compileFunction } = require('node:vm');
const loader = process.argv[2];
const ts = require(loader + '/node_modules/typescript/lib/typescript.js');
const root = 'examples/harmony-probe/entry/src/main/ets/';
const options = ts.readConfigFile(loader + '/tsconfig.json', ts.sys.readFile).config.compilerOptions;

function load(file, globals, panel = false) {
  const src = readFileSync(root + file, 'utf8');
  const ast = ts.createSourceFile(file, src, ts.ScriptTarget.Latest, true, ts.ScriptKind.ETS, options);
  assert.deepEqual(ast.parseDiagnostics.map(d => d.messageText), []);
  // 先用 ArkUI 配置解析完整组件，再剥离声明式布局和装饰器，只运行原文件的状态方法。
  const code = panel ? src.split('@Builder')[0].replace('@Component', '').replace('export struct', 'export class')
    .replace(/@(StorageLink|Watch)\('[A-Za-z]+'\)|@State/g, '') + '}' : src;
  const js = ts.transpileModule(code, { compilerOptions: { target: ts.ScriptTarget.ES2020,
    module: ts.ModuleKind.CommonJS } }).outputText;
  const api = {};
  compileFunction(js, ['exports', ...Object.keys(globals)], { filename: file })(api, ...Object.values(globals));
  return api;
}

test('进度按实际步骤更新，回放可暂停、续播、销毁，不能超出已有记录', () => {
  let tick;
  const { FlowPanel } = load('pages/FlowPanel.ets', {
    setInterval(fn, ms) { assert.equal(ms, 1300); tick = fn; return 1; },
    clearInterval() { tick = undefined; },
  }, true);
  const panel = new FlowPanel();
  const mib = [0, 0, 5, 5, 5, 5, 10, 13, 13];
  for (let i = 0; i < 20; ++i) {
    panel.step = i;
    assert.equal(panel.frameIndex(), i);
    assert.equal(panel.confirmed(true), mib[Math.min(i, 8)]);
    assert.equal(panel.confirmed(false), mib[Math.max(0, Math.min(i - 8, 8))]);
    assert.equal(panel.canReview(), i === 19);
    if (i === 7) assert.equal(panel.phaseLabel(true), '等待合并');
    if (i === 15) assert.equal(panel.phaseLabel(false), '等待发布');
  }
  panel.togglePlay();
  assert.equal(panel.frameIndex(), 0);
  tick(); tick(); panel.togglePlay();
  assert.equal(tick, undefined);
  assert.equal(panel.frameIndex(), 2);
  panel.togglePlay();
  for (let i = 3; i <= 19; ++i) { tick(); assert.equal(panel.frameIndex(), i); }
  assert.equal(tick, undefined);
  panel.seek(11);
  assert.equal(panel.phaseLabel(false), '已暂停');
  panel.togglePlay();
  panel.aboutToDisappear();
  assert.equal(tick, undefined);
  assert.equal(panel.step, 19);
  panel.replay = true; panel.step = 10; panel.resetView(); panel.seek(12);
  assert.equal(panel.frameIndex(), 10);
  panel.failed = true; panel.resetView(); panel.togglePlay();
  assert.equal(tick, undefined);
  assert.equal(panel.mode(), '已中断');
});

const run = 'a'.repeat(32);
const stages = [
  ['flowup1', 'mpup1', [1, 2, 3]], ['flowup2', 'mpup2', [4, 5, 6, 7, 8]],
  ['flowdown1', 'mpdown1', [9, 10, 11]], ['flowdown2', 'mpdown2', [12, 13, 14, 15, 16, 17, 18]],
  ['flowclean', 'cleanup', []],
];

// 每次重建运行环境，仅偏好数据跨阶段保留。用手动通知替代网络请求，跳过界面展示延时。
function start(db, events = [], result = 'PASS mock') {
  const calls = [], logged = [], ui = { flowActive: true };
  const modules = {
    '@kit.ArkData': { preferences: { getPreferencesSync: () => ({
      getSync: (key, fallback) => db[key] ?? fallback,
      putSync: (key, value) => { db[key] = value; }, flush: async () => {},
    }) } },
    '@kit.PerformanceAnalysisKit': { hilog: { info: (_, tag, fmt, id, phase, step) => logged.push(Number(step)) } },
    'libs3probe.so': { default: { verify: async (_, id, op) => { calls.push([id, op]); return result; } } },
    './MultipartTest': { multipartTest: async (_, id, op, record) => {
      calls.push([id, op]); events.forEach(record); return result;
    } },
  };
  const api = load('entryability/FlowRun.ets', {
    require: name => modules[name], setTimeout: fn => fn(),
    AppStorage: { setOrCreate: (key, value) => { ui[key] = value; } },
  });
  const context = { filesDir: '/sandbox' };
  return { calls, logged, ui, show: phase => api.showFlow(context, run, phase), available: () => api.hasFlow(context) };
}

test('五个阶段跨重启衔接，只在清理成功后允许完整回放', async () => {
  const db = {}, all = [];
  for (const [phase, op, events] of stages) {
    const h = start(db, events);
    assert.equal(await h.show(phase), 'PASS mock');
    assert.deepEqual(h.calls, [[run, op]]);
    all.push(...h.logged);
    assert.deepEqual(db, { run, step: all.length - 1 });
    assert.equal(h.ui.flowStep, db.step);
    assert.equal(h.ui.flowError, false);
    assert.equal(h.available(), op === 'cleanup');
    assert.equal(h.ui.flowActive, op !== 'cleanup');
  }
  assert.deepEqual(all, Array.from({ length: 20 }, (_, i) => i));
});

test('缺失、重复、倒序和越界回调均不得用成功结果补报', async () => {
  for (const [events, accepted] of [[[1, 2], 2], [[1, 1, 2, 3], 1], [[2, 1, 3], 0], [[1, 2, 3, 4], 3]]) {
    const db = {};
    const h = start(db, events);
    assert.equal(await h.show('flowup1'), 'FAIL step=flow_events');
    assert.deepEqual(h.logged, [0, 1, 2, 3].slice(0, accepted + 1));
    assert.equal(db.step, -1);
    assert.equal(h.ui.flowError, true);
    assert.equal(h.ui.flowActive, false);
  }
});

test('错误轮次、越级和未知阶段不能调用传输或覆盖已有记录', async () => {
  for (const db of [{ run: 'b'.repeat(32), step: 3 }, { run, step: 8 }]) {
    const saved = { ...db };
    const h = start(db);
    assert.equal(await h.show('flowup2'), 'FAIL step=flow_order');
    assert.equal(await h.show('unknown'), 'FAIL step=flow_input');
    assert.deepEqual(h.calls, []);
    assert.deepEqual(db, saved);
  }
});

test('核验中断或轮次不匹配仍执行本轮清理，不补报完成', async () => {
  const db = { run, step: 11 };
  const h = start(db, [12, 13, 14, 15, 16], 'FAIL step=mp_compare');
  assert.equal(await h.show('flowdown2'), 'FAIL step=mp_compare');
  assert.deepEqual(h.logged, [12, 13, 14, 15, 16]);
  assert.equal(db.step, 11);
  for (const saved of [db, { run: 'b'.repeat(32), step: 18 }]) {
    const clean = start(saved);
    assert.equal(await clean.show('flowclean'), 'PASS mock');
    assert.deepEqual(clean.calls, [[run, 'cleanup']]);
    assert.deepEqual(clean.logged, []);
    assert.equal(clean.available(), false);
    assert.equal(clean.ui.flowError, true);
  }
});

test('清理失败保留先前断点，偏好存储不可读时仍尝试清理', async () => {
  const db = { run, step: 18 };
  const h = start(db, [], 'FAIL step=cleanup');
  assert.equal(await h.show('flowclean'), 'FAIL step=cleanup');
  assert.equal(db.step, 18);
  assert.equal(h.ui.flowError, true);
  assert.deepEqual(h.logged, []);
  const broken = start(null);
  assert.equal(await broken.show('flowclean'), 'PASS mock');
  assert.deepEqual(broken.calls, [[run, 'cleanup']]);
  assert.equal(broken.available(), false);
});
"""


if __name__ == "__main__":
    unittest.main()

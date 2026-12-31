import { common } from '@kit.AbilityKit';
import { preferences } from '@kit.ArkData';
import { hilog } from '@kit.PerformanceAnalysisKit';
import s3probe from 'libs3probe.so';
import { multipartTest } from './MultipartTest';

// 用独立的偏好文件衔接几次重启。只保存演示轮次与已通过的步骤，不保存文件或临时凭证。
// 每一段的结束都以真实接口返回值和任务库复查为准，进度只来自 SDK 的 onProgress。
const STORE = 's3_flow_v1';
const PHASES: string[] = ['flowup1', 'flowup2', 'flowdown1', 'flowdown2', 'flowclean'];
const OPERATIONS: string[] = ['mpup1', 'mpup2', 'mpdown1', 'mpdown2', 'cleanup'];
const BOUNDARIES: number[] = [-1, 3, 8, 11, 18, 19];

export function hasFlow(context: common.UIAbilityContext): boolean {
  try {
    const state = preferences.getPreferencesSync(context, { name: STORE });
    return state.getSync('step', -1) === 19;
  } catch {
    return false;
  }
}

export function isFlow(phase: string): boolean {
  return PHASES.includes(phase);
}

// 给观众留出查看断点和核验结果的时间。不会插值、推算或提前发送任何进度事件。
function hold(ms: number): Promise<void> {
  return new Promise<void>((resolve) => {
    setTimeout(() => resolve(), ms);
  });
}

export async function showFlow(context: common.UIAbilityContext, run: string, phase: string): Promise<string> {
  const stage = PHASES.indexOf(phase);
  if (stage < 0) return 'FAIL step=flow_input';
  const cleaning = phase === 'flowclean';
  let passed = false;
  let cleaned = false;
  try {
    const state = preferences.getPreferencesSync(context, { name: STORE });
    const sameRun = state.getSync('run', '') === run;
    let current = stage === 0 || !sameRun ? -1 : state.getSync('step', -1) as number;
    const ready = current === BOUNDARIES[stage];
    AppStorage.setOrCreate('flowVisible', true);
    AppStorage.setOrCreate('flowStep', current);
    AppStorage.setOrCreate('flowError', !ready);
    if (stage === 0) {
      state.putSync('run', run);
      state.putSync('step', -1);
      await state.flush();
    }
    if (!ready && !cleaning) return 'FAIL step=flow_order';

    // 不允许以阶段结果倒推出回调。缺失、重复或倒序的通知会导致本轮失败。
    let valid = true;
    const record = (index: number): void => {
      if (!valid || index !== current + 1 || index > BOUNDARIES[stage + 1]) {
        valid = false;
        return;
      }
      current = index;
      AppStorage.setOrCreate('flowStep', current);
      hilog.info(0, 'S3Flow', 'S3FLOW %{public}s %{public}s %{public}s %{public}s',
        run, phase, index.toString(), Date.now().toString());
    };
    let result: string;
    if (cleaning) {
      result = await s3probe.verify(context.filesDir, run, 'cleanup');
      cleaned = true;
      if (!ready || !result.startsWith('PASS ')) return result;
      record(19);
    } else {
      if (stage === 0) record(0);
      await hold(stage === 0 ? 900 : 450);
      result = await multipartTest(context.filesDir, run, OPERATIONS[stage], record);
      if (!result.startsWith('PASS ')) return result;
    }
    if (!valid || current !== BOUNDARIES[stage + 1]) return 'FAIL step=flow_events';
    state.putSync('step', current);
    await state.flush();
    if (!cleaning) await hold(1500);
    else AppStorage.setOrCreate('flowAvailable', true);
    passed = true;
    return result;
  } catch {
    // 即使演示页状态损坏，仍尝试释放本轮的测试对象与临时文件。
    if (cleaning && !cleaned) return s3probe.verify(context.filesDir, run, 'cleanup');
    return 'FAIL step=flow_state';
  } finally {
    if (!passed) AppStorage.setOrCreate('flowError', true);
    if (cleaning || !passed) AppStorage.setOrCreate('flowActive', false);
  }
}

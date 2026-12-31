import { common } from '@kit.AbilityKit';
import { backgroundTaskManager } from '@kit.BackgroundTasksKit';
import { multipartTest } from './MultipartTest';

// 由宿主在前台申请一次短时任务，不续期、不请求长时任务权限。SDK 不管理系统后台额度。
// 所有阶段共用一个新轮次，测试完成或失败后均由运行器启动独立的 cleanup 阶段。
const PHASES: string[] = ['mpup1', 'mpup2', 'mpdown1', 'mpdown2'];
const LAST_EVENT: number[] = [3, 8, 11, 18];
const PROGRESS_EVENTS: number[] = [1, 2, 5, 6, 7, 8, 9, 10, 13, 14, 15, 16];

export class BackgroundTest {
  private foreground: boolean = false;
  private generation: number = 0;
  private started: boolean = false;
  private notify?: () => void;

  onForeground(): void {
    this.foreground = true;
    ++this.generation;
    if (this.notify !== undefined) this.notify();
  }

  onBackground(): void {
    this.foreground = false;
    ++this.generation;
    if (this.notify !== undefined) this.notify();
  }

  // 首先等待前台生命周期。请求转后台时，系统调用成功和 onBackground 到达的先后顺序均可。
  private waitForState(context?: common.UIAbilityContext): Promise<boolean> {
    const entering = context !== undefined;
    const expected = this.generation + 1;
    return new Promise<boolean>((resolve) => {
      let timer = -1;
      let done = false;
      let accepted = !entering;
      const finish = (ok: boolean): void => {
        if (done) return;
        done = true;
        clearTimeout(timer);
        this.notify = undefined;
        resolve(ok);
      };
      const check = (): void => {
        if (this.generation > expected) finish(false);
        else if (this.generation === expected && accepted) finish(this.foreground !== entering);
      };
      timer = setTimeout(() => finish(false), 8000);
      this.notify = check;
      if (context !== undefined) {
        try {
          context.moveAbilityToBackground().then(() => {
            accepted = true;
            check();
          }).catch(() => finish(false));
        } catch {
          finish(false);
        }
      }
    });
  }

  /** 冷启动后仅允许一次切换。期间即使只短暂回到前台也不能认定为后台完成。 */
  async run(context: common.UIAbilityContext, run: string): Promise<string> {
    if (this.started || !/^[a-f0-9]{32}$/.test(run)) return 'FAIL step=bg_input';
    this.started = true;
    if (!this.foreground && !await this.waitForState()) return 'FAIL step=bg_foreground';
    // 在 onForeground 返回后留出窗口启动时间，避免在启动栈内发起后台切换。
    const initial = this.generation;
    await new Promise<void>((resolve) => { setTimeout(() => resolve(), 400); });
    if (!this.foreground || this.generation !== initial) return 'FAIL step=bg_switch';
    let requestId = -1;
    let expired = false;
    let released = false;
    let releaseFailed = false;
    const release = (): void => {
      if (requestId < 0 || released) return;
      released = true;
      try {
        backgroundTaskManager.cancelSuspendDelay(requestId);
      } catch {
        releaseFailed = true;
      }
    };
    let result = 'FAIL step=bg_quota';
    const start = Date.now();
    let deadline = start;
    const valid = (): boolean => {
      const now = Date.now();
      return !expired && now >= start && now < deadline;
    };
    try {
      const grant = backgroundTaskManager.requestSuspendDelay('完成本轮 S3 合成文件传输验证', () => {
        // 到期通知可能早于当前原生调用返回。立即释放额度，不再调度下一阶段。
        expired = true;
        release();
      });
      if (Number.isSafeInteger(grant.requestId) && grant.requestId >= 0) {
        requestId = grant.requestId;
        if (Number.isSafeInteger(grant.actualDelayTime) && grant.actualDelayTime > 0) {
          deadline = start + grant.actualDelayTime;
          result = 'FAIL step=bg_worker';
          if (valid()) result = await this.transfer(context, run, initial, valid);
          if (!valid()) result = 'FAIL step=bg_expired';
        }
      }
    } catch {
      // 申请或传输异常保留固定失败码，禁止透出系统错误文本。
    } finally {
      release();
    }
    if (releaseFailed) return 'FAIL step=bg_release';
    if (result.startsWith('PASS ') && !valid()) return 'FAIL step=bg_expired';
    return result;
  }

  private async transfer(context: common.UIAbilityContext, run: string, initial: number,
    withinQuota: () => boolean): Promise<string> {
    if (!await this.waitForState(context)) return 'FAIL step=bg_switch';
    const inBackground = (): boolean => withinQuota() && !this.foreground && this.generation === initial + 1;
    let last = 0;
    let callbacks = 0;
    let valid = true;
    // multipartTest 每个进度事件已经检查实际字节与完成状态。其余事件包含断点、SHA-256 和结果确认。
    const observe = (index: number): void => {
      if (!inBackground() || index !== last + 1) valid = false;
      if (PROGRESS_EVENTS.includes(index)) ++callbacks;
      last = index;
    };
    for (let i = 0; i < PHASES.length; ++i) {
      if (!inBackground()) return 'FAIL step=bg_interrupted';
      const result = await multipartTest(context.filesDir, run, PHASES[i], observe);
      if (!result.startsWith('PASS ')) return result;
      if (!inBackground()) return 'FAIL step=bg_interrupted';
      if (!valid || last !== LAST_EVENT[i]) return 'FAIL step=bg_events';
    }
    if (callbacks !== PROGRESS_EVENTS.length) return 'FAIL step=bg_callbacks';
    return 'PASS background=1 callbacks=' + callbacks + ' verified=13631488 ack=2';
  }
}

import { UIAbility, Want } from '@kit.AbilityKit';
import { window } from '@kit.ArkUI';
import { smallTest } from './SmallTest';
import { multipartTest } from './MultipartTest';
import { BackgroundTest } from './BackgroundTest';
import { queueTest } from './QueueTest';
import { faultTest } from './FaultTest';
import { hasFlow, isFlow, showFlow } from './FlowRun';
import s3probe from 'libs3probe.so';
import { TransferStore } from 'aws-s3-file-transfer';
import { hilog } from '@kit.PerformanceAnalysisKit';

export default class EntryAbility extends UIAbility {
  private flowRun: string = '';
  private flowPhase: string = '';

  private backgroundTest: BackgroundTest = new BackgroundTest();

  onForeground(): void {
    this.backgroundTest.onForeground();
  }

  onBackground(): void {
    this.backgroundTest.onBackground();
  }

  onCreate(want: Want): void {
    // 运行器每个阶段重新启动进程。仅接受本测试约定的轮次格式和阶段名。
    const run = want.parameters?.['probeRun'];
    const phase = want.parameters?.['probeStage'];
    if (typeof run === 'string' && /^[a-f0-9]{32}$/.test(run) && typeof phase === 'string' && isFlow(phase)) {
      // 演示须等界面载入再开始，避免页面错过快速的首片回调。
      this.flowRun = run;
      this.flowPhase = phase;
      AppStorage.setOrCreate('flowVisible', true);
      AppStorage.setOrCreate('flowActive', true);
      return;
    }
    AppStorage.setOrCreate('flowAvailable', hasFlow(this.context));
    if (typeof run !== 'string' || typeof phase !== 'string' || !/^[a-f0-9]{32}$/.test(run) ||
      !/^(host1|host2|hostclean|identity|roundtrip|upload1|upload2|download1|download2|faults|refresh|pause|resume|abort|reconnect|small|mpup1|mpup2|mpdown1|mpdown2|mpcontrol|mpverify|mpfault|qseed|qrun|background|store1|store2|store3|large|huge|cleanup)$/.test(phase)) {
      return;
    }
    this.verify(run, phase);
  }

  private async verify(run: string, phase: string): Promise<void> {
    let result = 'FAIL step=napi';
    try {
      if (phase === 'store2' || phase === 'store3') {
        // 两次重启均须读到相同的待确认结果，另一作用域的待确认列表应始终为空。
        const dir = this.context.filesDir + '/verify-' + run + '.part.tasks';
        const tasks = await TransferStore.pending(dir, 'a');
        const other = await TransferStore.pending(dir, 'b');
        if (tasks.length !== 2 || tasks[0] !== run || tasks[1] !== run + '-download' || other.length !== 0) {
          throw new Error('unexpected pending results');
        }
        for (const id of tasks) {
          const item = await TransferStore.get(dir, 'a', id);
          if (item.taskId !== id || item.resourceId !== 'synthetic' || item.phase !== 'succeeded' ||
            item.direction !== (id === run ? 'upload' : 'download') || !item.pendingAck ||
            item.totalBytes !== '13631488' || item.confirmedBytes !== item.totalBytes || !item.resultId.length) {
            throw new Error('unexpected snapshot');
          }
        }
        if (phase === 'store3') {
          // 重复确认模拟业务回调重放。待确认标记应清除，成功结果仍能查询。
          for (const task of tasks) {
            await TransferStore.acknowledge(dir, 'a', task);
            await TransferStore.acknowledge(dir, 'a', task);
            const confirmed = await TransferStore.get(dir, 'a', task);
            if (confirmed.pendingAck || confirmed.phase !== 'succeeded' || !confirmed.resultId.length) {
              throw new Error('unexpected state after ack');
            }
          }
          if ((await TransferStore.pending(dir, 'a')).length !== 0) {
            throw new Error('pending after ack');
          }
        }
      }
      if (isFlow(phase)) {
        result = await showFlow(this.context, run, phase);
      } else if (phase === 'background') {
        result = await this.backgroundTest.run(this.context, run);
      } else if (phase === 'qseed' || phase === 'qrun') {
        result = await queueTest(this.context.filesDir, run, phase);
      } else if (phase === 'small') {
        result = await smallTest(this.context.filesDir, run);
      } else if (phase === 'mpfault') {
        result = await faultTest(this.context.filesDir, run);
      } else if (phase.startsWith('mp')) {
        result = await multipartTest(this.context.filesDir, run, phase);
      } else {
        result = await s3probe.verify(this.context.filesDir, run, phase);
      }
    } catch {
      result = 'FAIL step=worker';
    }
    hilog.info(0, 'S3Verify', 'S3VERIFY %{public}s %{public}s %{public}s', run, phase, result);
    if (!isFlow(phase)) AppStorage.setOrCreate('s3Result', phase + ' · ' + result);
  }

  async onWindowStageCreate(stage: window.WindowStage): Promise<void> {
    try {
      await stage.loadContent('pages/Index');
    } catch {
      hilog.error(0x0000, 'S3Probe', 'Unable to load the diagnostics page.');
      if (this.flowPhase !== 'flowclean') return;
    }
    if (this.flowPhase.length > 0) {
      const phase = this.flowPhase;
      this.flowPhase = '';
      await this.verify(this.flowRun, phase);
    }
  }
}

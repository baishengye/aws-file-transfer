import { common } from '@kit.AbilityKit';
import { picker } from '@kit.CoreFileKit';
import { initialManualState, ManualState, ManualTransfer } from '../entryability/ManualTransfer';

const INK = '#142D4E';
const MUTED = '#516685';
const BLUE = '#225FDA';
const TEAL = '#00776A';
const PALE = '#E9F0FE';

function readable(bytes: number): string {
  if (bytes < 1024) return Math.round(bytes).toString() + ' B';
  const unit = bytes < 1048576 ? 1024 : bytes < 1073741824 ? 1048576 : 1073741824;
  const value = bytes / unit;
  return value.toFixed(Number.isInteger(value) ? 0 : 2) + (unit === 1024 ? ' KiB' : unit === 1048576 ? ' MiB' : ' GiB');
}

function eta(seconds: number | null): string {
  if (seconds === null) return '—';
  if (seconds < 60) return seconds.toString() + ' 秒';
  return Math.floor(seconds / 60).toString() + ' 分 ' + (seconds % 60).toString() + ' 秒';
}

function percent(bytes: number, total: number): number {
  return total > 0 ? 100 * bytes / total : 0;
}

@Component
export struct ManualPanel {
  onTools: () => void = () => {};
  @State private view: ManualState = initialManualState();
  @State private selecting: boolean = false;
  @State private pickerError: string = '';
  private session?: ManualTransfer;

  aboutToAppear(): void {
    const host = this.getUIContext().getHostContext() as common.UIAbilityContext;
    this.session = new ManualTransfer(host.filesDir, (value: ManualState): void => { this.view = value; });
  }

  aboutToDisappear(): void {
    this.session?.dispose();
    this.session = undefined;
  }

  private blocked(): boolean {
    return this.selecting || this.view.busy;
  }

  private async pick(): Promise<void> {
    if (this.blocked() || this.view.selected) return;
    this.selecting = true;
    this.pickerError = '';
    const active = this.session;
    try {
      const host = this.getUIContext().getHostContext() as common.UIAbilityContext;
      const options = new picker.DocumentSelectOptions();
      options.maxSelectNumber = 1;
      const items = await new picker.DocumentViewPicker(host).select(options);
      if (items.length === 1 && this.session === active) {
        await active?.select(items[0]);
      }
    } catch {
      if (this.session === active) this.pickerError = '未选择文件，可以重新选择或生成示例。';
    } finally {
      if (this.session === active) this.selecting = false;
    }
  }

  @Builder
  private destination() {
    Column({ space: 9 }) {
      Row({ space: 4 }) {
        Button('MinIO Play').id('manualPlay').layoutWeight(1).height(40).borderRadius(10)
          .fontSize(15).fontColor(this.view.usePlay ? '#FFFFFF' : MUTED)
          .backgroundColor(this.view.usePlay ? BLUE : '#FFFFFF')
          .enabled(!this.blocked() && !this.view.selected)
          .onClick(() => {
            this.pickerError = '';
            this.session?.setPublic(true);
          })
        Button('USB 本地').id('manualLocal').layoutWeight(1).height(40).borderRadius(10)
          .fontSize(15).fontColor(this.view.usePlay ? MUTED : '#FFFFFF')
          .backgroundColor(this.view.usePlay ? '#FFFFFF' : BLUE)
          .enabled(!this.blocked() && !this.view.selected)
          .onClick(() => {
            this.pickerError = '';
            this.session?.setPublic(false);
          })
      }.width('100%').padding(4).backgroundColor('#FFFFFF').borderRadius(14)
      if (this.view.usePlay) {
        Text('文件将公开，请只选择可公开的测试文件。').id('manualPublicNotice')
          .fontSize(15).lineHeight(21).fontWeight(FontWeight.Medium).fontColor('#A1382B').width('100%')
        Text('点「开始上传」后，手机将直连 play.min.io，无需连接电脑。')
          .fontSize(14).lineHeight(20).fontColor(MUTED).width('100%')
      } else {
        Text('点「开始上传」后，文件将经 USB 发往所连接 Mac 的临时 S3 服务。')
          .fontSize(14).lineHeight(21).fontColor(MUTED).width('100%')
      }
    }.width('100%')
  }

  @Builder
  private sourceCard() {
    Column({ space: 10 }) {
      if (this.view.selected) {
        Text(this.view.name).id('manualFilename').fontSize(17).fontWeight(FontWeight.Medium)
          .fontColor(INK).maxLines(2).textOverflow({ overflow: TextOverflow.Ellipsis }).width('100%')
        Text(readable(this.view.total) + '   ·   上传 ' + Math.ceil(this.view.total / 5242880).toString() + ' 个分片')
          .fontSize(14).fontColor(MUTED)
      } else {
        Text(this.view.usePlay ? '选择可公开的测试文件' : '选择非敏感测试文件')
          .fontWeight(FontWeight.Medium).fontSize(17).fontColor(INK)
        Text('也可以在手机上生成 13 MiB 示例文件，体验 3 个分片的上传。')
          .fontSize(14).lineHeight(21).fontColor(MUTED)
        Row({ space: 10 }) {
          Button('选择文件').id('manualSelect').layoutWeight(1).height(46).borderRadius(12)
            .fontSize(16).backgroundColor(BLUE).enabled(!this.blocked()).onClick(() => { this.pick(); })
          Button('生成示例').id('manualGenerate').layoutWeight(1).height(46).borderRadius(12)
            .fontSize(16).fontColor(BLUE).backgroundColor(PALE).enabled(!this.blocked())
            .onClick(() => {
              this.pickerError = '';
              this.session?.generate();
            })
        }.width('100%')
      }
    }.width('100%').padding(18).borderRadius(18).backgroundColor('#FFFFFF').alignItems(HorizontalAlign.Start)
  }

  // @Builder 按值传参只保留初始值。只传固定方向，变化的指标由组件直接读取 @State。
  @Builder
  private meter(upload: boolean) {
    Column({ space: 7 }) {
      Row({ space: 8 }) {
        Text(upload ? '上传' : '下载').fontSize(15).fontColor(INK).fontWeight(FontWeight.Medium)
        Text(readable(upload ? this.view.sent : this.view.received) + ' / ' +
          (this.view.total === 0 ? '—' : readable(this.view.total)))
          .id(upload ? 'manualUploadBytes' : 'manualDownloadBytes').fontSize(13).fontColor(MUTED).layoutWeight(1)
        Text(Math.floor(percent(upload ? this.view.sent : this.view.received, this.view.total)).toString() + '%')
          .id(upload ? 'manualUploadPercent' : 'manualDownloadPercent')
          .fontSize(17).fontColor(upload ? BLUE : TEAL).fontWeight(FontWeight.Bold)
      }.width('100%')
      Progress({ value: percent(upload ? this.view.sent : this.view.received, this.view.total),
        total: 100, type: ProgressType.Linear })
        .id(upload ? 'manualUploadBar' : 'manualDownloadBar')
        .style({ strokeWidth: 8, enableSmoothEffect: false }).color(upload ? BLUE : TEAL)
        .backgroundColor('#E6EDF6').width('100%')
    }.width('100%')
  }

  @Builder
  private transferCard() {
    Column({ space: 16 }) {
      Row({ space: 9 }) {
        if (this.view.busy) {
          LoadingProgress().width(20).height(20).color(BLUE)
        }
        Text(this.selecting && !this.view.busy ? '等待选择' : this.view.status).id('manualStatus')
          .fontSize(19).fontWeight(FontWeight.Bold).fontColor(this.view.verified ? TEAL : INK).layoutWeight(1)
      }.width('100%')
      this.meter(true)
      this.meter(false)
      Row({ space: 8 }) {
        Column({ space: 4 }) {
          Text(this.view.downloading ? '平均下载速度' : '平均上传速度').fontSize(12).fontColor(MUTED)
          Text(this.view.speed === null ? '—' : readable(this.view.speed) + '/s')
            .id('manualSpeed').fontSize(15).fontWeight(FontWeight.Medium).fontColor(INK)
        }.alignItems(HorizontalAlign.Start).layoutWeight(1)
        Column({ space: 4 }) {
          Text('预计剩余时间').fontSize(12).fontColor(MUTED)
          Text(eta(this.view.remaining)).id('manualEta').fontSize(15).fontWeight(FontWeight.Medium).fontColor(INK)
        }.alignItems(HorizontalAlign.Start).layoutWeight(1)
      }.width('100%')
      if (this.view.error.length > 0 || this.pickerError.length > 0) {
        Text(this.pickerError || this.view.error).id('manualError').fontSize(14).lineHeight(21)
          .fontColor('#A1382B').width('100%')
      }
      if (this.view.verified) {
        Text(this.view.error.length > 0 || this.view.busy ? '下载内容与原文件一致。' : '下载内容与原文件一致。本轮临时数据已清理。')
          .id('manualResult').fontColor(TEAL).fontSize(14).lineHeight(21)
      } else if (this.view.cleanupPending) {
        Text('本轮仅可继续清理。').fontColor(MUTED).fontSize(14)
      } else if (this.view.uploaded) {
        Button(this.view.error.length > 0 ? '重试下载校验' : '下载并校验').id('manualDownload').height(48)
          .width('100%').borderRadius(12).backgroundColor(BLUE).enabled(!this.blocked())
          .onClick(() => { this.session?.download(); })
      } else {
        Button(this.view.uncertain ? '核实上传结果' :
          this.view.selected && this.view.error.length > 0 ? '重试上传' : '开始上传').id('manualUpload')
          .width('100%').height(48).borderRadius(12).backgroundColor(BLUE)
          .enabled(this.view.selected && !this.blocked()).onClick(() => { this.session?.upload(); })
      }
      if (this.view.selected) {
        Button(this.view.cleanupPending ? '重试清理' :
          this.view.verified && !this.view.error.length ? '再测一次' : '清理并重置').id('manualReset')
          .width('100%').height(42).borderRadius(12).backgroundColor(PALE).fontColor(BLUE)
          .enabled(!this.blocked()).onClick(() => { this.session?.reset(); })
      }
    }.width('100%').padding(18).borderRadius(18).backgroundColor('#FFFFFF').alignItems(HorizontalAlign.Start)
  }

  build() {
    Column({ space: 14 }) {
      Row() {
        Text('文件传输').fontColor(INK).fontSize(27).fontWeight(FontWeight.Bold)
        Blank()
        if (!this.view.selected) {
          Button('更多诊断').id('manualTools').fontSize(14).backgroundColor('#E1EBFC').fontColor(BLUE)
            .enabled(!this.blocked()).onClick(() => { this.onTools(); })
        }
      }.width('100%')
      this.destination()
      this.sourceCard()
      this.transferCard()
      Text('进度包含在途字节，重试时可能回退。下载仅写入应用私有目录，校验通过后尝试清理，不改动原文件。')
        .fontSize(13).lineHeight(20).fontColor(MUTED).width('100%')
    }.width('100%')
  }
}

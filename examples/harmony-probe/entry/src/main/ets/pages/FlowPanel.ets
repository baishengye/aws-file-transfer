interface FlowFrame {
  title: string;
  detail: string;
}

// 每项对应验证程序已上报的一个步骤。实时界面不根据计时器估算传输量。
const FRAMES: FlowFrame[] = [
  { title: '准备测试文件', detail: '生成 13 MiB 合成文件，获取临时授权。' },
  { title: '开始分片上传', detail: '分片大小依次为 5、5、3 MiB。' },
  { title: '第一片上传已确认', detail: '已保存 5 MiB 的上传回执。' },
  { title: '上传已暂停', detail: '暂停状态和 5 MiB 断点已保存，等待重启。' },
  { title: '找回上传断点', detail: '应用重启后，读到已确认的 5 MiB。' },
  { title: '从 5 MiB 继续上传', detail: '复用第一片，并发上传剩余两片。' },
  { title: '已确认上传 10 MiB', detail: '第二片回执已保存，还剩 3 MiB。' },
  { title: '分片已传满，等待合并', detail: '13 MiB 回执已齐，远端对象尚待确认。' },
  { title: '上传合并成功', detail: '远端已完成合并，13 MiB 对象可供下载。' },
  { title: '开始分段下载', detail: '先写入临时文件，全部确认后再发布。' },
  { title: '第一段下载已确认', detail: '前 5 MiB 已同步到磁盘并保存断点。' },
  { title: '下载已暂停', detail: '暂停状态已保存，确认最终文件尚未发布。' },
  { title: '找回下载断点', detail: '应用重启后，读到已确认的 5 MiB。' },
  { title: '从 5 MiB 继续下载', detail: '复用第一段，并发下载剩余两段。' },
  { title: '已确认下载 10 MiB', detail: '第二段已同步到磁盘，还剩 3 MiB。' },
  { title: '数据已写满，等待发布', detail: '13 MiB 均已落盘，最终文件尚待发布。' },
  { title: '下载文件已发布', detail: '所有分段已确认，最终文件可供读取。' },
  { title: '完整文件校验通过', detail: '两份文件均为 13 MiB，SHA-256 一致。' },
  { title: '两条成功结果已确认', detail: '上传和下载结果均已处理，待确认列表为空。' },
  { title: '验证完成，数据已清理', detail: '清理后查询远端对象，HEAD 返回 404。' }
];

const UPLOAD_COLOR: string = '#225FDA';
const DOWNLOAD_COLOR: string = '#007B70';

@Component
export struct FlowPanel {
  @StorageLink('flowStep') @Watch('resetView') private step: number = -1;
  @StorageLink('flowError') @Watch('resetView') private failed: boolean = false;
  @StorageLink('flowReplay') @Watch('resetView') private replay: boolean = false;
  @State private cursor: number = -1;
  @State private playing: boolean = false;
  private timer: number = -1;

  aboutToDisappear(): void {
    this.stop();
  }

  private resetView(): void {
    this.stop();
    this.cursor = -1;
  }

  private last(): number {
    return Math.max(0, Math.min(this.step, FRAMES.length - 1));
  }

  private canReview(): boolean {
    return !this.failed && this.step >= 0 && (this.replay || this.step === FRAMES.length - 1);
  }

  private frameIndex(): number {
    return this.canReview() && this.cursor >= 0 ? Math.min(this.cursor, this.last()) : this.last();
  }

  private stop(): void {
    if (this.timer !== -1) {
      clearInterval(this.timer);
      this.timer = -1;
    }
    this.playing = false;
  }

  // 回放只移动本地游标，不改写本轮记录，也不会启动任何传输。
  private seek(index: number): void {
    if (!this.canReview() || index < 0 || index > this.last()) {
      return;
    }
    this.stop();
    this.cursor = index;
  }

  private togglePlay(): void {
    if (this.playing || !this.canReview() || this.last() === 0) {
      this.stop();
      return;
    }
    this.cursor = this.frameIndex() === this.last() ? 0 : this.frameIndex();
    this.playing = true;
    this.timer = setInterval(() => {
      if (!this.playing || !this.canReview() || this.cursor >= this.last()) {
        this.stop();
        return;
      }
      this.cursor += 1;
      if (this.cursor === this.last()) {
        this.stop();
      }
    }, 1300);
  }

  private mode(): string {
    if (this.failed) {
      return '已中断';
    }
    if (this.replay || this.cursor >= 0) {
      return this.playing ? '自动回放' : '记录回看';
    }
    return this.canReview() ? '本轮通过' : '实时进度';
  }

  private modeColor(): string {
    if (this.failed) {
      return '#AB3232';
    }
    if (this.replay || this.cursor >= 0) {
      return '#6441B5';
    }
    return this.canReview() ? DOWNLOAD_COLOR : UPLOAD_COLOR;
  }

  // 两个方向使用同一组进度里程碑，下载从第 9 号事件开始。只统计已提交的回执。
  private confirmed(upload: boolean): number {
    const phase = this.frameIndex() - (upload ? 0 : 8);
    return phase >= 7 ? 13 : phase >= 6 ? 10 : phase >= 2 ? 5 : 0;
  }

  private phaseLabel(upload: boolean): string {
    const phase = this.frameIndex() - (upload ? 0 : 8);
    if (phase >= 8) {
      return upload ? '已合并' : '已发布';
    }
    if (this.failed || phase < 1) {
      return phase < 1 ? '未开始' : '已中断';
    }
    if (phase === 7) {
      return upload ? '等待合并' : '等待发布';
    }
    if (phase === 3 || phase === 4) {
      return phase === 3 ? '已暂停' : '已找回断点';
    }
    return phase >= 5 ? '并发续传中' : '传输中';
  }

  @Builder
  private meter(upload: boolean) {
    Column({ space: 7 }) {
      Row({ space: 8 }) {
        Text(upload ? '上传' : '下载').fontSize(15).fontWeight(FontWeight.Bold)
          .fontColor(upload ? UPLOAD_COLOR : DOWNLOAD_COLOR)
        Text(this.phaseLabel(upload)).fontSize(12).fontColor('#415572')
        Blank()
        Text(this.confirmed(upload).toString() + ' / 13 MiB').fontSize(14)
          .fontWeight(FontWeight.Medium).fontColor('#142D4E')
      }.width('100%')
      Progress({ value: this.confirmed(upload), total: 13, type: ProgressType.Linear })
        .style({ strokeWidth: 8, enableSmoothEffect: false })
        .color(upload ? UPLOAD_COLOR : DOWNLOAD_COLOR)
        .backgroundColor('#DBE5F3').width('100%')
    }.width('100%')
  }

  @Builder
  private milestone(index: number, label: string, color: string) {
    Row({ space: 4 }) {
      Text(this.frameIndex() >= index ? '✓' : '○').fontSize(13).fontWeight(FontWeight.Bold)
        .fontColor(this.frameIndex() === index ? '#FFFFFF' : this.frameIndex() > index ? color : '#6D7D95')
      Text(label).fontSize(12).fontWeight(FontWeight.Medium)
        .fontColor(this.frameIndex() === index ? '#FFFFFF' : this.frameIndex() > index ? color : '#586B85')
    }.height(36).layoutWeight(1).justifyContent(FlexAlign.Center).borderRadius(9)
    .backgroundColor(this.frameIndex() === index ? color : '#FFFFFF')
    .border({ width: 1, color: this.frameIndex() >= index ? color : '#DCE5F0' })
    .enabled(this.canReview() && index <= this.last())
    .onClick(() => { this.seek(index); })
  }

  @Builder
  private controls() {
    Row({ space: 8 }) {
      Button('上一步').layoutWeight(1).height(40).fontSize(14)
        .fontColor('#28466A').backgroundColor('#E0EAF8').enabled(this.frameIndex() > 0)
        .onClick(() => { this.seek(this.frameIndex() - 1); })
      Button(this.playing ? '暂停回放' : this.frameIndex() === this.last() ? '自动回放' : '继续回放')
        .layoutWeight(1.35).height(40).fontSize(14).backgroundColor('#5940AF')
        .enabled(this.last() > 0).onClick(() => { this.togglePlay(); })
      Button('下一步').layoutWeight(1).height(40).fontSize(14)
        .fontColor('#28466A').backgroundColor('#E0EAF8').enabled(this.frameIndex() < this.last())
        .onClick(() => { this.seek(this.frameIndex() + 1); })
    }.width('100%')
  }

  build() {
    Column({ space: 13 }) {
      Row() {
        Text('断点续传演示').fontSize(19).fontWeight(FontWeight.Bold).fontColor('#142D4E')
        Blank()
        Text(this.mode()).fontSize(12).fontWeight(FontWeight.Medium).fontColor('#FFFFFF')
          .backgroundColor(this.modeColor()).borderRadius(14).padding({ left: 10, right: 10, top: 5, bottom: 5 })
      }.width('100%')
      Column({ space: 6 }) {
        Row() {
          Text(this.failed ? '最后记录' : '13 MiB  ·  5 + 5 + 3 MiB').fontSize(12).fontColor('#BED6F7')
          Blank()
          Text((this.step < 0 ? 0 : this.frameIndex() + 1).toString() + ' / ' + FRAMES.length)
            .fontSize(12).fontColor('#D5E7FF')
        }.width('100%')
        Text(this.step < 0 ? '未收到进度' : FRAMES[this.frameIndex()].title)
          .fontSize(17).fontWeight(FontWeight.Bold).fontColor('#FFFFFF')
        Text(this.failed ? '验证中断，仅保留已收到的进度。' : FRAMES[this.frameIndex()].detail)
          .fontSize(12).lineHeight(18).fontColor('#D5E7FF')
      }.width('100%').alignItems(HorizontalAlign.Start).padding(13).borderRadius(13)
      .backgroundColor(this.failed ? '#672D38' : '#17375F')
      if (this.step >= 0) {
        this.meter(true)
        this.meter(false)
        Column({ space: 7 }) {
          Row() {
            Text('关键节点').fontSize(14).fontWeight(FontWeight.Medium).fontColor('#142D4E')
            Blank()
            if (this.canReview()) {
              Text('点按节点回看').fontSize(12).fontColor('#6441B5')
            }
          }.width('100%')
          Row({ space: 6 }) {
            this.milestone(3, '上传暂停', UPLOAD_COLOR)
            this.milestone(5, '上传续传', UPLOAD_COLOR)
            this.milestone(8, '上传合并', UPLOAD_COLOR)
          }.width('100%')
          Row({ space: 6 }) {
            this.milestone(11, '下载暂停', DOWNLOAD_COLOR)
            this.milestone(13, '下载续传', DOWNLOAD_COLOR)
            this.milestone(16, '下载发布', DOWNLOAD_COLOR)
          }.width('100%')
        }.width('100%')
        if (this.canReview()) {
          this.controls()
          if (this.step === FRAMES.length - 1) {
            Text('最终结果   SHA-256 一致  ·  确认 2 项  ·  已清理')
              .fontSize(12).fontWeight(FontWeight.Medium).fontColor(DOWNLOAD_COLOR)
          }
        }
      }
    }.width('100%').padding(15).borderRadius(20).backgroundColor('#F2F6FC')
    .border({ width: 1, color: '#DBE5F3' }).visibility(this.step >= 0 || this.failed ? Visibility.Visible : Visibility.None)
  }
}

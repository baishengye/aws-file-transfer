import certManager from '@ohos.security.certManager';
import { http } from '@kit.NetworkKit';
import { common } from '@kit.AbilityKit';
import { fileIo, picker } from '@kit.CoreFileKit';
import { preferences } from '@kit.ArkData';
import { BusinessError } from '@kit.BasicServicesKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import s3probe from 'libs3probe.so';
import { FlowPanel } from './FlowPanel';
import { ManualPanel } from './ManualPanel';

@Entry
@Component
struct Index {
  @StorageLink('s3Result') private s3Result: string = '';
  @StorageLink('flowVisible') private flowVisible: boolean = false;
  @StorageLink('flowActive') private flowActive: boolean = false;
  @StorageLink('flowAvailable') private flowAvailable: boolean = false;
  @StorageLink('flowReplay') private flowReplay: boolean = false;
  @StorageLink('flowError') private flowError: boolean = false;
  @StorageLink('flowStep') private flowStep: number = -1;
  @State private busy: boolean = false;
  @State private tools: boolean = false;
  @State private statusText: string = '请选择一个至少 96 字节的非敏感测试文件。';
  @State private localResult: string = '在应用私有目录写入合成数据。准备后结束进程，然后重启应用进行恢复。';
  @State private networkResult: string = '只访问 play.min.io 健康检查地址，不上传文件。';

  private async storage(resume: boolean): Promise<void> {
    this.busy = true;
    try {
      const context = this.getUIContext().getHostContext() as common.UIAbilityContext;
      this.localResult = await s3probe.storage(context.filesDir, resume);
    } catch (err) {
      this.localResult = '原生调用失败 · ' + (err as BusinessError).code;
    } finally {
      this.busy = false;
    }
  }

  private async crt(): Promise<void> {
    this.busy = true;
    this.networkResult = 'CRT 正在连接…';
    try {
      let caPath = '';
      if (canIUse('SystemCapability.Security.CertificateManager') && typeof certManager.getCertificateStorePath === 'function') {
        caPath = certManager.getCertificateStorePath({ certType: certManager.CertType.CA_CERT_SYSTEM });
      }
      this.networkResult = await s3probe.health(caPath);
    } catch (err) {
      this.networkResult = 'CRT 调用失败 · ' + (err as BusinessError).code;
    } finally {
      this.busy = false;
    }
  }

  private async health(): Promise<void> {
    this.busy = true;
    this.networkResult = '正在连接…';
    let request: http.HttpRequest | undefined = undefined;
    try {
      request = http.createHttp();
      const response = await request.request('https://play.min.io/minio/health/live', {
        method: http.RequestMethod.GET,
        usingCache: false,
        connectTimeout: 8000,
        readTimeout: 10000
      });
      this.networkResult = '系统 HTTPS · HTTP ' + response.responseCode;
    } catch (err) {
      this.networkResult = '系统 HTTPS 失败 · ' + (err as BusinessError).code;
    } finally {
      request?.destroy();
      this.busy = false;
    }
  }

  private async run(reopen: boolean, reauthorize: boolean = false): Promise<void> {
    this.busy = true;
    let stage = '读取设置';
    try {
      const host = this.getUIContext().getHostContext() as common.UIAbilityContext;
      const store = preferences.getPreferencesSync(host, { name: 'probe' });
      let uri = store.getSync('uri', '') as string;
      const previous = store.getSync('identity', '') as string;
      if (reauthorize && previous.length === 0) {
        this.statusText = '请先点「选择测试文件」建立内容校验基准。';
        return;
      }
      if (!reopen) {
        stage = '文件选择';
        const context = this.getUIContext().getHostContext() as common.UIAbilityContext;
        const view = new picker.DocumentViewPicker(context);
        const options = new picker.DocumentSelectOptions();
        options.maxSelectNumber = 1;
        const items = await view.select(options);
        if (items.length === 0) {
          this.statusText = '已取消选择。';
          return;
        }
        uri = items[0];
      } else if (uri.length === 0) {
        this.statusText = '还没有保存的文件引用。';
        return;
      }
      stage = reopen ? '重开 URI' : '首次打开 URI';
      this.statusText = '正在检查文件…';
      const file = await fileIo.open(uri, fileIo.OpenMode.READ_ONLY);
      // 诊断函数借用 fd。等原生异步读取完成后再关闭选择器文件。
      let result: string = '';
      try {
        stage = 'C++ 读取';
        result = await s3probe.probe(file.fd);
      } finally {
        await fileIo.close(file);
      }
      if (!/^[0-9]+#[0-9a-f]{64}$/.test(result)) {
        this.statusText = '无法完整读取文件，请确认来源支持随机读取且内容没有变动。';
        return;
      }
      const size = result.split('#')[0];
      if (Number(size) < 96) {
        this.statusText = '文件太小，请选择至少 96 字节的测试文件。';
        return;
      }
      if (reopen && previous.length === 0) {
        this.statusText = '旧版仅记录了长度。请点「选择测试文件」建立内容校验基准。';
        return;
      }
      // 重开或重新授权时同时核对长度和完整内容摘要，匹配前不覆盖旧的文件引用。
      if ((reopen || reauthorize) && previous !== result) {
        this.statusText = '文件内容不一致，已拒绝续传。上次记录保持不变。';
        hilog.info(0, 'S3Identity', 'MISMATCH');
        return;
      }
      if (reopen) {
        this.statusText = '跨次重开校验通过 · ' + size + ' 字节';
        hilog.info(0, 'S3Identity', 'REOPEN_MATCH');
        return;
      }
      stage = '保存引用';
      store.putSync('uri', uri);
      store.putSync('size', size);
      store.putSync('identity', result);
      await store.flush();
      if (reauthorize) {
        this.statusText = '重选校验通过，已更新授权引用。';
        hilog.info(0, 'S3Identity', 'RESELECT_MATCH');
      } else {
        this.statusText = '首次读取通过 · ' + size + ' 字节，已建立校验基准。';
        hilog.info(0, 'S3Identity', 'BASELINE');
      }
    } catch (err) {
      this.statusText = stage + '失败 · 错误码 ' + (err as BusinessError).code;
      if (reopen) {
        this.statusText += '。请尝试「重新授权并核验」。';
        hilog.info(0, 'S3Identity', 'REOPEN_FAILED');
      }
    } finally {
      this.busy = false;
    }
  }

  private async clearReference(): Promise<void> {
    this.busy = true;
    try {
      const host = this.getUIContext().getHostContext() as common.UIAbilityContext;
      const store = preferences.getPreferencesSync(host, { name: 'probe' });
      store.clearSync();
      await store.flush();
      this.statusText = '已清除引用，原文件未改动。';
    } catch (err) {
      this.statusText = '清除失败 · 错误码 ' + (err as BusinessError).code;
    } finally {
      this.busy = false;
    }
  }

  @Builder
  private diagnostics() {
    Text('S3 传输能力诊断').fontSize(25).fontWeight(FontWeight.Bold)
    if (this.s3Result.length > 0) {
      Text(this.s3Result).fontSize(14).width('100%')
    }
    Text('01   本地断点与 SQLite').fontSize(19).fontWeight(FontWeight.Medium)
    Text(this.localResult).fontSize(16).lineHeight(24).width('100%')
    Row({ space: 10 }) {
      Button('准备 13 MiB').layoutWeight(1).enabled(!this.busy).onClick(() => { this.storage(false); })
      Button('恢复并校验').layoutWeight(1).enabled(!this.busy).onClick(() => { this.storage(true); })
    }.width('100%')
    Divider()
    Text('02   文件选择器与 URI').fontSize(19).fontWeight(FontWeight.Medium)
    Text('选择测试文件会建立新的校验基准。应用在本机分块读取整个文件，仅保存 URI、长度与 SHA-256 摘要。重选时内容匹配才更新授权。文件和摘要均不上传。')
      .fontSize(16).lineHeight(24)
    Button('选择测试文件').width('100%').enabled(!this.busy).onClick(() => { this.run(false); })
    Button('重开上次文件').width('100%').enabled(!this.busy).onClick(() => { this.run(true); })
    Button('重新授权并核验').width('100%').enabled(!this.busy).onClick(() => { this.run(false, true); })
    Text(this.statusText).fontSize(17).lineHeight(26).width('100%')
    Button('清除保存的引用').width('100%').enabled(!this.busy).onClick(() => { this.clearReference(); })
    Divider()
    Text('03   HTTPS 连接').fontSize(19).fontWeight(FontWeight.Medium)
    Text(this.networkResult).fontSize(16).lineHeight(24).width('100%')
    Row({ space: 10 }) {
      Button('系统 HTTPS').layoutWeight(1).enabled(!this.busy).onClick(() => { this.health(); })
      Button('AWS CRT').layoutWeight(1).enabled(!this.busy).onClick(() => { this.crt(); })
    }.width('100%')
  }

  build() {
    Scroll() {
      Column({ space: 18 }) {
        if (this.flowVisible) {
          FlowPanel()
          if (!this.flowActive) {
            Button('返回诊断工具').width('100%').onClick(() => {
              this.tools = true;
              this.flowVisible = false;
            })
          }
        } else if (!this.tools && this.s3Result.length === 0) {
          ManualPanel({ onTools: () => { this.tools = true; } })
        } else {
          Button('返回文件传输').width('100%').enabled(!this.busy).onClick(() => {
            this.s3Result = '';
            this.tools = false;
          })
          if (this.flowAvailable) {
            Button('查看上次完整流程').width('100%').enabled(!this.busy).onClick(() => {
              // 只回看最近一次完整通过的演示，不打开选择器，也不发起网络请求。
              this.flowStep = 19;
              this.flowError = false;
              this.flowReplay = true;
              this.flowVisible = true;
            })
          }
          this.diagnostics()
        }
      }.width('100%').padding({ left: this.tools ? 24 : 16, right: this.tools ? 24 : 16,
        top: 48, bottom: 48 })
    }.height('100%').width('100%')
    .backgroundColor(this.tools || this.flowVisible || this.s3Result.length > 0 ? '#FFFFFF' : '#F2F6FC')
  }
}

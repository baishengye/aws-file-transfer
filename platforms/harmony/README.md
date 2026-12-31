# HarmonyOS S3 文件传输 HAR 预览版

独立 HAR `aws-s3-file-transfer` 对外提供小对象读写、预签名 PUT 直传、分片上传、分段下载、任务控制、取消清理和结果确认。分片传输使用 SDK 私有 SQLite 任务库。小对象整文件请求不会自动创建任务、重试或刷新凭证。完整类型与参数见[中文 API 参考](../../docs/api.md)。

## 构建与真机验证

使用安装了 DevEco Studio 和 HarmonyOS 6.1.1 SDK 的 Mac，在仓库根目录构建 arm64-v8a HAR。

| 命令 | 产物 | 适用范围 |
| --- | --- | --- |
| `bash scripts/build-harmony-har.sh` | `.work/harmony-sdk/transfer.har` | 正式包，支持显式指定 HTTPS 或 HTTP 端点 |
| `bash scripts/build-harmony-har.sh --probe` | `.work/harmony-sdk-test/transfer.har` | 诊断 HAP 专用，使用相同的端点规则，另行构建独立诊断库 |

`endpoint` 可使用 `https://storage.example.com` 或 `http://192.168.1.10:9000`，只包含协议、主机和可选端口。HTTPS 使用系统 CA 目录，目录不可用或证书校验失败时请求失败，不会自动改用 HTTP。HTTP 跳过 CA 目录读取，以明文传输文件和临时会话令牌，建议仅用于受信任的隔离网络。使用临时凭证续签时必须保持原端点不变。

构建脚本检查入口、类型声明和原生导出，逐字节核对包内 `libftcore.so` 与 `libfts3.so`，并输出 HAR 的 SHA-256。宿主将默认包作为本地 OHPM 依赖引入，勿分发诊断包。

按[诊断应用说明](../../examples/harmony-probe/README.md)配置宿主签名后，可运行 `python3 -B scripts/test-harmony.py --build --fixture --small-only`。真机上的 [SmallTest.ets](../../examples/harmony-probe/entry/src/main/ets/entryability/SmallTest.ets) 直接调用 HAR，向隔离的本机 RustFS 上传 64 KiB 合成文件。旧 ETag 请求被拒绝且目标文件保持为空，换用上传返回的 ETag 后下载成功，两端 SHA-256 一致。此命令只执行小对象测试与清理，不覆盖公司 HTTPS 环境。去掉 `--small-only` 可执行含任务库的基础回归和审核。

## ArkTS 小对象读写

单个对象上限为 **8 MiB**。宿主提供 [S3Target](transfer/src/main/cpp/types/libfts3/Index.d.ts)，包含 `endpoint`、`region`、`bucket`、`objectKey`、临时凭证 `accessKeyId`、`secretAccessKey`、`sessionToken` 和到期时间 `expirationUnixSeconds`（Unix 秒）。对象键使用未转义的 UTF-8 字符串，由 SDK 编码。不要记录凭证。

```ts
import { SmallObjectTransfer, S3Target, S3Result } from 'aws-s3-file-transfer'

async function roundTrip(target: S3Target, sourceFd: number, stageFd: number): Promise<S3Result> {
  const uploaded = await SmallObjectTransfer.put(target, sourceFd)
  return SmallObjectTransfer.get(target, stageFd, uploaded.etag)
}
```

- 上传源须为可读、支持按偏移读取的普通文件。下载目标须为新建的私有空文件，可写、无追加标志、无多重硬链接，建议权限 `0600`。传输期间不要修改文件。ArkTS 桥在排队前复制 fd，宿主负责关闭原 fd。下载成功后由宿主发布文件，失败时丢弃临时文件。
- 两个方法均返回 `Promise<S3Result>`，结果含 `bytes`、`httpStatus`、`etag`。下载的 `expectedETag` 必须保留双引号。版本不符或文件变化会以 `FT_CHANGED` 拒绝，其他常见错误包括 `FT_INVALID`、`FT_EXPIRED`、`FT_TOO_LARGE`、`FT_FILE_ERROR`、`FT_NOT_FOUND` 和 `FT_S3_FAILED`。
- [小对象 C ABI](../../include/file_transfer_s3.h) 的 `ft_s3_put_fd`、`ft_s3_get_fd` 为同步调用。请在工作线程执行，初始化目标和结果结构的 `struct_size`、`abi_version`，保持输入字符串及借用的 fd 有效直至函数返回。

## ArkTS 预签名 PUT 直传

从 0.5.0 起，使用服务端签发的完整 PUT 地址，通过 `UrlUpload.uploadByUrl` 直接读取文件描述符。单次请求流式发送，支持零字节和超过 8 MiB 的文件，无需临时凭证。实际大小上限取决于服务端。调用时保持文件不变，宿主负责关闭原 fd。

```ts
import { UrlUpload, UrlUploadTarget, TransferOptions, TransferProgress } from 'aws-s3-file-transfer'

async function uploadOnce(directory: string, taskId: string, url: string, fd: number,
  report: (progress: TransferProgress) => void): Promise<TransferProgress> {
  const target: UrlUploadTarget = { url: url, headers: ['Content-Type', 'application/pdf'] }
  const options: TransferOptions = {
    directory: directory, scope: 'example', taskId: taskId,
    partBytes: 5242880, concurrency: 1, maxParts: 0
  }
  return UrlUpload.uploadByUrl(target, fd, options, report)
}
```

- `headers` 按名称和值交替传入，示例假定服务端签名要求 `application/pdf`。未指定额外请求头时可以省略。地址和请求头均不可记录到日志。
- 使用原生调度器，单次占用一个上传名额和一个请求名额。`partBytes` 仅为兼容已有选项保留。进度条使用 `transferredBytes`，成功后才确认全部字节。不保存断点，不需要 `acknowledge`。
- 如需取消，先用 `TransferScheduler.claimUrlUpload(options, url.split('?')[0])` 申请实例，依次调用 `enqueue(ticket)` 和 `ready(ticket)`，获准后把 `ticket` 加入传输参数。等待时调用 `withdraw(ticket)`，获准后调用 `cancelUrlUpload(ticket)`。原调用结束后在 `finally` 中调用 `release(ticket)`。取消或丢失响应时，重传前先核实服务端结果。

## ArkTS 分片传输

使用 `ResumableTransfer` 分批传输。下例只发第一片便返回。新进程用相同参数、重新获取的授权和重新打开的同一源文件即可继续。宿主创建私有目录，保留任务 ID、存储目标和可重开的文件引用，负责关闭原始 fd。请勿在任务标识中填写个人信息、URI 或凭证。

```ts
import { ResumableTransfer, S3Target, TransferOptions, TransferProgress } from 'aws-s3-file-transfer'

async function uploadBatch(directory: string, taskId: string, target: S3Target,
  sourceFd: number, first: boolean): Promise<TransferProgress> {
  const options: TransferOptions = {
    directory, scope: 'test-account', taskId, partBytes: 5 * 1024 * 1024,
    concurrency: first ? 1 : 2, maxParts: first ? 1 : 0
  }
  return ResumableTransfer.upload(target, sourceFd, options)
}
```

上传片长支持 5 至 8 MiB，下载段长支持 256 KiB 至 8 MiB。尾片可以更短，每个任务最多 10000 片。空文件走整文件接口。`maxParts` 限制本次新传的片数，0 表示处理全部缺片。以 `completed` 判定成功，`confirmedBytes` 是已确认区间的字节总数，未必是文件的连续前缀。每次恢复上传都会分块计算整个源文件的 SHA-256，并核对远端分页列片结果。源内容、端点、区域、桶或对象键改变时拒绝复用。

下载调用 `ResumableTransfer.download(target, 'report.bin', options)`，请另用下载任务 ID。SDK 先固定长度和带引号的 ETag，再使用条件 Range 请求。区间同步落盘后才能确认，所有区间完成后原子发布到 `options.directory`，遇到同名目标拒绝覆盖。不要修改或替换 SDK 的 `.ft-*` 临时文件。上传结果标识为 ETag，下载结果标识为目标文件名。ETag 用于版本约束，不能作为通用内容摘要。

### 仅有预签名 GET 地址时下载

服务端只返回完整下载地址时，宿主提供一个稳定、非敏感的 `resourceId`，例如与该文件一一对应的业务任务 ID。无需访问密钥、桶名或单独的 HEAD 授权。不要把链接作为资源标识，不要写入日志或重新编码其中的路径和查询参数。推荐使用 HTTPS，明文 HTTP 会暴露整个授权链接。

```ts
import { PresignedTarget, TransferClient, TransferOptions, TransferProgress } from 'aws-s3-file-transfer'

async function downloadReportByUrl(url: string, resourceId: string, options: TransferOptions,
  fetchFreshUrl: () => Promise<string>, render: (progress: TransferProgress) => void): Promise<TransferProgress> {
  const client = new TransferClient()
  const target: PresignedTarget = { url, resourceId }
  const renew = async (): Promise<PresignedTarget> => {
    return { url: await fetchFreshUrl(), resourceId }
  }
  try {
    return await client.downloadByUrl(target, 'report.bin', options, renew, render)
  } finally {
    await client.close()
  }
}
```

- 选择 `maxParts: 0`。服务端支持 Range、强 ETag 和条件读取时，SDK 复用已确认的分段。忽略 Range 或缺少强 ETag 时，SDK 使用有明确长度的单条完整响应，暂停后重试会从头读取。
- `TransferClient` 和 `TransferQueue` 仅在 `FT_EXPIRED` 时调用一次 `renew`。新链接可变更主机、路径或签名，必须保持 `resourceId`，不能从 HTTPS 降级为 HTTP。文件长度或版本变化会返回 `FT_CHANGED`。
- 不需要自动续签时可直接调用 `ResumableTransfer.downloadByUrl(target, 'report.bin', options, render)`。需要托管任务时使用 `TransferManager.downloadByUrl(target, 'report.bin', options, render, restore)`。重新接管时，从服务端获取新链接，并沿用原任务、资源标识、分段大小和目标名。
- 手动取消须先调用 `TransferStore.cancel`，等原调用结束后再执行 `ResumableTransfer.cleanupByUrl(resourceId, options)`。清理只访问本地文件，无需获取新的签名。

### 单个文件的状态回调

分片上传和分段下载可以通过最后一个可选参数 `onStateChange` 接收本文件的状态。回调在 ArkTS 线程执行，只传入一个 `TransferState` 字符串。用每个文件的 `scope` 和 `taskId` 关联界面行。`ready` 表示托管任务已登记，此时可能仍在等待名额。`TransferScheduler.stats()` 返回进程内的汇总数量。

```ts
import { ManagedTask, S3Target, TransferManager, TransferOptions, TransferState } from 'aws-s3-file-transfer'

function downloadReport(target: S3Target, options: TransferOptions,
  update: (scope: string, taskId: string, state: TransferState) => void): ManagedTask {
  const scope = options.scope
  const taskId = options.taskId
  return TransferManager.download(target, 'report.bin', options, undefined, false,
    (state: TransferState): void => update(scope, taskId, state))
}
```

| 状态 | 触发时机 |
| --- | --- |
| `queued` | 原生调度器在这次入队时没有分配名额。立即获准的任务跳过该状态 |
| `running` | 已获准执行，先于首次进度。此时可能还在计算文件指纹 |
| `paused` | 托管任务暂停完成，或重新接管已暂停的待办。恢复时重新参与调度 |
| `retrying` | 客户端或内存队列准备续签，得到新授权后再次通知 `running`。不逐次报告底层网络重试 |
| `partial` | `ResumableTransfer` 已传完本轮允许的分片，整个文件仍需继续 |
| `completed` | 文件已合并或发布，本次操作成功 |
| `failed` | 本次操作失败，调用方从拒绝的 Promise 读取错误码 |
| `canceled` | 已撤回内存队列的等待任务，或已取消托管任务 |
| `closed` | 本次调用以 `FT_CLOSED` 结束。已经获准的任务可继续执行，并按实际结果通知 |

- `TransferManager.upload(target, fd, options, onProgress, restore, onStateChange)` 与下载使用相同的回调参数。推荐使用句柄的 `pause()`、`resume()`、`cancel()` 和 `close()`，便于获取实际控制结果。
- `TransferClient` 和 `TransferQueue` 在 `renew, onProgress` 后追加 `onStateChange`。`ResumableTransfer` 在 `onProgress` 后追加该参数。无需字节进度时，给 `onProgress` 传 `undefined` 即可。小对象整文件接口保留原进度回调。
- 等待通知可能在上传或下载调用返回前同步触发。回调中请避免引用尚未赋值的 Promise，保持操作轻量，异步操作自行处理拒绝。状态观察者抛出的同步异常不会中断传输。
- 使用底层调度接口时，`TransferScheduler.enqueue(ticket)` 返回 `true` 表示需要排队，返回 `false` 表示立即获准。两种情况都须等待 `TransferScheduler.ready(ticket)` 完成才能执行。

### 上传和下载进度回调

两种方向都可以在调用时传入 `onProgress`。既有调用不传回调仍可使用。分片内有进展时约每 200 毫秒通知一次，起点、整片确认和最终完成另外通知。传输较快时可能只收到这些关键通知。各项字节数均为十进制字符串。回调在 ArkTS 线程执行，请只做轻量的界面更新。请勿把整个事件、凭证或文件引用写到日志。等待分片期间若字节数没有变化，约每秒补报一次原值。

```ts
import { ResumableTransfer, S3Target, TransferOptions, TransferProgress } from 'aws-s3-file-transfer'

async function transferBoth(target: S3Target, fd: number,
  upload: TransferOptions, download: TransferOptions,
  update: (percent: number, completed: boolean) => void): Promise<void> {
  const progress = (value: TransferProgress): void => {
    const percent = Math.floor(Number(value.transferredBytes) * 100 / Number(value.totalBytes))
    update(percent, value.completed)
  }
  // 上传、下载分别使用不同任务 ID。分批传输只在上传完成后才能开始下载。
  const sent = await ResumableTransfer.upload(target, fd, upload, progress)
  if (sent.completed) await ResumableTransfer.download(target, 'report.bin', download, progress)
}
```

下表列出 13 MiB 文件按 5 MiB 分片、首片后暂停时的关键通知，省略分片内的进度。上传和下载使用相同语义。可用浏览器[逐步回看真机流程](../../docs/harmony-flow.html)，或查看[诊断应用如何处理回调、暂停、恢复与结果确认](../../examples/harmony-probe/entry/src/main/ets/entryability/MultipartTest.ets)。

| 时机 | 已确认 | `completed` |
| --- | ---: | --- |
| 首次开始 | 0 MiB | false |
| 首片提交，达到本次预算 | 5 MiB | false |
| 重启后核实并复用首片 | 5 MiB | false |
| 再确认一片 | 10 MiB | false |
| 最后一片确认，等待合并或发布 | 13 MiB | false |
| 合并或发布成功且已记入任务库 | 13 MiB | true |

- 用 `transferredBytes` 更新界面。它是已确认的字节数加上当前在途分片的进度，重试时可能回退。切勿对多次回调的值求和。
- `confirmedBytes` 只计算已入库分片，断点恢复会重新核对这些分片。即使界面字节数达到总量，也要等 `completed` 为 true 才显示成功。失败由 Promise 拒绝通知。
- ArkTS 线程忙时原生桥可能合并中间快照。Promise 结束后不再调用本次回调。

使用 `TransferClient` 时可以在续签函数后再传单任务回调，也可以按实例订阅。下例使用订阅收集该实例的全部进度。调用返回的函数可单独退订，客户端关闭时也会清空订阅。

```ts
import { TransferClient, TransferProgressEvent } from 'aws-s3-file-transfer'

function watch(client: TransferClient, render: (event: TransferProgressEvent) => void): () => void {
  const unsubscribe = client.subscribe((event: TransferProgressEvent) => {
    // 使用 scope、taskId 和 direction 关联对应进度条。
    render(event)
  })
  return unsubscribe
}
```

小对象接口也接受可选回调，调用形式为 `SmallObjectTransfer.put(target, fd, onProgress)` 和 `SmallObjectTransfer.get(target, fd, etag, onProgress)`。单次请求只有开始和成功两个通知。开始时 `totalBytes` 为 null，成功后等于 `confirmedBytes`。空对象用 `completed` 判断完成。C 调用方可使用 `ft_s3_upload_fd_observed`、`ft_s3_download_file_observed`，回调在调用传输函数的工作线程执行。

### 并发和授权

`new TransferClient()` 适用于 `maxParts: 0` 的任务。所有实例、直接分片调用和桥接调用共享同一进程的原生预算。名额不足时排队，重复提交同一任务返回 `FT_BUSY`。异步续签由宿主提供，回调应设置超时。只在明确收到 `FT_EXPIRED` 后续签一次。并发请求退出后再打开同一任务，使用新的授权补齐未确认片。普通拒绝访问不会续签。

```ts
import { TransferClient, TransferOptions, TransferProgress, S3Target } from 'aws-s3-file-transfer'

async function fetchReport(target: S3Target, options: TransferOptions,
  renew: () => Promise<S3Target>): Promise<TransferProgress> {
  const client = new TransferClient()
  try {
    return await client.download(target, 'report.bin', options, renew)
  } finally {
    await client.close()
  }
}
```

关闭客户端会停止接收新任务并等待已经进入的调用结束。不要在续签回调内等待同一实例关闭。上传时须在整个调用结束后再关闭源 fd。收到 `FT_UNCERTAIN` 表示上传合并结果无法确认，先核实对象归属和内容，禁止直接重放合并。下载中断在发布阶段时，用同一任务重新调用下载即可核对文件并补交成功记录。

### 全局调度与托管任务

应用可在首次创建任务前调用 `TransferScheduler.configure(files, parts, requests, uploads, downloads)`。存在实例时修改会收到 `FT_BUSY`。全部任务关闭后调用 `TransferScheduler.configure()` 恢复默认值。

| 参数 | 取值范围 | 默认值 | 用途 |
| --- | --- | --- | --- |
| `files` | 1 至 8 | 2 | 并行文件总数 |
| `parts` | 1 至 4 | 2 | 单个文件可占用的分片名额 |
| `requests` | 1 至 32 | 2 | 进程内所有分片任务共享的请求名额 |
| `uploads` | 1 至 8 | 同 `files` | 同时上传的文件数 |
| `downloads` | 1 至 8 | 同 `files` | 同时下载的文件数 |

例如 `TransferScheduler.configure(6, 3, 12, 2, 5)` 允许同时传输最多 6 个文件，其中最多 2 个上传、最多 5 个下载。只传前三个参数时，上传与下载都可使用全部文件名额。单任务的 `concurrency` 取 1 至 4 的整数，实际预留取该值、`parts` 与 `requests` 的最小值。增加全局上限时，单任务仍按自己申请的并发数运行。

`TransferScheduler.stats()` 返回运行数、等待数和已分配的请求名额。等待名额期间不占用传输线程。获准的分片传输使用独立的原生工作线程，最多 8 个，保留 N-API 工作池处理任务库与控制命令。并发上限表示预留预算，实际并发还受剩余分片和设备资源限制。

使用 `TransferManager` 可直接获得任务句柄。每个句柄独占任务标识和写入目标，暂停时归还并发名额并保留目标。不同作用域写同一上传对象或同一目录中的同一下载文件会返回 `FT_CONFLICT`。同一目录、作用域和任务标识重复提交返回 `FT_BUSY`。在其他进程或其他设备同时写入同一远端对象时仍需由业务方协调。

```ts
import { TransferManager, TransferOptions, TransferProgress, ManagedTask, S3Target } from 'aws-s3-file-transfer'

function start(target: S3Target, sourceFd: number, options: TransferOptions,
  render: (p: TransferProgress) => void, restore: boolean): ManagedTask {
  // maxParts 设为 0。调用方在 result 结束后关闭 sourceFd，排队和暂停期间均须保持有效。
  return TransferManager.upload(target, sourceFd, options, render, restore)
}

async function pauseAndResume(task: ManagedTask): Promise<TransferProgress> {
  await task.ready
  await task.pause()
  await task.resume()
  return task.result
}
```

- `TransferManager.download(target, 'report.bin', options, render, restore)` 返回同样的句柄。宿主可分别绑定 `pause()`、`resume()`、`cancel()` 和 `close()` 到界面按钮。取消会清理分片。关闭会撤回等待任务、保留待办，已获准的传输继续至本轮结束。
- `ready` 完成时已保存待办日志。成功完成或取消并清理后，SDK 移除待办标记。成功记录仍需在业务保存结果后调用 `TransferStore.acknowledge`。日志通过应用私有 SQLite 按目录和作用域隔离，只记录顺序、任务标识、传输方向和暂停状态。
- 进程重启或授权过期后调用 `TransferManager.list(directory, scope)`。重新取得原文件和临时授权，提供同一任务的参数，并将 `restore` 设为 true。尚未建立断点的等待任务也能接管，已暂停的任务保持暂停。列表查询不会自动传输。
- 进程可能在任务成功与待办移除之间退出。遇到 `FT_CONFLICT` 或 `FT_UNCERTAIN` 时先检查 `TransferStore.get`，按真实状态确认、清理或核实。确认没有执行者并处理完结果后可调用 `TransferStore.queueRemove(directory, scope, taskId)` 移除剩余的待办标记。

### 任务队列和恢复

需要内存队列和自动续签时使用 `new TransferQueue()`。每次提交立即向原生调度器申请名额。上传或下载已达到各自的文件上限时，另一方向可以继续使用剩余名额。排在前面的可执行任务若还缺分片名额，后续小任务不会插队。调用 `upload` 或 `download` 时设置 `maxParts: 0`。进度中的 `bytesPerSecond` 和 `remainingSeconds` 根据本轮新增的传输字节估算，计入在途进度。重试回退时重新计时，缺少数据时为 null。上传源 fd 从入队到 Promise 结束均须保持有效。

`cancelQueued(directory, scope, taskId)` 仅撤回等待中的任务。尚未启动的队列项只保存在内存中。进程重启后调用 `recoverable(directory, scope)` 可筛选已入库且允许运行的任务，宿主重新获取授权、打开原文件并提交。暂停、取消和合并结果待核实的上传不会自动继续。参见[真机队列示例](../../examples/harmony-probe/entry/src/main/ets/entryability/QueueTest.ets)。

### 暂停和取消

`TransferStore.pause(directory, scope, taskId)` 保存暂停意图。已派发的请求可能继续执行，旧代次的回执不会入库。`resume` 只恢复运行意图，宿主须再次调用上传或下载方法。已进入合并或发布的任务拒绝暂停与取消。取消时先调用 `TransferStore.cancel`，等原传输退出后调用 `ResumableTransfer.cleanup(target, options)`。未完成的上传会话将被终止，下载只删除本任务的私有临时文件。可重复清理，取消意图不可撤销。

分片 C ABI 见 [file_transfer_multipart.h](../../include/file_transfer_multipart.h)。在本机用 `python3 -B scripts/test-harmony.py --build --fixture --multipart-only` 检查公开接口的恢复、暂停、取消、续签和断流场景。该专项使用回环服务和合成数据。

## ArkTS 任务库

重启后先调用 `TransferStore.unfinished(directory, scope)` 列出任务 ID，再用 `get` 查询意图和阶段。列表包括仍在执行、等待继续、暂停、正在合并或发布的任务，也包括取消后尚有资源待清理的任务。不要对暂停或取消的任务自动调用传输。清理成功后任务仍可查询，且从未完成列表中移除。

对于处在 `finalizing` 的上传，若宿主确认对象键归属并接受按内容认定成功，可显式调用 `ResumableTransfer.verifyUpload(target, sourceFd, options)`。需要读取权限。SDK 核实源文件身份，按同一 ETag 逐段下载完整对象并逐字节比对，再核对末次 HEAD。该操作会消耗完整下载流量，不重发合并。内容相同不能证明这次上传创建了对象。比对失败时保留待核实状态。

真机已验证跨进程查询成功但未确认的任务、两个 scope 隔离、同一任务连续确认两次及确认后查询为空。`directory` 使用已存在的应用私有目录绝对路径，例如 `UIAbility` 中的 `this.context.filesDir`。创建任务、查询和确认时须使用相同的目录和 scope。

`scope` 是由宿主为环境、租户和账号分配的稳定标识，非空，最多 100 个 UTF-8 字节，不含 NUL。每个 scope 独立建库，目录名使用可逆的十六进制编码，勿传入凭证或个人信息。

```ts
import { TransferStore } from 'aws-s3-file-transfer'

async function processPending(directory: string, scope: string,
  saveResult: (taskId: string, resultId: string) => Promise<void>): Promise<void> {
  const ids = await TransferStore.pending(directory, scope)
  for (const taskId of ids) {
    const task = await TransferStore.get(directory, scope, taskId)
    if (!task.pendingAck) continue
    await saveResult(task.taskId, task.resultId)
    await TransferStore.acknowledge(directory, scope, taskId)
  }
}
```

`pending` 返回 `Promise<string[]>`，只包含任务 ID。`get` 返回 `Promise<TransferSnapshot>`，其中 `totalBytes` 与 `confirmedBytes` 以十进制字符串表示，避免整数精度丢失。快照还提供资源和结果标识、方向、用户意图、阶段以及确认状态。`saveResult` 由宿主提供，按任务 ID 幂等处理业务结果，成功后再确认。`acknowledge` 返回 `Promise<void>`，对同一成功任务重复确认是幂等的。调用失败时 Promise 会拒绝，未确认的结果可再次查询。

## 任务库 C ABI 与存储

[公开头文件](../../include/file_transfer.h)定义 ABI 版本 1。C 函数同步执行，每个 `ft_store` 句柄由一个工作线程串行使用，最终调用 `ft_store_close`。调用 `ft_store_get` 前设置 `ft_task_view` 的 `struct_size` 和 `abi_version`。返回的字符串和任务 ID 数组归句柄所有，需要保留时应在下一次调用或关闭之前复制，调用方不得释放。ArkTS 桥在后台线程完成数据库操作并复制结果。

SQLite 数据库位于 `<directory>/ft-<scope 的十六进制编码>/file-transfer.db`。当前 `user_version` 为 2，`application_id` 为 `0x46545331`。首次创建空库，遇到 v1 将在同一事务中增加任务方向、对象版本及临时文件标识。旧上传、已确认片和待确认结果都保留。遇到未知版本或标识会拒绝打开。

上传提交回执时检查任务代次和 uploadId。下载调用方先验证 206、Content-Range 和版本，按偏移写入并同步文件，再通过 `ft_store_commit_range` 提交。替换临时文件时用新的标识调用 `ft_store_reset_download`，随后重新查询代次。调用方负责发布文件，并在成功后调用 `ft_store_finish_download`。存储层会检查覆盖区间，无法代替文件系统的同步与发布。


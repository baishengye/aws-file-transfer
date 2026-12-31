# S3 文件传输 API 参考

由 `python3 -B docs/generate-api.py` 生成。修改接口时请同步更新源码中的中文注释。

当前为预览版。分片传输自动使用 SDK 的任务库，小对象整文件传输不创建任务。

[ArkTS](#harmonyos-arkts) · [C 任务库](#c-store) · [C 分片传输](#c-multipart) · [C 小对象传输](#c-s3)

## HarmonyOS ArkTS

从 `aws-s3-file-transfer` 导入以下类和类型。完整示例见[接入说明](../platforms/harmony/README.md)。

### [TransferState](../platforms/harmony/transfer/Index.ets#L7)

```ts
export type TransferState = 'queued' | 'running' | 'paused' | 'retrying' | 'partial' |
  'completed' | 'failed' | 'canceled' | 'closed';
```

单个文件的可见状态。partial 表示达到本轮片数上限，调用方仍需继续传输。

### [SmallObjectTransfer](../platforms/harmony/transfer/Index.ets#L83)

单次上传或下载最多 8 MiB 的完整对象。每次调用使用宿主提供的临时凭证，不自动续签、重试或创建持久化任务。原生桥在入队前复制文件描述符。宿主负责关闭原描述符，传输结束前须保持文件内容稳定。

#### SmallObjectTransfer.put

```ts
static put(target: S3Target, fd: number, onProgress?: (progress: SmallObjectProgress) => void): Promise<S3Result>
```

从文件开头读取全部内容，向指定对象发起一次 PUT 请求。

- `target`　存储目标与对此对象有写入权限的临时凭证。
- `fd`　支持按偏移读取的普通文件描述符，须具有读权限。
- `onProgress`　可选回调。整文件请求只通知开始和成功，失败时不会发送完成通知。

**返回值**　成功时 Promise 返回字节数、HTTP 状态和带双引号的 ETag。失败时以错误码拒绝，包括 FT_TOO_LARGE、FT_EXPIRED、FT_FILE_ERROR 和 FT_S3_FAILED。

#### SmallObjectTransfer.get

```ts
static get(target: S3Target, fd: number, expectedETag: string,
    onProgress?: (progress: SmallObjectProgress) => void): Promise<S3Result>
```

使用 If-Match 下载指定版本。校验响应后写入并同步临时文件。宿主应在成功后发布文件，失败时丢弃临时文件。

- `target`　存储目标与对此对象有读取权限的临时凭证。
- `fd`　新建私有空文件的可写描述符，禁用追加模式，不得有多个硬链接，建议权限 0600。
- `expectedETag`　预期的对象 ETag，保留两端双引号，可直接传入上传结果的 etag。
- `onProgress`　可选回调。开始时总长度未知，校验和写盘成功后才报告完整字节数。

**返回值**　成功时 Promise 返回传输结果。版本不符或文件变化时以 FT_CHANGED 拒绝，对象不存在时以 FT_NOT_FOUND 拒绝，超出大小限制时以 FT_TOO_LARGE 拒绝。

### [UrlUpload](../platforms/harmony/transfer/Index.ets#L117)

单次预签名 PUT 直传。由原生调度器分配名额，不创建任务库记录、不重试。

#### UrlUpload.uploadByUrl

```ts
static uploadByUrl(target: UrlUploadTarget, fd: number, options: TransferOptions,
    onProgress?: (progress: TransferProgress) => void, onStateChange?: (state: TransferState) => void): Promise<TransferProgress>
```

使用完整 PUT 地址流式上传文件，保留签名及服务端指定的请求头。

- `target`　预签名 URL 和可选的请求头名值数组。
- `fd`　有读取权限的完整文件。入队时复制描述符，宿主关闭原描述符，并保持文件内容不变。
- `options`　任务身份及调度参数。concurrency 设为 1，maxParts 设为 0，partBytes 不影响实际传输。
- `onProgress`　可选的字节进度回调，只有成功响应才会确认文件字节。
- `onStateChange`　可选的等待、运行和结束通知。

**返回值**　成功后返回最终进度。取消或丢失响应时远端可能已经写入，重传前应先核实。

### [ResumableTransfer](../platforms/harmony/transfer/Index.ets#L136)

在应用私有目录内保存分片断点。继续同一任务时沿用原目录、scope、任务 ID、目标对象和分片大小。非空对象最多分为 10000 片。零字节对象请使用 SmallObjectTransfer。当 completed 为 false 时，再次调用相同方法可继续传输。临时凭证过期后由宿主提供新凭证。任务完成后可通过 TransferStore.pending 查询，宿主保存业务结果后调用 TransferStore.acknowledge 确认。可选的 onProgress 在 ArkTS 线程依次报告恢复起点、分片内进度、已确认片和最终成功。慢消费者可能合并中间通知。只有 completed 为 true 才表示合并或发布已成功。以 Promise 拒绝判断失败，不会通过回调传递凭证或文件内容。任务占用时 Promise 以 FT_BUSY 拒绝。收到 FT_UNCERTAIN 时应先核实传输结果，避免重复提交。

#### ResumableTransfer.upload

```ts
static upload(target: S3Target, fd: number, options: TransferOptions,
    onProgress?: (progress: TransferProgress) => void, onStateChange?: (state: TransferState) => void): Promise<TransferProgress>
```

上传普通文件，恢复时核对本地断点与远端已接收的分片。

- `target`　目标对象及允许发起分片上传、列片、传片和合并的临时凭证。
- `fd`　可读且支持按偏移读取的源文件描述符。原生桥在入队前复制 fd，宿主负责关闭原描述符，直到任务完成前应保持源内容不变。
- `options`　持久化任务标识、分片大小、并发数及本次调用的片数上限。
- `onProgress`　可选回调。transferredBytes 含在途字节，confirmedBytes 只含已确认的分片。同步异常不改变传输结果，Promise 结束后不再调用。
- `onStateChange`　可选单文件状态回调。实际等待时通知 queued，获准后通知 running，分批未完成时通知 partial。

**返回值**　Promise 返回本次调用结束时的进度。已过期的凭证会导致 FT_EXPIRED，源文件变化会导致 FT_CHANGED。

#### ResumableTransfer.verifyUpload

```ts
static verifyUpload(target: S3Target, fd: number, options: TransferOptions): Promise<TransferProgress>
```

上传以 FT_UNCERTAIN 拒绝且任务仍处于 finalizing 阶段时，显式核实合并结果。宿主应先确认对象键归属、独占写入权，并允许按内容一致认定成功。内容一致无法证明对象由本次上传创建。仅向远端发起 HEAD 和逐段条件 GET，不重发合并请求。无法核实时保留原阶段。

- `target`　原存储目标和具备查询元数据、读取对象权限的临时凭证。
- `fd`　原上传源文件的可读描述符，须支持按偏移读取。原生桥在入队前复制 fd，宿主负责关闭原描述符，并在整个核对期间保持源文件内容不变。
- `options`　原任务标识和分片大小。完整核对需要串行读取整个对象，读取范围不受 maxParts 限制。

**返回值**　全部字节一致时任务标记成功，Promise 返回进度，transferredParts 为 0。阶段不符时以FT_CONFLICT 拒绝，目标、源文件或远端对象发生变化时以 FT_CHANGED 拒绝。

#### ResumableTransfer.download

```ts
static download(target: S3Target, destination: string, options: TransferOptions,
    onProgress?: (progress: TransferProgress) => void, onStateChange?: (state: TransferState) => void): Promise<TransferProgress>
```

分段下载并持久化已确认区间，完成后将文件发布到 options.directory 下。

- `target`　目标对象及允许查询元数据和分段读取的临时凭证。
- `destination`　尚不存在的单个文件名，最多 255 个 UTF-8 字节。不能含路径分隔符或控制字符，不能为单点、双点或以 .ft- 开头。续传时使用原文件名。
- `options`　持久化任务标识、分片大小、并发数及本次调用的片数上限。
- `onProgress`　可选回调。transferredBytes 含在途字节，confirmedBytes 只含已确认的分片。同步异常不改变传输结果，Promise 结束后不再调用。
- `onStateChange`　可选单文件状态回调。实际等待时通知 queued，获准后通知 running，分批未完成时通知 partial。

**返回值**　Promise 返回本次调用结束时的进度。对象版本变化时以 FT_CHANGED 拒绝，目标已存在时以FT_CONFLICT 拒绝，参数不合法时以 FT_INVALID 拒绝。

#### ResumableTransfer.downloadByUrl

```ts
static downloadByUrl(target: PresignedTarget, destination: string, options: TransferOptions,
    onProgress?: (progress: TransferProgress) => void, onStateChange?: (state: TransferState) => void): Promise<TransferProgress>
```

用服务端签发的 GET 链接创建或继续下载。原生层探测区间、核对版本并保存断点。

- `target`　原始预签名地址和稳定资源标识。不可重排查询参数或重新编码签名。
- `destination`　私有目录中的单个新文件名，恢复时沿用。
- `options`　任务参数。可用 maxParts 限制本轮传输的段数。
- `onProgress`　可选逐文件在途和确认进度。
- `onStateChange`　可选调度与结束通知。

**返回值**　仅 completed 为 true 时目标文件可用。链接过期时可用新授权和相同任务参数续传。

#### ResumableTransfer.cleanupByUrl

```ts
static cleanupByUrl(resourceId: string, options: TransferOptions): Promise<void>
```

在 TransferStore.cancel 成功且传输结束后清理预签名下载的本地临时文件。

- `resourceId`　原任务的稳定资源标识。无需 URL 或系统证书目录。
- `options`　原目录、账号、任务标识和分段大小。

**返回值**　清理完成后无返回值。不访问网络，也不删除已发布的文件。

#### ResumableTransfer.cleanup

```ts
static cleanup(target: S3Target, options: TransferOptions): Promise<void>
```

在 TransferStore.cancel 成功且原传输结束后，终止未完成的远端分片上传或清理本地下载临时文件。清理后任务记录仍保留取消状态，可重复清理。

- `target`　原存储目标及有效临时凭证。上传清理需要终止分片上传的权限。
- `options`　沿用原目录、scope、任务 ID 和分片大小。

**返回值**　清理完成后 Promise 成功且无返回值。任务尚未取消时以 FT_CONFLICT 拒绝。目标绑定或临时文件身份变化时以 FT_CHANGED 拒绝。若以 FT_BUSY 拒绝，应等待原传输结束后重试。

### [TransferClient](../platforms/harmony/transfer/Index.ets#L314)

使用 new TransferClient() 创建客户端。多个客户端与队列共享 TransferScheduler 的并发预算。同一目录、scope 和任务 ID 标识同一任务。重复提交以 FT_BUSY 拒绝，名额不足时在原生层排队。仅支持 maxParts 为 0 的任务，分批传输请使用 ResumableTransfer。调用时复制目标和任务参数。仅在原生传输返回 FT_EXPIRED 后调用一次 renew，使用新凭证重试一次。续签期间仍占用任务和并发名额。续签异常以 FT_EXPIRED 拒绝，变更 endpoint、region、bucket 或 objectKey 时以 FT_CHANGED 拒绝。

#### TransferClient.subscribe

```ts
subscribe(listener: (event: TransferProgressEvent) => void): () => void
```

订阅本实例的上传和下载进度，包含任务 ID、scope、方向、实时传输量及已确认字节数。

- `listener`　在 ArkTS 线程接收新进度。同步异常不影响其他订阅或任务。

**返回值**　解除本次订阅的函数。可重复调用。关闭客户端时自动解除所有订阅。

#### TransferClient.upload

```ts
async upload(target: S3Target, fd: number, options: TransferOptions,
    renew: () => Promise<S3Target>, onProgress?: (progress: TransferProgress) => void,
    onStateChange?: (state: TransferState) => void): Promise<TransferProgress>
```

上传或继续上传普通文件。重试会重新打开任务库，复用已确认的分片。

- `target`　目标对象和临时上传凭证。
- `fd`　可按偏移读取的源文件描述符。重试会再次使用原描述符，宿主必须等 Promise 完成后再关闭，且在整个传输期间保持文件内容不变。
- `options`　任务标识和调度参数。maxParts 必须为 0，否则以 FT_INVALID 拒绝。
- `renew`　返回同一存储目标及新临时凭证的异步回调。回调内请勿等待此实例关闭。
- `onProgress`　可选的单任务回调。包含在途进度，续签时不会重复通知相同起点。
- `onStateChange`　可选单文件状态回调。等待时通知 queued，获准后通知 running，续签时通知 retrying。

**返回值**　Promise 返回最后一次原生调用的进度。客户端已关闭或关闭后无法继续续签、重试时以 FT_CLOSED 拒绝。

#### TransferClient.download

```ts
async download(target: S3Target, destination: string, options: TransferOptions,
    renew: () => Promise<S3Target>, onProgress?: (progress: TransferProgress) => void,
    onStateChange?: (state: TransferState) => void): Promise<TransferProgress>
```

下载或继续下载对象，验证所有分段后在任务目录中发布文件。

- `target`　目标对象和临时读取凭证。
- `destination`　任务目录下尚不存在的单个文件名，续传时使用原文件名。
- `options`　任务标识和调度参数。maxParts 必须为 0，否则以 FT_INVALID 拒绝。
- `renew`　返回同一存储目标及新临时凭证的异步回调。回调内请勿等待此实例关闭。
- `onProgress`　可选的单任务回调。包含在途进度，续签时不会重复通知相同起点。
- `onStateChange`　可选单文件状态回调。等待时通知 queued，获准后通知 running，续签时通知 retrying。

**返回值**　Promise 返回最后一次原生调用的进度。客户端已关闭或关闭后无法继续续签、重试时以 FT_CLOSED 拒绝。

#### TransferClient.downloadByUrl

```ts
async downloadByUrl(target: PresignedTarget, destination: string, options: TransferOptions,
    renew: () => Promise<PresignedTarget>, onProgress?: (progress: TransferProgress) => void,
    onStateChange?: (state: TransferState) => void): Promise<TransferProgress>
```

使用预签名 GET 链接下载，授权明确过期时至多续签一次。

- `target`　原始链接和稳定资源标识。
- `destination`　单个新文件名。
- `options`　任务参数，maxParts 为 0。
- `renew`　为同一资源重新获取授权，不能从 HTTPS 降级到 HTTP。
- `onProgress`　可选进度回调。
- `onStateChange`　可选状态通知，续签前通知 retrying。

**返回值**　版本变化时以 FT_CHANGED 拒绝，其他错误按原生状态码返回。

#### TransferClient.close

```ts
close(): Promise<void>
```

停止接收新任务、发起续签和重试。已经开始的传输或续签会继续执行，持久化任务意图保持不变。

**返回值**　所有在途调用结束后 Promise 完成。重复调用返回同一个 Promise，已关闭的实例不能重新打开。

### [TransferStore](../platforms/harmony/transfer/Index.ets#L540)

查询和控制应用私有目录中的持久化任务，确认宿主已处理的成功结果。仅可更改活动任务的执行意图，重复设置同一意图不会重置进度。正在合并上传、发布下载文件或已成功的任务若收到暂停、恢复或取消请求，Promise 将以 FT_CONFLICT 拒绝。同一任务始终使用创建时的目录和 scope。scope 为非空稳定标识，最多 100 个 UTF-8 字节，应区分环境、租户和账号，不得包含凭证。参数无效或存储操作失败时 Promise 分别以FT_INVALID 或 FT_STORAGE_ERROR 拒绝。

#### TransferStore.queueList

```ts
static queueList(directory: string, scope: string): Promise<QueueRecord[]>
```

列出重启后可接管的待办标记，不会自动打开文件或访问网络。

- `directory`　私有任务目录。
- `scope`　任务所属的隔离范围。

**返回值**　按首次入队顺序排列的列表，包括正在执行或暂停的托管任务。

#### TransferStore.queueAdd

```ts
static queueAdd(directory: string, scope: string, taskId: string, direction: string, paused: boolean): Promise<void>
```

保存待办标记。TransferManager 已自动维护此日志，底层桥接可以单独调用。

- `directory`　私有任务目录。
- `scope`　任务所属的隔离范围。
- `taskId`　稳定的非敏感任务标识。
- `direction`　upload 或 download。
- `paused`　是否暂停。

**返回值**　持久化后完成。重复添加返回 FT_BUSY。

#### TransferStore.queuePause

```ts
static queuePause(directory: string, scope: string, taskId: string, paused: boolean): Promise<void>
```

更新日志中的暂停标记。已有传输断点时，须另外控制任务的执行意图。

- `directory`　私有任务目录。
- `scope`　任务所属的隔离范围。
- `taskId`　已登记的任务标识。
- `paused`　是否暂停。

**返回值**　持久化后完成。

#### TransferStore.queueRemove

```ts
static queueRemove(directory: string, scope: string, taskId: string): Promise<void>
```

仅删除待办日志，保留断点和未确认结果。请先关闭该任务的执行者。

- `directory`　私有任务目录。
- `scope`　任务所属的隔离范围。
- `taskId`　要移除的任务标识。

**返回值**　持久化后完成，可重复移除。

#### TransferStore.get

```ts
static get(directory: string, scope: string, taskId: string): Promise<TransferSnapshot>
```

读取单个任务在查询时的状态，不改变确认标记。

- `directory`　已存在的应用私有目录绝对路径。
- `scope`　任务所属的隔离范围标识。
- `taskId`　任务 ID。

**返回值**　Promise 返回任务快照，找不到任务时以 FT_NOT_FOUND 拒绝。

#### TransferStore.pause

```ts
static pause(directory: string, scope: string, taskId: string): Promise<void>
```

保存暂停意图，保留已确认的分片。调用成功时，在途请求可能仍在结束过程中。

- `directory`　已存在的应用私有目录绝对路径。
- `scope`　任务所属的隔离范围标识。
- `taskId`　要暂停的任务 ID。

**返回值**　暂停意图持久化后 Promise 完成。任务不存在时以 FT_NOT_FOUND 拒绝，任务已取消或状态冲突时以 FT_CONFLICT 拒绝。

#### TransferStore.resume

```ts
static resume(directory: string, scope: string, taskId: string): Promise<void>
```

允许任务继续执行。此操作不发起网络请求，宿主需再次调用 ResumableTransfer.upload 或 download。

- `directory`　已存在的应用私有目录绝对路径。
- `scope`　任务所属的隔离范围标识。
- `taskId`　要恢复的任务 ID。

**返回值**　运行意图持久化后 Promise 完成。任务不存在时以 FT_NOT_FOUND 拒绝，任务已取消或状态冲突时以 FT_CONFLICT 拒绝。

#### TransferStore.cancel

```ts
static cancel(directory: string, scope: string, taskId: string): Promise<void>
```

持久化不可恢复的取消意图。宿主还需单独调用 ResumableTransfer.cleanup 清理上传会话或下载临时文件。

- `directory`　已存在的应用私有目录绝对路径。
- `scope`　任务所属的隔离范围标识。
- `taskId`　要取消的任务 ID。

**返回值**　取消意图持久化后 Promise 完成。任务不存在时以 FT_NOT_FOUND 拒绝，状态冲突时以 FT_CONFLICT 拒绝。

#### TransferStore.pending

```ts
static pending(directory: string, scope: string): Promise<string[]>
```

列出已成功且仍待宿主确认的任务。应用重启后可再次查询。

- `directory`　已存在的应用私有目录绝对路径。
- `scope`　任务所属的隔离范围标识。

**返回值**　Promise 返回任务 ID 数组。没有待确认结果时返回空数组，查询失败时拒绝。

#### TransferStore.unfinished

```ts
static unfinished(directory: string, scope: string): Promise<string[]>
```

列出当前作用域中运行、暂停、正在合并上传或发布下载文件，以及已取消但仍待清理的任务。查询不会自动恢复任务。处理前请用 get 复查阶段和执行意图，避免恢复已暂停的任务或重发合并请求。成功待确认的任务请用 pending 查询。

- `directory`　已存在的应用私有目录绝对路径。
- `scope`　任务所属的隔离范围标识。

**返回值**　Promise 返回按任务 ID 升序排列的字符串数组，无匹配项时返回空数组。存储访问失败时以 FT_STORAGE_ERROR 拒绝。

#### TransferStore.acknowledge

```ts
static acknowledge(directory: string, scope: string, taskId: string): Promise<void>
```

清除成功任务的待确认标记。宿主应按任务 ID 幂等保存业务结果后再确认。重复确认同一成功任务是安全的，任务详情仍可查询。

- `directory`　已存在的应用私有目录绝对路径。
- `scope`　任务所属的隔离范围标识。
- `taskId`　已完成业务处理的任务 ID。

**返回值**　确认成功后 Promise 完成且无返回值，任务不存在或尚未成功时以 FT_CONFLICT 拒绝。

### [TransferQueue](../platforms/harmony/transfer/Index.ets#L761)

使用 new TransferQueue() 创建内存队列。每个队列独享一个 TransferClient，按入队顺序启动任务。名额与其他实例共享，由 TransferScheduler 统一分配。某个方向已满时，另一方向仍可利用剩余名额。每个任务以目录、scope 和任务 ID 去重。重复排队或重复运行时以 FT_BUSY 拒绝。等待中的任务不写入数据库，进程退出后由宿主重新提交。已经开始的任务使用原有持久化断点。进度回调包含平均速度和预计剩余时间，成功仍以 completed 为准。

#### TransferQueue.upload

```ts
upload(target: S3Target, fd: number, options: TransferOptions,
    renew: () => Promise<S3Target>, onProgress?: (progress: TransferQueueProgress) => void,
    onStateChange?: (state: TransferState) => void): Promise<TransferProgress>
```

排队上传。凭证过期后由内置客户端按任务续签一次，续签期间保留并发名额。

- `target`　目标和临时凭证，入队时复制。
- `fd`　宿主须保持源描述符打开且文件不变，直到返回的 Promise 结束，包含排队期间。
- `options`　分片传输参数，maxParts 必须为 0。
- `renew`　提供同一目标新授权的回调，需设置超时，回调内请勿等待队列关闭。
- `onProgress`　可选进度回调，抛出的同步异常不影响任务。
- `onStateChange`　可选单文件状态回调。撤回时通知 canceled，关闭等待任务时通知 closed。

**返回值**　上传结果。排队期间被移除时以 FT_CANCELED 拒绝，队列已关闭时以 FT_CLOSED 拒绝。

#### TransferQueue.download

```ts
download(target: S3Target, destination: string, options: TransferOptions,
    renew: () => Promise<S3Target>, onProgress?: (progress: TransferQueueProgress) => void,
    onStateChange?: (state: TransferState) => void): Promise<TransferProgress>
```

排队下载，复用已有断点。仅成功发布后目标文件可用。

- `target`　存储目标和临时凭证，入队时复制。
- `destination`　任务目录中的目标文件名，续传时沿用原文件名。
- `options`　分片传输参数，maxParts 必须为 0。
- `renew`　提供同一目标新授权的回调，需设置超时，回调内请勿等待队列关闭。
- `onProgress`　可选进度回调，抛出的同步异常不影响任务。
- `onStateChange`　可选单文件状态回调。撤回时通知 canceled，关闭等待任务时通知 closed。

**返回值**　下载结果。排队期间被移除时以 FT_CANCELED 拒绝，队列已关闭时以 FT_CLOSED 拒绝。

#### TransferQueue.downloadByUrl

```ts
downloadByUrl(target: PresignedTarget, destination: string, options: TransferOptions,
    renew: () => Promise<PresignedTarget>, onProgress?: (progress: TransferQueueProgress) => void,
    onStateChange?: (state: TransferState) => void): Promise<TransferProgress>
```

排队下载预签名对象，与其他下载按目标文件名互斥。

- `target`　原始 GET 授权和稳定资源标识。
- `destination`　私有目录内的新文件名。
- `options`　任务参数，maxParts 为 0。
- `renew`　同一资源的续签回调，最多调用一次。
- `onProgress`　可选进度、速度和剩余时间回调。
- `onStateChange`　可选单任务状态通知。

**返回值**　成功后返回下载结果，排队撤回时以 FT_CANCELED 拒绝。

#### TransferQueue.cancelQueued

```ts
async cancelQueued(directory: string, scope: string, taskId: string): Promise<boolean>
```

仅撤回尚未启动的排队请求，保留已有断点和任务意图。取消持久化任务另用 TransferStore.cancel。

- `directory`　任务目录。
- `scope`　任务所属的隔离范围标识。
- `taskId`　要撤回的任务 ID。

**返回值**　成功撤回返回 true，同时原调用以 FT_CANCELED 拒绝。已启动或不存在时返回 false。

#### TransferQueue.recoverable

```ts
async recoverable(directory: string, scope: string): Promise<TransferSnapshot[]>
```

进程重启后筛选可继续的任务，不改变任务意图，不发起网络请求。宿主重新取得凭证和文件后调用 upload 或 download。暂停、取消、成功及本队列已接收的任务不返回。合并结果未知的上传需另行 verifyUpload，待发布下载可继续。

- `directory`　已有任务库的应用私有目录。
- `scope`　当前账号的隔离范围标识。

**返回值**　按任务 ID 排序的候选快照。查询不会锁定任务，真正启动时 SDK 会再次检查状态和资源身份。

#### TransferQueue.close

```ts
close(): Promise<void>
```

拒绝新请求，排队中的任务以 FT_CLOSED 拒绝。已启动的传输遵循 TransferClient.close 语义。

**返回值**　在途调用和任务查询结束后完成。重复关闭返回相同的 Promise。

### [TransferScheduler](../platforms/harmony/transfer/Index.ets#L967)

进程级原生调度器。所有分片任务、队列和桥接实例共享限制。常规使用只需 configure 和 stats，需要自行管理工作线程或跨语言控制时，按 claim、enqueue、ready、执行、finish、release 的顺序使用。

#### TransferScheduler.configure

```ts
static configure(files: number = 2, parts: number = 2, requests: number = 2,
    uploads: number = files, downloads: number = files): void
```

在创建任务前配置并发预算。仍有任务实例时返回 FT_BUSY。

- `files`　同时执行的文件数上限，1 至 8，默认 2。
- `parts`　每个文件的分片并发上限，1 至 4，默认 2。
- `requests`　全进程分片名额上限，1 至 32，默认 2。
- `uploads`　同时上传的文件数上限，1 至 8，省略时沿用 files。
- `downloads`　同时下载的文件数上限，1 至 8，省略时沿用 files。

#### TransferScheduler.stats

```ts
static stats(): TransferStats
```

获取同一时刻的全局调度统计。

**返回值**　运行数、等待数及分片名额占用。

#### TransferScheduler.claimUpload

```ts
static claimUpload(options: TransferOptions, endpoint: string, bucket: string, objectKey: string): number
```

占用任务和远端写入目标，直至调用 release。不同 scope 也不能同时写同一对象。

- `options`　传输参数，不含 ticket。
- `endpoint`　远端地址。
- `bucket`　存储桶。
- `objectKey`　目标对象原始键。

**返回值**　仅在本进程有效的实例编号。任务重复返回 FT_BUSY，写目标冲突返回 FT_CONFLICT。

#### TransferScheduler.claimUrlUpload

```ts
static claimUrlUpload(options: TransferOptions, url: string): number
```

为单次 PUT 占用实例和写入目标。enqueue、ready 后将 ticket 传给 UrlUpload.uploadByUrl。

- `options`　任务身份及调度参数，不含 ticket。
- `url`　已编码的地址，调度器只需协议、主机及路径，无需签名查询参数。

**返回值**　仅在本进程有效的实例编号。原调用结束后使用 release 释放。

#### TransferScheduler.cancelUrlUpload

```ts
static cancelUrlUpload(ticket: number): boolean
```

请求取消已获准的预签名 PUT。仍在排队时请调用 withdraw。

- `ticket`　已获准的单次 PUT 实例编号。

**返回值**　仅表示已接收请求，实际结果取决于原上传 Promise。

#### TransferScheduler.claimDownload

```ts
static claimDownload(options: TransferOptions, destination: string): number
```

占用任务和本地写入目标，直至调用 release。

- `options`　传输参数，不含 ticket。
- `destination`　任务目录内的单个文件名。

**返回值**　仅在本进程有效的实例编号。

#### TransferScheduler.enqueue

```ts
static enqueue(ticket: number): boolean
```

申请全局文件、方向与分片名额。同方向按入队顺序分配。

- `ticket`　已创建的实例编号。

**返回值**　当前任务在本次入队时需要等待返回 true，立即获准返回 false。两种情况均须再调用 ready。

#### TransferScheduler.ready

```ts
static ready(ticket: number): Promise<void>
```

每轮入队后调用一次，不会占用传输线程。

- `ticket`　已入队的实例编号。

**返回值**　获准后完成，随后在 ResumableTransfer 的 options 中传入同一 ticket。

#### TransferScheduler.withdraw

```ts
static withdraw(ticket: number): boolean
```

仅撤回仍在等待的申请，实例与目标保留。

- `ticket`　已入队的实例编号。

**返回值**　撤回成功返回 true。已执行的分片任务通过任务库控制，单次 PUT 使用 cancelUrlUpload。

#### TransferScheduler.finish

```ts
static finish(ticket: number): void
```

本轮传输退出后归还名额，保留任务与写入目标。

- `ticket`　实例编号。

#### TransferScheduler.release

```ts
static release(ticket: number): void
```

销毁实例，释放名额和写入目标。必须等待原生网络调用退出。

- `ticket`　实例编号。

### [TransferManager](../platforms/harmony/transfer/Index.ets#L1094)

内置等待队列与任务句柄。宿主负责提供可用授权以及原始文件。日志不保存凭证或文件内容。调用失败后用 list 查看待办记录，重新提供与原任务一致的参数并传入 restore 为 true。

#### TransferManager.upload

```ts
static upload(target: S3Target, fd: number, options: TransferOptions,
    onProgress?: (progress: TransferProgress) => void, restore: boolean = false,
    onStateChange?: (state: TransferState) => void): ManagedTask
```

创建或接管一个分片上传。

- `target`　目标及有效的临时授权。
- `fd`　原始文件描述符，排队和暂停期间均需保持打开，直到 result 结束。
- `options`　任务参数，maxParts 为 0，不传 ticket。
- `onProgress`　可选进度回调。
- `restore`　是否接管 list 中的任务。
- `onStateChange`　可选单文件状态回调。恢复已暂停的任务时先通知 paused，恢复传输时重新参与调度。

**返回值**　可暂停、恢复、取消和关闭的实例。

#### TransferManager.download

```ts
static download(target: S3Target, destination: string, options: TransferOptions,
    onProgress?: (progress: TransferProgress) => void, restore: boolean = false,
    onStateChange?: (state: TransferState) => void): ManagedTask
```

创建或接管一个分段下载。

- `target`　目标及有效的临时授权。
- `destination`　私有任务目录内的单个目标文件名。
- `options`　任务参数，maxParts 为 0，不传 ticket。
- `onProgress`　可选进度回调。
- `restore`　是否接管 list 中的任务。
- `onStateChange`　可选单文件状态回调。恢复已暂停的任务时先通知 paused，恢复传输时重新参与调度。

**返回值**　可暂停、恢复、取消和关闭的实例。

#### TransferManager.downloadByUrl

```ts
static downloadByUrl(target: PresignedTarget, destination: string, options: TransferOptions,
    onProgress?: (progress: TransferProgress) => void, restore: boolean = false,
    onStateChange?: (state: TransferState) => void): ManagedTask
```

创建或接管预签名下载。待办日志只保存任务信息，重启后需重新提供授权。

- `target`　原始 GET 链接和稳定资源标识。
- `destination`　目标文件名，续传时保持一致。
- `options`　任务参数，maxParts 为 0，不传 ticket。
- `onProgress`　可选进度回调。
- `restore`　是否恢复同一账号、任务和资源。
- `onStateChange`　可选单文件状态回调。

**返回值**　可暂停、恢复、取消及关闭的实例。过期失败后可提供新链接并传入 restore。

#### TransferManager.list

```ts
static list(directory: string, scope: string): Promise<QueueRecord[]>
```

查询当前待办日志，包括未开始的等待任务。

- `directory`　私有任务目录。
- `scope`　任务所属隔离范围。

**返回值**　按首次入队顺序列出任务，不自动发起请求。

### [TransferQueueProgress](../platforms/harmony/transfer/Index.ets#L686)

排队任务的进度。按本轮新增的传输字节估算速度，包含在途字节。

继承 `TransferProgress` 的全部字段，并增加下列属性。

| 属性 | 类型 | 说明 |
| --- | --- | --- |
| `bytesPerSecond` | `number \| null` | 从本次起点到当前的平均字节数每秒。首次通知、未新增字节或时间不足时为 null。 |
| `remainingSeconds` | `number \| null` | 按平均速度估计的剩余整秒数，向上取整。无法估算或等待合并、发布时为 null，成功后为 0。 |

### [ManagedTask](../platforms/harmony/transfer/Index.ets#L1078)

一次托管任务的生命周期。每个控制命令独立完成，暂停不会结束 result。

| 属性 | 类型 | 说明 |
| --- | --- | --- |
| `ready` | `Promise<void>` | 待办日志已经落盘，任务已入队或恢复为暂停。 |
| `result` | `Promise<TransferProgress>` | 最终传输结果。取消、关闭未执行任务分别以 FT_CANCELED、FT_CLOSED 拒绝。 |
| `pause` | `() => Promise<void>` | 暂停等待或在途任务，保留已确认的断点和写入目标。 |
| `resume` | `() => Promise<void>` | 以原参数重新排队。 |
| `cancel` | `() => Promise<void>` | 终止任务，清理未完成的分片和待办标记。 |
| `close` | `() => Promise<void>` | 撤回未执行的申请并保留日志，已经获准的任务等待传输结束。 |

### [TransferSnapshot](../platforms/harmony/transfer/src/main/cpp/types/libftcore/Index.d.ts#L1)

任务的只读快照。字节数采用十进制字符串，保留 64 位整数精度。

| 属性 | 类型 | 说明 |
| --- | --- | --- |
| `taskId` | `string` | 当前 scope 内的稳定任务 ID，供宿主幂等处理业务结果。 |
| `resourceId` | `string` | 创建任务时关联的业务资源标识。 |
| `resultId` | `string` | 任务成功时记录的结果标识，尚无结果时为空字符串。 |
| `direction` | `'upload' \| 'download'` | 传输方向，upload 表示上传，download 表示下载。 |
| `intent` | `'run' \| 'pause' \| 'cancel'` | 用户希望任务运行、暂停或取消的意图，实际执行阶段见 phase。 |
| `phase` | `'active' \| 'finalizing' \| 'succeeded'` | 持久化阶段，依次表示活动、正在合并上传或发布下载文件、已成功。仅活动阶段允许修改意图。 |
| `totalBytes` | `string` | 任务的总字节数，十进制。 |
| `confirmedBytes` | `string` | 已持久确认的字节数，十进制，不含在途数据。 |
| `pendingAck` | `boolean` | 为 true 时，宿主仍需处理成功结果并调用 acknowledge。 |

### [QueueRecord](../platforms/harmony/transfer/src/main/cpp/types/libftcore/Index.d.ts#L77)

等待日志中的任务，按首次入队顺序列出。不会保存临时授权、URI 或文件描述符。

| 属性 | 类型 | 说明 |
| --- | --- | --- |
| `taskId` | `string` | 任务所属 scope 内的稳定标识。 |
| `direction` | `'upload' \| 'download'` | 文件传输方向。 |
| `paused` | `boolean` | 恢复时是否应保持暂停。 |

### [S3Target](../platforms/harmony/transfer/src/main/cpp/types/libfts3/Index.d.ts#L1)

本次调用使用的存储目标及临时授权。凭证应仅存于内存，避免记录或序列化整个对象。

| 属性 | 类型 | 说明 |
| --- | --- | --- |
| `endpoint` | `string` | 仅含协议、主机及可选端口的 HTTPS 或 HTTP 地址。HTTP 明文传输，请优先使用 HTTPS。 |
| `region` | `string` | 用于 SigV4 签名的存储区域。 |
| `bucket` | `string` | 路径式寻址使用的存储桶名称。 |
| `objectKey` | `string` | 未经 URL 转义的对象键，最多 1024 个 UTF-8 字节，由 SDK 编码。 |
| `accessKeyId` | `string` | 临时访问密钥标识，与本次会话的密钥和令牌配套使用。 |
| `secretAccessKey` | `string` | 临时访问密钥，仅用于请求签名。 |
| `sessionToken` | `string` | 与临时访问密钥一起签发的会话令牌。 |
| `expirationUnixSeconds` | `number` | 临时凭证到期时间，使用 Unix 时间戳，单位为秒。 |

### [PresignedTarget](../platforms/harmony/transfer/src/main/cpp/types/libfts3/Index.d.ts#L21)

仅用于分段下载的预签名 GET 授权，禁止在日志或任务库中保存完整 URL。

| 属性 | 类型 | 说明 |
| --- | --- | --- |
| `url` | `string` | 服务端返回的原始 HTTP 或 HTTPS GET 地址，最多 32768 个 UTF-8 字节，建议使用 HTTPS。 |
| `resourceId` | `string` | 宿主提供的稳定资源标识，1 至 1024 个 UTF-8 字节，不能使用完整 URL 或其他凭证。 |

### [UrlUploadTarget](../platforms/harmony/transfer/src/main/cpp/types/libfts3/Index.d.ts#L29)

一次 PUT 上传授权。仅在内存中使用，禁止写入日志或任务库。

| 属性 | 类型 | 说明 |
| --- | --- | --- |
| `url` | `string` | 原始预签名 PUT 地址。保留百分号编码和全部查询参数。 |
| `headers?` | `string[]` | 可选的签名请求头，依次填写名称和值，最多 32 对。例如 ['Content-Type', 'application/pdf']。 |

### [SmallObjectProgress](../platforms/harmony/transfer/src/main/cpp/types/libfts3/Index.d.ts#L37)

整文件请求只有一次远端确认。开始时总长度未知，成功后才报告完整字节数。

| 属性 | 类型 | 说明 |
| --- | --- | --- |
| `totalBytes` | `string \| null` | 开始时为 null，成功后为十进制的对象字节数。 |
| `confirmedBytes` | `string` | 开始时为字符串 0，成功后为完整字节数。 |
| `completed` | `boolean` | 仅在整次请求成功后为 true。空文件也以此字段判断完成。 |

### [S3Result](../platforms/harmony/transfer/src/main/cpp/types/libfts3/Index.d.ts#L47)

整文件请求成功后返回的元数据。

| 属性 | 类型 | 说明 |
| --- | --- | --- |
| `bytes` | `number` | 上传或下载的对象字节数。 |
| `httpStatus` | `number` | 成功响应的 HTTP 状态码。 |
| `etag` | `string` | 服务端返回的 ETag，包含双引号，可直接用作条件下载的 expectedETag。 |

### [TransferOptions](../platforms/harmony/transfer/src/main/cpp/types/libfts3/Index.d.ts#L57)

分片传输的任务标识和调度参数。数值参数均为整数。

| 属性 | 类型 | 说明 |
| --- | --- | --- |
| `directory` | `string` | 已存在的应用私有目录绝对路径，最多 4095 个 UTF-8 字节。任务库和下载文件位于该目录下。 |
| `scope` | `string` | 用于隔离环境、租户和账号的非空标识，最多 100 个 UTF-8 字节，不得包含凭证。 |
| `taskId` | `string` | 在同一 scope 内唯一的稳定任务 ID，长度为 1 至 255 个 UTF-8 字节。 |
| `partBytes` | `number` | 单位为字节。上传片长 5 至 8 MiB，下载段长 256 KiB 至 8 MiB。末片可以更短，恢复和清理沿用原值。 |
| `concurrency` | `number` | 单文件请求的分片并发数，取 1 至 4 的整数，受全局预算约束。 |
| `maxParts` | `number` | 本次调用最多传输的片数。0 表示处理全部剩余分片，1 至 10000 表示分批处理。 |
| `ticket?` | `number` | 调度器签发的临时句柄，仅供已获准的任务使用。普通调用省略，由原生层自动分配。 |

### [TransferProgress](../platforms/harmony/transfer/src/main/cpp/types/libfts3/Index.d.ts#L75)

分片传输及预签名 PUT 进度。字节数以十进制字符串保留 64 位整数精度。

| 属性 | 类型 | 说明 |
| --- | --- | --- |
| `totalBytes` | `string` | 任务的总字节数。 |
| `transferredBytes` | `string` | 当前已确认字节与在途字节总和。用于界面展示，重试时可能回退，不能用作断点。 |
| `confirmedBytes` | `string` | 已写入任务库的分片回执对应的字节数之和。单次 PUT 只在成功时确认全部字节。 |
| `transferredParts` | `number` | 本次调用实际传输的片数。 |
| `reusedParts` | `number` | 本次调用复用的已确认片数。 |
| `completed` | `boolean` | 整个任务是否完成。仅完成当前批次时为 false，宿主可继续调用。 |
| `etag` | `string` | 完成时返回带双引号的对象 ETag，未完成时为空字符串。 |
| `peakInFlight` | `number` | 本次调用观测到的在途请求并发峰值。 |

### [TransferProgressEvent](../platforms/harmony/transfer/src/main/cpp/types/libfts3/Index.d.ts#L95)

客户端订阅事件。只包含任务标识和计数，不包含文件内容或授权。

| 属性 | 类型 | 说明 |
| --- | --- | --- |
| `scope` | `string` | 任务所属的隔离范围。 |
| `taskId` | `string` | 宿主指定的任务 ID。 |
| `direction` | `'upload' \| 'download'` | 上传或下载。 |
| `progress` | `TransferProgress` | 本次通知对应的进度快照。 |

### [TransferStats](../platforms/harmony/transfer/src/main/cpp/types/libfts3/Index.d.ts#L178)

当前进程内所有实例共享的调度统计。

| 属性 | 类型 | 说明 |
| --- | --- | --- |
| `running` | `number` | 已分配执行名额的任务数。 |
| `waiting` | `number` | 正在排队的任务数，暂停任务除外。 |
| `reservedRequests` | `number` | 已分配的分片请求名额，并非实时网络连接数。 |

<a id="c-store"></a>

## C 接口 · [file_transfer.h](../include/file_transfer.h)

上传和下载任务的本地持久化接口（预览版）。

任务库保存执行意图、传输进度、分片回执和待确认结果。调用方负责网络请求、文件读写、发布和远端清理。任务标识、资源标识及回执会写入数据库，请勿传入凭据、预签名 URL 或其他敏感信息。

**线程与所有权**

所有调用同步执行。一个句柄由一个工作线程串行使用，读、写、关闭均不可并发。同一任务的状态变更应串行提交。输入字符串须为以 NUL 结尾的非空 UTF-8，调用方负责在函数返回前保持其有效。输出字符串和数组由句柄持有，调用方不能修改或释放，需要保留时请在同一句柄的下一次调用或关闭之前复制。

**任务状态与代次**

新任务以 FT_ACTIVE、FT_RUN 和代次 1 开始。派发请求时保存当前代次，提交回执时传回派发时的值。变更意图、接管执行、更换下载临时文件或回退合并与发布阶段后，通过 ft_store_get() 读取新代次。旧请求不得改用新代次补交回执。上传合并或下载发布前先进入 FT_FINALIZING，核实结果后再确认成功。重启后通过 ft_store_unfinished() 找到待继续、待核实或待清理的任务。成功结果在宿主确认前保留，可通过 ft_store_pending() 单独获取。

[`ft_abi_version`](#ft_abi_version) · [`ft_store_open`](#ft_store_open) · [`ft_store_close`](#ft_store_close) · [`ft_store_create_upload`](#ft_store_create_upload) · [`ft_store_create_download`](#ft_store_create_download) · [`ft_store_reset_download`](#ft_store_reset_download) · [`ft_store_commit_range`](#ft_store_commit_range) · [`ft_store_publishing`](#ft_store_publishing) · [`ft_store_finish_download`](#ft_store_finish_download) · [`ft_store_get`](#ft_store_get) · [`ft_store_change`](#ft_store_change) · [`ft_store_reopen`](#ft_store_reopen) · [`ft_store_bind_upload`](#ft_store_bind_upload) · [`ft_store_commit_part`](#ft_store_commit_part) · [`ft_store_discard_part`](#ft_store_discard_part) · [`ft_store_get_part`](#ft_store_get_part) · [`ft_store_finalizing`](#ft_store_finalizing) · [`ft_store_rollback_finalizing`](#ft_store_rollback_finalizing) · [`ft_store_finish`](#ft_store_finish) · [`ft_store_unfinished`](#ft_store_unfinished) · [`ft_store_mark_cleaned`](#ft_store_mark_cleaned) · [`ft_store_pending`](#ft_store_pending) · [`ft_store_acknowledge`](#ft_store_acknowledge) · [`ft_store_queue_list`](#ft_store_queue_list) · [`ft_store_queue_add`](#ft_store_queue_add) · [`ft_store_queue_pause`](#ft_store_queue_pause) · [`ft_store_queue_remove`](#ft_store_queue_remove)

### [ft_task_view](../include/file_transfer.h#L81)

ft_store_get() 返回的任务快照。

结构体存储由调用方提供，字符串指针借用自句柄。尚未设置或不适用的字符串为空字符串。经由同一句柄执行下一次调用后，已复制的数值仍可使用。

| C 字段声明 | 含义 |
| --- | --- |
| `uint32_t struct_size;` | 输入缓冲区大小，初始化为 sizeof(ft_task_view)，成功后为写入大小。 |
| `uint32_t abi_version;` | 调用前设为 FT_ABI_VERSION。 |
| `const char *resource_id;` | 宿主指定的资源标识。 |
| `const char *upload_id;` | 当前上传会话标识，上传成功或确认取消清理后清空。 |
| `const char *result_id;` | 成功时保存的业务结果标识，宿主确认后仍保留。 |
| `uint64_t size_bytes;` | 文件总字节数。 |
| `uint64_t part_bytes;` | 标准分片字节数，尾片可能更短。 |
| `uint64_t confirmed_bytes;` | 已确认分片的字节数之和，分片可能不连续。 |
| `uint64_t epoch;` | 当前执行代次，用于识别过期回执。 |
| `uint32_t intent;` | 执行意图，取 FT_RUN、FT_PAUSE 或 FT_CANCEL。 |
| `uint32_t phase;` | 处理阶段，取 FT_ACTIVE、FT_FINALIZING 或 FT_SUCCEEDED。 |
| `uint32_t pending_ack;` | 1 表示成功结果待宿主确认，0 表示无待确认结果。 |
| `uint32_t direction;` | 传输方向，取 FT_UPLOAD 或 FT_DOWNLOAD。 |
| `const char *object_version;` | 下载时固定的远端对象版本标识。 |
| `const char *temporary_id;` | 下载临时文件的身份标识，替换时必须更新，确认取消清理后清空。 |

### [ft_queue_record](../include/file_transfer.h#L412)

等待及运行中的托管任务。仅保存恢复所需的标识、方向和暂停意图。

| C 字段声明 | 含义 |
| --- | --- |
| `const char *task_id;` | 非敏感任务标识。 |
| `uint32_t direction;` | FT_UPLOAD 或 FT_DOWNLOAD。 |
| `uint32_t paused;` | 1 表示宿主明确暂停。重启后需显式恢复。 |

**FT_ABI_VERSION**　`1u`

| 常量 | 数值 | 含义 |
| --- | ---: | --- |
| `FT_OK` | 0 | 操作成功。 |
| `FT_INVALID` | 1 | 参数、结构体大小或 ABI 版本不符合约定。 |
| `FT_NOT_FOUND` | 2 | 查询的任务、分片回执或远端对象不存在。 |
| `FT_CONFLICT` | 3 | 任务标识重复，或操作与当前任务、代次或回执冲突。 |
| `FT_STORAGE_ERROR` | 4 | 目录检查、数据库打开、迁移或读写失败。 |
| `FT_OUT_OF_MEMORY` | 5 | 分配内存失败。 |
| `FT_INTERNAL` | 6 | 未归类的内部错误。 |
| `FT_BUSY` | 13 | 任务已被持有或调度器正在使用。 |
| `FT_RUN` | 0 | 允许执行当前阶段的操作。 |
| `FT_PAUSE` | 1 | 暂停派发及回执提交，保留已确认进度。 |
| `FT_CANCEL` | 2 | 取消后不可恢复，上传会话或临时文件由调用方负责清理。 |
| `FT_ACTIVE` | 0 | 可变更执行意图，处于运行状态时可提交回执。 |
| `FT_FINALIZING` | 1 | 回执已齐全，等待确认远端合并或本地文件发布结果。 |
| `FT_SUCCEEDED` | 2 | 传输结果已保存，是否仍待宿主确认由 pending_ack 表示。 |
| `FT_UPLOAD` | 0 | 上传到远端对象。 |
| `FT_DOWNLOAD` | 1 | 下载到本地文件。 |

<a id="ft_abi_version"></a>

### [ft_abi_version](../include/file_transfer.h#L105)

```c
uint32_t ft_abi_version(void);
```

查询运行时库支持的 C ABI 版本。

**返回值**　当前实现的 FT_ABI_VERSION，独立于数据库版本。

<a id="ft_store_open"></a>

### [ft_store_open](../include/file_transfer.h#L111)

```c
ft_status ft_store_open(const char *private_directory, const char *scope, ft_store **out);
```

打开指定作用域的任务库，按需建库或在事务中升级旧库。

- `private_directory`（输入）　已存在的应用私有目录绝对路径。不能为根目录，路径组件不得包含符号链接、单点或双点目录。
- `scope`（输入）　宿主为环境、租户和账号分配的稳定标识，最多 100 个 UTF-8 字节。各作用域独立建库，目录名使用可逆的十六进制编码。
- `out`（输出）　非空句柄输出地址。成功时由调用方负责关闭，失败时置为 NULL。

**返回码**

- `FT_OK`　可使用返回的句柄。
- `FT_INVALID`　路径格式、作用域或输出地址无效。
- `FT_STORAGE_ERROR`　路径不可用、数据库属于其他应用、版本未知或初始化失败。

**相关接口**　[`ft_store_close`](#ft_store_close)

<a id="ft_store_close"></a>

### [ft_store_close](../include/file_transfer.h#L125)

```c
void ft_store_close(ft_store *store);
```

关闭任务库，释放句柄及其持有的所有查询结果。

- `store`（输入）　要关闭的句柄。允许传入 NULL。非空句柄只能关闭一次。

**前置条件**　同一句柄的其他调用均已返回。

<a id="ft_store_create_upload"></a>

### [ft_store_create_upload](../include/file_transfer.h#L132)

```c
ft_status ft_store_create_upload(ft_store *store, const char *task, const char *resource,
                                 uint64_t bytes, uint64_t part_bytes);
```

创建上传任务及分片计划，初始上传会话为空。

- `store`（输入）　任务库句柄。
- `task`（输入）　作用域内唯一的任务标识，上传和下载共用该标识空间。
- `resource`（输入）　宿主用于定位源文件的稳定资源标识。
- `bytes`（输入）　文件总字节数，范围为 1 至 INT64_MAX。
- `part_bytes`（输入）　标准分片大小，范围为 1 至 INT64_MAX 字节。

**返回码**

- `FT_OK`　任务已创建，尚未发起远端上传。
- `FT_INVALID`　分片大小或总长度无效，或向上取整的片数超过 UINT32_MAX。
- `FT_CONFLICT`　任务标识已存在，原记录保持不变。

**相关接口**　[`ft_store_bind_upload`](#ft_store_bind_upload)

<a id="ft_store_create_download"></a>

### [ft_store_create_download](../include/file_transfer.h#L147)

```c
ft_status ft_store_create_download(ft_store *store, const char *task, const char *resource,
                                   uint64_t bytes, uint64_t part_bytes, const char *version,
                                   const char *temporary);
```

创建下载任务并固定对象版本和临时文件身份。

- `store`（输入）　任务库句柄。
- `task`（输入）　作用域内唯一的任务标识。
- `resource`（输入）　宿主用于定位远端对象的稳定资源标识。
- `bytes`（输入）　对象总字节数，范围为 1 至 INT64_MAX。
- `part_bytes`（输入）　标准下载区间大小，范围为 1 至 INT64_MAX 字节。
- `version`（输入）　本次下载固定使用的版本标识，例如保留双引号的 ETag。
- `temporary`（输入）　宿主分配的临时文件标识，应能区分同一路径下的不同文件。

**返回码**

- `FT_OK`　任务已创建。调用方负责创建和维护临时文件。
- `FT_INVALID`　分片计划无效或片数超过 UINT32_MAX。
- `FT_CONFLICT`　任务标识已存在。

<a id="ft_store_reset_download"></a>

### [ft_store_reset_download](../include/file_transfer.h#L164)

```c
ft_status ft_store_reset_download(ft_store *store, const char *task, uint64_t epoch,
                                  const char *temporary);
```

更换下载临时文件，在同一事务内清除所有回执、清零进度并将代次加一。

- `store`（输入）　任务库句柄。
- `task`（输入）　处于 FT_ACTIVE 且意图为 FT_RUN 的下载任务。
- `epoch`（输入）　更换前的当前代次。
- `temporary`（输入）　新文件的标识，必须与旧标识不同。

**返回码**

- `FT_OK`　对象版本保持不变。请重新读取代次再派发下载。
- `FT_CONFLICT`　任务状态或代次不匹配，或重复使用旧文件标识。

<a id="ft_store_commit_range"></a>

### [ft_store_commit_range](../include/file_transfer.h#L176)

```c
ft_status ft_store_commit_range(ft_store *store, const char *task, uint64_t epoch,
                                const char *version, const char *temporary,
                                uint32_t number, uint64_t length);
```

记录一个已持久化的下载区间，并在同一事务内更新确认字节数。

**前置条件**　调用方已核验响应状态、Content-Range、版本及长度，并完成按偏移写入和文件同步。

- `store`（输入）　任务库句柄。
- `task`（输入）　处于 FT_ACTIVE 且意图为 FT_RUN 的下载任务。
- `epoch`（输入）　派发区间请求时的代次。
- `version`（输入）　请求对应的对象版本标识。
- `temporary`（输入）　实际写入的临时文件标识。
- `number`（输入）　从 1 开始的区间编号，可乱序提交。
- `length`（输入）　实际写入的字节数，须符合分片计划，尾片按剩余字节数计算。

**返回码**

- `FT_OK`　已保存。重复提交相同回执不会重复累计进度。
- `FT_CONFLICT`　任务、代次、版本、文件、区间或已有回执不匹配。

<a id="ft_store_publishing"></a>

### [ft_store_publishing](../include/file_transfer.h#L193)

```c
ft_status ft_store_publishing(ft_store *store, const char *task, uint64_t epoch,
                             const char *version, const char *temporary);
```

在发布下载文件前核验全部区间，并在同一事务内将任务转为 FT_FINALIZING。

**前置条件**　调用方已同步临时文件。只有本调用成功后才可执行发布操作。

- `store`（输入）　任务库句柄。
- `task`（输入）　处于 FT_ACTIVE 且意图为 FT_RUN 的下载任务。
- `epoch`（输入）　当前执行代次。
- `version`（输入）　已核实的对象版本。
- `temporary`（输入）　待发布的临时文件标识。

**返回码**

- `FT_OK`　已记录发布意图。期间不再接受暂停、取消或区间回执。
- `FT_CONFLICT`　任务、代次、版本、临时文件不匹配，或回执未完整覆盖对象。

**说明**　进程重启后先核实文件是否已发布，避免重复发布或覆盖已有文件。

**相关接口**　[`ft_store_finish_download`](#ft_store_finish_download)

**相关接口**　[`ft_store_rollback_finalizing`](#ft_store_rollback_finalizing)

<a id="ft_store_finish_download"></a>

### [ft_store_finish_download](../include/file_transfer.h#L210)

```c
ft_status ft_store_finish_download(ft_store *store, const char *task, uint64_t epoch,
                                   const char *version, const char *temporary,
                                   const char *result_id);
```

检查下载区间完整性，保存成功结果并标记为待确认。

**前置条件**　调用方已验证并发布完整文件。此函数仅检查持久化回执和任务元数据。

- `store`（输入）　任务库句柄。
- `task`（输入）　处于 FT_FINALIZING 且意图为 FT_RUN 的下载任务。兼容旧调用方的 FT_ACTIVE 任务。
- `epoch`（输入）　本次下载的执行代次。
- `version`（输入）　已发布文件对应的对象版本。
- `temporary`（输入）　本次下载使用的临时文件标识。
- `result_id`（输入）　宿主可用于追踪发布结果的持久标识。

**返回码**

- `FT_OK`　任务进入 FT_SUCCEEDED，结果等待宿主确认。
- `FT_CONFLICT`　任务身份或状态不匹配，或回执未完整覆盖对象。

**相关接口**　[`ft_store_acknowledge`](#ft_store_acknowledge)

<a id="ft_store_get"></a>

### [ft_store_get](../include/file_transfer.h#L227)

```c
ft_status ft_store_get(ft_store *store, const char *task, ft_task_view *out);
```

读取任务快照，不改变代次或任务状态。

- `store`（输入）　任务库句柄。
- `task`（输入）　任务标识。
- `out`（输入输出）　调用方提供的快照，先设置 struct_size 和 abi_version。输出字符串须在同一句柄的下一次调用或关闭前复制。

**返回码**

- `FT_OK`　已写入快照。旧版上传结构体只可读取原有字段。
- `FT_NOT_FOUND`　此作用域中没有该任务。
- `FT_INVALID`　参数、版本或结构体大小无效。

<a id="ft_store_change"></a>

### [ft_store_change](../include/file_transfer.h#L239)

```c
ft_status ft_store_change(ft_store *store, const char *task, uint64_t epoch, uint32_t intent);
```

变更执行意图。意图实际改变时，代次加一并保留已有回执。

- `store`（输入）　任务库句柄。
- `task`（输入）　处于 FT_ACTIVE 的任务。
- `epoch`（输入）　变更前的当前代次。
- `intent`（输入）　目标意图，取 FT_RUN、FT_PAUSE 或 FT_CANCEL。

**返回码**

- `FT_OK`　意图已生效。以当前代次重复设置相同意图时，代次不变。
- `FT_INVALID`　意图值无效。
- `FT_CONFLICT`　阶段或代次不匹配，或尝试恢复已取消的任务。

**说明**　宿主负责停止派发、处理在途请求和清理上传会话或下载临时文件。

**相关接口**　[`ft_store_mark_cleaned`](#ft_store_mark_cleaned)

<a id="ft_store_reopen"></a>

### [ft_store_reopen](../include/file_transfer.h#L253)

```c
ft_status ft_store_reopen(ft_store *store, const char *task, uint64_t epoch);
```

新执行者接管运行中的任务，保留会话及回执并将代次加一。

- `store`（输入）　已打开的任务库句柄。
- `task`（输入）　需要接管的任务标识。
- `epoch`（输入）　接管前的当前代次。

**返回码**

- `FT_OK`　旧执行者尚未提交的回执将被拒绝，请调用 ft_store_get() 读取新代次。
- `FT_CONFLICT`　任务未处于 FT_ACTIVE 和 FT_RUN，或代次不匹配。

<a id="ft_store_bind_upload"></a>

### [ft_store_bind_upload](../include/file_transfer.h#L263)

```c
ft_status ft_store_bind_upload(ft_store *store, const char *task, uint64_t epoch, const char *upload);
```

绑定远端上传会话。更换会话时清除旧分片回执并清零进度，代次不变。

- `store`（输入）　任务库句柄。
- `task`（输入）　处于 FT_ACTIVE 且意图为 FT_RUN 的上传任务。
- `epoch`（输入）　当前执行代次。
- `upload`（输入）　远端返回的上传会话标识 UploadId。

**返回码**

- `FT_OK`　会话已绑定。再次绑定相同标识时保留已有进度。
- `FT_CONFLICT`　任务方向、状态或代次不匹配。

<a id="ft_store_commit_part"></a>

### [ft_store_commit_part](../include/file_transfer.h#L274)

```c
ft_status ft_store_commit_part(ft_store *store, const char *task, uint64_t epoch, const char *upload,
                              uint32_t number, uint64_t length, const char *etag);
```

将远端已确认的上传分片回执与累计进度一起提交。

- `store`（输入）　任务库句柄。
- `task`（输入）　处于 FT_ACTIVE 且意图为 FT_RUN 的上传任务。
- `epoch`（输入）　派发分片请求时的代次。
- `upload`（输入）　请求使用的上传会话标识。
- `number`（输入）　从 1 开始的分片编号，可乱序提交。
- `length`（输入）　分片字节数，须符合分片计划，尾片按剩余字节数计算。
- `etag`（输入）　远端返回的该分片 ETag，按原值保存和比较。

**返回码**

- `FT_OK`　已保存。相同回执重复提交只累计一次。
- `FT_CONFLICT`　任务、代次、会话、编号、长度或已有回执不匹配。

<a id="ft_store_discard_part"></a>

### [ft_store_discard_part](../include/file_transfer.h#L289)

```c
ft_status ft_store_discard_part(ft_store *store, const char *task, uint64_t epoch,
                               const char *upload, uint32_t number);
```

核对远端 ListParts 后，撤销缺失或不一致的本地上传回执并扣减该片已确认的字节数。

- `store`（输入）　已打开的任务库句柄。
- `task`（输入）　处于 FT_ACTIVE 且意图为 FT_RUN 的上传任务。
- `epoch`（输入）　本次核对使用的当前执行代次。
- `upload`（输入）　本次核对的上传会话标识 UploadId。
- `number`（输入）　从 1 开始且位于分片计划内的编号。

**返回码**

- `FT_OK`　已在同一事务内删除回执并更新进度。回执本就不存在时进度不变。
- `FT_INVALID`　句柄、任务标识或上传会话标识无效。
- `FT_CONFLICT`　任务、状态、代次、会话或分片编号不匹配。
- `FT_STORAGE_ERROR`　数据库操作失败，事务回滚。

**说明**　仅修改本地记录，保留远端会话和其他分片。重传成功后调用 ft_store_commit_part()。

<a id="ft_store_get_part"></a>

### [ft_store_get_part](../include/file_transfer.h#L305)

```c
ft_status ft_store_get_part(ft_store *store, const char *task, uint32_t number,
                            uint64_t *length, const char **etag);
```

读取指定分片的本地回执，可用于对照远端 ListParts 或查找缺失的下载区间。

- `store`（输入）　任务库句柄。
- `task`（输入）　上传或下载任务标识。
- `number`（输入）　从 1 开始的分片编号。
- `length`（输出）　已确认字节数的输出地址。
- `etag`（输出）　借用字符串的输出地址。上传返回分片 ETag，下载返回对象版本标识。字符串仅在同一句柄的下一次调用或关闭前有效。

**返回码**

- `FT_OK`　找到回执。
- `FT_NOT_FOUND`　任务或回执不存在，输出长度为 0，字符串指针为 NULL。
- `FT_INVALID`　编号为 0 或参数无效。

<a id="ft_store_finalizing"></a>

### [ft_store_finalizing](../include/file_transfer.h#L320)

```c
ft_status ft_store_finalizing(ft_store *store, const char *task, uint64_t epoch, const char *upload);
```

校验上传分片已完整覆盖文件，记录即将发起远端合并的状态。

- `store`（输入）　任务库句柄。
- `task`（输入）　处于 FT_ACTIVE 且意图为 FT_RUN 的上传任务。
- `epoch`（输入）　当前执行代次。
- `upload`（输入）　当前上传会话标识。

**返回码**

- `FT_OK`　任务进入 FT_FINALIZING，后续不再接受分片回执或意图变更。
- `FT_CONFLICT`　任务、代次或会话不匹配，或分片不完整。

**说明**　由调用方执行远端合并。若合并结果不确定，先核实远端结果再调用 ft_store_finish()。

<a id="ft_store_rollback_finalizing"></a>

### [ft_store_rollback_finalizing](../include/file_transfer.h#L332)

```c
ft_status ft_store_rollback_finalizing(ft_store *store, const char *task, uint64_t epoch,
                                      const char *binding);
```

将确定尚未合并或发布的任务退回 FT_ACTIVE，递增代次并保留已确认的回执。

**前置条件**　调用方已确认上传合并未执行（未发出或远端明确拒绝），或下载文件未发布，且没有在途操作。

**注意**　任务库无法检查远端对象或本地文件。结果未知时禁止回退，须先核实实际结果。

- `store`（输入）　任务库句柄。
- `task`（输入）　处于 FT_FINALIZING 且意图为 FT_RUN 的任务。
- `epoch`（输入）　进入合并或发布时的执行代次。
- `binding`（输入）　上传传入 UploadId，下载传入临时文件标识。

**返回码**

- `FT_OK`　已回退。请重新读取代次，旧代次不能再提交成功结果。
- `FT_CONFLICT`　任务状态、代次或绑定标识不匹配，任务保持不变。

**相关接口**　[`ft_store_get`](#ft_store_get)

<a id="ft_store_finish"></a>

### [ft_store_finish](../include/file_transfer.h#L347)

```c
ft_status ft_store_finish(ft_store *store, const char *task, uint64_t epoch, const char *upload,
                         const char *result_id);
```

在确认远端合并成功后保存上传结果，清空会话标识并标记为待确认。

- `store`（输入）　任务库句柄。
- `task`（输入）　处于 FT_FINALIZING 的上传任务。
- `epoch`（输入）　合并对应的执行代次。
- `upload`（输入）　合并对应的上传会话标识。
- `result_id`（输入）　宿主可用于追踪远端结果的持久标识。

**返回码**

- `FT_OK`　任务进入 FT_SUCCEEDED，结果等待宿主确认。
- `FT_CONFLICT`　任务、阶段、代次或会话不匹配，包括重复完成同一任务。

**相关接口**　[`ft_store_acknowledge`](#ft_store_acknowledge)

<a id="ft_store_unfinished"></a>

### [ft_store_unfinished](../include/file_transfer.h#L361)

```c
ft_status ft_store_unfinished(ft_store *store, const char *const **tasks, uint32_t *count);
```

按任务标识升序列出当前作用域内仍需处理的任务。

**详细说明**　包括运行中、已暂停、处于 FT_FINALIZING 的任务，以及取消后仍保留上传会话或下载临时文件标识的任务。成功任务即使尚未确认也不在此列表中。

- `store`（输入）　任务库句柄。
- `tasks`（输出）　由句柄持有的只读任务标识数组，空列表返回 NULL。
- `count`（输出）　数组中的任务个数。

**返回码**

- `FT_OK`　查询成功。查询本身不改变意图、阶段或代次。
- `FT_INTERNAL`　记录数超过 UINT32_MAX 或出现内部错误。

**注意**　请在同一句柄的下一次调用或关闭前复制所有需要的标识。逐项处理前通过ft_store_get() 复查状态，不能自动恢复已暂停任务或重放结果未知的合并操作。

**相关接口**　[`ft_store_mark_cleaned`](#ft_store_mark_cleaned)

**相关接口**　[`ft_store_pending`](#ft_store_pending)

<a id="ft_store_mark_cleaned"></a>

### [ft_store_mark_cleaned](../include/file_transfer.h#L377)

```c
ft_status ft_store_mark_cleaned(ft_store *store, const char *task, uint64_t epoch);
```

确认已完成取消清理，清空上传会话和下载临时文件标识。

**前置条件**　调用方已停止在途操作，并确认对应上传会话或临时文件已清理或不存在。

- `store`（输入）　任务库句柄。
- `task`（输入）　处于 FT_ACTIVE 且意图为 FT_CANCEL 的任务。
- `epoch`（输入）　取消生效后通过 ft_store_get() 读取的当前代次。

**返回码**

- `FT_OK`　已标记，重复确认仍成功。任务保留取消状态、原代次、已确认进度和回执。
- `FT_CONFLICT`　任务不存在、状态不符或代次不匹配。

**注意**　此函数只更新本地记录。实际清理失败或结果未知时请保留标识以便重试。

**相关接口**　[`ft_store_unfinished`](#ft_store_unfinished)

<a id="ft_store_pending"></a>

### [ft_store_pending](../include/file_transfer.h#L390)

```c
ft_status ft_store_pending(ft_store *store, const char *const **tasks, uint32_t *count);
```

按任务标识升序列出本作用域中成功但尚未确认的上传和下载任务。

- `store`（输入）　任务库句柄。
- `tasks`（输出）　只读任务标识数组的输出地址，元素个数由 count 指定。
- `count`（输出）　任务个数的输出地址。为 0 时无需访问数组。

**返回码**

- `FT_OK`　查询成功，空列表同样返回成功。
- `FT_INTERNAL`　记录数超过 UINT32_MAX 或出现内部错误。

**注意**　数组及其中的字符串均归句柄所有。遍历中若要调用 ft_store_get()或其他同句柄接口，请先复制所有需要的任务标识。

<a id="ft_store_acknowledge"></a>

### [ft_store_acknowledge](../include/file_transfer.h#L402)

```c
ft_status ft_store_acknowledge(ft_store *store, const char *task);
```

宿主完成业务处理后，清除成功结果的待确认标记，保留任务和结果。

- `store`（输入）　任务库句柄。
- `task`（输入）　已成功的任务标识。

**返回码**

- `FT_OK`　已确认。重复确认同一成功任务仍返回成功。
- `FT_CONFLICT`　任务不存在或尚未成功。

**说明**　进程可能在业务处理完成后、确认前退出。宿主应按任务标识幂等处理结果。

<a id="ft_store_queue_list"></a>

### [ft_store_queue_list](../include/file_transfer.h#L419)

```c
ft_status ft_store_queue_list(ft_store *store, const ft_queue_record **records, uint32_t *count);
```

按登记顺序读取本作用域的待办任务。由宿主重新提供文件位置及授权。

- `store`（输入）　任务库句柄。
- `records`（输出）　句柄持有的借用数组。为空时返回空指针。
- `count`（输出）　记录数。

<a id="ft_store_queue_add"></a>

### [ft_store_queue_add](../include/file_transfer.h#L427)

```c
ft_status ft_store_queue_add(ft_store *store, const char *task_id, uint32_t direction, uint32_t paused);
```

在入队前登记待办任务。重复登记返回 FT_BUSY，不修改已有记录。

- `store`（输入）　任务库句柄。
- `task_id`（输入）　任务标识，最长 255 字节。
- `direction`（输入）　FT_UPLOAD 或 FT_DOWNLOAD。
- `paused`（输入）　0 或 1。

<a id="ft_store_queue_pause"></a>

### [ft_store_queue_pause](../include/file_transfer.h#L436)

```c
ft_status ft_store_queue_pause(ft_store *store, const char *task_id, uint32_t paused);
```

更新待办的暂停标记。记录缺失返回 FT_NOT_FOUND。执行中任务还需变更任务库意图。

- `store`（输入）　任务库句柄。
- `task_id`（输入）　任务标识。
- `paused`（输入）　1 为暂停，0 为允许重新排队。

<a id="ft_store_queue_remove"></a>

### [ft_store_queue_remove](../include/file_transfer.h#L444)

```c
ft_status ft_store_queue_remove(ft_store *store, const char *task_id);
```

幂等删除待办，不改动分片断点及待确认结果。

- `store`（输入）　任务库句柄。
- `task_id`（输入）　任务标识。

<a id="c-multipart"></a>

## C 接口 · [file_transfer_multipart.h](../include/file_transfer_multipart.h)

分片上传和分段下载的同步工作线程接口。

每次调用只操作一个任务，任务由目录、scope 和 task_id 共同标识。任务库使用 SDK 的独立 SQLite 文件。调用方提供临时授权并负责到期后续签。恢复时可以更新凭据、并发和本次片数预算，不能更换目标、分片大小或源内容。

**运行与恢复**

调用前为选项和进度结构体填写 struct_size 以及 FT_ABI_VERSION。进度仅在 FT_OK 时有效。completed 为 0 时可以再次调用同一接口继续执行。成功任务在宿主调用 ft_store_acknowledge() 前可通过 ft_store_pending() 查询。零字节对象请使用整文件接口。

[`ft_scheduler_claim_url_upload`](#ft_scheduler_claim_url_upload) · [`ft_scheduler_cancel_url_upload`](#ft_scheduler_cancel_url_upload) · [`ft_s3_upload_url_fd_observed`](#ft_s3_upload_url_fd_observed) · [`ft_s3_upload_fd`](#ft_s3_upload_fd) · [`ft_s3_upload_fd_observed`](#ft_s3_upload_fd_observed) · [`ft_s3_verify_upload_fd`](#ft_s3_verify_upload_fd) · [`ft_s3_download_file`](#ft_s3_download_file) · [`ft_s3_download_file_observed`](#ft_s3_download_file_observed) · [`ft_s3_cleanup_cancelled`](#ft_s3_cleanup_cancelled) · [`ft_s3_download_url_observed`](#ft_s3_download_url_observed) · [`ft_s3_cleanup_url`](#ft_s3_cleanup_url) · [`ft_scheduler_configure`](#ft_scheduler_configure) · [`ft_scheduler_configure_ex`](#ft_scheduler_configure_ex) · [`ft_scheduler_stats`](#ft_scheduler_stats) · [`ft_scheduler_claim`](#ft_scheduler_claim) · [`ft_scheduler_enqueue`](#ft_scheduler_enqueue) · [`ft_scheduler_enqueue_ex`](#ft_scheduler_enqueue_ex) · [`ft_scheduler_on_ready`](#ft_scheduler_on_ready) · [`ft_scheduler_withdraw`](#ft_scheduler_withdraw) · [`ft_scheduler_finish`](#ft_scheduler_finish) · [`ft_scheduler_release`](#ft_scheduler_release)

### [ft_progress_callback](../include/file_transfer_multipart.h#L77)

```c
typedef void (*ft_progress_callback)(const ft_transfer_progress *progress, void *user_data);
```

分片传输的实时进度回调，运行在调用传输函数的工作线程。

- `progress`（输入）　仅在回调期间有效，保留时请复制。不会包含文件内容或凭证。
- `user_data`（输入）　调用方提供的上下文，需保持有效直到传输函数返回。

**说明**　分片传输中约每 200 毫秒采样，有变化就通知，无变化时约每秒补报原值。起点、分片确认、成功完成立即通知。进度展示用 transferred_bytes，断点用 confirmed_bytes。最后一片确认时 completed 仍为 0，只有合并或发布成功才为 1。请快速返回，禁止跨 C 边界抛异常。函数返回后不会再回调。

### [ft_scheduler_callback](../include/file_transfer_multipart.h#L284)

```c
typedef void (*ft_scheduler_callback)(ft_status status, void *data);
```

可能同步或在任意工作线程触发。快速返回，不抛异常。在工作线程执行获准的传输。

- `status`（输入）　FT_OK 表示分配成功，FT_CONFLICT 表示已撤回。
- `data`（输入）　注册时提供的上下文。

### [ft_presigned_target](../include/file_transfer_multipart.h#L25)

一次操作的完整预签名 GET 或 PUT 地址。URL 只在本次执行期间借用，禁止持久化。

续签后须提供相同的资源标识。客户端不解码、拼接或重新签名路径与查询参数。

| C 字段声明 | 含义 |
| --- | --- |
| `uint32_t struct_size;` | 设为 sizeof(ft_presigned_target)。 |
| `uint32_t abi_version;` | 设为 FT_ABI_VERSION。 |
| `const char *url;` | 完整 HTTP 或 HTTPS 地址，最多 32768 字节，须已编码。 |
| `const char *resource_id;` | 下载的非敏感业务文件标识，PUT 忽略。1 到 1024 字节，不可使用 URL。 |
| `const char *system_ca_directory;` | HTTPS 同 ft_s3_target，iOS 固定传 "/"。 |

### [ft_transfer_options](../include/file_transfer_multipart.h#L50)

任务定位与单次调度参数。所有字符串在调用结束前应保持有效。

| C 字段声明 | 含义 |
| --- | --- |
| `uint32_t struct_size;` | 设为 sizeof(ft_transfer_options)。 |
| `uint32_t abi_version;` | 设为 FT_ABI_VERSION。 |
| `const char *directory;` | 宿主已创建的私有目录绝对路径，最长 4095 字节。 |
| `const char *scope;` | 账号和环境的稳定隔离标识，1 到 100 个 UTF-8 字节。 |
| `const char *task_id;` | 作用域内唯一的任务标识，1 到 255 个 UTF-8 字节。 |
| `uint64_t part_bytes;` | 上传片长 5 至 8 MiB，下载段长 256 KiB 至 8 MiB。最多 10000 片，恢复和清理沿用原值。 |
| `uint32_t concurrency;` | 单个任务的数据请求并发上限，支持 1 至 4。 |
| `uint32_t max_parts;` | 本次最多新传输的片数，1 到 10000。0 表示传完所有缺片。 |
| `uint64_t scheduler_ticket;` | 普通调用设为 0，自动参与全局调度。托管任务填入已获准的实例编号。 |

### [ft_transfer_progress](../include/file_transfer_multipart.h#L63)

本次工作结束时的任务进度，已确认字节包含本次复用的分片。

| C 字段声明 | 含义 |
| --- | --- |
| `uint32_t struct_size;` | 设为 sizeof(ft_transfer_progress)。 |
| `uint32_t abi_version;` | 设为 FT_ABI_VERSION。 |
| `uint64_t total_bytes;` | 文件总字节数。 |
| `uint64_t confirmed_bytes;` | 已提交回执的字节数，可能分布在不相邻区间。 |
| `uint32_t transferred_parts;` | 本次实际发送并提交的分片或下载区间数。 |
| `uint32_t reused_parts;` | 本次开始时校验通过并复用的片数。 |
| `uint32_t completed;` | 1 表示远端已合并或本地已发布，0 表示还有缺片。 |
| `uint32_t peak_in_flight;` | 实测 HTTP 请求的并发峰值。无完整采样时为 0。 |
| `char etag[256];` | 完成时返回带双引号的对象 ETag，未完成时为空。 |
| `uint64_t transferred_bytes;` | 已确认 + 在途字节。上传为交给 HTTP 发送层，下载为已收到的正文。重试可回退，不用于恢复。 |

**FT_MAX_CONCURRENT_FILES**　`8u`

**FT_MAX_CONCURRENT_PARTS**　`4u`

**FT_MAX_CONCURRENT_REQUESTS**　`32u`

| 常量 | 数值 | 含义 |
| --- | ---: | --- |
| `FT_CANCELED` | 15 | 单次 PUT 已取消，远端可能已收到请求。 |
| `FT_UNCERTAIN` | 12 | 远端合并结果无法确认。请先核实对象，禁止盲目重建或再次合并。 |

<a id="ft_scheduler_claim_url_upload"></a>

### [ft_scheduler_claim_url_upload](../include/file_transfer_multipart.h#L87)

```c
ft_status ft_scheduler_claim_url_upload(const ft_transfer_options *options, const char *url, uint64_t *ticket);
```

以去掉查询串的 URL 申请单次上传实例，入队、就绪和释放沿用全局调度器。

- `options`　使用目录、scope、task_id，单次上传只占一个请求名额。
- `url`　已编码的 HTTP(S) 地址，建议只传协议、主机和完整路径。
- `ticket`　成功返回本进程内的实例编号。使用后调用 ft_scheduler_release。

<a id="ft_scheduler_cancel_url_upload"></a>

### [ft_scheduler_cancel_url_upload](../include/file_transfer_multipart.h#L94)

```c
ft_status ft_scheduler_cancel_url_upload(uint64_t ticket);
```

请求取消已获准的单次上传。排队中应使用 ft_scheduler_withdraw。

- `ticket`　此次上传的实例编号。FT_OK 表示已接受请求，最终结果以执行返回值为准。

<a id="ft_s3_upload_url_fd_observed"></a>

### [ft_s3_upload_url_fd_observed](../include/file_transfer_multipart.h#L99)

```c
ft_status ft_s3_upload_url_fd_observed(const ft_presigned_target *target, int fd,
    const char *const *headers, uint32_t header_count, const ft_transfer_options *options,
    ft_progress_callback callback, void *user_data, ft_transfer_progress *out);
```

使用完整预签名 PUT 地址流式发送一个文件。仅一次请求，不重试、不记录断点。

- `target`　已编码的 URL 和系统 CA。无需 STS，忽略 resource_id。
- `fd`　借用的可读普通文件描述符。长度已知，可为空，执行中禁止改写。
- `headers`　交替排列的请求头名和值。0 项可传 NULL。禁止重复和覆盖 Host、Content-Length 等协议头。
- `header_count`　字符串数量，必须为偶数，最多 64 个。名称 1 到 128 字节，值 1 到 8192 个可打印 ASCII 字节。
- `options`　任务身份及可选调度票据。每次占一个名额，忽略分片大小。max_parts 必须为零。
- `callback`　可选的工作线程进度回调。只有成功后才更新 confirmed_bytes。
- `user_data`　回调上下文，在函数返回前保持有效。
- `out`　成功时返回最终进度。无 ETag 时为空字符串。

**注意**　取消或丢失响应并不能证明远端未写入。再次上传前由业务方核对结果。

<a id="ft_s3_upload_fd"></a>

### [ft_s3_upload_fd](../include/file_transfer_multipart.h#L115)

```c
ft_status ft_s3_upload_fd(const ft_s3_target *target, int fd, const ft_transfer_options *options,
                          ft_transfer_progress *out);
```

对同一个源文件创建或恢复分片上传。每次运行分块计算源文件身份。

- `target`（输入）　目标及临时凭证，需允许分片上传、列片和合并。
- `fd`（输入）　借用的可读普通文件描述符。调用期间保持有效，文件不可修改。
- `options`（输入）　任务标识、分片和并发设置。
- `out`（输出）　已初始化的进度缓冲区。

**返回码**

- `FT_OK`　本次预算已执行或任务已完成，请检查 completed。
- `FT_CHANGED`　源内容、存储目标或任务绑定发生变化。
- `FT_EXPIRED`　临时授权已到期，续签后可以恢复。
- `FT_UNCERTAIN`　合并已发出或可能已发出，需要先核实远端状态。
- `FT_BUSY`　任务正在执行。

<a id="ft_s3_upload_fd_observed"></a>

### [ft_s3_upload_fd_observed](../include/file_transfer_multipart.h#L130)

```c
ft_status ft_s3_upload_fd_observed(const ft_s3_target *target, int fd, const ft_transfer_options *options,
                                   ft_progress_callback callback, void *user_data, ft_transfer_progress *out);
```

分片上传并按顺序通知恢复起点、每片回执提交和最终成功。

- `target`（输入）　存储目标和上传授权。
- `fd`（输入）　保持有效的只读源文件描述符。
- `options`（输入）　原任务标识、分片大小及本次调度设置。
- `callback`（输入）　可空的 ft_progress_callback，报告发送进度和已确认断点。
- `user_data`（输入）　传给回调的上下文，可为空。
- `out`（输出）　已初始化的进度缓冲区。

**返回值**　同 ft_s3_upload_fd。失败时可能已有部分进度回调，使用函数返回码判定本次结果。

**相关接口**　[`ft_s3_upload_fd`](#ft_s3_upload_fd)

<a id="ft_s3_verify_upload_fd"></a>

### [ft_s3_verify_upload_fd](../include/file_transfer_multipart.h#L144)

```c
ft_status ft_s3_verify_upload_fd(const ft_s3_target *target, int fd, const ft_transfer_options *options,
                                 ft_transfer_progress *out);
```

合并结果未知时，显式比对整个远端对象，确认内容一致后提交成功记录。

- `target`（输入）　原目标及允许 HEAD 和条件 Range GET 的临时授权。
- `fd`（输入）　原上传源的可读描述符，调用期间不得更改文件。
- `options`（输入）　原任务标识和片长。核对时按片串行读取整个对象，不使用本次片数预算。
- `out`（输出）　已初始化的进度缓冲区。核对成功时 transferred_parts 为 0。

**前置条件**　宿主已确认对象键的归属，允许按内容一致认定成功。相同内容不证明是本次上传创建的对象。

**说明**　此操作只发起读取请求，不能重放合并。无法核实时保留原阶段。

**返回码**

- `FT_OK`　原源文件与远端全部字节一致，成功结果可供确认。
- `FT_CONFLICT`　任务不处于等待核实的上传合并阶段。
- `FT_CHANGED`　目标、源内容或远端对象发生变化。

<a id="ft_s3_download_file"></a>

### [ft_s3_download_file](../include/file_transfer_multipart.h#L159)

```c
ft_status ft_s3_download_file(const ft_s3_target *target, const char *destination,
                              const ft_transfer_options *options, ft_transfer_progress *out);
```

在应用私有目录中创建或恢复分段下载，校验完整后发布且不覆盖既有文件。

- `target`（输入）　对象及临时凭证，需允许 HEAD 与条件 Range GET。
- `destination`（输入）　目录内的单个目标文件名，最长 255 字节。禁止路径分隔符、控制字符、单点和双点目录或 .ft- 前缀。请为每个任务分配独立的文件名。
- `options`（输入）　任务标识、分片和并发设置。宿主不得改动 SDK 临时文件。
- `out`（输出）　已初始化的进度缓冲区。

**返回码**

- `FT_OK`　本次预算已执行或任务已完成，请检查 completed。
- `FT_CHANGED`　对象版本、长度或绑定目标已改变。
- `FT_CONFLICT`　文件名已占用或任务状态不允许继续。
- `FT_FILE_ERROR`　创建、同步、写入或发布临时文件失败。
- `FT_BUSY`　任务正在执行。

<a id="ft_s3_download_file_observed"></a>

### [ft_s3_download_file_observed](../include/file_transfer_multipart.h#L175)

```c
ft_status ft_s3_download_file_observed(const ft_s3_target *target, const char *destination,
                                       const ft_transfer_options *options, ft_progress_callback callback,
                                       void *user_data, ft_transfer_progress *out);
```

分段下载并通知已确认的进度。文件同步落盘且区间回执提交后才会计数。

- `target`（输入）　存储目标和条件读取授权。
- `destination`（输入）　应用私有目录中的目标文件名。
- `options`（输入）　原任务标识、分片大小及本次调度设置。
- `callback`（输入）　可空的 ft_progress_callback，报告接收进度、已提交区间和最终发布结果。
- `user_data`（输入）　传给回调的上下文，可为空。
- `out`（输出）　已初始化的进度缓冲区。

**返回值**　同 ft_s3_download_file。失败时不得将最后一次已确认字节数视为成功。

**相关接口**　[`ft_s3_download_file`](#ft_s3_download_file)

<a id="ft_s3_cleanup_cancelled"></a>

### [ft_s3_cleanup_cancelled](../include/file_transfer_multipart.h#L190)

```c
ft_status ft_s3_cleanup_cancelled(const ft_s3_target *target, const ft_transfer_options *options);
```

为已取消的任务终止远端上传会话或删除未发布的下载临时文件，可重复执行。

- `target`（输入）　原存储目标和有效临时凭证。清理上传需要中止分片上传权限。
- `options`（输入）　原任务标识和分片大小。并发和片数预算应为合法值，清理不会传输新片。

**前置条件**　先用 ft_store_change() 将意图设置为 FT_CANCEL，再等待执行者退出。

**返回值**　清理完成返回 FT_OK。任务保留在库中，仍为取消状态。

**返回码**

- `FT_BUSY`　仍有执行者，请等待原调用结束后重试。
- `FT_CONFLICT`　任务未取消、正在发布或已完成。
- `FT_CHANGED`　目标绑定或临时文件身份发生变化。

<a id="ft_s3_download_url_observed"></a>

### [ft_s3_download_url_observed](../include/file_transfer_multipart.h#L202)

```c
ft_status ft_s3_download_url_observed(const ft_presigned_target *target, const char *destination,
                                      const ft_transfer_options *options, ft_progress_callback callback,
                                      void *user_data, ft_transfer_progress *out);
```

按预签名 GET 地址下载文件。支持 Range 和强 ETag 时，跨进程复用已确认区间。

- `target`（输入）　下载授权和跨续签保持不变的资源标识。
- `destination`（输入）　私有目录内的新文件名，禁止覆盖。
- `options`（输入）　传输参数和任务标识。
- `callback`（输入）　进度回调，可为空。
- `user_data`（输入）　回调上下文。
- `out`（输入输出）　已初始化的结果。成功后检查 completed。

**返回码**

- `FT_EXPIRED`　授权明确过期，取得新 URL 后可使用原任务重试。
- `FT_CHANGED`　已绑定的资源、文件长度或对象版本不一致。
- `FT_S3_FAILED`　请求失败或响应缺少必要信息。

<a id="ft_s3_cleanup_url"></a>

### [ft_s3_cleanup_url](../include/file_transfer_multipart.h#L218)

```c
ft_status ft_s3_cleanup_url(const ft_presigned_target *target, const ft_transfer_options *options);
```

清理已取消的预签名下载。仅检查本地任务与临时文件，不需要有效授权或网络。

- `target`（输入）　仅使用结构大小、版本和 resource_id，url 和 system_ca_directory 可为空。
- `options`（输入）　原任务的 scope、task_id 和片长。

**返回值**　清理成功返回 FT_OK，未取消或绑定不一致时拒绝删除。

<a id="ft_scheduler_configure"></a>

### [ft_scheduler_configure](../include/file_transfer_multipart.h#L226)

```c
ft_status ft_scheduler_configure(uint32_t files, uint32_t parts, uint32_t requests);
```

配置同一进程内共享的分片传输预算，同时将两个方向的上限重置为 files。存在任务实例时返回 FT_BUSY。

- `files`（输入）　同时运行的文件数上限，1 至 8，默认 2。
- `parts`（输入）　单文件的请求数上限，1 至 4，默认 2。
- `requests`（输入）　全部文件的请求名额上限，1 至 32，默认 2。

<a id="ft_scheduler_configure_ex"></a>

### [ft_scheduler_configure_ex](../include/file_transfer_multipart.h#L234)

```c
ft_status ft_scheduler_configure_ex(uint32_t files, uint32_t parts, uint32_t requests,
                                    uint32_t uploads, uint32_t downloads);
```

空闲时设置总预算和分方向文件上限。上传和下载合计最多 8 个文件。

- `files`（输入）　上传与下载同时执行的文件数上限，1 至 8。
- `parts`（输入）　单文件的分片并发上限，1 至 4，仍受传输选项 concurrency 限制。
- `requests`（输入）　所有文件共享的分片请求名额，1 至 32。
- `uploads`（输入）　同时执行的上传文件数上限，1 至 8，受 files 限制。
- `downloads`（输入）　同时执行的下载文件数上限，1 至 8，受 files 限制。

**返回码**

- `FT_INVALID`　参数越界，原设置不变。
- `FT_BUSY`　存在持有、排队或运行中的任务，原设置不变。

<a id="ft_scheduler_stats"></a>

### [ft_scheduler_stats](../include/file_transfer_multipart.h#L247)

```c
void ft_scheduler_stats(uint32_t *running, uint32_t *waiting, uint32_t *reserved);
```

获取同一时刻的调度快照。输出指针可以为空。

- `running`（输出）　已获准的文件数。
- `waiting`（输出）　正在等待名额的文件数，不含已暂停任务。
- `reserved`（输出）　已分配的请求名额数，并非实际 HTTP 连接数。

<a id="ft_scheduler_claim"></a>

### [ft_scheduler_claim](../include/file_transfer_multipart.h#L255)

```c
ft_status ft_scheduler_claim(const ft_transfer_options *options, uint32_t direction, const char *endpoint,
                             const char *bucket, const char *object_key, const char *destination, uint64_t *ticket);
```

创建任务实例，独占任务标识和写入目标，直到释放。此操作不访问网络或磁盘。

- `options`（输入）　提供目录、作用域、任务标识、请求并发及结构版本。应将结构体清零后初始化。
- `direction`（输入）　FT_UPLOAD 或 FT_DOWNLOAD。
- `endpoint`（输入）　上传端点，下载传空指针。
- `bucket`（输入）　上传存储桶，下载传空指针。
- `object_key`（输入）　上传目标原始键，下载传空指针。
- `destination`（输入）　目录内的下载文件名，上传传空指针。
- `ticket`（输出）　仅在本进程当前生命周期内有效的正整数。不可跨进程持久化。

**返回码**

- `FT_BUSY`　同一目录、作用域和任务标识的实例已存在。
- `FT_CONFLICT`　同一远端对象或本地下载路径已被占用。

<a id="ft_scheduler_enqueue"></a>

### [ft_scheduler_enqueue](../include/file_transfer_multipart.h#L270)

```c
ft_status ft_scheduler_enqueue(uint64_t ticket);
```

申请名额，按入队顺序调度，某一方向已满时允许另一方向继续。成功后注册一次就绪通知。

- `ticket`（输入）　已创建或上一轮已结束的实例。

<a id="ft_scheduler_enqueue_ex"></a>

### [ft_scheduler_enqueue_ex](../include/file_transfer_multipart.h#L276)

```c
ft_status ft_scheduler_enqueue_ex(uint64_t ticket, uint32_t *queued);
```

入队并返回本次调度结果。通过 ft_scheduler_on_ready() 继续接收获准或撤回通知。

- `ticket`（输入）　已创建或上一轮已结束的实例。
- `queued`（输出）　不可为空。成功时 1 表示入队后仍在等待，0 表示立即获准。失败时置 0。

**说明**　结果与派发在同一临界区内确定。任务随后可能已获准，请勿用此值代替就绪通知。

<a id="ft_scheduler_on_ready"></a>

### [ft_scheduler_on_ready](../include/file_transfer_multipart.h#L291)

```c
ft_status ft_scheduler_on_ready(uint64_t ticket, ft_scheduler_callback callback, void *data);
```

每轮只注册一次。返回 FT_OK 时保证通知一次，失败时不触发通知。

- `ticket`（输入）　已入队的实例。
- `callback`（输入）　就绪或撤回通知。
- `data`（输入）　在通知前保持有效的上下文。

<a id="ft_scheduler_withdraw"></a>

### [ft_scheduler_withdraw](../include/file_transfer_multipart.h#L299)

```c
ft_status ft_scheduler_withdraw(uint64_t ticket);
```

仅撤回尚未获准的任务。已获准时返回 FT_CONFLICT，需改用任务库控制执行意图。

- `ticket`（输入）　待撤回的实例。成功后保留写入目标，可再次入队。

<a id="ft_scheduler_finish"></a>

### [ft_scheduler_finish](../include/file_transfer_multipart.h#L305)

```c
ft_status ft_scheduler_finish(uint64_t ticket);
```

本轮结束后归还名额，保留任务与写入目标。正在执行时返回 FT_BUSY。

- `ticket`（输入）　对应本轮的实例。

<a id="ft_scheduler_release"></a>

### [ft_scheduler_release](../include/file_transfer_multipart.h#L311)

```c
ft_status ft_scheduler_release(uint64_t ticket);
```

关闭实例并归还名额和写入目标。正在执行时返回 FT_BUSY，应等待其退出。

- `ticket`（输入）　待关闭的实例。

<a id="c-s3"></a>

## C 接口 · [file_transfer_s3.h](../include/file_transfer_s3.h)

使用临时凭据和文件描述符进行小对象的整文件上传与条件下载。

接口在调用线程同步执行，建议在工作线程调用。每次调用最多发起一次请求，不自动重试、刷新凭据或创建任务库记录。支持零字节对象，单个对象上限为FT_SMALL_OBJECT_MAX 字节。请求或响应正文整体缓存在内存中。

**线程与所有权**

调用方持有目标结构、输入字符串、文件描述符和结果缓冲区。函数返回前保持输入有效且不变，禁止关闭或复用文件描述符。并发调用请分别提供结果缓冲区和下载临时文件。接口从偏移 0 读写，保持文件当前位置不变，文件描述符由调用方关闭。

**结构体初始化**

每次调用前将目标和结果的 struct_size 分别设为 sizeof(ft_s3_target) 和sizeof(ft_s3_result)，将各自的 abi_version 设为 FT_ABI_VERSION。所有字符串均以 NUL 结尾，长度限制按字节计，不含末尾 NUL。

[`ft_s3_put_fd`](#ft_s3_put_fd) · [`ft_s3_get_fd`](#ft_s3_get_fd)

### [ft_s3_target](../include/file_transfer_s3.h#L40)

单次 S3 操作的目标地址和显式临时凭据。

请求使用路径形式访问存储桶和对象。传入原始 UTF-8 对象键，接口会保留路径分隔符并对需要转义的字节进行百分号编码。预先编码的百分号会被再次编码。

**注意**　三个凭据字段均必填，只接受不含空格的可见 ASCII 字符。不要将凭据写入任务库、日志或错误报告。调用方负责在再次请求前更新过期凭据。

| C 字段声明 | 含义 |
| --- | --- |
| `uint32_t struct_size;` | 调用方提供的结构体大小，单位为字节。 |
| `uint32_t abi_version;` | 调用前设为 FT_ABI_VERSION。 |
| `const char *endpoint;` | HTTP 或 HTTPS 端点，仅含协议、主机及可选端口，最长 270 字节。<br>不含路径、末尾斜杠、用户信息、查询参数或片段。IPv6 地址需加方括号。显式传入 http:// 时使用明文，文件和会话令牌可能被旁路读取。推荐使用 https://。证书校验失败时不会切换到 HTTP。 |
| `const char *region;` | 签名区域，如 us-east-1，最长 63 字节。 |
| `const char *bucket;` | 符合 S3 命名规则的存储桶名，长度为 3 至 63 字节。 |
| `const char *object_key;` | 原始 UTF-8 键，1 至 1024 字节，禁止控制字符和单点、双点路径段。 |
| `const char *access_key_id;` | 临时访问密钥标识，最长 1024 字节。 |
| `const char *secret_access_key;` | 临时访问密钥，最长 4096 字节。 |
| `const char *session_token;` | 会话令牌，最长 65536 字节。 |
| `int64_t expiration_unix_seconds;` | 凭据到期时间，以 Unix 秒表示，须晚于请求时的系统时间。 |
| `const char *system_ca_directory;` | HTTP 忽略此字段，HTTPS 必填。iOS 固定传 "/"，由系统验证证书。其他平台传系统 CA 目录绝对路径，最长 4096 字节。 |

### [ft_s3_result](../include/file_transfer_s3.h#L70)

调用方持有的小对象传输结果，ETag 直接存储在结构体内。

仅当返回 FT_OK 时才可使用 bytes 和 etag。即使收到 HTTP 200，后续响应校验或文件写入仍可能失败。输出结构体大小或 ABI 版本无效时，接口不会更新其内容。

| C 字段声明 | 含义 |
| --- | --- |
| `uint32_t struct_size;` | 输入缓冲区大小，成功后为实际写入的结构体大小。 |
| `uint32_t abi_version;` | 调用前设为 FT_ABI_VERSION。 |
| `uint64_t bytes;` | 成功上传或下载的正文大小，单位为字节。 |
| `int32_t http_status;` | 收到的 HTTP 状态码，未取得响应状态时为 0。 |
| `char etag[256];` | 保留双引号并以 NUL 结尾的对象 ETag，最长 255 字节。 |

**FT_SMALL_OBJECT_MAX**　`(8u * 1024u * 1024u)`

| 常量 | 数值 | 含义 |
| --- | ---: | --- |
| `FT_TOO_LARGE` | 7 | 源文件、响应正文或声明的下载长度超限，或响应缓冲区溢出。 |
| `FT_S3_FAILED` | 8 | 请求失败、响应状态异常，或响应头与正文不符合约定。 |
| `FT_FILE_ERROR` | 9 | 文件描述符、文件类型、访问模式或权限不合要求，或文件读写、同步失败。 |
| `FT_EXPIRED` | 10 | 请求前凭据已到期，或无法取得当前系统时间。 |
| `FT_CHANGED` | 11 | 检测到本地文件变化、HTTP 412 或响应 ETag 与预期不符。 |

<a id="ft_s3_put_fd"></a>

### [ft_s3_put_fd](../include/file_transfer_s3.h#L84)

```c
ft_status ft_s3_put_fd(const ft_s3_target *target, int fd, ft_s3_result *out);
```

读取整个源文件并执行一次 PutObject。

- `target`（输入）　已初始化的目标和临时凭据，调用期间保持有效。
- `fd`（输入）　借用的可读普通文件描述符，须支持按偏移读取。调用期间禁止修改源文件。
- `out`（输入输出）　已初始化的结果缓冲区。成功时包含上传字节数和远端返回的 ETag。

**返回码**

- `FT_OK`　收到 HTTP 200 和有效的对象 ETag。
- `FT_INVALID`　目标、凭据格式、结构体大小或 ABI 版本无效。
- `FT_EXPIRED`　无法确认凭据仍在有效期内，未发起请求。
- `FT_TOO_LARGE`　文件或响应超限。
- `FT_FILE_ERROR`　文件不可读、类型不符合要求或读取失败。
- `FT_CHANGED`　读取时检测到源文件变化，或远端返回 HTTP 412。
- `FT_S3_FAILED`　请求失败或响应无效。若请求已发出，重试前请核实远端结果。
- `FT_OUT_OF_MEMORY`　分配内存失败。

**相关接口**　[`ft_s3_get_fd`](#ft_s3_get_fd)

<a id="ft_s3_get_fd"></a>

### [ft_s3_get_fd](../include/file_transfer_s3.h#L101)

```c
ft_status ft_s3_get_fd(const ft_s3_target *target, int fd, const char *expected_etag, ft_s3_result *out);
```

使用 If-Match 条件下载整个对象，校验响应后写入并同步临时文件。

- `target`（输入）　已初始化的目标和临时凭据，调用期间保持有效。
- `fd`（输入）　借用的新建私有空文件描述符。须为可写普通文件，未设置 O_APPEND，硬链接数不超过 1，组用户和其他用户无权限，建议创建时使用 0600。
- `expected_etag`（输入）　预期对象 ETag，保留首尾双引号，含引号共 3 至 255 个可见ASCII 字符，内部不得包含空格或双引号。可直接传入上次上传的 out->etag。
- `out`（输入输出）　已初始化的结果缓冲区，可复用提供 expected_etag 的上传结果。

**返回码**

- `FT_OK`　HTTP 200、ETag 和 Content-Length 均已核验，写入及文件同步成功。
- `FT_INVALID`　目标、凭据格式、预期 ETag 或结构体无效。
- `FT_EXPIRED`　无法确认凭据仍在有效期内，未发起请求。
- `FT_NOT_FOUND`　远端返回 HTTP 404。
- `FT_CHANGED`　远端返回 HTTP 412、ETag 不匹配或检测到临时文件变化。
- `FT_TOO_LARGE`　响应正文或声明的长度超限。
- `FT_FILE_ERROR`　临时文件不符合要求，或写入、同步失败。
- `FT_S3_FAILED`　请求失败或响应无效，包括缺少长度或声明长度与正文不符。
- `FT_OUT_OF_MEMORY`　分配内存失败。

**注意**　响应校验失败时不会写入正文。写入或同步失败时可能已留下部分或全部数据。仅在返回 FT_OK 后由调用方发布文件，失败时丢弃该临时文件。

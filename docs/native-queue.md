# 原生多文件调度与重启恢复

0.5.0 的 Android、HarmonyOS、iOS SDK 共用一份 C++ 调度逻辑和 SQLite 待办表。独立应用直接链接对应的 AAR、HAR 或 XCFramework 即可使用全部功能。[单次 PUT](presigned-upload.md) 使用相同的进程内名额，不写入待办表或断点表。调度器随 SDK 加载，应用无需安装 React Native 或提供业务数据库。

## 选择入口

| 使用场景 | Android | HarmonyOS | iOS |
| --- | --- | --- | --- |
| 进程内配置与统计 | `S3Transfer.configure`、`stats` | `TransferScheduler.configure`、`stats` | `[AWSFTTransfer schedule:error:]` |
| 需要重启恢复的上传或下载 | `ManagedTask.upload`、`download` | `TransferManager.upload`、`download` | `AWSFTManagedTask` |
| [预签名下载](presigned-download.md) | `ManagedTask.download` 与 `Target.presigned` | `TransferManager.downloadByUrl` | `AWSFTManagedTask downloadByURL` |
| 读取待办 | `TransferStore.queueList` | `TransferManager.list` | `[AWSFTTransfer store:@"queueList" options:error:]` |
| 原生调用示例 | [Java](../platforms/android/README.md) | [ArkTS](../platforms/harmony/README.md) | [Objective-C](../platforms/ios/README.md) |

直接调用旧的分片传输入口也会参与同一预算和写入互斥。只需要本轮传输的调用可以沿用原来方式。要在**首次请求之前**也能查看、暂停和还原任务，请使用托管实例。创建、控制、访问 SQLite 和同步传输均应放到工作线程，ArkTS 使用异步接口。

## 预算和独占范围

同一进程内，上传和下载合计最多同时运行 **8 个文件**。默认同时运行 2 个文件，每个文件最多并发 2 片，全部任务共享 2 个请求名额。总文件数与两个方向各自的上限均可设为 1 至 8，单文件上限可设为 1 至 4，总请求名额可设为 1 至 32。只允许在没有任务实例时修改配置。

```c
// 在创建任务之前设置。合计最多 8 个文件，其中上传最多 6 个，下载最多 4 个。
// 每个文件最多 2 片，所有文件共享 8 个分片名额。
ft_status status = ft_scheduler_configure_ex(8, 2, 8, 6, 4);
```

原有三参数接口 `ft_scheduler_configure(8, 2, 8)` 将两个方向的上限都设为 8，上传和下载仍共用 8 个文件名额。方向上限不会预留固定名额。每个任务占用的请求数取任务并发、单文件上限与总请求名额三者的最小值。如果每个任务都要求 2 片并发，上面的 8 个请求名额只能同时容纳 4 个文件。

同一方向按入队顺序派发。某个方向达到上限后，另一方向可继续。两个方向都可以派发时，较早排队的任务优先。若它需要 2 个请求名额而只剩 1 个，后来的任务会等它先获准。

### 单个文件的状态与进度

Android 使用 `S3Transfer.StateListener`，HarmonyOS 使用末尾可选参数 `onStateChange`，iOS 在启动前设置 `AWSFTManagedTask.onStateChange`。三端的托管上传和下载均可订阅。独立分片调用、暂停及关闭语义见上方各平台的接口说明。

- `queued` 表示本次入队未取得名额。能立即启动的文件直接进入 `running`。此时可能还在打开文件或计算指纹，进度回调稍后才会收到首个字节样本。
- `paused` 表示保留了可恢复的任务。恢复时重新竞争名额。具有自动续签能力的接口会在续签时报告 `retrying`，重发时报告 `running`。单个 HTTP 请求的内部重试不会产生文件级状态。
- `completed` 表示文件传输成功。`partial` 表示调用方设置了片数上限且本次只完成一部分。`failed`、`canceled`、`closed` 分别表示本轮失败、取消和关闭。错误详情和回执仍通过原返回值取得。

使用 C API 时，`ft_scheduler_enqueue_ex(ticket, &queued)` 与派发在同一把锁下记录结果。成功且 `queued == 1` 时才通知排队。两种结果都应注册一次 `ft_scheduler_on_ready`，只在收到 `FT_OK` 后执行传输。`FT_CONFLICT` 表示等待被撤回，由调用方根据暂停、取消或关闭意图确定状态。旧的 `ft_scheduler_enqueue` 调用保持兼容。

### 写入互斥

| 检查项 | 行为 |
| --- | --- |
| 相同私有目录、scope、taskId | 返回 `FT_BUSY`，避免两个实例驱动同一断点 |
| 相同端点、存储桶、原始对象键的上传 | 返回 `FT_CONFLICT`，覆盖不同 scope 和目录。比较时统一主机大小写、端口前导零和默认端口（HTTP 80、HTTPS 443）。不同协议分别比较 |
| 相同目录、相同文件名的下载 | 返回 `FT_CONFLICT`，不同 scope 共用目录时同样检查。允许下载同一对象到不同文件 |
| 等待或暂停的托管实例 | 保留任务与写入目标，不占请求名额。关闭后释放内存占用并保留未完成的待办 |

上限表示文件和分片请求名额，实际 HTTP 并发还取决于剩余片数、平台工作线程和网络。作用范围为进程内同一 SDK 实例的分片上传与分段下载。整文件接口、核实和清理不计入预算。请统一使用规范的端点和目录名，宿主仍需协调别名路径、不同进程和设备，以及上一轮结束后对同一对象的覆盖。下载最终发布继续执行文件存在性检查。

## 等待、运行与恢复

1. 每个文件分配一个不含敏感信息的任务 ID，账号和环境用 scope 隔离。使用固定的私有目录和分片大小。创建托管实例时先检查占用，再登记待办。成功写入后才可依赖待办进行恢复。
2. 申请名额，获准后开始传输。进度展示使用 `transferredBytes`，重启续传使用数据库已确认的回执。暂停等待任务会撤回本次排队。暂停运行任务会更新执行意图，等本轮退出后再恢复，避免新旧请求交错。
3. 进程重启后按登记顺序读取列表，重新提供原始目标、原文件访问权和有效授权，再以 `restore` 模式创建实例。等待记录可能还没有分片断点。暂停项须显式继续，应用退出后不会自行发起网络请求。
4. 成功或完成取消清理后移除待办。失败时查询待办与任务快照。若进程恰好在成功落库后退出，先处理待确认的业务结果，再确认和移除剩余待办。已取消的任务只做清理，合并结果不确定时先核实对象，禁止自动重发合并。

待办和分片回执分开管理。SDK 在原有作用域数据库中增加独立表 `transfer_queue`，只保存顺序、任务 ID、方向和暂停标记。旧版 v2 分片表结构保持不变。待办中没有源 URI、描述符、文件内容、对象键、请求签名或凭证。宿主负责根据任务 ID 找回业务参数。首次建立分片断点之前无法据此校验原文件身份，恢复时应核对业务记录。

## C 接口生命周期

1. 将 `ft_transfer_options` 清零，填写结构大小和 ABI 版本。旧版结构按调用方提供的长度读取。普通同步传输将 `scheduler_ticket` 保持为 0。
2. 异步适配器通过 `ft_scheduler_claim` 创建实例。托管任务调用 `ft_store_queue_add` 或接管已有记录，失败时释放实例。每轮调用 `ft_scheduler_enqueue` 后只注册一次 `ft_scheduler_on_ready`。通知可能同步发生，也可能在其他工作线程到达，回调应快速返回。
3. 收到 `FT_OK` 后将实例编号写入 `scheduler_ticket`，在工作线程调用上传或下载。凭据过期可在同一轮更新授权并重试同一目标。等待中的调用可用 `ft_scheduler_withdraw` 撤回，已获准的调用通过任务库控制执行意图。
4. 退出本轮后调用 `ft_scheduler_finish` 归还名额，可复用同一实例继续申请。停止使用时执行 `ft_scheduler_release` 释放实例。等待通知尚未处理完毕时不要重用同一编号启动下一轮。传输期间释放会返回 `FT_BUSY`。

完整参数和状态码见[中文 API 参考](api.md)。

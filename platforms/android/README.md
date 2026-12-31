# Android 原生 SDK 开发工程

在 Android Studio 选择 **File → Open**，打开本目录 `platforms/android`。工程的 `:transfer` 是 Android Library，生成 AAR。要运行示例，请打开 [examples/android-probe](../../examples/android-probe/README.md)，选择 `app`。

当前在 Apple 芯片 Mac 上验证，使用 Android Studio 自带 JBR、Gradle 8.13、AGP 8.13.1、SDK 35、NDK 29.0.14033849、CMake 3.22.1，最低支持 Android 9（API 28），目标架构为 `armeabi-v7a` 和 `arm64-v8a`。源码使用 Java 8 和 C++17。保留整个仓库结构，首次同步需要能访问依赖仓库并使用 Bash、curl、tar、shasum 和 unzip。构建脚本校验固定版本的 CRT 和 SQLite 源码后在仓库的 `.work` 目录生成依赖。开发机目录和签名材料不进源码。

### 构建与集成

Gradle 默认把 32 位和 64 位的 `libawsft.so` 打进同一个 AAR。CMake 按 ABI 分别编译 AWS CRT、AWS-LC 和 SQLite，两个架构共用已校验的依赖源码。两端文件偏移均使用 64 位，Java 层保留 `long` 类型记录文件长度和进度。

宿主如果设置了 `ndk.abiFilters`，请同时保留 `armeabi-v7a` 与 `arm64-v8a`，并确认其他原生依赖也提供对应架构。启用 APK 分包时，每个分包只需包含对应架构的库。当前不提供 x86 系列库。参见[双架构复现步骤](../../examples/android-probe/README.md#分别验证两种架构)。

在本目录构建或运行测试。命令行使用 Gradle Wrapper 时，请设置 `JAVA_HOME` 和 `ANDROID_HOME` 或使用 Android Studio 的终端。仓库根目录的构建脚本会自动查找 macOS 默认安装路径。

```sh
./gradlew :transfer:assembleRelease
./gradlew :transfer:testDebugUnitTest :transfer:lintDebug
./gradlew :transfer:connectedDebugAndroidTest
```

最后一条需要已授权的 Android 真机。正式 SDK 从 0.3.1 起接受显式 HTTP 和 HTTPS 端点。产物位于 `transfer/build/outputs/aar/transfer-release.aar`。在仓库根目录执行 `bash scripts/build-android.sh` 还会核对 JNI 导出、依赖与测试代码隔离，并将副本放到 `.work/android/sdk/`。

`endpoint` 可填写 `http://192.168.1.10:9000` 或 `https://storage.example.com`，不带路径或末尾斜杠。HTTPS 保留系统证书校验，失败时不会自动降级。HTTP 明文传输文件与会话令牌，建议仅在受信任的隔离网络中使用。SDK 不会替宿主全局放开明文流量。

| 模块目录 | 用途 |
| --- | --- |
| `transfer/src/main/java/io/awsft/transfer/` | Java 接口。S3Transfer 提供同步传输与全局调度，ManagedTask 管理持久化任务，TransferQueue 提供异步排队、速度估算与续签，TransferStore 读写 SDK 私有任务库 |
| `transfer/src/main/cpp/` | CMake 和 JNI。直接编译仓库共享的 `src/` 和 `include/`，通过链接脚本限制导出 |
| `transfer/src/test/` | JVM 队列测试 |
| `transfer/src/androidTest/` | 真机上的 JNI、任务库迁移、账号隔离与描述符测试 |

### 预签名 PUT 直传

从 0.5.0 起，`S3Transfer.uploadByUrl` 用一个 PUT 请求从已授权的普通文件流式读取，可以上传超过 8 MiB 的文件。调用期间保持源文件和读取权限有效。服务端需要签发 PUT 地址，签名中要求的请求头要一并传入。SDK 自动设置 Host 和 Content-Length，无需提供密钥。

```java
// 在工作线程执行。uri 来自系统选择器，url 来自业务服务器。
S3Transfer.Options options = new S3Transfer.Options(dir, scope, taskId, 5242880L, 1, 0);
try (AndroidSource source = AndroidSource.open(resolver, uri)) {
    S3Transfer.Progress result = S3Transfer.uploadByUrl(url, source.fd(),
            Collections.singletonMap("Content-Type", "application/octet-stream"), options,
            progress -> updateProgress(progress.transferredBytes, progress.totalBytes),
            state -> updateState(state));
    // 成功后可读 result.etag，服务器未提供 ETag 时为空。
}
```

- 请求头参数可传 `null`，或提供最多 32 个名称互异的请求头。示例中的 Content-Type 需按服务端签名调整。
- 单次 PUT 共用全局并发调度，每个文件占一个请求名额，忽略片长且要求 `maxParts=0`。无断点，不自动重试，不创建待确认结果，不需要调用 acknowledge。
- 需要主动停止时用 `S3Transfer.Task.claimUrlUpload(options, url)` 创建实例。调用 `enqueue()`，等待 `ready()` 后用 `task.uploadByUrl(url, fd, headers, listener)` 发起传输。排队时调用 `task.withdraw()`，获准后用 `task.cancelUrlUpload()` 请求取消，等调用结束再 `close()`。返回 true 表示取消请求已受理，最终以传输结果为准。
- 仅当 `completed` 为真才能确认成功。若用户取消、响应丢失或网络中断，应先核对远端对象再决定是否重新上传。签名 URL 和请求头只在调用期间使用，请勿记入日志或任务库。

### 预签名 GET 下载

从 0.4.0 起，只拿到服务端提供的下载链接时，可用 `S3Transfer.Target.presigned(url, resourceId)`。传入完整的 HTTP 或 HTTPS 地址以及稳定、非敏感的业务文件标识。不要解码链接、拼接参数或将链接用作任务标识。生产环境建议使用 HTTPS，不要在日志、崩溃报告或待办中保存签名链接。

```java
// 示例变量 url、dir、scope、taskId、fileId 由宿主提供。仅在工作线程执行同步方法。
S3Transfer.Target authorization = S3Transfer.Target.presigned(url, fileId);
S3Transfer.Options options = new S3Transfer.Options(dir, scope, taskId, 5242880L, 2, 0);
S3Transfer.Progress result = S3Transfer.download(authorization, "report.zip", options,
        progress -> updateProgress(progress.transferredBytes, progress.totalBytes),
        state -> updateState(state));
```

- 与普通分段下载共用调度器、目标文件冲突保护和进度。SDK 先发送 `GET Range: bytes=0-0`，不调用 `HEAD`，也不需要宿主提供临时密钥。要支持并发与断点复用，链接应允许多次 GET、动态 `Range` 和 `If-Match`，服务端须返回正确的 206、Content-Range 和强 ETag。
- 若服务端忽略 Range 并返回 200，SDK 直接读取该响应。若返回 206 但缺少强 ETag，SDK 会重新请求完整文件。这两种情况都需要明确的文件长度，使用单连接顺序写入，恢复时从头下载。建议保持 `maxParts=0`，小于文件总片数的非零限制会返回 `FT_INVALID`。
- `TransferQueue.download` 的续签函数可返回 `S3Transfer.Target.presigned(newUrl, fileId)`。只在明确过期时续签一次，续签可更换主机和路径，禁止从 HTTPS 降级为 HTTP。托管任务通过 `ManagedTask.download` 创建，暂停或本轮退出后调用 `job.renew(freshTarget)` 并重新启动。恢复时保持相同文件标识、目录、scope、任务 ID、分段大小和下载文件名。
- 已记录取消意图且本轮退出后，可调用 `S3Transfer.cleanupByUrl(fileId, options)` 清理临时文件。清理不联网，重启后也无需获取新链接。托管任务的取消方法会自动执行清理。
- 该 GET 授权只允许分段下载。分片上传、上传核实、整对象 put 和 get 仍使用密钥授权。

### 进度与断点

`S3Transfer.Listener` 接收 `Progress`，通过队列时读取 `TransferQueue.Sample.progress`。持续传输中有字节变化时约每 200 毫秒更新一次。起点、分片确认和任务完成另行回调，快速请求可能在第一次定时更新前结束。等待分片期间若字节数没有变化，约每秒补报一次原值。

- 界面按 `transferredBytes / totalBytes` 显示累计进度。该值已经包含确认和在途部分，重试时可能回退。队列按实时读数估算速度和剩余秒数。
- `confirmedBytes` 表示分片回执已持久化的字节数，预签名 PUT 直传在成功响应后一次性确认。只有 `completed` 为真，才能确认上传已合并或下载已发布。请在回调线程快速返回，在主线程更新界面。

旧接口 `TransferQueue.recoverable` 只查找已入库且可继续的分片任务，`TransferQueue` 的等待项随进程退出而消失。需要恢复等待项时使用下文的 `ManagedTask`。通过 `AndroidSource` 接管已授权的完整只读文件，等 Future 完成再关闭。当前明确拒绝管道及容器子区间，不会自动复制文件。真实提供者的授权与撤权验证留到 P1。

### 单个文件的状态回调

上传和下载都支持在进度监听器后追加 `S3Transfer.StateListener`。每个文件传入独立的监听器，闭包内保留业务任务 ID。原有签名仍可直接使用。

```java
TransferQueue queue = new TransferQueue();
S3Transfer.StateListener state = value -> {
    // 通过 taskId 找到界面上的文件行，切回主线程更新状态。
};
Future<S3Transfer.Progress> upload = queue.upload(target, fd, plan, renew, sample -> {
    // 这里只更新字节数、速度和预计时间。
}, state);
// 下载使用 queue.download(target, "report.zip", plan, renew, listener, state)。
// 待任务结束后再关闭队列。队列关闭会撤回等待中的任务。
```

| 状态 | 触发条件 |
| --- | --- |
| `queued` | 本次入队时没有可用名额。能立即运行的任务跳过该状态 |
| `running` | 已获准执行，在首个字节进度前通知。此时可能仍在打开文件、计算指纹 |
| `paused` | 托管任务暂停或恢复到暂停状态。执行中的任务退出该轮传输后通知 |
| `retrying` | 队列检测授权过期，开始续签重试，或托管任务上次失败后再次启动。底层 HTTP 的单次重试不单独通知 |
| `completed` | 上传完成合并或下载完成发布，进度结果中的 `completed` 为真 |
| `partial` | 同步分批接口达到 `maxParts` 后正常结束本轮，仍有分片未传输 |
| `failed` | 本轮执行失败，具体原因从异常取得 |
| `canceled` | 排队被撤回，或托管任务取消并完成清理 |
| `closed` | 显式关闭未完成实例，或关闭队列导致请求无法继续 |

同步方法 `S3Transfer.upload`、`S3Transfer.download` 也可在进度参数后传入状态监听器。托管任务可在 `ManagedTask.upload`、`ManagedTask.download` 的 `restore` 参数后传入监听器，或者用 `job.start(progress, state)` 设置。后续 `start(progress)` 沿用已设置的监听器。自动释放已成功或已取消的实例时不会额外通知 `closed`。

状态通知在提交、控制或工作线程派发，请快速返回。监听器抛出的运行时异常不影响任务。回调内请勿同步等待同一个队列的任务，可异步提交控制操作。低层接口 `S3Transfer.Task.enqueueAndCheckQueued()` 直接返回入队时是否等待，配合 `ready()` 可观察实际获准时刻，无需轮询全局统计。

### 全局并发与持久化任务

同一进程内的分片上传、分段下载和预签名 PUT 直传共用调度器，覆盖 `ManagedTask`、`TransferQueue` 和直接调用的 `S3Transfer.upload`、`S3Transfer.download`。默认最多同时执行 2 个文件，每个文件最多 2 片，同时分配的分片请求名额最多 2 个。空闲时调用 `S3Transfer.configure()` 可恢复默认值。实例未释放时修改返回 `FT_BUSY`，参数越界返回 `FT_INVALID`。

```java
// 最多 5 个文件，每个文件最多 3 片，共 10 个分片请求名额。
// 其中上传最多 2 个文件，下载最多 4 个文件。
S3Transfer.configure(5, 3, 10, 2, 4);
```

| 参数 | 范围 | 用途 |
| --- | --- | --- |
| `files` | 1 到 8 | 所有文件的并发上限 |
| `parts` | 1 到 4 | 每文件分片并发上限 |
| `requests` | 1 到 32 | 全部分片请求共享的名额 |
| `uploads`、`downloads` | 各 1 到 8 | 上传、下载各自的文件上限，仍受 `files` 约束 |

三参数形式 `S3Transfer.configure(files, parts, requests)` 将两个方向的上限都设为 `files`。任务通过 `S3Transfer.Options` 的 `concurrency` 申请 1 到 4 个名额，实际预留量取 `concurrency`、`parts` 和 `requests` 中的最小值。某个方向已满时，另一方向仍可继续。两个方向都有空位时按入队顺序分配，先到任务的请求名额不足时，后到的小任务不能插队。`S3Transfer.stats()` 返回 `running`、`waiting` 和 `reservedRequests`。线程按需启动，空闲后回收。请求并发越高，分片缓冲占用越大，在 ARMv7 等内存受限设备上建议从默认值开始压测。

同一目录、scope 和 taskId 只允许一个实例，重复登记返回 `FT_BUSY`。上传独占端点、桶和对象键，下载独占本地目录和文件名。其他任务同时写同一目标会返回 `FT_CONFLICT`，包括等待和暂停中的实例。同一对象可并行下载到不同文件。本地登记无法阻止其他进程或设备修改远端对象。

`ManagedTask` 会在创建时登记待办，启动后在获得名额时才使用工作线程。下例在工作线程上操作，`dir` 为已创建的私有目录，`target` 包含本次授权，`fd` 由宿主保持有效。托管任务的 `maxParts` 设为 0。

```java
S3Transfer.Options plan = new S3Transfer.Options(dir, scope, taskId, 5242880L, 1, 0);
ManagedTask job = ManagedTask.upload(target, fd, plan, false);
// 下载创建方式为 ManagedTask.download(target, "report.zip", plan, false)
CompletionStage<S3Transfer.Progress> attempt = job.start(progress -> {
    // 用 transferredBytes 与 totalBytes 更新当前任务的进度，界面操作切回主线程。
});
```

- 调用 `job.pauseWhenReady()` 或 `job.cancelWhenReady()` 时，若尚在计算文件身份，SDK 会等到首个进度或调用退出再保存控制意图。返回的 `CompletionStage<Void>` 只确认控制操作，待 `attempt` 结束后再重用描述符。已暂停或取消的本轮通常以 `FT_CONFLICT` 结束。同步的 `pause()` 和 `cancel()` 在分片断点尚未创建时可能返回 `FT_NOT_FOUND`。
- 暂停或授权过期后，可用 `job.renew(freshTarget)` 更新同一对象的授权，再调用 `job.start(listener)` 继续。取消时 SDK 会尝试清理未完成的上传会话或下载临时文件。若清理失败，可更新授权后再调用 `cancel()`。
- 成功与取消清理完毕后自动移除待办并关闭实例。业务写入成功结果后再调用 `TransferStore.acknowledge(dir, scope, taskId)`。未完成任务不再使用时调用 `job.close()`，归还名额和目标并保留日志。正在传输时请先暂停并等待本轮退出。
- 重启后用 `TransferStore.queueList(dir, scope)` 按登记顺序读取 taskId、direction 和 paused。仅在宿主重新提供同一文件、目标和授权后，以最后一个参数 `true` 重建对应实例。对暂停项，等用户明确继续时再调用 `start`。待办表不保存 URI、描述符、对象键和临时凭证。已成功、已取消或合并状态不明的旧任务不能重放，按 `TransferStore.get` 结果分别确认、清理或核实后，再用 `TransferStore.queueRemove` 移除相应待办。

需要自行管理任务生命周期时，可通过 `S3Transfer.Task.claimUpload` 或 `claimDownload` 登记内存实例。每轮先 `enqueue()` 再注册一次 `ready()`，获得名额后在工作线程上传或下载，本轮调用退出后 `finish()`，最终 `close()`。对同一实例的控制请串行执行，避免在进度回调里同步等待其他任务。

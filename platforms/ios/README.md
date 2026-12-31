# AWSFT iOS 原生 SDK

`AWSFTTransfer` 用 Objective-C++ 封装共享 C ABI。应用提供临时凭证或预签名地址、文件授权和任务标识。需要断点恢复的任务使用应用私有目录中的独立 SQLite 任务库。无需打开宿主数据库。

## 在 Xcode 中直接编译

在 Apple 芯片 Mac 上打开 [AWSFT.xcodeproj](AWSFT.xcodeproj)，或用根目录的 [AWSFileTransfer.xcworkspace](../../AWSFileTransfer.xcworkspace) 同时查看 SDK 和应用。工程最低支持 iOS 15，已在 Xcode 26.5 验证。保留整个仓库的相对目录即可移动项目。无需终端预处理、CocoaPods、CMake 或下载依赖。

| 目的 | 方案 | 选择 iPhone 模拟器后操作 |
| --- | --- | --- |
| 编译正式动态框架 | `AWSFT` | ⌘B，在 Products 中右键 `AWSFT.framework` 选择 Show in Finder |
| 运行离线单元测试 | `AWSFT` | ⌘U，检查 ABI、任务重开、并发排队、暂停、取消、账号隔离和文件清理 |
| 启动带界面的诊断应用 | `AWSFTProbe` | 从工作区或[示例工程](../../examples/ios-probe/AWSFTProbe.xcodeproj)启动，按 ⌘R |

`AWSFT` 是库，没有独立的启动界面。从 0.3.1 起，正式框架接受显式指定的 HTTP 和 HTTPS 端点。HTTPS 使用 Apple 系统信任链。两套工程都直接编译 `AWSFTTransfer.mm` 和仓库的 `src/`。示例工程单独编译并嵌入 `AWSFTDiagnostics.framework`，仅供模拟器测试。修改共享源码后，重新构建所选方案即可生效。

## 依赖和交付

- [Vendor](Vendor/) 随仓提供 AWS CRT 与 SQLite 的私有静态依赖、头文件、[版本与校验值](Vendor/manifest.json)和[许可声明](Vendor/THIRD-PARTY-NOTICES.txt)。这两个 arm64 切片必须随仓保留，分别用于 iOS 和 iOS Simulator。标准 Xcode 构建不读取 `.work`，没有 Run Script 阶段。
- ⌘B 生成当前目标平台的单个 framework。若需同时交付两个切片，保留原有的可选打包命令 `bash scripts/build-ios.sh`，生成 `.work/ios/AWSFT.xcframework`。该命令从锁定源码独立构建，需要 CMake 3.22+、Ninja、Python 3 和 Xcode。宿主选择 **Embed & Sign**，使用 `#import <AWSFT/AWSFTTransfer.h>` 或 Swift 的 `import AWSFT`。
- 仅更新第三方依赖时才需要重建 Vendor。在仓库根目录依次运行 `bash scripts/fetch-harmony-crt.sh`、`bash scripts/prepare-harmony-sqlite.sh`、`python3 -B scripts/prepare-ios-vendor.py`。用 `python3 -B scripts/prepare-ios-vendor.py --check` 离线核对当前依赖。更新后复测 Debug 与 Release。

## 预签名 PUT 上传

0.5.0 起可以直接使用服务端签发的完整 PUT URL，在工作线程上以单个请求发送一个可读、长度已知的普通文件。链接保留原始编码。服务端签名时如果要求特定请求头，按原值传入 `headers`。不要记录链接和请求头。SDK 从文件描述符流式读取，支持空文件，传输期间不得修改文件。

```objective-c
// fileURL 是已获得访问授权的本地文件，signedURL 是服务端提供的 PUT 地址字符串。
NSDictionary *options = @{@"directory": directory, @"scope": @"user-1", @"taskId": @"send-123"};
NSDictionary *headers = @{@"Content-Type": @"application/pdf"}; // 若服务端无额外要求可传 nil。
NSError *error = nil;
NSDictionary *result = [AWSFTTransfer uploadByURL:signedURL source:fileURL headers:headers
    options:options progress:^(NSDictionary *progress) {
        // transferredBytes 表示已交给发送层的字节，成功后 confirmedBytes 才等于文件长度。
    } error:&error];
if ([result[@"completed"] boolValue]) {
    // 宿主保存业务结果。此接口没有待确认记录，无须调用 acknowledge。
}
```

单次 PUT 与分片任务共用上传预算，每个文件占一个请求名额。上例会自动获得并释放名额。需要显式排队或取消时，使用 `schedule:error:` 调用 `claimUrlUpload`，提供上述 `options` 和去掉查询串的 `url`。用返回的 `ticket` 执行 `enqueue` 和 `whenReady:completion:`，获准后将 `ticket` 加入上传的 `options`。排队时可 `withdraw`，获准后可调用 `cancelUrlUpload` 请求取消。等待或执行退出后均须 `release` 票据。

不支持断点或自动重试。出现 `FT_CANCELED` 或丢失响应时，对象可能已经写入。宿主应先核实远端结果，再决定是否重新签发 URL 并完整上传。

## 预签名 GET 下载

0.4.0 起可直接使用服务端签发的完整 HTTP(S) URL 下载，不需要在应用中保存密钥。传入原始字符串，保留已编码的路径和查询串。请勿通过 URL 组件重组、重复转义或记录链接。建议使用 HTTPS。用稳定、非敏感的业务文件标识作为 `resourceId`，每次续签都保持它不变。

```objective-c
// 在工作线程调用，directory 为已创建的应用私有目录，signedURL 为服务端返回的字符串。
NSDictionary *target = @{@"url": signedURL, @"resourceId": @"attachment-123"};
NSDictionary *options = @{@"directory": directory, @"scope": @"user-1", @"taskId": @"copy-123",
                          @"partBytes": @(5 * 1024 * 1024), @"concurrency": @2, @"maxParts": @0};
NSError *error = nil;
NSDictionary *result = [AWSFTTransfer downloadByURL:target destination:@"附件.pdf" options:options
    progress:^(NSDictionary *progress) {
        // 用 transferredBytes 更新进度条。confirmedBytes 记录已写盘并提交的字节数。
    } error:&error];
if ([result[@"completed"] boolValue]) {
    // 宿主处理已发布的文件后再执行 acknowledge。
    [AWSFTTransfer store:@"acknowledge" options:options error:&error];
}
```

Swift 通过 `import AWSFT` 调用相同入口。同步下载会阻塞当前线程，请在后台执行。

```swift
import AWSFT

func downloadAttachment(signedURL: String, directory: String) throws {
    let target = ["url": signedURL, "resourceId": "attachment-123"]
    let options: [String: Any] = [
        "directory": directory, "scope": "user-1", "taskId": "copy-123",
        "partBytes": 5 * 1024 * 1024, "concurrency": 2, "maxParts": 0
    ]
    let result = try AWSFTTransfer.download(byURL: target, destination: "附件.pdf",
                                            options: options, progress: nil)
    if result["completed"] as? Bool == true {
        // 宿主保存业务结果后再调用 acknowledge。
        _ = try AWSFTTransfer.store("acknowledge", options: options)
    }
}
```

若要沿用原生排队、暂停、恢复和取消控制，调用 `[AWSFTManagedTask downloadByURL:target destination:name options:options restore:NO error:&error]` 后按下文方式启动。两种下载授权共用任务和目标互斥。待办不保存 URL，重启时由宿主提供新授权，再用 `restore:YES` 接管待办。

- 先发起 `GET` 并携带 `Range: bytes=0-0`。要保留分段续传，服务端需允许同一 URL 重复发起不同的 `Range` 请求，支持 `If-Match`，并提供准确的 `Content-Range` 和稳定的强 ETag。请勿把单一固定 Range 签入通用下载链接。
- 服务端忽略 Range 并返回 `200` 时直接读取该响应。返回 `206` 但没有可用的强 ETag 时会再发一次全量 GET。这两种情况下需要完整响应包含 `Content-Length`，传输会逐段写入，暂停后重启从头下载。建议使用 `maxParts: 0`，小于文件总片数的正数预算会返回 `FT_INVALID`。
- 失败为 `FT_EXPIRED` 时，宿主重新获取同一资源的有效链接后再试。沿用原任务、目录、目标文件名和片长。文件版本不符时停止续传，避免拼接不同版本。
- 同步接口取消后，等执行退出，再调用 `[AWSFTTransfer cleanupByURL:@{@"resourceId": @"attachment-123"} options:options error:&error]`。清理只访问本地，不要求重新签发 URL。托管任务的 `cancel:` 已包含清理。

## 多文件调度与持久化

独立 iOS 应用可直接使用 `AWSFTManagedTask`。分片上传、分段下载的同步接口和任务句柄共享进程内调度器。等待中的句柄不占传输线程。调度器按入队顺序分配名额，某个方向的文件数已满时，另一方向仍可执行。仅在没有任务实例时修改配置。调用 `[AWSFTTransfer schedule:@{@"op": @"configure"} error:&error]` 会重置为默认值。

| 配置字段 | 可选整数 | 默认值 | 作用 |
| --- | --- | --- | --- |
| `files` | 1 至 8 | 2 | 所有方向同时执行的文件总数上限 |
| `parts` | 1 至 4 | 2 | 每个文件同时处理的分片数上限 |
| `requests` | 1 至 32 | 2 | 所有文件共用的分片名额上限 |
| `uploads` | 1 至 8 | `files` | 同时上传的文件数上限 |
| `downloads` | 1 至 8 | `files` | 同时下载的文件数上限 |

任务占用的名额取 `options.concurrency`、`parts` 和 `requests` 的最小值。方向配额与总文件数同时生效。名额代表调度预算，实际在途请求数还受剩余分片数等因素影响。提高并发会增加内存、连接和文件读写开销。

```objc
// 启动时配置一次。stats 可随时读取 running、waiting、reservedRequests。
NSError *error = nil;
// 合计最多 4 个文件，同时上传不超过 2 个，同时下载不超过 3 个。
NSDictionary *limits = @{@"op": @"configure", @"files": @4, @"parts": @4, @"requests": @8,
                         @"uploads": @2, @"downloads": @3};
if (![AWSFTTransfer schedule:limits error:&error]) return;
NSDictionary *stats = [AWSFTTransfer schedule:@{@"op": @"stats"} error:&error];
```

下例假设宿主已创建私有目录 `directory`，按下文准备好 `target` 和已授权的文件 URL `source`。创建实例、暂停、取消和恢复都在工作线程调用。宿主持有返回的任务实例即可控制单个文件。

```objc
static AWSFTManagedTask *submit(NSDictionary *target, NSURL *source, NSString *directory,
                                NSString *taskID, BOOL restore, AWSFTProgress onProgress,
                                AWSFTStateChange onStateChange,
                                void (^finish)(NSDictionary *, NSError *), NSError **error) {
    NSDictionary *options = @{
        @"directory": directory, @"scope": @"test-user", @"taskId": taskID,
        @"partBytes": @(5 * 1024 * 1024), @"concurrency": @2, @"maxParts": @0
    };
    AWSFTManagedTask *task = [AWSFTManagedTask upload:target source:source options:options
                                             restore:restore error:error];
    task.onStateChange = onStateChange;
    if (![task startWithProgress:onProgress completion:finish error:error]) return nil;
    return task;
}
```

下载改用 `[AWSFTManagedTask download:target destination:name options:options restore:restore error:&error]`。每个任务的目录、scope 与 taskId 必须唯一，重复申请返回 `FT_BUSY`。不同任务写入同一 S3 对象或同一目录下的同名文件返回 `FT_CONFLICT`。已暂停的实例仍保留任务与写入目标，直到取消或关闭。保护范围为同一进程中的分片传输，宿主仍需协调其他进程、其他客户端和整文件请求。

| 操作 | 行为 |
| --- | --- |
| `[task pause:&error]` | 保存暂停意图，撤回等待任务或等待在途请求退出。若刚开始读取文件、尚未创建断点，会等待首次进度或本轮退出。 |
| `[task startWithProgress:onProgress completion:finish error:&error]` | 首次启动、暂停后恢复，或继续已用完片数预算的任务。上一轮回调结束后再启动下一轮。 |
| `[task cancel:&error]` | 取消后清理未完成的分片与临时文件，清理成功才删除待办。空闲时同步清理，运行时等待本轮回调确认结果。 |
| `[task close:&error]` | 释放空闲实例并保留待办。正在排队或执行时返回 `FT_BUSY`。 |

每次成功入队都会有一次完成回调。暂停和取消主动结束本轮时返回 `FT_CONFLICT`，控制或清理失败请检查实际错误码。传输成功会释放实例并删除待办，仍需业务确认。传输失败会释放实例并保留待办，凭证过期后由宿主续签再恢复。恢复时先读取日志和已有断点。

```objc
NSDictionary *account = @{@"directory": directory, @"scope": @"test-user"};
NSArray *records = [AWSFTTransfer store:@"queueList" options:account error:&error];
```

记录按入队顺序包含 `taskId`、`direction` 和 `paused`。等待日志不保存文件地址、对象键、凭证或回调。重启后应由宿主重新提供原文件、目标和授权，以 `restore:YES` 创建同方向实例。对已暂停的记录，用户明确恢复后再调用启动方法。上传合并结果未知时请先核实，取消后清理失败时请重试清理。若成功后还没来得及移除待办就退出，先处理已有结果，再对已无实例的任务调用 `store:@"queueRemove"`，不要重复传输。

### 单个文件的状态通知

上传和下载都可以在调用 `startWithProgress:completion:error:` 前设置 `task.onStateChange`。每个句柄只报告自己的状态，宿主可用稳定的 `taskId` 标识文件。保留原有启动方法即可继续只接收进度。

```objc
// updateUI 由宿主提供。回调和传输在同一条后台串行队列上执行。
task.onStateChange = ^(NSString *state) {
    dispatch_async(dispatch_get_main_queue(), ^{
        updateUI(taskID, state);
    });
};
```

| 状态 | 何时发出 |
| --- | --- |
| `queued` | 原生调度器确定本轮需要等待。立即获得名额的任务跳过此状态。 |
| `running` | 已获准执行，即将打开文件或读取远端元数据。首条字节进度可能稍后才到。 |
| `paused` | 已暂停。等待时暂停会直接从 `queued` 进入 `paused`。恢复为暂停的句柄设置回调时也会收到此状态。 |
| `partial` | 达到 `maxParts`，本批已完成，文件仍有缺片。保留句柄，待本轮完成回调后启动下一批。 |
| `completed` | 文件传输完成并移除待办，仍须按业务流程确认成功结果。 |
| `failed` | 本轮执行或收尾失败，请查看完成回调的错误码。 |
| `canceled` | 已取消并清理成功。 |
| `closed` | 主动关闭空闲句柄，保留待办。任务自然结束不会额外发出 `closed`。 |

状态回调与进度按顺序送达，每轮最后一个状态先于 `completion`。回调内可调用暂停或取消。引用句柄时用 `__weak`，不要同步等待本轮结束。将回调设为 `nil` 会停止订阅，已提交的通知仍可能送达。启动方法同步返回 `NO` 时没有新一轮回调，请检查 `error`。

iOS 原生托管任务遇到 `FT_EXPIRED` 会结束本轮并报告 `failed`，由宿主更新凭证并以 `restore:YES` 重新创建。SDK 不把分片内部的网络重试当成整文件重试。同步上传和下载接口只提供字节进度。自定义桥可以从 `schedule` 的 `enqueue` 返回值读取 `queued` 布尔值，随后统一通过 `whenReady:completion:` 等待获准。

## 上传后下载

下例使用 `AWSFTTransfer` 的同步接口。把传输放在工作队列，进度回调在该线程串行运行。若需刷新界面，再异步派发到主线程。不要将凭证、完整参数字典或安全作用域 URL 写入日志。

下例假设 `target` 已由业务服务下发，`source` 是系统文件选择器返回的本地 URL，`directory` 是已创建的私有目录。两个任务 ID 必须由宿主保存，并在恢复时复用。只有业务方完成幂等处理后才确认成功结果。

```objc
#import <AWSFT/AWSFTTransfer.h>

static void roundTrip(NSDictionary *target, NSURL *source, NSString *directory,
                      NSString *uploadID, NSString *downloadID, NSString *filename,
                      AWSFTProgress onProgress, void (^finish)(NSDictionary *, NSError *)) {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        NSError *error = nil;
        NSDictionary *upload = @{
            @"directory": directory, @"scope": @"test-user", @"taskId": uploadID,
            @"partBytes": @(5 * 1024 * 1024), @"concurrency": @2, @"maxParts": @0
        };
        NSDictionary *sent = [AWSFTTransfer upload:target source:source options:upload
                                          progress:onProgress error:&error];
        if (![sent[@"completed"] boolValue]) {
            finish(sent, error);
            return;
        }

        NSMutableDictionary *download = [upload mutableCopy];
        download[@"taskId"] = downloadID;
        download[@"partBytes"] = @(1024 * 1024);
        NSDictionary *received = [AWSFTTransfer download:target destination:filename
                                                 options:download progress:onProgress error:&error];
        finish(received, error);
    });
}
```

`filename` 必须是目录内独立的单个文件名，最多 255 个 UTF-8 字节。已有文件不会被覆盖。上传会直接以只读方式打开支持随机读取的普通文件，没有额外的沙盒副本。外部文件建议用 `UIDocumentPickerViewController` 的 `asCopy:NO` 方式选择。SDK 在本次调用期间申请并释放安全作用域访问，文件提供方仍可能先将云端文件下载到本机。宿主需保证文件传输期间不会被修改。跨启动恢复时，宿主应自行保存可恢复的文件授权，或让用户重新选择原文件。

## 参数与进度

`target` 的 `endpoint` 仅含协议、主机和可选端口，例如 `http://192.168.1.10:9000` 或 `https://storage.example.com`。桶和对象键单独传入，不加末尾斜杠。分片上传、分段下载和整文件请求共用这一设置。

HTTPS 校验服务端证书，连接失败时不会自动改用 HTTP。HTTP 会明文传输文件和会话令牌，建议仅在受信任的隔离网络中使用。正式框架通过 AWS CRT 发送 S3 请求，本机模拟器的回环 HTTP 验证未添加 ATS 例外。宿主若另用 `URLSession` 请求业务授权，仍应遵循 [Apple 的 ATS 说明](https://developer.apple.com/documentation/security/preventing-insecure-network-connections)。无需为接入 SDK 全局关闭 ATS。

`region`、`bucket`、原始未转义的 `objectKey` 以及临时凭证 `accessKeyId`、`secretAccessKey`、`sessionToken` 都是字符串。`expirationUnixSeconds` 为 Unix 秒，可用整数 `NSNumber` 或十进制字符串。传输前或过期后由宿主续签，SDK 不持久化密钥。

| options 字段 | 要求 |
| --- | --- |
| `directory` | 已存在的应用私有目录绝对路径，目录下不要放置自定义符号链接。 |
| `scope` | 独立的环境、租户和账号标识，最多 100 个 UTF-8 字节。 |
| `taskId` | 作用域内唯一的稳定字符串，最多 255 个 UTF-8 字节。 |
| `partBytes` | 整数。上传 5 至 8 MiB，下载 256 KiB 至 8 MiB，最多 10000 片。恢复时保持不变。 |
| `concurrency` | 同一任务同时在途的分片数上限，整数 1 至 4。 |
| `maxParts` | 每次新增传输的片数上限，整数 1 至 10000。0 表示本次处理所有缺片。 |

分片上传和分段下载共用进度字典。传输量变化时，分片内约每 200 毫秒回调一次。开始或恢复、分片确认和任务完成会单独通知。很快完成的请求可能没有中间采样。等待分片期间若字节数没有变化，约每秒补报一次原值。

| 字节字段 | 含义 |
| --- | --- |
| `totalBytes` | 文件总长度。 |
| `transferredBytes` | 已确认字节加在途字节，用于进度条和速度估算。重试时可能回退，此时重新开始测速。 |
| `confirmedBytes` | 已提交回执的字节数，用于断点恢复。 |

三个字段均为十进制字符串。进度字典和成功返回值还包含 `transferredParts`、`reusedParts`、`peakInFlight`、`completed` 和 `etag`。传输量达到 100% 后仍需等待回执、合并或文件发布，以 `completed` 为真判断成功。若已用完本次片数预算且未完成，继续调用同一接口即可。

## 任务控制和恢复

`[AWSFTTransfer store:action options:options error:&error]` 接受下表中的操作。查询列表只需传 `directory` 和 `scope`，其余操作还需要 `taskId`。控制请求可以在另一条工作队列执行。

| action | 返回值与后续操作 |
| --- | --- |
| `get` | 返回任务快照，含 `taskId`、`resourceId`、`resultId`、`direction`、`intent`、`phase`、`totalBytes`、`confirmedBytes` 和 `pendingAck`。 |
| `pause`、`resume` | 写入意图并返回快照。暂停不强行中断在途请求。恢复后等待原执行者退出，再以相同对象、文件和任务参数发起传输。 |
| `cancel` | 返回取消快照。取消不可恢复。等执行者退出后调用 `cleanup:options:error:`，传入原目标、有效凭证和原分片参数，可重复清理。 |
| `unfinished` | 返回未完成的任务 ID 数组。重启后逐个读取快照，按意图和阶段继续、核实或清理。 |
| `pending` | 返回已成功但仍待宿主确认的任务 ID 数组。 |
| `acknowledge` | 宿主可靠保存结果后确认，成功返回 `@YES`。 |

失败时返回 `nil` 或 `NO`，错误域为 `AWSFTTransfer`，`NSError.code` 为 C 状态码，`localizedDescription` 为 `FT_` 名称。常见恢复路径如下。

- `FT_EXPIRED` 需要获取新临时凭证。`FT_BUSY` 说明已有执行者，等待其退出。
- `FT_CONFLICT` 时先查快照，核对暂停、取消状态和目标文件是否已存在。`FT_CHANGED` 时应停止并核对源文件或远端对象版本。
- 上传合并遇到 `FT_UNCERTAIN` 时，确认对象键的归属和读取权限后，调用 `verifyUpload:source:options:error:` 对比整个远端对象。它只执行读取，不重放合并。内容相同无法证明对象由本次上传创建。
- `FT_FILE_ERROR` 时检查文件是否已下载到本机、可随机访问、有读取授权，以及下载目录权限。各错误码及限制见 [C 接口](../../include/)。

## 零字节和小对象

`put:source:progress:error:` 和 `get:destination:expectedETag:progress:error:` 适用于 0 至 8 MiB 的整文件请求，无断点任务。响应正文或请求正文会完整缓存在内存。成功结果含数字 `bytes`、`httpStatus` 和带双引号的字符串 `etag`。把上传的 `etag` 原样传给条件下载，目标须为尚不存在的私有临时文件 URL，成功后由宿主发布。整文件接口仅在开始和成功时回调。开始时 `totalBytes = NSNull`，`transferredBytes`、`confirmedBytes` 均为 `"0"`。成功后给出完整字节数和 `completed = YES`。零字节文件同样依靠 `completed` 判断结果。

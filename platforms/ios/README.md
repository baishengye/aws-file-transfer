# AWSFT iOS 原生 SDK

`AWSFTTransfer` 用 Objective-C++ 封装共享 C ABI。应用提供临时凭证、文件授权和任务标识，SDK 在应用的私有目录维护独立 SQLite 任务库。无需打开宿主数据库。

## 在 Xcode 中直接编译

在 Apple 芯片 Mac 上打开 [AWSFT.xcodeproj](AWSFT.xcodeproj)，或用根目录的 [AWSFileTransfer.xcworkspace](../../AWSFileTransfer.xcworkspace) 同时查看 SDK 和应用。工程最低支持 iOS 15，已在 Xcode 26.5 验证。保留整个仓库的相对目录即可移动项目。无需终端预处理、CocoaPods、CMake 或下载依赖。

| 目的 | 方案 | 选择 iPhone 模拟器后操作 |
| --- | --- | --- |
| 编译正式动态框架 | `AWSFT` | ⌘B，在 Products 中右键 `AWSFT.framework` 选择 Show in Finder |
| 运行离线单元测试 | `AWSFT` | ⌘U，检查 ABI、HTTP 拒绝、任务重开、账号隔离和文件清理 |
| 启动带界面的诊断应用 | `AWSFTProbe` | 从工作区或[示例工程](../../examples/ios-probe/AWSFTProbe.xcodeproj)启动，按 ⌘R |

`AWSFT` 是库，没有独立的启动界面。正式框架只接受 HTTPS，使用 Apple 系统信任链。两套工程都直接编译 `AWSFTTransfer.mm` 和仓库的 `src/`。示例工程单独编译并嵌入 `AWSFTDiagnostics.framework`，仅供模拟器测试。修改共享源码后，重新构建所选方案即可生效。

## 依赖和交付

- [Vendor](Vendor/) 随仓提供 AWS CRT 与 SQLite 的私有静态依赖、头文件、[版本与校验值](Vendor/manifest.json)和[许可声明](Vendor/THIRD-PARTY-NOTICES.txt)。这两个 arm64 切片必须随仓保留，分别用于 iOS 和 iOS Simulator。标准 Xcode 构建不读取 `.work`，没有 Run Script 阶段。
- ⌘B 生成当前目标平台的单个 framework。若需同时交付两个切片，保留原有的可选打包命令 `bash scripts/build-ios.sh`，生成 `.work/ios/AWSFT.xcframework`。该命令从锁定源码独立构建，需要 CMake 3.22+、Ninja、Python 3 和 Xcode。宿主选择 **Embed & Sign**，使用 `#import <AWSFT/AWSFTTransfer.h>` 或 Swift 的 `import AWSFT`。
- 仅更新第三方依赖时才需要重建 Vendor。在仓库根目录依次运行 `bash scripts/fetch-harmony-crt.sh`、`bash scripts/prepare-harmony-sqlite.sh`、`python3 -B scripts/prepare-ios-vendor.py`。用 `python3 -B scripts/prepare-ios-vendor.py --check` 离线核对当前依赖。更新后复测 Debug 与 Release。

## 上传后下载

所有方法同步执行。把传输放在工作队列，进度回调在该线程串行运行。若需刷新界面，再异步派发到主线程。不要将凭证、完整参数字典或安全作用域 URL 写入日志。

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

`target` 的 `endpoint` 仅含 HTTPS 协议、主机和可选端口。`region`、`bucket`、原始未转义的 `objectKey` 以及临时凭证 `accessKeyId`、`secretAccessKey`、`sessionToken` 都是字符串。`expirationUnixSeconds` 为 Unix 秒，可用整数 `NSNumber` 或十进制字符串。传输前或过期后由宿主续签，SDK 不持久化密钥。

| options 字段 | 要求 |
| --- | --- |
| `directory` | 已存在的应用私有目录绝对路径，目录下不要放置自定义符号链接。 |
| `scope` | 独立的环境、租户和账号标识，最多 100 个 UTF-8 字节。 |
| `taskId` | 作用域内唯一的稳定字符串，最多 255 个 UTF-8 字节。 |
| `partBytes` | 整数。上传 5 至 8 MiB，下载 256 KiB 至 8 MiB，最多 10000 片。恢复时保持不变。 |
| `concurrency` | 同一任务同时在途的分片数上限，整数 1 或 2。 |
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

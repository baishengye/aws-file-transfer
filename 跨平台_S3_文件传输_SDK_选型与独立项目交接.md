# 跨平台 S3 文件传输 SDK · 六端原生设计与项目交接

设计与选型评估稿 · 2026-12-30 · Android / iOS / HarmonyOS / Windows / macOS / Linux

**独立项目交付六端原生 SDK。** 采用共用 C++ 核心和统一 C ABI，SDK 自管 SQLite 任务库与全部 S3 请求。原生 SDK 交付后，OA 团队在自己的仓库封装 React Native 模块，桌面团队按需接入各自的技术栈。

| 接手时先确认 | 当前结论 |
| --- | --- |
| 项目边界 | 独立仓库不设 `bindings/`，无需 React Native、Node.js 或 .NET 即可运行原生示例。六端交付物见第 2 节 |
| 正式环境 | 宿主获取和刷新 STS，SDK 使用标准 S3 API 直连 RustFS。宿主自行处理业务建档 |
| 开发环境 | 公司 STS 暂不可用时，可在示例中用 MinIO Play 做小规模验证。测试配置和限制见第 7.1 节 |
| 选型进度 | 优先验证 AWS C 库 `aws-c-s3`。已核对源码和发布包，尚未编译六端 SDK，也未做签名上传下载或 RustFS 联调 |

**建议阅读顺序**　先看第 2 节的交付边界、第 4 节的凭证与数据库设计和第 7 节的验证步骤。第 8 节提供 Android、iOS 旧版实现的源码导读，第 9 节列出开源仓库、提交号和拉取命令。

## 1. 这个项目要解决什么问题

用户从系统文件选择器选中一个大视频后，应能直接上传。传输中可以暂停、断网、切到后台或退出应用。重新打开应用后，在源文件仍可访问、远端任务仍有效的条件下，能从上次确认成功的位置继续。

| 目标 | 需要交付的行为 |
| --- | --- |
| 源文件直传 | 接受文件路径或系统 URI。无需事先调用 `copyTo` 复制整文件，不把文件转成 Base64，不通过 RN 传输文件字节 |
| 上传 | 支持整文件 PUT、串行分片、并行分片。可设置分片大小和并发上限，并发为 1 时可验证逐片发送 |
| 下载 | 支持整文件 GET、串行和并行 Range 下载。分段写入临时文件，核对完整性后再交付目标文件 |
| 断点恢复 | 区分暂停、取消、网络中断和进程意外退出。上传续用有效会话，下载只复用同一版本中已确认写入的内容 |
| 任务管理 | 返回稳定任务 ID，支持查询、进度、暂停、恢复、取消和失败重试。重试不重复累计进度 |
| 凭证与部署 | 宿主按任务提供短期 STS 凭证和存储定位参数。SDK 使用 AWS SigV4，支持自定义 HTTPS 地址和路径式寻址 |
| 独立交付 | 各端原生示例仅需配置测试凭证提供者、隔离标识与测试文件。SDK 自行建库、迁移和恢复任务，六端操作及状态含义一致 |

**范围约定**　目标存储采用 RustFS 标准 S3 协议。仅要求同一部署阶段内续传，不要求一期切换到二期后继续旧任务。本期目标是应用重新运行后恢复任务，不承诺系统终止进程后仍能在后台传输。

## 2. 六端原生 SDK 的交付边界

### 2.1 两个项目如何衔接

```text
移动端 OA 仓库                         桌面宿主仓库
React Native 业务页面                  Windows / macOS / Linux 应用
         ↓                                      ↓
@itc/file-transfer（OA 团队后续桥接）    直接调用 C ABI 或由宿主封装
         ↓                                      ↓
──────────────────── 原生 SDK 交付边界 ────────────────────
Android AAR / Apple XCFramework / HarmonyOS HAR / Windows DLL / Linux SO
                            ↓
                  file_transfer.h · 统一 C ABI
                            ↓
                    C++ 文件传输核心
          ┌─────────────────┼──────────────────┐
       任务与调度         SQLite 断点库         S3 传输引擎
```

**独立仓库建议结构**

```text
file-transfer-sdk/
├── include/file_transfer.h     对外 C 接口、句柄、回调和错误码
├── core/
│   ├── upload/                 建立会话、分片上传、合并和中止
│   ├── download/               Range 计划、区间写入和完整性校验
│   ├── scheduler/              并发限制、状态转换、重试和取消
│   ├── checkpoint/             恢复核对、源文件与远端对象身份校验
│   ├── database/               SQLite 建库、迁移、事务和清理
│   ├── credentials/            请求凭证、并发续签和内存失效
│   ├── network/                S3 客户端及错误映射
│   └── file/                   统一文件读写接口与能力查询
├── platforms/                  android、ios、harmony、windows、macos、linux
├── examples/                   原生最小示例和仅供开发使用的凭证提供者
├── tests/                      共用行为用例及各端文件访问测试
├── third_party/                依赖版本、来源和许可证
└── CMakeLists.txt              核心构建入口
```

平台层处理文件授权、可重开的文件引用、按偏移读写、持久化目录、线程切换与打包。任务状态、断点规则、重试策略和 S3 调用都留在核心。若传输引擎需要平台适配，通过核心内部接口接入。

### 2.2 每个平台交付什么

以下是目标产物。每个平台按所支持的 CPU 架构分别构建和验证，随包提供版本、最低系统要求、依赖清单、接入说明和能独立运行的示例。

| 平台 | 建议原生产物与调用入口 | 优先验证 |
| --- | --- | --- |
| Android | [AAR](https://developer.android.com/studio/projects/android-library) 内含各 ABI 的 `.so`，Kotlin / Java 通过 JNI 调用 | `content://` 授权、文件起始偏移、能否随机读和重开 |
| iOS | [XCFramework](https://developer.apple.com/documentation/xcode/creating-a-multi-platform-binary-framework-bundle)，Swift / Objective-C 通过 C 头文件或 Objective-C++ 调用 | 真机与模拟器、文件提供者授权、应用重启后重新打开 |
| HarmonyOS | HAR 内含原生 `.so` 和 ArkTS 接口，通过 [NDK / Node-API](https://gitee.com/openharmony/docs/blob/master/en/application-dev/napi/ndk-development-overview.md) 调用 | 交叉编译、TLS 证书、沙盒及选择器 URI。这里的 Node-API 用于 ArkTS 调用原生代码，无需交付 Node.js 包 |
| Windows | [DLL](https://learn.microsoft.com/en-us/cpp/build/exporting-from-a-dll?view=msvc-170)、导入库 `.lib` 和 C 头文件 | 导出符号、调用约定、中文路径、文件占用与大偏移 |
| macOS | XCFramework 或 `.dylib` 配套头文件 | 目标架构、沙盒外文件访问、重启后授权及目录可写性 |
| Linux | [共享库](https://cmake.org/cmake/help/latest/command/add_library.html) `.so` 和 C 头文件 | 发行版运行库、系统证书、目录权限、并发写入和大偏移 |

### 2.3 原生对外接口约定

下表用于对齐接口语义，函数名为示意。六端通过同一份头文件约定 ABI 版本，C++ 对象和异常留在库内。对外使用不透明客户端句柄、固定宽度整数和 UTF-8 字符串，文件长度与偏移使用 64 位整数。

| 操作 | 输入与结果 | 关键约束 |
| --- | --- | --- |
| 创建与关闭客户端 | `scope`、凭证回调、事件回调 → 客户端句柄 | 初始化时打开独立任务库。关闭时提交断点、释放文件资源，关闭完成后停止向宿主回调 |
| 提交上传或下载 | 源文件引用或下载目标、业务资源标识、可选片大小与并发上限 → `taskId` | 任务 ID 跨重启稳定。源文件不支持随机访问时返回能力限制，禁止静默复制整个文件 |
| 查询与控制 | 按 `taskId` 查询、暂停、恢复、取消、重试，或列出当前范围的任务 | 可查询当前状态和待确认结果，宿主无需靠历史事件重建状态 |
| 凭证请求与应答 | SDK 发出 `requestId`、`taskId` 和申请原因，宿主异步返回授权或失败 | 只接受当前范围内仍有效的请求。凭证回调不阻塞传输线程，详见第 4 节 |
| 订阅与确认结果 | 回调携带任务 ID、状态、字节进度、错误或结果。业务处理成功后宿主确认 | 头文件声明回调线程、参数有效期与释放方。宿主自行切换 UI 线程。事件不传文件字节 |

**OA 团队后续工作**　原生示例验收后，再在 OA 仓库的 `packages/file-transfer/` 创建 `@itc/file-transfer`。Android、iOS 和 HarmonyOS 分别引用已发布的 AAR、XCFramework 和 HAR。RN 层映射方法、凭证回调与进度事件，处理订阅解绑。OA 负责登录态和业务建档。桌面团队可直接使用 C ABI，按所用语言自行封装。

### 2.4 一次传输由谁负责

```text
宿主应用
  ├── 凭证服务 ── 获取或刷新 STS
  └── 业务页面 ── 提交任务、查询进度、接收结果
          ↕
独立文件传输 SDK
  ├── 任务管理 ── 暂停、恢复、重试、取消
  ├── SQLite  ── file-transfer.db（任务、分片、断点、待确认结果）
  ├── 文件访问 ── 源 URI、分段读写、临时文件
  └── S3 客户端 ─ 签名、分片调度、传输校验
          ↕ 标准 S3 API
        RustFS
```

| 问题 | 谁负责 | 具体约定 |
| --- | --- | --- |
| 谁向业务服务器请求 STS？ | 宿主 | 使用自己的登录态和 HTTP 库。SDK 只调用凭证提供者，获取首次授权或续签结果 |
| 谁向 RustFS 发请求？ | SDK | 在内部签名和发送请求，处理响应头、XML、字节流、错误和重试。宿主无需提供通用 HTTP 客户端 |
| 谁管理数据库和断点？ | SDK | 原生层独立维护 SQLite 文件、连接、表结构、迁移、事务与清理。宿主通过任务 API 操作，无需注入数据库或直接读写表 |
| 如何隔离不同账号？ | 双方 | 宿主提供稳定的隔离标识，SDK 限定任务查询、事件、恢复和清理的范围 |
| 谁负责业务文件建档？ | 宿主 | 收到上传成功结果后自行建档、发送消息或更新附件。建档失败时只重试建档 |
| 谁负责源文件访问权？ | 双方 | 宿主交付有效 URI 和必要授权。SDK 负责本次打开、读取、关闭，失效时明确通知宿主重新授权 |

### SDK 内部用到的 8 个 S3 操作

| 场景 | 内部调用 |
| --- | --- |
| 小文件上传 | `PutObject` |
| 大文件上传 | `CreateMultipartUpload` → 多次 `UploadPart` → `CompleteMultipartUpload` |
| 上传恢复或取消 | `ListParts` 核对已传分片，`AbortMultipartUpload` 取消会话 |
| 查询和下载 | `HeadObject` 取得长度与 ETag，`GetObject` 获取整文件或指定字节区间 |

串行和并行共用这组操作。RustFS 是否允许新凭证操作原 `uploadId`，需在实际部署的权限策略下验证。参见 [RustFS S3 兼容说明](https://docs.rustfs.com/en/administration/protocols/s3) 和 [临时凭证说明](https://docs.rustfs.com/en/security-compliance/iam/sts)。

## 3. 各 SDK 已经做到了哪一步

**表中的并发指同一个文件的多个分片并行传输。** 能在进程内暂停任务，也不代表应用重启后能自动恢复。

| 候选 | 已有能力 | 独立项目还要处理什么 | 建议 |
| --- | --- | --- | --- |
| [AWS C · aws-c-s3](https://github.com/awslabs/aws-c-s3) | 自动并行分片上传、并行 Range 下载、异步暂停、上传令牌重建 | 保存恢复状态，处理下载续传、源 URI、内存和六端构建 | **优先验证共用核心** |
| [AWS C++ · TransferManager](https://github.com/aws/aws-sdk-cpp/tree/main/src/aws-cpp-sdk-transfer) | 已有上传和下载并发调度，可使用任务句柄重试 | 进程退出后原句柄消失，仍要设计持久化与任务重建 | 备选，先比较依赖和包体 |
| [AWS C++ · S3TransferManager](https://github.com/aws/aws-sdk-cpp/tree/main/src/aws-cpp-sdk-s3-transfer) | 通过 AWS Common Runtime 执行传输 | 要验证封装层是否暴露必要的暂停、恢复和文件输入能力 | 若选择 C++，与直接使用 C 库对比 |
| [Android · AWS CRT](https://github.com/awslabs/aws-crt-java) | `0.50.4` AAR 已有原生库、S3 客户端和恢复令牌接口 | 仍需保存任务状态，核实 URI、自定义地址与恢复能力 | Android 单端优先备选 |
| [Android · AWS SDK for Kotlin](https://github.com/aws/aws-sdk-kotlin) | `1.10.3` 提供分片、列片、合并和 Range 等请求 | 本次检查的 S3 服务客户端需要上层组织并发和跨重启恢复 | 适合精确控制每片请求 |
| [iOS · AWS SDK for Swift](https://github.com/awslabs/aws-sdk-swift) | Swift Package 提供 S3 操作及异步接口 | 需要组合分片调度、恢复和授权文件访问 | iOS 单端备选 |
| [HarmonyOS · 社区 AWS SDK](https://gitcode.com/CPF-ApplicationTPC/aws-sdk-js-v3) | `client-s3` 有 8 项操作，`lib-storage` 有并发分片上传 | 需补充跨重启恢复和并行分段下载，核实片大小及内存 | 鸿蒙单端备选 |
| [旧 Android](https://github.com/aws-amplify/aws-sdk-android) 与 [旧 iOS](https://github.com/aws-amplify/aws-sdk-ios) 的 TransferUtility | Android 保存任务和分片，iOS 结合数据库与系统后台会话恢复 | 两个旧版移动 SDK 已结束支持，具体恢复条件依赖平台 | 研究已有实现 |
| [阿里云 OSS C](https://github.com/aliyun/aliyun-oss-c-sdk) 与 [C++ V1](https://github.com/aliyun/aliyun-oss-cpp-sdk) | 有并发、文件分片和断点记录 | 需改造 OSS 签名、请求头、元数据、校验与路径读取，并长期维护 | 只参考断点设计 |
| [libcurl](https://curl.se/libcurl/c/CURLOPT_AWS_SIGV4.html) | 支持 HTTP 传输与 AWS SigV4 | 需自行组合 S3 操作、XML、分片、并发、重试与恢复 | 最后备选 |

### 两条可落地的路线

**路线 A · 六端共用 C++ 核心及 AWS C 传输引擎**

在 `aws-c-s3` 外封装任务管理，按平台接入文件访问和生命周期。尽量复用库内分片调度。需要验证其自动调度能否满足严格串行和指定的单文件并发上限，连接数上限不能直接当作分片并发数。

**路线 B · 保留统一 C ABI 与任务核心，按需替换个别平台的传输引擎**

若某端无法接入 AWS C 引擎，可分别评估 Android CRT 或 Kotlin、iOS Swift、HarmonyOS 社区 S3 HAR，桌面端可评估 AWS C++。平台实现通过内部接口完成 S3 操作，复用同一套任务状态、SQLite 和验收用例。若问题出在底层 CRT 依赖，共用该依赖的封装仍需验证。

**选择依据**　先验证 A。若某个平台在构建、内存、源文件访问或恢复上达不到目标，可只替换该平台的内部实现。两条路线都由独立 SDK 处理 S3 网络请求。

## 4. 宿主提供凭证，SDK 自管 SQLite

原生核心负责管理任务、分片和断点。平台层提供应用私有目录与文件访问能力，宿主通过原生 API 操作任务、订阅事件。即使更换底层 S3 库，数据库仍由独立 SDK 维护。以下文件名、目录和表结构为建议，具体实现待验证。

```text
应用初始化
  宿主传入 scope 与 credentialsProvider
  SDK 打开当前范围的 file-transfer.db，按需建表或迁移

应用运行
  提交上传或下载 → 得到 taskId → 订阅进度及状态
  暂停 / 恢复 / 取消 / 重试
  应用重启 → SDK 查询未完成任务 → 重新授权并核对断点 → 继续传输
  结果待确认 → 宿主完成业务处理 → 通知 SDK 清理记录
```

### 正式环境的唯一外部网络接口 · CredentialsProvider

| 项目 | 建议约定 |
| --- | --- |
| 触发时机 | 首次授权、到期前刷新、服务端明确返回 `ExpiredToken`、重启后恢复 |
| SDK 提供 | 隔离范围、`taskId`、上传或下载方向、宿主资源标识、申请原因。首次上传可附文件名、字节数和 MIME |
| 宿主返回 | `endpoint`、`region`、`bucketName`、`objectKey`、`usePathStyle`，以及 `accessKeyId`、`secretAccessKey`、`sessionToken`、`expiration` |
| 续签约束 | 同一任务的并发分片共用一次刷新。新凭证必须允许访问原上传目标。若目标变化或权限撤销，停止续传 |
| 不可用时 | 断网保留进度。业务拒绝授权时通知宿主。普通 403、签名错误不触发无限刷新 |

SDK 内部用临时凭证生成每个 S3 请求的签名。续签成功后，待发请求和需要重试的分片改用新凭证重新签名，已成功的分片继续保留。宿主使用什么登录方式、请求哪个凭证地址都可以自行决定。STS 密钥、会话令牌和完整签名 URL 不进入断点记录或日志。

### SDK 内部存储 · SQLite

建议在应用私有持久化目录下按 `scope` 分目录，每个目录维护一个 `file-transfer.db`。宿主可按环境、租户、账号生成稳定的 `scope`，SDK 将其映射为安全目录名。切换范围时暂停旧任务并完成断点提交，迟到的回调只能关联原任务。清理普通缓存时保留数据库。若临时文件已被清理，恢复时重新下载缺失内容。

| 建议表 | 记录粒度 | 主要内容 |
| --- | --- | --- |
| `transfer_tasks` | 每个任务一行 | `taskId`、方向、状态、版本、资源标识、存储目标、文件大小、源或目标引用、上传会话或下载版本、待确认结果 |
| `transfer_parts` | 每个任务的每个分片一行 | `taskId`、分片编号、起始偏移、实际长度、确认状态、上传返回的 ETag。下载按已确认的字节区间恢复 |

| 记录 | 建议保存的内容 |
| --- | --- |
| 公共 | 任务 ID、方向、状态、宿主资源标识、存储目标、文件大小、分片策略和记录版本 |
| 上传 | 可重开的源文件引用、源文件标识、`uploadId`、实际分片大小、总片数及恢复令牌字段。手动分片时额外保存各片编号和 ETag |
| 下载 | 临时文件引用、目标位置、对象大小、ETag 或版本号、已可靠写入的连续长度，或已完成的区间集合 |
| 结果 | 传输完成但宿主尚未确认时保留结果。宿主重试业务建档时可重新取回，避免再次上传 |

**数据库只保存元数据。** 文件内容直接在原生层读写。UI 进度按需节流，断点持久化独立于 JS 回调。建议由原生写入队列统一提交事务，避免多个并发分片互相覆盖进度。

1. 创建分片上传后，先持久化 `uploadId`，再调度分片。恢复时通过 `ListParts` 核对服务端已收到的分片。
2. 下载先确保对应字节已可靠写入文件，再用事务记录已完成区间与任务进度。崩溃后允许重传未确认的片。
3. 暂停、取消或失败时保存状态，按任务版本过滤过期回调。已暂停的任务等待用户恢复，已取消的任务不再自动执行。
4. 成功后先保存结果再通知宿主。若宿主尚未确认收到结果，重启后可再次查询。业务建档按任务 ID 去重，确认后由 SDK 清理断点。

## 5. 一个 200 MiB 视频如何恢复

以 8 MiB 为示例片大小，共 25 片。示例用于验证行为，实际记录以传输引擎采用的片大小为准。

### 上传到第 12 片后退出，重新进入时 STS 已过期

```text
SDK → SQLite   读出原任务、源文件引用和上传恢复信息
宿主凭证服务   为同一任务重新获取短期凭证
SDK            重开源文件，确认内容与上传目标仍一致
SDK → RustFS   使用原 uploadId 核对已传分片
SDK → RustFS   若前 12 片均有效，补传第 13～25 片并合并
SDK → SQLite   保存已完成、待宿主确认的传输结果
SDK → 宿主     返回对象键、大小和 ETag 等结果
宿主应用       按业务需要完成建档或发送消息
```

如果源 URI 已失效，返回“需要重新授权”，用户重新选择后先核对文件身份。若合并请求已发出但结果丢失，应先核实远端对象或由宿主确认业务结果。写入凭证可能没有读取权限，此时不能假设 SDK 能自行调用 `HeadObject` 确认上传成功。

### 并行下载时第 13 片缺失，第 14 片已经落盘

前 12 片连续可靠写入，共 96 MiB。第 14 片写入后，文件长度可能已经达到 112 MiB。直接从文件尾恢复会跳过第 13 片。

- **只保存连续长度**　从 `bytes=100663296-` 恢复，允许重新下载第 14 片。
- **保存了可靠的区间集合**　可只补第 13 片 `bytes=100663296-109051903`，再下载其他缺失区间。
- **对象发生变化**　每次恢复都核对文件大小和 ETag，区间请求携带 `If-Match`。返回 `412` 时重新获取文件信息。只将匹配区间的 `206` 写入相应偏移，避免将整文件 `200` 拼接到旧片段。

参见 [S3 分片上传与合并](https://docs.aws.amazon.com/AmazonS3/latest/userguide/mpuoverview.html) 和 [GetObject 条件读取与 Range](https://docs.aws.amazon.com/AmazonS3/latest/API/API_GetObject.html)。

## 6. 决定选型前必须验证的风险

| 风险 | 已核对的事实 | 验证方法 |
| --- | --- | --- |
| SQLite 与宿主共存 | OA 已使用 SQLCipher。SDK 独立管理库文件，SQLite 的链接方式仍需验证。参见 [SQLite 对多份库访问同一文件的说明](https://www.sqlite.org/howtocorrupt.html#multiple_copies_of_sqlite_linked_into_the_same_application) | 对比独立示例和 OA 宿主。检查 OA 移动三端的符号解析、两库并行读写和升级后重开，确保各自只打开自己的文件 |
| 移动端内存 | [C 库默认缓冲池](https://github.com/awslabs/aws-c-s3/blob/84231afd1563d3935446f4cf6c40b9245040c430/source/s3_default_buffer_pool.c#L222) 拒绝低于 256 MiB 的内存上限。该值是配置下限，实际驻留内存需要测量 | 对比单任务和多任务的内存峰值、释放情况及低内存设备表现，避免按任务重复创建大缓冲池 |
| 文件长度与访问权 | [C 库上传定义](https://github.com/awslabs/aws-c-s3/blob/84231afd1563d3935446f4cf6c40b9245040c430/include/aws/s3/s3_client.h#L62) 说明未知长度上传不支持暂停恢复 | 移动端测试真实 URI，桌面端测试路径和沙盒授权。检查长度、偏移读取、重启后的访问权。能力不足时明确提示或降级，不静默复制整文件 |
| 非正常退出 | [上传恢复令牌](https://github.com/awslabs/aws-c-s3/blob/84231afd1563d3935446f4cf6c40b9245040c430/include/aws/s3/s3_client.h#L1697) 可由持久化字段重建，但突然退出时可能没有暂停回调 | 首片完成后直接结束进程，确认能否提前取得 `uploadId`。若拿不到，评估由 SDK 内部显式初始化分片并保存会话 |
| 下载恢复 | [C 库下载令牌](https://github.com/awslabs/aws-c-s3/blob/84231afd1563d3935446f4cf6c40b9245040c430/include/aws/s3/s3_client.h#L1790) 仍需要调用方重新构造 Range | 让前后片乱序完成并杀进程，验证不会留下数据空洞，最终按字节校验 |
| 平台构建 | [AWS I/O 构建脚本](https://github.com/awslabs/aws-c-io/blob/a7f60214f6ab6201f882569ece32fbe02446b22f/CMakeLists.txt#L56) 有 Windows、Linux、Android 和 Apple 平台分支，本次核对的版本未见单独的 OHOS 分支 | 逐端验证工具链、网络事件循环、证书和 TLS，再通过原生示例调用同一份 C ABI |
| 鸿蒙兼容 | 现有 HAR 属于社区移植的 JS v3 系列，无法据此判断 C 库可直接运行。社区源码的 `Upload` 使用 `queueSize`，当前构造函数未读取 `options.partSize` | 优先验证 C 库的 TLS、文件读写和传输。备用 HAR 另测片大小、内存、失败保留分片和续签 |
| RustFS 私有化 | 标准 API 可作为协议基础，具体版本、域名、证书和临时凭证策略仍影响结果 | 测试自定义地址、路径式寻址、中文文件名、凭证 A 建任务后用凭证 B 列片、补片和合并 |

## 7. 开发验证与正式验收

### 7.1 公司 STS 暂不可用时，用 MinIO Play 验证 S3 传输

**仅用于小规模功能验证。** [MinIO 官方示例](https://docs.min.io/aistor/developers/sdk/go/) 提供公开的测试凭证。任何上传内容都应视为公开且可能随时丢失。只用随机生成的测试数据，禁止使用真实业务文件、公司凭证、可识别的文件名和账号信息。

```text
开发示例 → Play 测试凭证提供者 → 同一套 SDK → https://play.min.io
正式宿主 → 公司 STS 凭证提供者 → 同一套 SDK → 公司 RustFS
```

| 配置 | 开发示例 | 正式部署 |
| --- | --- | --- |
| 服务地址 | `https://play.min.io`，HTTPS 443，示例区域 `us-east-1`，优先试路径式寻址 | 使用公司授权结果中的 endpoint、region、usePathStyle |
| 凭证 | 示例从本地测试配置读取官方公开 AK/SK，按静态凭证签名，省略会话令牌和过期时间 | 使用完整 STS 临时凭证，缺少令牌或过期时间时报告配置错误 |
| 桶和对象 | 测试夹具准备可写测试桶，每次使用随机前缀和唯一对象键。建桶、清理交给测试夹具 | 使用宿主授权的桶和对象键 |
| 隔离 | 使用单独的测试 `scope`，Play 配置和凭证提供者只放在 `examples/` | 正式包不包含 Play 配置。公司 STS 失败时禁止回退到公共服务 |

**最小验证用例**　准备 13 MiB 合成文件，指定分片大小 5 MiB，并确认实际触发 multipart。应得到 5、5、3 MiB 三片，最后一片允许小于 5 MiB，见 [S3 分片限制](https://docs.aws.amazon.com/AmazonS3/latest/userguide/qfacts.html)。若引擎自动调整阈值，先核对实际请求，单次 PUT 成功不能证明分片成功。

1. **串行与并行上传**　分别设并发上限 1 和 2，用不同对象键记录片号、同时在途请求数和 ETag，确认按片号合并。
2. **暂停与恢复**　串行任务首片确认后暂停，重启示例。使用原 `uploadId` 核对 `ListParts`，确认只补剩余分片。另起一个任务测试取消和远端中止。
3. **乱序下载**　让第 1、3 段先写入，保留第 2 段空洞并重启。按第 5 节恢复，核对 Range、响应偏移和最终文件逐字节一致性。
4. **清理**　只删除本次创建的测试对象，终止本次遗留的未完成上传。共享环境遇到限流、权限不足或对象被清除时，改用自管测试实例复现。

**当前核对范围**　2026-12-30 仅做只读连通性检查。首次连接超时，重试后 [存活探针](https://play.min.io/minio/health/live) 与 [就绪探针](https://play.min.io/minio/health/ready) 均返回 HTTP 200，匿名访问根路径返回 403 `AccessDenied`。尚未验证签名请求、桶写入或上述传输用例。

### 7.2 哪些结果可以作为验收依据

| 验证环境 | 适合验证 | 仍需补测 |
| --- | --- | --- |
| MinIO Play | 单文件整传、分片、Range、暂停、取消和断点记录 | 真实 STS 生命周期、公司权限策略、长期恢复、吞吐和压测 |
| 本地模拟凭证提供者 | 并发请求只刷新一次、过期与拒绝分支、迟到回调隔离 | 模拟结果无法证明服务端接受新凭证 |
| 自管测试存储 | 200 MiB、超过 2 GiB 的大文件，强制结束进程、断网、重传和内存测试 | 若服务并非目标 RustFS 版本，仍需在公司环境复测 |
| 公司 RustFS + STS | 凭证 A 创建会话，凭证 B 续用同一 `uploadId` 列片、补片、合并。验证撤权、目标变化、授权过期与下载续签 | 记录实际服务版本、授权策略和各端结果，作为正式联调依据 |

### 7.3 建议交付顺序

| 顺序 | 负责人及验证内容 | 通过依据 |
| --- | --- | --- |
| 1 | SDK 团队先验证 HarmonyOS 的构建、TLS 和文件读写，同时用桌面原生示例跑通第 7.1 节 | 示例独立运行，记录实际发出的 S3 操作，确认核心不依赖 OA 或 RN |
| 2 | SDK 团队分别交付移动三端与桌面三端，逐端执行同一套用例 | 每端提供产物、头文件或原生接口、版本、目标架构、原生示例和实测结果。未测平台单独列出 |
| 3 | SDK 团队在自管环境验证大文件、断网、进程退出、迁移和账号切换 | 比较文件内容、重传量、峰值内存、临时磁盘占用。已暂停任务不自动恢复，取消后不继续传输，账号数据不串用 |
| 4 | 公司 STS 就绪后，宿主与 SDK 团队联调真实 RustFS | 完成第 7.2 节的续签、拒绝和恢复用例。测试提供者不进入正式包 |
| 5 | OA 团队在原生 SDK 交付后单独验证 RN 桥接及业务建档 | 事件订阅和解绑正常，JS 暂停不影响原生断点落库。两库共存，建档失败可取回结果，不重复上传 |

**选型结论仍待实测。** 接手团队应先对齐最低测试设备、可接受的内存峰值和包体增量。若 AWS C 库的构建或资源占用不满足约束，再按同一套用例比较分平台方案。

## 8. 旧版 Android 和 iOS SDK 源码导读

**建议先跟一遍 Android 的分片上传，再看 iOS 如何恢复任务。** 下表链接固定到本次核对的提交和行号。两端 README 均列出 2026 年 8 月 1 日为支持截止日，见 [Android 维护说明](https://github.com/aws-amplify/aws-sdk-android/blob/48b1f996d0da6c5706c295e8449ccefa6c6a4517/README.md#L10) 和 [iOS 维护说明](https://github.com/aws-amplify/aws-sdk-ios/blob/e631f4a051b54df3ee679826ced54fb8adf999b8/README.md#L4)。旧版只供阅读和设计对照，独立项目无需引入这两个包。

### 8.1 Android · 从任务建档到分片合并

仓库内目录为 `aws-android-sdk-s3/src/main/java/com/amazonaws/mobileconnectors/s3/transferutility/`。先打开 [createMultipartUploadRecords](https://github.com/aws-amplify/aws-sdk-android/blob/48b1f996d0da6c5706c295e8449ccefa6c6a4517/aws-android-sdk-s3/src/main/java/com/amazonaws/mobileconnectors/s3/transferutility/TransferUtility.java#L774)，跟踪同一任务的本地 ID、远端 `uploadId` 和分片号如何关联。

| 阅读顺序与源码 | 旧版实现 | 独立 SDK 可以借鉴的做法 |
| --- | --- | --- |
| 1. [TransferDatabaseHelper.java](https://github.com/aws-amplify/aws-sdk-android/blob/48b1f996d0da6c5706c295e8449ccefa6c6a4517/aws-android-sdk-s3/src/main/java/com/amazonaws/mobileconnectors/s3/transferutility/TransferDatabaseHelper.java#L22)、[TransferTable.java](https://github.com/aws-amplify/aws-sdk-android/blob/48b1f996d0da6c5706c295e8449ccefa6c6a4517/aws-android-sdk-s3/src/main/java/com/amazonaws/mobileconnectors/s3/transferutility/TransferTable.java#L212)、[onUpgrade](https://github.com/aws-amplify/aws-sdk-android/blob/48b1f996d0da6c5706c295e8449ccefa6c6a4517/aws-android-sdk-s3/src/main/java/com/amazonaws/mobileconnectors/s3/transferutility/TransferTable.java#L267) | 通过 SQLiteOpenHelper 创建和升级数据库。用同一张 `awstransfer` 表保存主任务和分片，按 `main_upload_id` 关联 | 采用第 4 节的两张表。通过 `taskId` 关联，约束同一任务内分片号唯一，迁移时保留未完成任务 |
| 2. [TransferUtility.java](https://github.com/aws-amplify/aws-sdk-android/blob/48b1f996d0da6c5706c295e8449ccefa6c6a4517/aws-android-sdk-s3/src/main/java/com/amazonaws/mobileconnectors/s3/transferutility/TransferUtility.java#L774) | 根据文件长度、最小片大小和最大片数计算分片方案。批量写入一条汇总记录和各片偏移、长度，最后一片按剩余字节计算 | 若自行调度，首次建档就冻结分片方案。重启后即使默认片大小变化，也沿用原任务的偏移和长度 |
| 3. [UploadTask.java](https://github.com/aws-amplify/aws-sdk-android/blob/48b1f996d0da6c5706c295e8449ccefa6c6a4517/aws-android-sdk-s3/src/main/java/com/amazonaws/mobileconnectors/s3/transferutility/UploadTask.java#L119)、[getNonCompletedPartRequestsFromDB](https://github.com/aws-amplify/aws-sdk-android/blob/48b1f996d0da6c5706c295e8449ccefa6c6a4517/aws-android-sdk-s3/src/main/java/com/amazonaws/mobileconnectors/s3/transferutility/TransferDBUtil.java#L600) | 新上传先取得并保存 `multipartId`。恢复时读取未完成分片，按原文件路径、偏移、片号和长度重建请求 | 将远端 `uploadId` 与本地 `taskId` 分开保存。恢复前重开源文件、检查身份，并通过 `ListParts` 核对远端进度 |
| 4. [TransferThreadPool.java](https://github.com/aws-amplify/aws-sdk-android/blob/48b1f996d0da6c5706c295e8449ccefa6c6a4517/aws-android-sdk-s3/src/main/java/com/amazonaws/mobileconnectors/s3/transferutility/TransferThreadPool.java#L32)、[UploadPartTask.java](https://github.com/aws-amplify/aws-sdk-android/blob/48b1f996d0da6c5706c295e8449ccefa6c6a4517/aws-android-sdk-s3/src/main/java/com/amazonaws/mobileconnectors/s3/transferutility/UploadPartTask.java#L63) | 主任务与分片使用不同执行队列。分片失败时重置本次进度，按错误类型判断是否退避重试 | 限制单文件与全局并发。统计已确认字节和本轮在途字节，重试同一片时撤销该片上次的临时进度 |
| 5. [queryPartETagsOfUpload](https://github.com/aws-amplify/aws-sdk-android/blob/48b1f996d0da6c5706c295e8449ccefa6c6a4517/aws-android-sdk-s3/src/main/java/com/amazonaws/mobileconnectors/s3/transferutility/TransferDBUtil.java#L571)、[completeMultiPartUpload](https://github.com/aws-amplify/aws-sdk-android/blob/48b1f996d0da6c5706c295e8449ccefa6c6a4517/aws-android-sdk-s3/src/main/java/com/amazonaws/mobileconnectors/s3/transferutility/UploadTask.java#L352) | 读取已保存的片号和 ETag，使用原上传会话完成合并 | 合并前检查片号、完成状态和 ETag 是否齐全。合并结果不确定时保留会话并核实结果 |
| 6. [TransferState.java](https://github.com/aws-amplify/aws-sdk-android/blob/48b1f996d0da6c5706c295e8449ccefa6c6a4517/aws-android-sdk-s3/src/main/java/com/amazonaws/mobileconnectors/s3/transferutility/TransferState.java#L33)、[pause / resume / cancel](https://github.com/aws-amplify/aws-sdk-android/blob/48b1f996d0da6c5706c295e8449ccefa6c6a4517/aws-android-sdk-s3/src/main/java/com/amazonaws/mobileconnectors/s3/transferutility/TransferUtility.java#L836) | 区分请求暂停、已暂停、等待网络、取消等状态 | 收到暂停请求后停止分发新片。任务重建时只恢复允许继续的任务，保留用户主动暂停的状态 |

**两个容易误用的入口**

- [InputStream 上传](https://github.com/aws-amplify/aws-sdk-android/blob/48b1f996d0da6c5706c295e8449ccefa6c6a4517/aws-android-sdk-s3/src/main/java/com/amazonaws/mobileconnectors/s3/transferutility/TransferUtility.java#L627) 调用了 [writeInputStreamToFile](https://github.com/aws-amplify/aws-sdk-android/blob/48b1f996d0da6c5706c295e8449ccefa6c6a4517/aws-android-sdk-s3/src/main/java/com/amazonaws/mobileconnectors/s3/transferutility/TransferUtility.java#L805)，会先把输入流写成完整临时文件。新 SDK 应由平台层打开原 URI，确认能否按偏移读和重新打开。仅支持顺序读取时明确告知能力限制。
- [DownloadTask.java](https://github.com/aws-amplify/aws-sdk-android/blob/48b1f996d0da6c5706c295e8449ccefa6c6a4517/aws-android-sdk-s3/src/main/java/com/amazonaws/mobileconnectors/s3/transferutility/DownloadTask.java#L89) 按本地文件长度设置 Range，适合顺序追加。并行乱序落盘会在文件中间留下空洞，按第 5 节的连续长度或区间集合恢复。

### 8.2 iOS · 恢复任务并补齐并发队列

仓库内目录为 `AWSS3/`。重点看 `AWSS3TransferUtility.m` 中的恢复链路。先区分本地任务、系统会话任务和 S3 分片，再决定哪些工作需要重新发起。

| 阅读顺序与源码 | 旧版实现 | 独立 SDK 可以借鉴的做法 |
| --- | --- | --- |
| 1. [AWSS3TransferUtilityDatabaseHelper.m](https://github.com/aws-amplify/aws-sdk-ios/blob/e631f4a051b54df3ee679826ced54fb8adf999b8/AWSS3/AWSS3TransferUtilityDatabaseHelper.m#L30) | 通过数据库队列管理 SQLite，记录传输 ID、系统会话与任务 ID、片号、状态和 ETag | 用稳定的 SDK 任务 ID 关联记录。系统任务 ID 只在使用对应平台传输实现时保存 |
| 2. [recover](https://github.com/aws-amplify/aws-sdk-ios/blob/e631f4a051b54df3ee679826ced54fb8adf999b8/AWSS3/AWSS3TransferUtility.m#L340) → [hydrateFromDB](https://github.com/aws-amplify/aws-sdk-ios/blob/e631f4a051b54df3ee679826ced54fb8adf999b8/AWSS3/AWSS3TransferUtility.m#L358) → [linkTransfersToNSURLSession](https://github.com/aws-amplify/aws-sdk-ios/blob/e631f4a051b54df3ee679826ced54fb8adf999b8/AWSS3/AWSS3TransferUtility.m#L435) | 先从数据库还原主任务和子任务，再与系统会话中仍存在的任务匹配 | 若采用普通 C/C++ 进程内传输，重启后没有可接管的 URLSession 任务。此时从 SQLite 读取记录，重新取得 STS，再与服务端和本地文件核对 |
| 3. [handleUnlinkedTransfers](https://github.com/aws-amplify/aws-sdk-ios/blob/e631f4a051b54df3ee679826ced54fb8adf999b8/AWSS3/AWSS3TransferUtility.m#L574)、[恢复后补足并发](https://github.com/aws-amplify/aws-sdk-ios/blob/e631f4a051b54df3ee679826ced54fb8adf999b8/AWSS3/AWSS3TransferUtility.m#L642)、[并发配置](https://github.com/aws-amplify/aws-sdk-ios/blob/e631f4a051b54df3ee679826ced54fb8adf999b8/AWSS3/AWSS3TransferUtility.h#L695) | 处理未匹配的传输，跳过已暂停任务，从等待集合中补充运行分片，直至达到 `multiPartConcurrencyLimit` | 恢复前先统计仍有效的在途分片。并发上限设为 1 时逐片执行，调高时按空余名额补片 |
| 4. [分片完成回调](https://github.com/aws-amplify/aws-sdk-ios/blob/e631f4a051b54df3ee679826ced54fb8adf999b8/AWSS3/AWSS3TransferUtility.m#L2184)、[updateTransferRequestInDB](https://github.com/aws-amplify/aws-sdk-ios/blob/e631f4a051b54df3ee679826ced54fb8adf999b8/AWSS3/AWSS3TransferUtilityDatabaseHelper.m#L122) | 分片成功后更新完成集合、进度和数据库，随后补充下一片。状态、ETag 和重试次数可在同一条 SQL 中更新 | 先确认本次回调仍属于当前任务版本，再用事务提交分片结果和任务进度，避免重试、取消和迟到回调互相覆盖 |
| 5. [callFinishMultiPartForUploadTask](https://github.com/aws-amplify/aws-sdk-ios/blob/e631f4a051b54df3ee679826ced54fb8adf999b8/AWSS3/AWSS3TransferUtility.m#L1900)、[callAbortMultiPartForUploadTask](https://github.com/aws-amplify/aws-sdk-ios/blob/e631f4a051b54df3ee679826ced54fb8adf999b8/AWSS3/AWSS3TransferUtility.m#L1931) | 将乱序完成的分片按编号整理后合并，另有中止上传的请求入口 | 仅当全部预期分片核对通过才按片号升序提交。暂停保留会话，明确取消后才发起远端中止 |
| 6. [AWSS3TransferUtilityTasks.m](https://github.com/aws-amplify/aws-sdk-ios/blob/e631f4a051b54df3ee679826ced54fb8adf999b8/AWSS3/AWSS3TransferUtilityTasks.m#L142)、[取消测试](https://github.com/aws-amplify/aws-sdk-ios/blob/e631f4a051b54df3ee679826ced54fb8adf999b8/AWSS3Tests/AWSS3TransferUtilityTests.swift#L1610)、[暂停恢复测试](https://github.com/aws-amplify/aws-sdk-ios/blob/e631f4a051b54df3ee679826ced54fb8adf999b8/AWSS3Tests/AWSS3TransferUtilityTests.swift#L1720) | 主任务协调子任务的暂停、恢复与取消，集成测试覆盖主动中断场景 | 在这些用例之外，再覆盖没有暂停回调的强制退出、凭证过期和源文件授权丢失 |

**磁盘开销**　[createUploadSubTask](https://github.com/aws-amplify/aws-sdk-ios/blob/e631f4a051b54df3ee679826ced54fb8adf999b8/AWSS3/AWSS3TransferUtility.m#L1435) 会按需调用 [createTemporaryFileForPart](https://github.com/aws-amplify/aws-sdk-ios/blob/e631f4a051b54df3ee679826ced54fb8adf999b8/AWSS3/AWSS3TransferUtility.m#L1284) 生成分片临时文件。独立 SDK 优先从原文件按区间读取。若未来需要系统托管后台上传，应单独评估临时磁盘占用与清理时机。

### 8.3 把两端经验组合成一条可验证的恢复流程

以第 12 片上传成功后应用突然退出为例。Android 的 [分片成功处理](https://github.com/aws-amplify/aws-sdk-android/blob/48b1f996d0da6c5706c295e8449ccefa6c6a4517/aws-android-sdk-s3/src/main/java/com/amazonaws/mobileconnectors/s3/transferutility/UploadPartTask.java#L63) 分两步写入完成状态和 ETag，iOS 的 [分片更新语句](https://github.com/aws-amplify/aws-sdk-ios/blob/e631f4a051b54df3ee679826ced54fb8adf999b8/AWSS3/AWSS3TransferUtilityDatabaseHelper.m#L130) 把两者放在同一条 SQL 中。新 SDK 建议在同一个 SQLite 事务中提交这两项和汇总进度。即使如此，远端已接收分片到本地提交事务之间仍有中断窗口。

```text
重启 → 按 scope 读 SQLite → 检查任务状态、源文件身份和权限 → 获取 STS
  └── 使用原 uploadId 分页列出 RustFS 上的分片
      ├── 远端与本地记录一致     → 保留该片
      ├── 远端有片，本地缺记录   → 核实片号、长度和可用校验信息，无法确认则重传该片
      ├── 本地完成，远端缺片     → 该片重新排队
      └── uploadId 已失效       → 先排除合并已成功的情况，再决定是否重建任务
核对完成 → 保存修正结果 → 按并发上限补片 → 按片号合并 → 保存待确认结果
```

**调度只由一层负责。** 若选用 `aws-c-s3` 自动分片，应先验证其 [上传恢复与列片](https://github.com/awslabs/aws-c-s3/blob/84231afd1563d3935446f4cf6c40b9245040c430/source/s3_auto_ranged_put.c#L353) 能力，避免上层重复调度和重复重试。若必须精确控制每一片，才由独立 SDK 显式管理分片请求。两种方式都需要验证进程意外退出前能否保存足够的恢复信息。

## 9. 开源仓库和拉取方式

**第一轮阅读只需三个仓库。** `aws-sdk-android` 看任务与分片如何入库，`aws-sdk-ios` 看恢复和调度，`aws-c-s3` 看传输引擎能够接管哪些工作。表中仓库名可直接打开，HTTPS 地址可复制给 `git clone`。提交号用于复现评估时的源码，实际集成版本仍须单独验证。

### 9.1 核心源码与旧版参考

| 仓库 | Git 拉取地址 | 核对提交 | 优先阅读 |
| --- | --- | --- | --- |
| [aws-sdk-android](https://github.com/aws-amplify/aws-sdk-android) | `https://github.com/aws-amplify/aws-sdk-android.git` | [`48b1f996d0`](https://github.com/aws-amplify/aws-sdk-android/commit/48b1f996d0da6c5706c295e8449ccefa6c6a4517) | 第 8.1 节的 SQLite、任务状态和上传恢复 |
| [aws-sdk-ios](https://github.com/aws-amplify/aws-sdk-ios) | `https://github.com/aws-amplify/aws-sdk-ios.git` | [`e631f4a051`](https://github.com/aws-amplify/aws-sdk-ios/commit/e631f4a051b54df3ee679826ced54fb8adf999b8) | 第 8.2 节的分片队列、恢复和测试 |
| [aws-c-s3](https://github.com/awslabs/aws-c-s3) | `https://github.com/awslabs/aws-c-s3.git` | [`84231afd15`](https://github.com/awslabs/aws-c-s3/commit/84231afd1563d3935446f4cf6c40b9245040c430) | 自动分片、Range、暂停及恢复令牌 |

在空目录下运行以下命令，可获得本文引用的三份源码。旧版仓库仅检出相关模块，便于阅读。命令不安装依赖，也不触发编译。

```sh
git clone --filter=blob:none --sparse https://github.com/aws-amplify/aws-sdk-android.git
git -C aws-sdk-android sparse-checkout set aws-android-sdk-s3
git -C aws-sdk-android checkout --detach 48b1f996d0da6c5706c295e8449ccefa6c6a4517

git clone --filter=blob:none --sparse https://github.com/aws-amplify/aws-sdk-ios.git
git -C aws-sdk-ios sparse-checkout set AWSS3 AWSS3Tests AWSS3UnitTests
git -C aws-sdk-ios checkout --detach e631f4a051b54df3ee679826ced54fb8adf999b8

git clone https://github.com/awslabs/aws-c-s3.git
git -C aws-c-s3 checkout --detach 84231afd1563d3935446f4cf6c40b9245040c430
```

### 9.2 按问题查找其他 AWS 仓库

| 仓库 | Git 拉取地址 | 核对提交 | 何时查阅 |
| --- | --- | --- | --- |
| [aws-sdk-cpp](https://github.com/aws/aws-sdk-cpp) | `https://github.com/aws/aws-sdk-cpp.git` | [`ee84e48dda`](https://github.com/aws/aws-sdk-cpp/commit/ee84e48dda06c1469db16cf39d6bf4e24d38722c) | 比较 TransferManager 与 S3TransferManager 的调度及重试 |
| [aws-crt-cpp](https://github.com/awslabs/aws-crt-cpp) | `https://github.com/awslabs/aws-crt-cpp.git` | [`57d090d27f`](https://github.com/awslabs/aws-crt-cpp/commit/57d090d27f7833707ee33a17c91e5195a6e1e61c) | C++ 对 AWS C 组件的封装与资源生命周期 |
| [aws-crt-java](https://github.com/awslabs/aws-crt-java) | `https://github.com/awslabs/aws-crt-java.git` | [`a18875c221`](https://github.com/awslabs/aws-crt-java/commit/a18875c221137a9f6635f5ce30ac0debd55d680d) | Android JNI、异步暂停回调与恢复令牌 |
| [aws-crt-swift](https://github.com/awslabs/aws-crt-swift) | `https://github.com/awslabs/aws-crt-swift.git` | [`d7c5e9d725`](https://github.com/awslabs/aws-crt-swift/commit/d7c5e9d7251cb293bed7f488115c55365513e632) | Swift 调用 C 运行时、连接与资源管理 |
| [aws-sdk-kotlin](https://github.com/aws/aws-sdk-kotlin) | `https://github.com/aws/aws-sdk-kotlin.git` | [`c3e9bdbc25`](https://github.com/aws/aws-sdk-kotlin/commit/c3e9bdbc252099836651f889c8f08b9fd20f176e) | Android 备选，核对单个 S3 操作和参数 |
| [aws-sdk-swift](https://github.com/awslabs/aws-sdk-swift) | `https://github.com/awslabs/aws-sdk-swift.git` | [`0a9dac1322`](https://github.com/awslabs/aws-sdk-swift/commit/0a9dac13225461c7af28fd7221f2653151235e58) | iOS 备选，核对单个 S3 操作和异步接口 |
| [aws-sdk-js-v3-ohos](https://gitcode.com/CPF-ApplicationTPC/aws-sdk-js-v3) | `https://gitcode.com/CPF-ApplicationTPC/aws-sdk-js-v3.git` | `89a75f0a80`（分支 `bump-0.33.0`） | HarmonyOS 社区移植，查看 lib-storage 分片上传及文件流 |
| [aws-c-auth](https://github.com/awslabs/aws-c-auth) | `https://github.com/awslabs/aws-c-auth.git` | [`24bae874ee`](https://github.com/awslabs/aws-c-auth/commit/24bae874ee6964b56f1ccc9aac6cae220f699907) | STS 凭证提供者、过期刷新与 SigV4 签名 |
| [aws-c-http](https://github.com/awslabs/aws-c-http) | `https://github.com/awslabs/aws-c-http.git` | [`10b6600868`](https://github.com/awslabs/aws-c-http/commit/10b6600868daeeb498dc077dbef09315e0ba5dfa) | HTTP 连接和请求流 |
| [aws-c-io](https://github.com/awslabs/aws-c-io) | `https://github.com/awslabs/aws-c-io.git` | [`a7f60214f6`](https://github.com/awslabs/aws-c-io/commit/a7f60214f6ab6201f882569ece32fbe02446b22f) | 网络事件循环、I/O 与 TLS |
| [aws-c-common](https://github.com/awslabs/aws-c-common) | `https://github.com/awslabs/aws-c-common.git` | [`78d8d9ec62`](https://github.com/awslabs/aws-c-common/commit/78d8d9ec6216d17e1db88aeaf9df3ea29cbf5943) | 基础数据结构、内存分配和错误处理 |

HarmonyOS 仓库在本次资料中的目录名为 `aws-sdk-js-v3-ohos`。拉取对应分支可用 `git clone --branch bump-0.33.0 https://gitcode.com/CPF-ApplicationTPC/aws-sdk-js-v3.git aws-sdk-js-v3-ohos`。各仓库快照与第 3 节列出的 AAR、HAR、Swift Package 发布版本可能不同。这份清单用于阅读源码，尚未验证这些提交可以一起编译。

### 9.3 数据库、存储服务和备选实现

| 仓库 | Git 拉取地址 | 何时查阅 |
| --- | --- | --- |
| [SQLite](https://github.com/sqlite/sqlite) | `https://github.com/sqlite/sqlite.git` | 官方 Git 镜像。核对原生嵌入、事务与数据库文件管理 |
| [RustFS](https://github.com/rustfs/rustfs) | `https://github.com/rustfs/rustfs.git` | 核对 S3 服务端行为，联调时以实际部署版本为准 |
| [阿里云 OSS C](https://github.com/aliyun/aliyun-oss-c-sdk) | `https://github.com/aliyun/aliyun-oss-c-sdk.git` | 对照文件断点记录及分片恢复 |
| [阿里云 OSS C++](https://github.com/aliyun/aliyun-oss-cpp-sdk) | `https://github.com/aliyun/aliyun-oss-cpp-sdk.git` | 对照可恢复上传、下载和文件读取。OSS 签名不能直接用于 RustFS S3 |
| [curl / libcurl](https://github.com/curl/curl) | `https://github.com/curl/curl.git` | 评估自行封装 HTTP 和 SigV4 时查阅 |

### 随交接文档附带的本地资料

- [AWS SDK 文件传输源码索引](./AWS%20SDK%20文件传输源码索引.md) 包含本机源码路径和已检查的发布包。
- [下载清单](../aws/manifest.json) 记录完整提交号、检出范围、制品来源和文件摘要。

只转发本篇 Markdown 也可通过第 8、9 节访问上游源码。如需连同本地资料一起移交，请保留相对目录结构。原项目默认忽略 `vendors/`，常规 Git 拉取不会自动带上这些文件。

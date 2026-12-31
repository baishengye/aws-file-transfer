# 传输接口拆分与桌面 SDK 实施计划

**待启动 · 2026-12-31**

桌面开发继续暂停，待项目负责人明确重启。本文中的接口、目录、平台顺序和构建产物均为设计建议。Electron 最低主版本 **43** 是既定需求。

目标是让 Windows、macOS、Linux 应用分别独立调用原生 SDK，三个原生平台完成开发验证后，再以独立的 Electron 库提供接近 RN 的调用方式。文件读写、调度、重试和断点恢复由同一个 C++ 引擎负责。

## 1. 下次从哪里开始

复工后的第一份合并请求只补现有行为的测试。先证明能从既有断点恢复，再拆分 `Transport`。按[移动端优先计划](delivery-plan.md)核对三端开发验证记录，保留未测项。本文不提前启动原计划的 P1、P2，也不安排 OA 接入。

| 顺序 | 可独立交付的工作 | 进入下一步的条件 |
| --- | --- | --- |
| ① 固定基线 | 记录当前提交、公开接口、旧任务库样本、普通 URL 与签名 URL 的测试结果 | 旧版能够重放暂停、待确认、待清理和上传合并结果不明四种状态 |
| ② 拆分传输接口 | 分离读、写能力，显式表达可续传或仅可顺序读取 | 只读实现无需上传方法。原生三端和 RN 旧入口、断点、回调行为保持兼容 |
| ③ 分离平台文件操作 | 抽出路径校验、随机读写、文件身份、互斥和发布操作，先接回现有 POSIX 实现 | 移动回归通过，通用调度和恢复代码可脱离 POSIX 句柄测试 |
| ④ 交付三个原生 SDK | 建议 Windows → macOS → Linux。先处理差异最大的 Windows，再复用 POSIX 适配 | 每端用独立原生宿主加载发布包，通过第 6 节原生验收。记录系统、架构和缺口 |
| ⑤ 开发 Electron 43+ 桥 | 单独建仓，提供 Node-API 模块、主进程 API、预加载示例和多窗口演示 | Windows、macOS、Linux 打包安装后均通过第 6 节桌面验收 |
| ⑥ 发布与交接 | 固定依赖、验证升级及回退，整理示例、中文 API 文档、许可证和脱敏报告 | 在干净环境只用发布物完成安装、传输、重启恢复和结果确认 |

### 第一份合并请求的测试范围

1. 在 [运行时契约](../tests/multipart_runtime_contract.cpp) 固定上传核实、下载恢复和清理行为。在 [协议测试](../scripts/test-presigned.py) 中增加无查询串的普通 URL 用例，分别模拟完整 200 和可续传 206。
2. 用旧版生成合成任务库，记录状态、预期复用的片号和结果摘要。测试时复制样本，避免复测修改唯一的旧库。
3. 从原生仓库根目录运行 `python3 -B -m unittest discover -s tests`，再按[预签名下载复测步骤](presigned-download.md#复测)验证真实签名。分开记录这两套结果，后续每次拆分都用同一批样本对比。

### 当前可复用的基线

- 记录时为原生 SDK `0.4.0`（`98b823a`，C ABI `1`）和 `react-native-aws-s3-file-transfer@0.5.0`（`02d3f92`）。复工以届时版本为准，保留这两个提交做兼容对照。
- [STS 下载和 URL 下载](presigned-download.md)已共用[下载运行时](../src/runtime/multipart.cpp)和[调度器](../src/runtime/scheduler.h)。`CrtTransport` 使用 S3 临时凭证，`UrlTransport` 直接发送 GET。普通 HTTP(S) 地址和 CDN 直链也可走 `downloadByUrl`，无需检查签名参数。
- 普通无签名 HTTP 已在本机验证完整 200 和分段 206。HarmonyOS 真机已用真实预签名链接验证换签、跨进程续传及离线清理，见[脱敏报告](evidence/core/presigned-harmony-0.4.0.json)。普通 HTTPS 直链、完整 RNOH 宿主和各桌面平台分别验收，不能由上述结果推断通过。
- [原生队列](native-queue.md)已支持进程内文件并发、任务独占和下载目标互斥。SDK 使用私有 SQLite。普通 SQLite 宿主与 SQLCipher 宿主的共存情况需要分别验收。

## 2. 传输能力如何拆分

```mermaid
flowchart TD
    Mobile[Android / iOS / HarmonyOS] --> ABI[公共 C ABI]
    Desktop[Windows / macOS / Linux 原生应用] --> ABI
    Electron[Electron 43+ 主进程] --> Node[Node-API 桥]
    Node --> ABI
    ABI --> Engine[任务调度、恢复、进度和结果确认]
    Engine --> Read[DownloadTransport]
    Engine --> Write[UploadTransport]
    Engine --> Files[文件与目录操作]
    Engine --> Store[独立 SQLite 任务库]
    Read --> S3[CrtTransport]
    Write --> S3
    Read --> URL[UrlTransport]
    Files --> Win[Windows 文件实现]
    Files --> Posix[POSIX 文件实现]
```

原生应用直接使用 C ABI。Electron 由主进程管理原生实例，调用过程见第 5 节。

### 2.1 按操作声明依赖

当前[分片端口](../src/ports/multipart.h)将读写放在同一个 `Transport`。只读的 [UrlTransport](../src/adapters/aws_crt/presigned.h) 因而保留了五个直接返回 `FT_INVALID` 的上传方法。建议先在 C++ 内部拆分，保持[公开 C 接口](../include/file_transfer_multipart.h)的二进制布局、符号、错误码和移动桥的调用方式。

| 建议的内部接口 | 职责 | 谁使用 |
| --- | --- | --- |
| `DownloadTransport` | `metadata()` 获取长度、强 ETag 和本轮读取模式，`read()` 读取指定分段或顺序读取下一段 | S3 下载、URL 下载、上传结果核实 |
| `UploadTransport` | `create / list / send / complete / abort` 管理 S3 上传会话和分片回执 | S3 上传、取消未完成上传 |
| 传输统计 | 保留实际并发峰值和在途字节采样。任务运行时负责合并进度、提交回执 | 上传和下载 |
| 平台文件接口 | 通过有明确所有权的句柄完成身份核对、偏移读写、落盘、互斥及无覆盖发布 | 上传源、下载目标、任务目录 |

1. 将 `head()` 演进为描述业务含义的 `metadata()`。S3 可以发 HEAD，URL 可以发单字节 GET。探测结果同时给出本轮读取模式，避免多个能力标志互相矛盾。适配器保留已打开的响应流。
2. 调整[入口分派](../src/api/file_transfer_multipart.cpp)和 `run / Job` 的依赖。按操作创建读端或写端，保留共享的任务上下文。`CrtTransport` 同时提供两种能力，`UrlTransport` 只提供读取。用只有读取接口的测试替身验证依赖已拆开。
3. 特别保留 `verifyUpload`。上传合并响应丢失时，先由宿主确认对象归属，再用读端核对首尾版本、长度和每段内容。无法核实时保留 `FT_FINALIZING` 和不确定结果，避免重复合并。下载取消只核对本地绑定并删除本任务临时文件，断网时也应可执行。
4. 小对象 `put / getObject` 已有[独立端口](../src/ports/object_request.h)。先保持 8 MiB 限制和零字节语义，单独迁移底层文件操作。保留中文接口注释并复查 API 生成结果。

### 2.2 用实际响应决定是否续传

| 探测或传输结果 | 引擎行为 | 恢复规则 |
| --- | --- | --- |
| S3 元数据有效，或 URL 的 `Range: bytes=0-0` 返回正确 206、总长度和强 ETag | 分段请求带 `If-Match`，写前核对状态码、区间、长度与版本 | 复核目标和临时文件身份，只补缺失段 |
| 探测直接返回完整 200，且 `Content-Length` 有效 | 沿用同一条响应，按接收窗口顺序落盘 | 并发为 1，中断后清除旧回执并从头下载 |
| 206 缺少强 ETag 或只提供弱 ETag | 丢弃探测字节，再请求完整 GET，要求 200 且长度匹配 | 顺序读取，禁止跨版本拼接 |
| 分段中途变为 200、区间错误、截断，或已有版本发生变化 | 失败段不写入有效回执，不发布最终文件。版本不一致返回 `FT_CHANGED` | 不能在已有分段上直接追加整份正文 |
| 明确的签名或令牌过期 | 将 `FT_EXPIRED` 交给授权层。已配置 `renew` 的客户端每轮最多续签一次 | 同一任务继续，普通权限拒绝不续签，不自动从 HTTPS 降级到 HTTP |

**身份和授权分开保存。** 保留现有 STS 目标摘要与 `presigned-get` 资源摘要的构造规则。URL 方式沿用稳定的 `resourceId`，RN 省略时使用 `taskId`。恢复要匹配目录、`scope`、任务、目的文件名、分段大小、资源和已保存版本。临时凭证、URL、请求头、文件内容都不进入队列记录和日志。重启时由宿主重新提供授权，禁止把已有 STS 断点直接切换为 URL 断点。

**首版范围。** 继续支持显式 HTTP 和 HTTPS。生产环境推荐 HTTPS，证书校验失败时结束请求。URL 下载沿用非空、长度已知、最多 10000 段的限制。顺序模式建议 `maxParts = 0`。需要自定义认证头、跳转、未知长度或 WebDAV 的场景单列后续任务，见第 7 节。

## 3. 原生跨平台边界与分仓

沿用[按交付责任分仓](repository-strategy.md)的原则。下表中的新目录仅在正式启动对应阶段时创建。

| 仓库 | 计划放置的内容 | 依赖方式 |
| --- | --- | --- |
| 现有 `aws-file-transfer` | `include/`、`src/domain/`、`src/runtime/`、`src/ports/`、共享适配器、`platforms/{windows,macos,linux}/` 和各端独立示例 | 同一提交产出三端 C ABI、原生库和校验清单 |
| 现有 `react-native-aws-s3-file-transfer` | Android、iOS、HarmonyOS 桥，保持现有公开 API | 继续锁定移动制品，独立升级和回归 |
| 建议新建 `electron-aws-s3-file-transfer` | `native/` Node-API 桥、`src/main/`、`src/preload/`、共享类型、打包配置、独立示例 | 固定原生版本、架构和 SHA-256。仓库名与 npm 名均为暂定 |
| 业务宿主 | 用户登录、授权服务、文件选择、业务结果保存和界面 | 原生项目直接用对应 SDK，Electron 项目使用桥接库 |

### 先解决四个移植问题

| 现有位置 | 要做的改造 | 完成判据 |
| --- | --- | --- |
| [C 导出宏](../include/file_transfer.h) 与现有 `int fd` 接口 | 补 Windows 导入导出和调用约定。桌面新增 UTF-8 路径或不透明文件句柄入口，明确借用、复制和释放责任。禁止把 Windows `HANDLE` 强转成 `int` | 旧移动调用方按原布局运行。独立 C 和 C++ 客户端可链接，64 位偏移无截断 |
| [任务入口](../src/api/file_transfer_multipart.cpp)、[调度器](../src/runtime/scheduler.h)、[SQLite 路径](../src/adapters/sqlite/task_store.cpp) | 将三处对 `/` 开头目录的判断收敛到平台目录接口。依据实际文件系统规则生成互斥键，保留原始签名路径和用户文件名 | 中文、空格、大小写别名、跨账号同一目标、目录替换均有测试。不得写出授权目录 |
| [运行时文件操作](../src/runtime/multipart.cpp)、[文件指纹](../src/adapters/aws_crt/file_identity.cpp)、[小对象 I/O](../src/api/file_transfer_s3.cpp) | 封装随机读写、文件身份、任务锁、刷盘、同目录临时文件和禁止覆盖的发布操作。保持任务代次与回执提交顺序 | 文件被替换或占用、磁盘满、发布前后进程退出都能恢复或明确失败。不能覆盖已有文件 |
| [网络与证书初始化](../src/adapters/aws_crt/request_client.cpp) | 按平台提供 TLS 信任配置，解除对 POSIX CA 目录的共同假设。沿用锁定的 CRT 依赖并验证静态依赖及导出符号 | HTTPS 正常证书成功，错误主机名和不可信证书失败。显式 HTTP 仍可用 |

**并发边界。** 文件预算在同一进程加载的 SDK 实例内共享。现有跨进程任务锁按任务生效。不同进程、不同任务写同一文件时，还要依靠文件系统保证最终发布不覆盖。如需跨进程统一限流，应另行设计唯一的后台执行进程和接管协议。

## 4. 三个原生平台的实施与交付

首批 CPU 架构为建议值，复工时根据目标用户确认最低系统、架构与工具链。每端先构建库，再用脱离源码树的原生示例消费产物。示例可直接通过 IDE 或标准构建系统编译，自动化测试与手动操作共用公开 API。

| 平台与建议首测架构 | 平台实现重点 | 交付与专项验收 |
| --- | --- | --- |
| Windows x64，后续评估 arm64 | CMake + MSVC，UTF-8 转宽路径。基于 [Win32 文件接口](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-createfilew) 实现按偏移读写、文件身份、共享与锁。处理盘符、保留名、长路径、重解析点和大小写 | DLL、导入库 `.lib`、C 头文件、Visual Studio 可打开的示例。验证中文目录、外部程序占用、并发重名、超过 4 GiB 的文件偏移和进程重启 |
| macOS arm64、x86_64 分别验收 | CMake + Xcode。复用 POSIX I/O，区分 macOS 与 iOS 构建目标。按 [App Sandbox 文件访问](https://developer.apple.com/documentation/security/accessing-files-from-the-macos-app-sandbox) 设计宿主授权、书签重开和释放 | 先交付 `.dylib`、头文件与 Xcode 示例，按需要增加 XCFramework。验证两种架构、授权撤回、重启重选、系统信任链、签名及安装后加载 |
| Linux x64，后续评估 arm64 | CMake + GCC 或 Clang。选定目标发行版、glibc 和 C++ 运行库基线，测试 CA、目录权限和符号链接。核验文件系统对 [RENAME_NOREPLACE](https://man7.org/linux/man-pages/man2/rename.2.html) 的支持 | 带 SONAME 的 `.so`、头文件、CMake 消费示例。验证干净系统加载、只读目录、动态库搜索、文件锁、异常退出。无法保证禁止覆盖时安全失败 |

三端使用同一原生用例表并分别保留结果。原生示例至少能选择上传源、配置下载目标、显示队列与字节进度、暂停、恢复、取消、关闭和重启接管。原生部分不依赖 Node.js、Electron、RN 或宿主的业务数据库。

## 5. Electron 43+ 独立桥接

**建议首版采用一个主进程管理器和一个 Node-API 原生模块。** 所有窗口共用管理器，网络、磁盘和 SQLite 操作在原生工作线程完成。若后续明确需要进程崩溃隔离，再评估将唯一执行实例迁到 [utilityProcess](https://www.electronjs.org/docs/latest/api/utility-process)。不要在两个进程分别创建调度器来管理同一批任务。

```text
窗口 A / 窗口 B
       ↓ 任务 ID、操作、订阅
preload + contextBridge
       ↓ 受限 IPC
Electron 主进程 · 校验来源、管理授权和窗口订阅
       ↓ 异步调用
Node-API 模块 · .node
       ↓ 公共 C ABI
Windows DLL / macOS dylib / Linux so
```

### 5.1 对外接口与事件

| 接口草案 | 约定 |
| --- | --- |
| `configureTransferLimits`、`transferStats` | 沿用原生预算，默认 2 个文件，上传下载合计最多 8 个，单文件最多 4 个并发分段。所有窗口共用 |
| `manager.upload`、`manager.download`、`manager.downloadByUrl` | 主进程提供接近 RN 的调用方式。文件由宿主选定，授权和 `renew` 回调保留在主进程，返回可控任务 |
| `ready`、`result`、`pause`、`resume`、`cancel`、`close` | 区分入队与完成。关闭窗口只移除该窗口订阅。关闭管理器保留可恢复任务，取消则按方向清理 |
| `onStateChange`、`onProgress` | 状态和进度分发给已授权订阅者。字节数用十进制字符串，区分 `transferredBytes` 与 `confirmedBytes`。有变化时约 200 毫秒通知，停滞时约 1 秒补报 |
| `list`、`get`、`pending`、`acknowledge` | 重启先查待办、未完成记录和待确认结果。重新授权后用同一任务接管，暂停项等待继续，成功项由业务幂等保存后确认 |

### 5.2 一次任务的完整路径

1. 窗口提交业务文件 ID。主进程核对发送窗口、来源、账号及权限，确定本地文件和下载目录，再向业务服务申请授权。跨 IPC 只传可序列化的标识、命令、结果和进度。
2. 原生引擎分配名额。真正等待时通知 `queued`，获准后通知 `running`。Node-API 通过[线程安全函数](https://nodejs.org/api/n-api.html#asynchronous-thread-safe-function-calls)将快照送回 JS 线程。用有界队列合并中间进度，保证终态和最终确认值不丢失。
3. 授权明确过期时主进程申请新授权，复用原任务和名额，发出 `retrying → running`。本轮重试仍失败时，返回脱敏错误码并保留合法断点。
4. 页面刷新或另开窗口后，凭任务 ID 重新订阅并读取快照。退出应用时停止接单、排空在途回调并释放句柄。异常退出靠持久化记录恢复，首版不承诺应用完全退出后继续传输。
5. 文件发布成功后发送 `completed`。主进程保存业务结果后调用 `acknowledge`。若两步之间进程退出，下一次只补做结果确认，避免重复传输。

### 5.3 权限与安装包

- 开启上下文隔离，关闭渲染进程的 Node 集成。按[上下文隔离指南](https://www.electronjs.org/docs/latest/tutorial/context-isolation)和[安全检查表](https://www.electronjs.org/docs/latest/tutorial/security)逐项暴露预加载方法并校验 IPC 发送者。窗口不持有任意文件路径的读写权限、完整签名链接、STS 密钥或通用 IPC 通道。
- 按系统与 CPU 提供预编译模块和匹配的原生库。按[原生模块指南](https://www.electronjs.org/docs/latest/tutorial/using-native-node-modules)在 Electron 43 和发布时选定的较新主版本分别验收加载。将 `.node` 与依赖库放入可由系统加载的[解包目录](https://www.electronjs.org/docs/latest/tutorial/asar-archives)，核对 Windows DLL 定位、macOS 签名和 Linux 动态库搜索路径。
- 提供主进程、预加载脚本和双窗口示例。渲染进程不直接加载原生模块，整文件内容不经 JS 或 IPC 中转。

## 6. 验收清单与回退

复工时先建立基线，再逐端填写结果。下列复选框表示**未来版本的复测任务**。每个环境分别记录通过、失败、阻塞或未测，并附提交号、系统、CPU、工具链、制品摘要和脱敏证据。先跑自动化，集中安排 GUI 验收。

### 原生 SDK 和移动兼容

- [ ] **原有用户可升级。** 以记录时的 ABI 1 头文件编译独立客户端。覆盖旧结构体大小、旧下载断点、待确认结果、已取消待清理任务。保留 Android ARMv7、ARM64、HarmonyOS arm64 和本机 iOS 模拟器回归。
- [ ] **STS 上传下载闭环。** 用可控 RustFS 或 S3 测试桶上传 13 MiB 加 9 字节合成文件，再下载并比较 SHA-256。模拟上传合并响应丢失，先核实内容再确认结果，重复确认不产生第二次业务记录。
- [ ] **真实过期与恢复。** 下载首段 5 MiB 后暂停、退出进程，等旧链接真实过期再恢复。验证只换签一次、复用一段、补齐两段，最终 SHA-256 相同。另测普通 403、版本变化以及取消后断开存储服务仍能清理。
- [ ] **普通 URL 与 CDN。** 测无查询串的 HTTP、HTTPS，覆盖 200、强 ETag 的 206、弱 ETag、错误区间和截断。顺序回退的文件重新从零开始，已有最终文件不被覆盖。
- [ ] **资源与故障。** 9 个任务竞争 8 个文件名额，验证双向上限、暂停让出名额、排队撤回、重试期间进度和关闭后无回调。用 200 MiB 实体文件记录内存峰值与重传量，另测超过 4 GiB 偏移，区分稀疏文件测试和完整大文件传输。
- [ ] **本地一致性。** 双进程争用同一任务、不同任务写同一目标、路径别名、磁盘满、文件被替换、发布前后强停均有用例。分别验证普通 SQLite 宿主和 SQLCipher 宿主与 SDK 私有库共存，账号之间互不串用。

### Electron 与发布

- [ ] **独立消费。** 每个承诺支持的系统及架构，在 Electron 43 和选定较新版本下分别验证开发模式及打包安装。干净环境可加载桥、执行上传和两类下载、重启恢复，缺失或错误架构能明确报错。
- [ ] **多窗口。** 窗口 A 开始任务，窗口 B 查询、订阅、暂停及恢复。关闭 A 后 B 可继续，重载订阅无重复事件。两个窗口争用一个目标只有一个可成功发布。
- [ ] **权限与退出。** 拒绝未知来源、跨账号任务控制、任意目录写入。验证续签中退出、窗口销毁、主进程崩溃与重新启动。日志和错误里无签名 URL、凭证、路径及文件内容。
- [ ] **发布与回退。** 原生包先发布，Electron 仓锁定其版本及摘要。记录 C ABI、数据库格式、运行库、签名、开源许可证和第三方声明。桥回退前试读升级后的任务库。若旧版无法读取，保留数据并发布兼容修复，禁止删除断点或强制降级。

已有测试入口可从[运行时契约](../tests/multipart_runtime_contract.cpp)、[任务库契约](../tests/store_contract.c)、[传输重试](../tests/multipart_retry_contract.cpp)和[预签名协议测试](../scripts/test-presigned.py)开始。现有预签名测试库依赖 Apple 主机和 iOS 的依赖缓存，桌面阶段需把相同协议用例接到各自的正式原生包。

## 7. 后续扩展如何取舍

| 新需求 | 首选改动 | 需要额外定义的行为 |
| --- | --- | --- |
| 普通文件服务器、CDN 直链 | 继续复用 `UrlTransport` | 按源站响应决定分段与恢复，补实际部署环境用例 |
| Bearer Token 或自定义请求头 | 在 URL 请求构造层注入按任务提供的授权 | 允许的请求头、过期判定、脱敏和重试。保护 `Host`、`Range`、`If-Match` 等协议字段 |
| 受控重定向 | 增加明确启用的跳转策略 | 限制次数、来源和协议，跨站不转发凭证。预签名 URL 默认维持禁止跳转 |
| WebDAV | 只需可直接 GET 的文件时沿用 URL。需要独立元数据查询或其他协议操作时再新增适配器 | 明确支持的操作、版本校验和认证范围。普通 HTTP 上传也需单独定义服务端协议 |
| 零字节 URL、未知长度流 | 单独设计完成条件、进度和恢复规则 | 先评估 `PartPlan`、SQLite 约束、磁盘限额与旧数据兼容，再决定是否增加流式任务类型 |

**复工时先确认三项。** 目标 Windows 版本与 CPU、macOS 最低版本和沙盒要求、Linux 首批发行版与架构。再核对实际业务是否需要自定义请求头或跳转，决定哪些扩展进入首版。

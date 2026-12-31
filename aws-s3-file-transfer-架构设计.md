# aws-s3-file-transfer 实现与架构设计

依据[六端交接文档](./跨平台_S3_文件传输_SDK_选型与独立项目交接.md)整理。本文区分架构建议与[HarmonyOS 真机实测结果](docs/harmony-results.md)。其余平台尚未验证。

## 1. 以可恢复任务为核心

宿主持有 taskId。一次任务可以经历多次运行、多次 STS 续签，必要时经确认后重建上传会话。taskId、uploadId、凭证 requestId 和单次网络请求 ID 各有独立生命周期。任何平台都能通过 taskId 查询最新快照，无需重放事件。

建议先做一个 CMake 工程，内部按静态库划分依赖，最终每端只发布一个 SDK 包。以下箭头表示编译依赖。

```text
平台入口 JNI / ObjC++ / ArkTS / 桌面 C
                   ↓
          ft_api + bootstrap ───────────────┐
                   ↓                       ↓
             ft_runtime              具体适配器
              ↓       ↘             ↙        ↓
          ft_domain    ft_ports ←──┘    CRT / SQLite / OS
               ↑          │
               └──────────┘
```

| 建议路径与构建目标 | 拥有的职责 | 验证方式 |
| --- | --- | --- |
| include/file_transfer.h、src/api/，ft_api | C ABI 参数转换、句柄生命周期、错误映射、组装依赖 | 纯 C 示例编译链接、关闭后无回调 |
| src/domain/，ft_domain | 任务状态转换、分片计划、断点核对、进度计算、重试判定 | 纯 C++ 单测，无网络、数据库和平台头文件 |
| src/ports/，ft_ports | 核心需要的存储、文件、传输、凭证、时钟及事件接口 | 测试替身可完全替换真实实现 |
| src/runtime/，ft_runtime | Client、任务控制队列、上传和下载流程、恢复、并发预算、凭证合并 | 用可控回调顺序模拟断网、过期和迟到响应 |
| src/adapters/sqlite/ | 建库、迁移、事务、任务查询与清理 | 真实临时库重开、迁移失败回滚 |
| src/adapters/aws_crt/ | S3 请求构造、SigV4、流式收发、响应解析、资源释放 | 记录实际请求、故障注入、兼容性测试 |
| platforms/{android,ios,harmony}/ | 文件访问、目录、平台回调和原生包装。iOS 只打包移动端切片 | 重开 URI、沙盒授权、大偏移读写 |
| examples/、tests/、third_party/ | 六端原生示例、通用行为测试和依赖锁定清单 | 示例仅链接发布接口，测试配置不进正式包 |

依赖规则由 CMake 的目标链接关系和私有 include 路径落实。只有组装代码同时知道运行时和具体实现。禁止 AWS 类型、sqlite3 指针、JNI 对象穿过核心接口。独立项目 `@aws/react-native-aws-s3-file-transfer` 负责 RN 桥。宿主负责登录、STS 服务调用、业务建档及 UI。独立 SDK 内不设 bindings/。

## 2. 先确定分片调度权

**首版采用核心显式调度分片和 Range。** HarmonyOS 真机上，适配器使用 `AWS_S3_META_REQUEST_TYPE_DEFAULT` 每次发送一条指定操作，关闭 CRT 级重试。创建上传后，先将 uploadId 和旧片失效操作放在同一 SQLite 事务内提交，再派发首片。重启后按页核对远端片号、大小和 ETag。实测可恢复同一会话、只补缺片，并能从 CRT 请求时间线区分串行与双并发。

对锁定的 [aws-c-s3 自动上传实现](https://github.com/awslabs/aws-c-s3/blob/801646a5ee4a7c10bf521180b8a3d588685b7cbe/source/s3_auto_ranged_put.c#L1748-L1799)做了源码核查。该版本解析并在内部保存 uploadId 后就标记创建完成，后续可以调度分片。未找到让宿主在首片前确认事务提交的公开接口。自动模式尚未在手机做对照传输。后续若引入第二种模式，须持久化执行模式、断点格式版本和实际片大小，恢复时禁止默默换模式。

### 当前实现边界

- [领域层](src/domain/) 负责 64 位分片计划、区间验证、断点核对与任务意图。[分片运行时](src/runtime/multipart.cpp) 在工作线程显式调度，通过[传输端口](src/ports/multipart.h)访问远端，通过 C 接口提交任务进度。当前文件锁、按偏移读写、同步与原子改名依赖 POSIX 文件接口。网络和 SQLite 的实现细节留在适配器内。
- [共享 SQLite 任务库](src/adapters/sqlite/task_store.cpp)保存上传回执、已同步的下载区间和待确认结果，通过 [C ABI](include/file_transfer.h) 与 [HarmonyOS HAR](platforms/harmony/README.md) 供宿主使用。诊断 HAP 使用真实任务数据验证跨进程补片、下载补洞、结果查询和重复确认。
- [小对象 C ABI](include/file_transfer_s3.h) 支持不超过 8 MiB 的单次 PUT 和指定 ETag 的 GET。ArkTS 桥复制 fd 并投递工作线程。[文件与协议校验](src/api/file_transfer_s3.cpp)通过[对象请求接口](src/ports/object_request.h)调用[共享 CRT 适配器](src/adapters/aws_crt/object_request.cpp)。离线测试用可控响应替换网络。这条路径独立于任务库，不会自动建立断点。
- [可恢复传输 C ABI](include/file_transfer_multipart.h) 提供上传、下载、合并结果核实及取消清理。每次调用使用同一份目标与授权快照，任务锁排除跨进程重复执行。两个工作线程可以并发传片，回执由调用线程串行提交。下载先在事务中冻结发布意图，再用同目录原子改名发布，禁止覆盖现有文件。合并结果未知时只接受显式核实。
- [ArkTS 客户端](platforms/harmony/transfer/Index.ets) 按实例限制任务数及预留的并发请求数。一次原生调用会收齐已经派发的请求，明确令牌过期才向宿主请求新授权，最多重试一次。关闭实例时等在途调用结束。静态接口可限制单次片数，不共享客户端配额。已有的 [C++ 凭证合并器](src/runtime/credential_refresh.h)用于并发续签协议验证。
- [进度通知](platforms/harmony/native/s3_napi.cpp) 在事务提交后从调度线程复制快照，经有界队列和 N-API 线程安全函数通知 ArkTS。传输线程不等待界面，缓冲满时可合并中间进度。完成 Promise 之前排空剩余快照。宿主可按任务传入回调，也可通过客户端订阅和解除订阅。计数只包含已确认字节，最终成功另有完成标志。
- [诊断应用](probes/harmony/verify.cpp)保留本地凭证签发、故障注入和独立的底层引擎对照测试。公开 HAR 用例直接调用宿主可见的 ArkTS 接口。诊断包在单独的临时目录组装，默认 HAR 禁止回环 HTTP，独立编译时不引入诊断目标。

此版本 DEFAULT 请求可以在用户回调前缓存完整响应。[构建适配](third_party/aws-crt/limit.cmake)校验上游文件摘要后在构建目录生成副本，插入[接收限制](third_party/aws-crt/response_limit.inc)，在扩容前拒绝超过 16 MiB 的单响应及带 Range 却返回 200 的响应体。真机已验证未分段的 200 MiB 响应触发限制，客户端仍可正常分段读取。回环服务忽略 Range 返回 200 时进度保持为零。多请求、文件缓冲、TLS 及其他内存分配仍需整体预算。更新 CRT 必须复查接收路径。

| 需要回答的问题 | 通过标准 | 未通过时的处理 |
| --- | --- | --- |
| 自动上传能否保证先保存会话再发片？ | 可在首片派发前取得 uploadId、片大小和重建参数并等待事务提交。强杀后可继续原会话 | 改为核心显式 Create、落库、UploadPart |
| 能否限制单文件并发？ | 设 1 时请求不重叠，设 2 时可重叠且最多两个。以实际请求时间线为准 | 核心按空闲名额派发单片 |
| 能否直接读取移动端源文件并重试？ | 支持起始偏移、限定长度、重读及重开，内存符合设备预算 | 验证单片流式输入及平台文件适配。仍不支持则报告能力限制 |
| 自动下载能否只补缺失段？ | 能按版本约束读取，准确报告已可靠写入的区间，恢复后无空洞 | 核心规划显式 Range，按偏移写入 |
| 能否在续签后安全重试？ | 原目标不变，凭证 B 可继续会话 A，已确认片无需重传 | 先区分存储权限与引擎限制。权限问题由宿主和服务端解决 |

建议接口按操作粒度分开，生产首版只实现验证通过且需要的路径。

- 自动模式用 ITransferEngine.start(plan, checkpoint, io, observer)，一次提交整项任务。引擎拥有分片、片级重试和在途请求。核心管任务准入、持久化和恢复决策。若引擎只报告总字节，禁止据此推算已确认片号。
- 显式模式用 IS3Operations，覆盖 PutObject、CreateMultipartUpload、UploadPart、ListParts、CompleteMultipartUpload、AbortMultipartUpload、HeadObject、GetObject。每次调用只执行一次指定操作，适配器必须验证能关闭自动拆片和重复重试。核心负责分页、排序、并发、退避和恢复。若高层 API 不满足，再评估 CRT HTTP 与签名组件。
- 两条路径共享任务状态和文件契约。单个平台无法构建 CRT 时，在组装处选择实现相同契约的适配器。不要让平台重写任务库和状态机。

## 3. 核心契约与执行模型

建议 C ABI 版本化。配置结构带 struct_size 和 abi_version，提供不透明客户端句柄、UTF-8 字符串、固定宽度数值和 64 位偏移。C++ 异常在边界内转换为错误码。下表为接口草案。

| 调用 | 语义 |
| --- | --- |
| ft_open / ft_close | 按 scope 打开和迁移数据库。同一目录建议仅允许一个写入客户端。关闭时禁止新任务、停止派发、等待文件操作和回调退出、提交断点后释放 |
| ft_upload / ft_download | 传入资源 ID、文件引用、传输策略及并发限制。任务落库后返回稳定 ID。同步调用放在宿主工作线程 |
| ft_get / ft_list / ft_snapshot_free | 查询持久状态、阶段、进度、错误和待确认结果。由 SDK 分配的快照由 SDK 释放 |
| ft_pause / ft_resume / ft_cancel / ft_retry | 命令受理与操作完成分开，最终状态以查询或事件为准。重复命令按当前状态幂等处理 |
| ft_provide_credentials / ft_reject_credentials | 对应异步请求 ID。校验客户端、任务、运行代次、请求有效性和原存储目标 |
| ft_reauthorize_file / ft_resolve_outcome | 建议增补。分别处理文件重授权和宿主核实远端未知结果。重新选文件必须核对身份，结果不明时禁止直接标成功 |
| ft_ack_result | 宿主按 taskId 幂等建档后确认，重复确认安全。未确认结果跨重启可查 |

每个 scope 用一个串行控制队列执行短事务和状态转换。网络与文件 I/O 在队列外异步执行。回调只向队列投递结果。宿主事件使用独立串行队列，参数仅在回调期间有效，宿主复制后切到 UI 线程。禁止在回调线程同步等待关闭，可向工作线程提交关闭请求。

核心内部约定如下。

- ITaskStore 提供 create、load、list、commitPart、saveSession、saveResult、ack 等原子操作。commitPart 在一个事务内校验任务代次、幂等更新分片及汇总进度。
- IFileAccess 提供 probe、reopen、readAt、writeAt、sync、publish。能力包括长度、随机访问、重开和可靠提交。持久化可重开的引用，进程内句柄只在本次运行有效。Android 子文件以逻辑偏移加起始偏移读取，并限制读取边界。不能随机访问时明确报错，不自动整文件复制。
- CredentialBroker 以任务为单位合并刷新，凭证附内存版本号。旧版本的 ExpiredToken 不得触发第二次刷新。普通 403 进入授权错误。密钥、令牌及签名 URL 不入库、不进日志。
- Scheduler 同时约束活动任务数、全局在途请求、单任务并发和缓冲区字节数。显式模式按任务轮转补片，流式使用有界缓冲区。自动模式须核实引擎能落实哪些限额。进度事件可节流，断点提交独立执行。

## 4. 状态、数据与崩溃窗口

将用户意图、运行阶段、等待原因分开保存。例如用户要求暂停时，即使网络恢复也不能重新调度。

```text
intent     RUN | PAUSE | CANCEL
phase      QUEUED → PREPARING → TRANSFERRING → FINALIZING → SUCCEEDED
           另外可进入 PAUSING / PAUSED / CANCELING / CANCELED / FAILED / UNCERTAIN
waitReason NONE | NETWORK | CREDENTIALS | FILE_PERMISSION | BACKOFF
result     NONE → PENDING_ACK → ACKED
```

暂停先保存意图并停止补片，等待在途操作收尾或中断，再提交 PAUSED，保留会话。取消先保存意图，停止并排空在途写入，随后中止未完成上传或删除本任务临时文件。断网时保留清理记录，仅重试清理。若已发出合并或 PUT，先核实结果，不能用取消推断对象不存在。客户端关闭不改变用户原有的运行意图。

建议 SQLite 每个 scope 独立目录，scope 由环境、租户、账号稳定派生并映射为安全目录名。先用两张表。

| 表 | 建议字段 |
| --- | --- |
| transfer_tasks | task_id 主键、resource_id、direction、intent、phase、wait_reason、run_epoch、目标定位、文件引用与身份、total_bytes、confirmed_bytes、模式、片大小、upload_id、对象版本、临时文件引用、错误、待确认结果、清理标记 |
| transfer_parts | 主键 (task_id, part_no)，offset、length、状态、ETag、可用校验值、attempt。下载按固定区间编号，末段保存真实长度 |

重启或重新执行前递增 run_epoch。回调携带客户端实例 ID、taskId、run_epoch、片号及 attempt，仅接受当前有效操作。代次过滤只能阻止过期回调改库，无法撤回已发生的文件写入。重用同一临时文件前必须等旧写入结束，或改用新文件。重建上传会话时在同一事务内清空旧片记录和汇总值。确认进度为已确认区间的去重总和，在途字节仅用于显示。

| 中断位置 | 恢复处理 |
| --- | --- |
| 创建上传成功，uploadId 尚未落库 | 此时不应已发片。可能遗留空会话，记录风险并与存储团队约定过期清理 |
| 远端收片，本地事务尚未提交 | 重开并核对源文件，获取同目标 STS，分页 ListParts。验证片号、长度、ETag 或可信校验信息，无法证明一致则重传该片。缺失片重新排队 |
| 合并或单次 PUT 发出后响应遗失 | 先持久化 FINALIZING 再发请求。重启后核实对象归属、版本及可用校验值。仅同键同大小不足以证明成功。无读取权限时进入 UNCERTAIN，由宿主核实 |
| 下载文件已写入，区间未提交 | 允许重传。先验证 206、Content-Range、总长和对象版本，再按偏移写入，完整接收并 sync 后提交区间。可批量同步后统一确认 |
| 下载版本变化或临时文件丢失 | HeadObject 重新核对，Range 使用版本约束或 If-Match。412、意外整文件 200 或区间不匹配时停止拼接。版本改变后废弃旧区间，临时文件丢失时清零 |
| 下载已发布，成功事务未提交 | 发布前记录目标与临时文件身份。优先同目录临时文件，校验完整覆盖、长度及可用校验值后发布。重启核实目标，避免覆盖用户文件。平台无法原子发布时需单测中断恢复 |
| 结果已提交，宿主尚未确认 | SUCCEEDED 和 PENDING_ACK 同事务提交后再发事件。重启仅重新交付结果，建档失败不重新传输 |

单次 PUT 中断后需重新发送整文件，整文件 GET 未保存可靠区间时从头开始。要求续传的任务应在创建计划时选择 multipart 或 Range。上传合并前检查预期片齐全并按片号升序提交。下载不能用临时文件长度代表进度，也不能把 ETag 一律当成文件摘要。

## 5. 开发顺序与验收

以[移动端实施计划](docs/delivery-plan.md)和[真机实测记录](docs/harmony-results.md)为准。先在 HarmonyOS 手机上验证原生调用、URI、SQLite 断点、实际 S3 引擎和强制退出恢复，再推进 Android。两端真机开发验证通过后开发 iOS，验证环境仅限本机模拟器。完成 iOS 后交付独立 RN 桥。PC 原生 SDK 在移动三端验证通过后另行安排。

原生 SDK 源码、示例和行为测试共用一个仓库。宿主按版本消费平台包，仓库边界与拆分条件见[分仓方案](docs/repository-strategy.md)。

# HarmonyOS 手机诊断应用

`com.example.s3transferprobe` 是面向 arm64-v8a 手机的调试 HAP。以下命令均在仓库根目录执行。

| 入口 | 用途 | 数据去向 |
| --- | --- | --- |
| 文件传输首页 | 「选择文件」或「生成示例」后，点击上传、查看分片进度、下载校验 | 主动点击上传后发送至所选服务。默认 MinIO Play，上传内容公开。也可选 USB 本地 |
| 更多诊断 | 验证本地 SQLite 恢复、文件选择器、跨进程重开以及两条 HTTPS 路径 | 此处的「选择测试文件」始终只读本地内容。只有点网络检查按钮才会对公共 MinIO Play 发起匿名健康请求 |
| [真机脚本](../../scripts/test-harmony.py) | 自动重启应用，通过 AWS CRT 验证 SigV4、STS、分片上传和 Range 下载 | 自动生成测试数据，经 USB 发送给本机临时 RustFS。不会读取或上传选择器文件 |

请使用示例或非敏感测试文件。不要接入公司凭证或生产桶，也不要把诊断 HAP 作为正式 SDK 分发。

## 手动传输

参考[手机点击验证](../../README.md#手机点击验证)。首页默认通过 HTTPS 直连 MinIO Play，**文件将公开**。选择可公开的文件后点「开始上传」，看到「上传成功」再点「下载并校验」。两条进度分别显示上传与下载的实时传输量，分片内有进展时约每 200 毫秒更新一次。重试可能引起回退，整片确认后才保存断点。若使用「USB 本地」，需保持 Mac 临时服务窗口和 USB 连接直到校验和清理结束。

[手动传输控制器](entry/src/main/ets/entryability/ManualTransfer.ets) 用 `fileIo.open(uri, READ_ONLY)` 检查文件，上传前重新打开本次 URI 并核对 SHA-256，随后将 fd 借给 HAR 的 `TransferQueue.upload`。原文件不复制进沙盒，文件选择器授权失效需重新选择。该页面不会读取「更多诊断」中保存的旧 URI。

## 首次准备

1. 使用 Apple 芯片 Mac，安装 DevEco Studio、HarmonyOS 6.1.1 SDK、Python 3，确保 `hdc`、`lsof`、支持 `--aws-sigv4` 的 `curl`、`shasum`、`tar` 和 `unzip` 可用。使用 USB 连接一部启用开发者模式及 USB 调试的手机，在手机上授权。确保主机和手机时间同步。
2. 运行以下命令。构建脚本使用 DevEco 自带的 JBR、Node、OHPM、Hvigor、CMake 和 Ninja，下载并校验 SQLite 和 AWS CRT 依赖。首次构建会从模板生成本地 `build-profile.json5`，已有配置会保留。没有签名时只能得到未签名 HAP。

   ```sh
   export DEVECO_CONTENTS="${DEVECO_CONTENTS:-/Applications/DevEco-Studio.app/Contents}"
   export PATH="${DEVECO_SDK_HOME:-$DEVECO_CONTENTS/sdk}/default/openharmony/toolchains:$PATH"
   hdc list targets
   ./scripts/build-harmony-hap.sh
   ```

3. 用 DevEco Studio 打开 `examples/harmony-probe`。进入 **File → Project Structure → Signing Configs**，为本项目生成调试签名，并在 Products 中将 `default` 产品绑定到 `default` 签名配置。不要提交本地签名配置、证书或密码。

## 观看一次完整传输

用浏览器打开[已归档的真机回放](../../docs/harmony-flow.html)，点「播放流程」或直接选右侧事件。回放完全离线。页面上的秒数来自手机事件时间，包含重启应用和演示停留时间，不能用来估算网络吞吐量。

想在手机上实际跑一轮，完成首次准备后执行以下命令。保持手机解锁，脚本会构建、验签、覆盖安装诊断应用，并在每个阶段启动新的应用进程。

```sh
python3 -B scripts/demo-harmony.py
```

1. 用 13 MiB 合成文件和临时授权上传第一片，确认 5 MiB 后暂停。
2. 重启应用，从任务库找回断点，并发上传余下 5 MiB 和 3 MiB，等待远端合并。
3. 分段下载同一对象。首段 5 MiB 落盘后暂停，检查最终文件名尚不可见。
4. 重启后复用首段，下载剩余两段并发布文件。比对完整长度和 SHA-256，确认两条成功结果。
5. 删除本轮测试数据，确认远端 HEAD 返回 404。手机停在结果页，点「自动回放」可从头看，也可以逐步查看。下次正常打开应用时，点「查看上次完整流程」进入最近一次成功演示的回放页。

两个方向都用 `maxParts: 1` 控制首轮在第一片结束，再调用 `TransferStore.pause`。恢复后首个 `onProgress` 已有 5 MiB。演示只记录起点、分片确认和完成，不记录分片内进度。末片确认和最终成功各有一次 13 MiB 的确认通知，最终成功时 `completed` 才为真。详见[回调接入示例](../../platforms/harmony/README.md#上传和下载进度回调)。

命令行记录保存在 `.work/harmony-flows/<轮次>.json`，核对 20 个事件通过后生成同名 HTML。手机只保存演示轮次与已通过的步骤编号，以固定步速回看。演示不读取选择器文件，不覆盖其授权记录。若要复用已有的签名诊断包，可加 `--install`。演示记录单独存放，完整回归仍需执行下方命令。

## 自动回归

完成签名后，根据测试范围选择一条命令。以下命令均会构建、验签、安装和运行测试。日常优先用离线测试和命令行真机回归，待 HarmonyOS 功能齐备后集中做手动 GUI 验收。

```sh
python3 -B scripts/test-harmony.py --build --fixture --small-only
python3 -B scripts/test-harmony.py --build --fixture --multipart-only
python3 -B scripts/test-harmony.py --build --fixture
python3 -B scripts/test-harmony.py --build --fixture --large
python3 -B scripts/test-harmony.py --build --fixture --huge
```

- `--build` 先在临时目录打包[诊断 HAR](../../platforms/harmony/README.md) 到 `.work/harmony-sdk-test/transfer.har`，再由宿主通过 OHPM 引入，要求本次构建产生新的 `entry-default-signed.hap`。脚本检查包名，调用 `hap-sign-tool.jar verify-app` 验签，逐字节核对 HAR 与 HAP 中的原生库，记录两个包的 SHA-256 并通过 `hdc install -r` 更新诊断应用。复测已有签名包及其配套 HAR 时可用 `--install` 替代 `--build`。
- `--fixture` 首次从 [RustFS 1.1.0 官方发布页](https://github.com/rustfs/rustfs/releases/tag/1.1.0) 下载约 206 MiB 的 macOS ARM64 ZIP，按[测试服务脚本](../../scripts/harmony-fixture.py)固定的 SHA-256 校验。缓存位于 `.work/fixture/`，可提前执行 `python3 -B scripts/harmony-fixture.py --prepare`。服务只监听 `127.0.0.1:19640`，使用独立临时目录和本地测试账号。建桶及签名读写自检后，脚本用 `hdc rport` 把手机同端口反向转发到主机。此路径使用回环 HTTP。
- `--small-only` 只执行小对象接口及清理，不得与大文件选项同时使用。专项报告仅在本地记录，不进入全量审核。
- `--multipart-only` 只执行下表中以 `mp` 开头的公开 HAR 验证和清理。该专项不能与小对象专项或大文件选项同用。运行 `mpfault` 时另用 `127.0.0.1:19641` 提供故障响应，只有本轮创建的映射才会被移除。
- `--large` 增加 200 MiB 测试。`--huge` 包含 200 MiB，再加 2049 MiB。后者使用稀疏源文件，所有逻辑字节都要上传和下载。请预留主机及手机存储空间，保持 USB 连接。
- **运行中不要操作诊断应用。** 脚本会在每个阶段前强制结束该应用，并使用同一轮次 ID 重新启动。首片确认时会额外强停一次。无需点击界面按钮。

| 阶段 | 预期行为 |
| --- | --- |
| `roundtrip` | 64 KiB 对象签名 PUT、HEAD、GET、比较与删除，另查匿名拒绝和 64 位偏移 |
| `upload1`、`upload2` | 13 MiB 分成 5、5、3 MiB。首片提交后记录 READY 并强停进程。重启后换取 STS，复用上传会话，分页核对，只并发补第 2、3 片后合并 |
| `download1`、`download2` | 确认第 1、3 段后重启，只补第 2 段并逐字节比较。注入短写后空间不足和同步失败，确认进度不增加。另测临时文件丢失、对象变化返回 412，以及拒绝把整文件 200 当作分段写入 |
| `faults`、`refresh` | 构造远端与 SQLite 记录不一致，核对补片。主动丢弃合并响应后从远端重新核实内容。向两个工作线程注入凭证过期事件，合并为一次实际 STS 刷新，再执行签名 Range 请求 |
| `pause`、`resume` | 暂停意图跨进程保存。显式恢复后重传未记账片，取消后排空请求并中止会话，核对旧代次回执均未写入 SQLite |
| `identity` | 核对已知 SHA-256 测试向量、重新打开、等长替换与不可随机读取的管道。此项只用合成内容 |
| `abort` | 串行发片，取消后确认上传会话不可再列片 |
| `reconnect` | 暂时移除本轮 USB 反向映射，建立连接失败后恢复原映射。重复一次有条件的 Range 请求并核对 5 MiB。手机 Wi-Fi、移动网络与其他映射保持原状 |
| `small` | 通过 HAR 公开 ArkTS 方法上传合成的 64 KiB 文件，错误 ETag 下载拒绝且目标为空，正确 ETag 下载后比较完整 SHA-256。三次请求共 5 次通知，只有 2 次成功通知 |
| `mpup1`、`mpup2` | 调用公开分片上传方法，首片成功后暂停并重启应用。查询未完成任务，显式恢复，换取新凭证补传剩余两片 |
| `mpdown1`、`mpdown2` | 首段落盘后验证最终文件还不可见。重启后恢复并发布，比较完整 SHA-256，核对并确认两条成功记录 |
| `mpcontrol`、`mpverify` | 核对暂停、恢复、取消和重复清理。随后向独立测试键上传，故意拒绝本地成功事务。重启后显式读取远端对象，核实内容并确认成功 |
| `mpfault` | 对照手机和故障服务计数，验证忽略 Range 的 200、普通拒绝、两个并发过期响应触发一次续签、206 中途断开、客户端并发限制及关闭 |
| `store1` 至 `store3` | 检查共享库内的真实上传与下载结果，验证同名任务按账号隔离、重复回执、事务回滚和旧回调拒绝。通过 ArkTS 从 HAR 查询未确认的任务 ID 和详情，重启后连续确认两次，再核对 C 接口和宿主视图 |
| `large`、`huge` | 可选。200 MiB 整体响应先触发 16 MiB 限制，验证客户端仍可继续工作。大文件按 8 MiB 逐片上传，合并后逐段读回并与源数据比较。没有 HTTP 状态且出现连接关闭时，同一个 UploadPart 或带 If-Match 的 Range 请求最多重试两次 |
| `cleanup` | 尝试中止本轮遗留的上传，删除测试对象、核对 404 并清理手机临时文件 |

第十版审核还检查分片进度。回归按起点、整片确认和最终完成计数，首次上传或下载各 2 次，重启恢复后各 4 次。分片内进度不参与计数。自动化合成文件测试会在首片确认前通过 `FTLive` 标记记录测试轮次、阶段、相对毫秒数和在途字节数，可用 `hdc shell hilog -x -T FTLive` 查看。对照已确认的字节数、最终状态和结果 ETag，检查监听器抛错、凭证续签、重复退订和 Promise 完成后无迟到通知。回调示例见[公开 HAR 接入说明](../../platforms/harmony/README.md#上传和下载进度回调)。

首个失败会停止后续业务阶段。进入测试流程后，脚本在退出时尝试执行清理，移除本轮建立的端口转发，停止临时服务并清除本轮服务端数据。已有转发不会被覆盖。断线或进程被强杀时，检查 `cleanup` 结果和 `hdc fport ls`，不要删除其他任务的映射。应用、构建缓存和诊断报告会保留。

## 普通 SQLite 和 SQLCipher 双宿主验收

在仓库根目录运行 `python3 -B scripts/test-harmony-host.py`。只检查本地 arm64 编译和导出可追加 `--native-only`。首次需要网络下载固定摘要的 SQLCipher 和 OpenSSL 源码，准备好 Python 3、Perl、Make 和 DevEco Studio 工具链。无需安装 RN、连接业务数据库或提供业务密钥。SQLCipher 和 OpenSSL 只供测试宿主编译，SDK 打包不执行这一步。

真机模式依次构建、验签并安装两个诊断 HAP。两者复用同一份 HAR，在私有目录使用本轮独立测试文件。`host1` 让宿主写事务与 SDK 两次分片提交交错，检查两个库文件各自独立。`host2` 在新进程核对宿主记录、完整性、SDK 进度和重复确认。SQLCipher 还须拒绝测试用的错误密钥。`hostclean` 清理本轮文件。报告写入 `.work/harmony-host-tests/`，两版都通过且源码与 SDK 摘要一致才计入共存验收。

## 证据审核与排错

终端显示阶段状态和脱敏计数。脚本根据本轮 ID 和阶段名筛选 `S3Verify` 日志，将报告写入 `.work/harmony-tests/<run>.json`。完整回归中，`--build` 或 `--install` 与 `--fixture` 同用且各阶段均通过时，运行器自动调用[审核脚本](../../scripts/harmony-gate.py)，核对签名和安装记录、测试版本、阶段顺序、中断证据、并发重叠、恢复字节数和清理结果。终端会打印 `audit PASS` 或 `audit FAIL`，审核失败时退出码为 1。两种专项报告都不进入完整审核。

也可离线复核报告。将 `RUN_ID` 替换为报告文件名中的 32 位十六进制 ID，按运行范围选用相同的扩展参数。

```sh
python3 -B scripts/harmony-gate.py RUN_ID
python3 -B scripts/harmony-gate.py RUN_ID --large
python3 -B scripts/harmony-gate.py RUN_ID --huge
```

| 现象 | 检查方法 |
| --- | --- |
| 未产生新签名包、验签或安装失败 | 单独运行构建脚本查看 Hvigor 输出。检查签名绑定、调试设备授权和 SDK 路径。不要用未签名包替代 |
| 设备数量错误、端口冲突 | 用 `hdc list targets` 确认只连接一台授权设备，用 `hdc fport ls` 和 `lsof -nP -iTCP:19640` 检查占用 |
| RustFS 未就绪、校验失败 | 检查源码下载、ZIP 摘要、磁盘空间和 curl 的 SigV4 支持。不要关闭校验 |
| 阶段超时或缺少证据 | 先读 JSON 中的阶段、`step` 和错误码。确认 USB 连接、两端时间和剩余空间。默认每阶段 100 秒，大文件阶段至少 300 或 900 秒，可用 `--timeout` 增加上限 |

报告用于核对测试证据的一致性。临时服务使用本地测试权限，凭证过期由程序注入。公司 RustFS 权限、真实过期与撤权、生产 HTTPS、系统终止后的后台行为和完整传输 HAR 仍需分别验收。审核通过不会自动开放其他平台。

## 功能完成后的 GUI 验收

在 DevEco Studio 中运行 entry，或在安装后直接启动应用，点首页「更多诊断」。修改 `probes/harmony/crt/` 后先重新执行仓库根目录的构建脚本。

- 验证**本地断点**时，点「准备 13 MiB」，待第 1、3 段已落盘且第 2 段事务未提交后，使用下方命令重启。点「恢复并校验」，检查是否只补第 2 段并恢复完整数据。重新点「准备」会重建合成文件。
- 验证**文件授权**时，点「选择测试文件」，选一份至少 96 字节的非敏感测试文件。C++ 检查乱序读取，再按 64 KiB 分块计算全文件 SHA-256。私有偏好保存 URI、长度和摘要。重启后点「重开上次文件」。点「重新授权并核验」并选择另一文件时，内容不匹配会保留原记录，选回原文件才更新引用。旧版只保存长度，需要先重新建立校验基准。点「清除保存的引用」清除记录，原文件保持不变。
- 验证 **HTTPS** 时，分别点「系统 HTTPS」和「AWS CRT」。两者均访问 `https://play.min.io/minio/health/live`，不传凭证、文件或 URI。在系统支持时，CRT 使用系统 CA 目录并保留证书校验。需要排查握手时可查看 `S3CrtTest` 的阶段日志。

```sh
hdc shell aa force-stop com.example.s3transferprobe
hdc shell aa start -a EntryAbility -b com.example.s3transferprobe
```

更多信息见[实施计划](../../docs/delivery-plan.md)和[真机记录](../../docs/harmony-results.md)。

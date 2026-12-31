# aws-s3-file-transfer

独立原生 SDK 项目，当前处于 **P0 移动端开发**。HarmonyOS HAR、Android AAR 和 iOS XCFramework 共用 C++ 传输引擎和 SDK 私有任务库。两台真机和本机 iOS 模拟器均已验证分片上传、分段下载、进度和跨进程续传。P1、P2 在全部原生 SDK 完成并接入 RN 后进行。

- [Android Studio SDK 工程](platforms/android/README.md) · [Android 诊断应用](examples/android-probe/README.md)
- [iOS 原生 SDK](platforms/ios/README.md) · [Xcode 模拟器诊断应用](examples/ios-probe/README.md)
- [0.5.0 预签名 PUT 直传与取消](docs/presigned-upload.md)
- [0.4.0 预签名 GET 下载、续签和恢复条件](docs/presigned-download.md)
- [原生多文件调度、任务控制与重启恢复](docs/native-queue.md)
- [本轮三端开发验证记录](docs/mobile-results.md)
- [观看 HarmonyOS 真机完整回放](docs/harmony-flow.html) · 用浏览器打开，逐步查看上传、暂停、重启续传、下载、校验和清理
- [中文 API 参考](docs/api.md)
- [上传和下载进度回调示例](platforms/harmony/README.md#上传和下载进度回调)
- [独立 HAR 预览版和接入示例](platforms/harmony/README.md)
- [共享任务库 C 接口](include/file_transfer.h)、[分片传输 C 接口](include/file_transfer_multipart.h)和[小对象 C 接口](include/file_transfer_s3.h)
- [阶段计划和验收标准](docs/delivery-plan.md)
- [传输接口拆分与桌面 SDK 计划（Windows、macOS、Linux、Electron 43+，待启动）](docs/desktop-plan.md)
- [HarmonyOS 实测记录](docs/harmony-results.md)
- [手机诊断应用、签名和复测步骤](examples/harmony-probe/README.md)
- [Git 仓库和发布策略](docs/repository-strategy.md)
- [共享核心架构](aws-s3-file-transfer-架构设计.md)
- [原始交接文档](跨平台_S3_文件传输_SDK_选型与独立项目交接.md)

## 存储端点

只拿到服务端签发的 PUT 链接时，使用[单次直传](docs/presigned-upload.md)，无需 STS 或分片授权。只拿到服务端签发的 GET 链接时，使用[预签名下载](docs/presigned-download.md)，完整 URL 直接交给 SDK。

使用 S3 临时凭证时，从 0.3.1 起，三端正式 SDK 的分片和整文件接口均按 `endpoint` 显式指定的协议连接，例如 `https://storage.example.com` 或 `http://192.168.1.10:9000`。桶和对象键另传，端点不带路径或末尾斜杠。无需启用诊断构建。

推荐使用 HTTPS。HTTP 以明文传输文件和临时会话令牌。仅在明确接受风险的网络中使用 HTTP。HTTPS 保留证书校验，校验失败时不会降级。续签和续传应保持原始端点不变。

## 手机点击验证

打开 HarmonyOS「S3 文件诊断」或 Android「S3 传输诊断」。安装好应用后，默认可直接用手机联网验证，无需运行电脑脚本。

1. 在「文件传输」页确认目标。默认 **MinIO Play** 使用 HTTPS 直连公共服务，**上传内容视为完全公开**。只用可公开的测试文件。可在选取前切换到「USB 本地」，具体步骤见下方。
2. 点「选择文件」或「生成示例」。此时只做本地检查，所选目标随本轮任务锁定。失败不会自动切换服务。
3. 点「开始上传」，查看在途进度、百分比、速度和剩余时间。13 MiB 示例分三片上传。传输不足 200 毫秒时可能直接到 100%。Play 默认每 256 KiB 确认一段下载，较大文件会自动增大段长以满足最多 10000 段的限制。看到「上传成功」后点「下载并校验」。
4. 等待 SHA-256 核对和清理结果。应用会尝试删除本轮远端对象、Play 随机桶和本地临时文件。若清理失败，请联网后重试清理。中途结束进程、服务异常或网络中断可能留下公开数据。清理成功也不能撤回此前已被别人获取的内容。

选择器返回的 URI 由应用只读打开。SDK 使用文件描述符按偏移读取，不把原文件复制到沙盒。手动页会核对文件 SHA-256，读取大文件时准备阶段可能耗时。仅支持能确定长度且可随机读取的非空完整本地文件。授权留在本次会话，手动页进程退出后需重新选择。私有目录用于任务库、主动生成的示例和下载校验副本。

[MinIO 官方文档](https://docs.min.io/aistor/developers/sdk/javascript/)说明 Play 是共享的公共测试服务。三端的[诊断代码](probes/minio_play.h)只向固定 Play 地址申请临时凭证，使用随机桶名和对象键。原文件名、URI 和手机路径不进入对象键。请勿上传个人或公司资料。正式 AAR、HAR、XCFramework 和 RN 库不包含演示账号。

### 可选的 USB 本地模式

在 Apple 芯片 Mac 上通过 USB 连接已授权调试的设备，每端最多一台。双击仓库根目录的 [启动传输验证.command](启动传输验证.command)，首次使用会下载并校验 RustFS。看到「USB 通道就绪」后在手机上选「USB 本地」，再选文件。此模式通过 USB 反向转发的回环 HTTP 访问 Mac 上的临时 RustFS。

**所有手机完成后**再在终端按回车停止服务。服务关闭会清除本轮临时对象并回收本轮 USB 映射。若中途关闭或重新启动，需清理重置并重新上传。运行自动回归前也需先结束 USB 手动会话。

## 工程边界

本仓独立构建、测试和交付。SDK 在应用私有目录中按 scope 管理自己的任务库，无需接入宿主数据库，也不依赖 OA 工程、React Native 或业务登录。宿主负责提供临时授权和处理业务结果。RN 桥独立放在同级目录 `react-native-aws-s3-file-transfer`，包名为 `@aws/react-native-aws-s3-file-transfer`。它消费原生 SDK，业务接入由宿主项目自行完成。

C 接口以 `include/` 的中文 Doxygen 注释为准。ArkTS 方法与字段使用文档注释。运行 `python3 -B docs/generate-api.py` 更新[中文 API 参考](docs/api.md)，使用 `--check` 核对文档及参数名。请直接修改声明旁的注释。

## 上传与下载进度

分片上传和分段下载中，进度条使用 `transferredBytes`（C 接口为 `transferred_bytes`）。上传统计交给 HTTP 发送层的正文，下载统计已接收的分段正文。并发请求分别计数，重试会撤销失败请求的在途字节。只有 `confirmedBytes` 写入断点，任务完成以 `completed` 为准。

[逐文件状态](docs/native-queue.md#单个文件的状态与进度)由单独的回调提供。任务等待名额时收到 `queued`，已获准时收到 `running`。立即执行的文件跳过 `queued`。

传输线程约每 200 毫秒采样一次，有新数据就回调。分片请求等待期间若字节数不变，约每秒补报原值。起点、分片确认、完成会立即通知。调度、休眠和宿主回调耗时会影响实际间隔。预签名 PUT 也提供在途进度。小对象接口 `put` 和 `getObject` 仍只通知开始与成功。

在本机执行 `python3 -B scripts/test-ios.py --live` 可用模拟器和限速回环服务检查上传、下载的首片内部进度与重启恢复。

## Android 开发

Android SDK 和诊断应用支持 Android 9（API 28）及以上的 `armeabi-v7a`（32 位）和 `arm64-v8a`（64 位）。同一个 AAR 提供两份原生库，Java 接口一致。可查看[双架构真机验证记录](docs/mobile-results.md#android-双架构验证)。

在 Android Studio 中打开 `examples/android-probe` 可同时查看示例和 SDK。独立开发库时打开 `platforms/android`。在仓库根目录执行 `bash scripts/build-android.sh` 构建 AAR，或用 `python3 -B scripts/test-android.py --p0` 在已授权 USB 设备上进行开发验证。

## iOS 开发

用 Xcode 打开 [AWSFileTransfer.xcworkspace](AWSFileTransfer.xcworkspace)，选择 iPhone 模拟器。在 `AWSFTProbe` 方案下按 ⌘R 运行诊断界面。在 `AWSFT` 方案下按 ⌘B 编译 SDK 或按 ⌘U 运行单元测试。两个工程也可独立打开。日常构建无需预先运行脚本，保留 `platforms/ios/Vendor` 下的静态依赖即可。

需要双切片交付包时可选用 `bash scripts/build-ios.sh`，输出 `.work/ios/AWSFT.xcframework`。以下是额外的自动化回归命令，只使用本机现有的 iPhone 17 Pro 模拟器。

```sh
python3 -B scripts/test-ios.py --build
python3 -B scripts/test-ios.py --play
```

第一条在本机检查 13 MiB 跨进程恢复及小对象等场景。第二条向公开站上传 64 KiB 自动生成的数据，再下载、校验与清理。源码归档准备好后，`python3 -B scripts/collect-notices.py` 可生成随包上游声明。

## HarmonyOS 开发与验证

迭代时先用离线测试检查参数、协议、SQLite 迁移与恢复。需要实际 SDK 时单独构建默认 HAR。正式包同时支持 HTTP 和 HTTPS，输出到 `.work/harmony-sdk/transfer.har`。

```sh
python3 -B -m unittest discover -s tests
bash scripts/build-harmony-har.sh
```

首次在 Apple 芯片 Mac 上准备 DevEco Studio、USB 调试和本项目的调试签名，见[手机诊断应用说明](examples/harmony-probe/README.md)。接入一台已授权的 HarmonyOS 手机后，在根目录按需选择命令。

| 真机范围 | 命令 |
| --- | --- |
| 在手机上演示断点续传，生成可离线查看的回放 | `python3 -B scripts/demo-harmony.py` |
| 队列、断点筛选与断流自动恢复 | `python3 -B scripts/test-harmony.py --build --fixture --p0 queue` |
| 宿主申请一次短时后台任务，验证回调和释放 | `python3 -B scripts/test-harmony.py --build --fixture --p0 background` |
| 同一个 HAR 分别与普通 SQLite、SQLCipher 独立宿主共存 | `python3 -B scripts/test-harmony-host.py` |
| 只验证 HAR 小对象上传、条件下载、内容比对及清理 | `python3 -B scripts/test-harmony.py --build --fixture --small-only` |
| 只验证 HAR 分片恢复、任务控制、故障处理和清理 | `python3 -B scripts/test-harmony.py --build --fixture --multipart-only` |
| 基础回归，含签名、进程恢复、连接失败重试及结果确认 | `python3 -B scripts/test-harmony.py --build --fixture` |
| 基础回归加 200 MiB，再加 2049 MiB 时用 `--huge` 替换 `--large` | `python3 -B scripts/test-harmony.py --build --fixture --large` |

S3 运行器构建独立的 `-probe` 诊断 HAR 并验签 HAP。安装前逐字节核对两个包内的 `libftcore.so` 和 `libfts3.so`。每步检查证据，失败后停止后续传输并尝试清理。报告位于 `.work/harmony-tests/`。专项结果不计入完整审核。

自动测试经 USB 连接本机临时 RustFS，只传合成数据，不访问手动选择的文件。脚本会启动或重启诊断应用，依据脱敏日志判定结果，无需抓取界面。所有原生 SDK 完成并接入 RN 后再推进 P1 验收与 P2 发布准备。Mac 只承担交叉编译、离线测试和临时服务。

## 许可证

本项目的原创代码采用 [Apache License 2.0](LICENSE)（`Apache-2.0`）。第三方组件及其修改部分保留各自的许可和版权声明。

分发原生 SDK 时，在准备好依赖源码后运行 `python3 -B scripts/collect-notices.py`，将生成的 `.work/LICENSE` 和 `.work/THIRD-PARTY-NOTICES.txt` 与 SDK 一起提供。iOS 工程随仓附带的依赖声明见 [THIRD-PARTY-NOTICES.txt](platforms/ios/Vendor/THIRD-PARTY-NOTICES.txt)。

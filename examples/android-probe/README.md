# Android 诊断应用

在 Android Studio 打开 `examples/android-probe`，选择 `app`，连接支持 `armeabi-v7a` 或 `arm64-v8a` 的 Android 9（API 28）及以上设备运行。启动页为「文件传输」，右上角「本地自检」可单独验证 JNI 和任务库。自动化使用的 ProbeActivity 保留系统调试权限限制。

## 手动传输

参考[手机点击验证](../../README.md#手机点击验证)。首页默认通过 HTTPS 直连 MinIO Play，**文件将公开**。选择可公开的测试文件或生成 13 MiB 示例，点「开始上传」，上传成功后点「下载并校验」。请等到校验和清理结束。若使用「USB 本地」，先在 Mac 上双击 [启动传输验证.command](../../启动传输验证.command)，并保持连接和服务窗口。

进度条和「已传输」包含在途字节，有变化时约每 200 毫秒刷新一次。「已确认」只在分片回执持久化后推进。重试时实时值可能回退，即使达到 100%，也需等待上传合并或下载保存成功。

系统选择器仅请求本地文档的只读权限。[ManualTransfer](app/src/debug/java/io/awsft/probe/ManualTransfer.java) 通过 `AndroidSource.open` 打开 `content://` 引用，校验时通过 `pread` 分块读取，上传时把同一个源 fd 传给 `TransferQueue`。不要提前关闭源。应用不会为外部文件创建上传副本，无法随机访问的管道、容器内子区间和空文件会被拒绝。点击清理、校验成功或关闭页面后释放描述符。

## 开发和自动回归

工程包含本地 `:app` 与仓库中同一份 [`:transfer` 库](../../platforms/android/README.md)。请保留完整仓库。构建目录与独立 SDK 隔离。普通开发环境使用 Android 默认调试签名，已通过早期命令行脚本生成本项目专用调试签名时会复用它。

| 目录 | 用途 |
| --- | --- |
| [app/src/main](app/src/main) | 任务库自检、图标、主题及备份配置 |
| [app/src/debug](app/src/debug) | 文件传输首页、调试 Activity、权限声明与回环服务 JNI。示例只构建 debug 变体 |
| [app/src/test](app/src/test) 和 [app/src/testDebug](app/src/testDebug) | 本地自检、按钮状态和进度显示的 JVM 测试 |

在本目录运行以下命令检查应用。

```sh
./gradlew :app:assembleDebug
./gradlew :app:testDebugUnitTest :app:lintDebug
```

产物位于 `app/build/outputs/apk/debug/app-debug.apk`。完整传输开发验证在**仓库根目录**执行。本机临时服务需要 Apple 芯片 Mac、Python 3、`lsof` 和支持 `--aws-sigv4` 的 curl，首次使用会下载并校验 RustFS。请安装 Android SDK Platform-Tools 和 Build-Tools 35.0.0。

```sh
python3 -B scripts/test-android.py --p0
```

运行器会构建 AAR 和诊断 APK，核对签名与设备安装包摘要，在唯一一台已授权的 USB 设备上反复重启诊断应用。每次传输均使用 13 MiB 合成文件和本机临时 RustFS 的短期授权，首片 5 MiB 后暂停，重启后复用断点，核对进度、完整 SHA-256 和两条结果确认。P0 另测 64 KiB 小对象、队列撤回、临时授权续签、断流、拒绝访问和文件描述符边界。

自动回执中的 `callbacks` 只统计起点、分片确认和最终成功。传输中如有在途更新，可通过 `adb -d logcat -d -v brief -s FTLive:I` 查看自动化合成文件的阶段、相对毫秒数和两种进度读数。短任务可能仅有确认回调。

去掉 `--p0` 可只跑基础五阶段。加 `--install` 可复用 `.work/android/` 内经脚本核对过的包。每轮使用独立目录，结束时检查测试对象删除和端口映射清理，记录位于 `.work/android/checks/`。不要使用公司凭证或用户文件。

## 分别验证两种架构

默认按设备报告的 ABI 顺序选用首个支持的架构。在同时支持 32 位和 64 位的设备上，可以顺序执行以下两条命令。第一轮构建并安装，第二轮复用同一份 APK，重新按 ARM64 安装。仅支持其中一种架构的设备只运行对应命令，首次构建请去掉 `--install`。

```sh
python3 -B scripts/test-android.py --p0 --abi armeabi-v7a
python3 -B scripts/test-android.py --p0 --install --abi arm64-v8a
```

运行器检查正式 AAR 与诊断 APK 的 ELF 类型和机器架构，并在各阶段核对应用报告的进程位数。报告中的 `process_bits` 应分别为 32 和 64。P0 在稀疏文件上跨 2 GiB、4 GiB 边界写入并核对标记，检测偏移回绕。详见[真机验证记录](../../docs/mobile-results.md#android-双架构验证)。

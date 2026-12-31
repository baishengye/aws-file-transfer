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

最后一条需要已授权的 Android 真机。默认 SDK 仅允许 HTTPS。产物位于 `transfer/build/outputs/aar/transfer-release.aar`。在仓库根目录执行 `bash scripts/build-android.sh` 还会核对 JNI 导出、依赖与测试代码隔离，并将副本放到 `.work/android/sdk/`。

| 模块目录 | 用途 |
| --- | --- |
| `transfer/src/main/java/io/awsft/transfer/` | Java 接口。S3Transfer 在工作线程同步执行，TransferQueue 提供异步队列、速度估算与续签，TransferStore 读写 SDK 私有任务库 |
| `transfer/src/main/cpp/` | CMake 和 JNI。直接编译仓库共享的 `src/` 和 `include/`，通过链接脚本限制导出 |
| `transfer/src/test/` | JVM 队列测试 |
| `transfer/src/androidTest/` | 真机上的 JNI、任务库迁移、账号隔离与描述符测试 |

### 进度与断点

`S3Transfer.Listener` 接收 `Progress`，通过队列时读取 `TransferQueue.Sample.progress`。持续传输中有字节变化时约每 200 毫秒更新一次。起点、分片确认和任务完成另行回调，快速请求可能在第一次定时更新前结束。等待分片期间若字节数没有变化，约每秒补报一次原值。

- 界面按 `transferredBytes / totalBytes` 显示累计进度。该值已经包含确认和在途部分，重试时可能回退。队列按实时读数估算速度和剩余秒数。
- `confirmedBytes` 表示回执已持久化的字节数。只有 `completed` 为真，才能确认上传已合并或下载已发布。请在回调线程快速返回，在主线程更新界面。

重启后用 `recoverable` 查找已入库且可继续的任务。宿主需重新取得凭证、重开源文件并提交。尚未启动的排队项只在内存中。通过 `AndroidSource` 接管已授权的完整只读文件，等 Future 完成再关闭。当前明确拒绝管道及容器子区间，不会自动复制文件。真实提供者的授权与撤权验证留到 P1。

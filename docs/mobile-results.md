# 三端开发验证记录

2026-12-30，P0。以下均使用自动生成的文件。移动端测试程序包含诊断专用授权入口，交付给 RN 的是独立构建的 HTTPS 版。

| 平台与环境 | 实际操作 | 结论 |
| --- | --- | --- |
| HarmonyOS，ADY-AL10 真机 | 诊断页面选择 MinIO Play，生成 13 MiB、上传、下载、校验、清理、复位 | 通过。首次公网流程完成后发现两条进度文字仍为 0%，修复后另用 USB 临时 RustFS 回归，两条进度均显示 100%，上传字节为 13 MiB / 13 MiB |
| Android，CMR-W09 真机，API 28 | 同样的公网手动流程，使用自动点击和文本状态检查 | 通过。下载进度持续变化，最终 100%，13 MiB / 13 MiB，SHA-256 一致，界面确认清理后复位 |
| iOS 26.5，iPhone 17 Pro 模拟器 | RustFS 1.1.0，13 MiB 分片上传下载，各完成首片 5 MiB 后暂停，另起进程继续，另测取消和小对象 | [通过](evidence/ios/local.json)。两个方向各复用 1 片、新传 2 片。验证开始、已确认和最终回调，SHA-256 一致，两个成功结果已确认 |
| 同一 iOS 模拟器 | MinIO Play HTTPS，64 KiB，临时授权、PUT、错误 ETag、条件 GET、比对、清理 | [通过](evidence/ios/play.json)。校验通过后清理，HEAD 确认随机桶已不存在 |

最初 Android 和 HarmonyOS 公网下载按 5 MiB 请求，弱网下发生超时。清理后将诊断页公网下载段长调整为至少 256 KiB，并保证不超过 10000 段。上传分片下限仍为 5 MiB。以上客户端使用随机对象键，未上传用户文件。公共站吞吐量随网络变化，不能用于判断生产性能。

## Android 双架构验证

2026-12-31，在同一台支持两种 ABI 的 CMR-W09（Android 9，API 28）上，用同一份诊断 APK 分别安装并运行。每个阶段均核对实际进程位数。正式 AAR 与诊断 APK 也分别检查了两份 ELF 和 JNI 入口。

| ABI | 实际进程 | P0 六个阶段 | 报告 |
| --- | --- | --- | --- |
| `armeabi-v7a` | 32 位 | 全部通过 | [ARMv7](evidence/android/armeabi-v7a.json) |
| `arm64-v8a` | 64 位 | 全部通过 | [ARM64](evidence/android/arm64-v8a.json) |

- 两轮均通过 USB 访问本机临时 RustFS 1.1.0。上传、下载各在 5 MiB 处暂停，重启后复用 1 片、续传 2 片，最终完成 13 MiB。进度从已确认位置恢复，校验 SHA-256、确认结果并清理。
- 两轮均验证了 64 KiB 小对象、错误 ETag、排队撤回、临时授权续签、访问被拒和断流后的恢复。
- 用稀疏文件在 96、2 GiB + 96、4 GiB + 96 三个字节偏移分别写入不同标记并回读。文件逻辑长度为 4,294,967,393 字节，实际分配小于 4 MiB。该测试覆盖 64 位偏移和长度传递，未全量传输 4 GiB 文件。
- [复现步骤](../examples/android-probe/README.md#分别验证两种架构)。此次使用支持两种架构的真机，未覆盖仅支持 32 位的旧设备及其内存限制。

## 分片内实时进度

2026-12-31，三端原生诊断应用使用 13 MiB 合成文件和本机 RustFS 1.1.0。每条连接双向限速约 1 MiB/s。表中依次列出首个 5 MiB 分片确认前的不同读数个数、相邻采样间隔中位数和最长间隔，时间单位为毫秒。仅统计 `confirmedBytes = 0` 且 `0 < transferredBytes < 5242880` 的样本。报告中的 `callbacks` 只统计起点、分片确认与成功事件，在途样本单列在 `live`。

| 环境 | 上传（个 / ms / ms） | 下载（个 / ms / ms） | 记录 |
| --- | --- | --- | --- |
| iOS 26.5，iPhone 17 Pro 模拟器 | 11 / 405.5 / 610 | 27 / 203 / 206 | [原始记录](evidence/ios/live.json) |
| Android，CMR-W09，armeabi-v7a | 4 / 802 / 802 | 27 / 201 / 202 | [原始记录](evidence/android/live-armeabi-v7a.json) |
| Android，CMR-W09，arm64-v8a | 4 / 801 / 801 | 27 / 201 / 202 | [原始记录](evidence/android/live-arm64-v8a.json) |
| HarmonyOS，ADY-AL10 | 4 / 801 / 802 | 29 / 200.5 / 203 | [原始记录](evidence/harmony/live.json) |

- 三端均在上传、下载首片确认后暂停，重启诊断应用，复用断点完成余下两片，校验文件并清理。首片内时间只反映本轮原生测量。JS 线程调度、系统缓冲和网络状况会改变送达间隔。
- iOS 使用 `python3 -B scripts/test-ios.py --live` 在本机模拟器上复测。Android 和 HarmonyOS 使用临时设备回环中继，避免 USB 隧道预先缓存整片上传数据。Android 复用原诊断 APK，HarmonyOS 使用另含限速中继的临时诊断 HAP，核对其中原生库与诊断 HAR 完全一致，测试后恢复普通 HAP。中继仅供测量，未随 SDK 发布。
- 上传读数表示提交给 HTTP 发送层的正文，等待服务器响应时可能提前到达整片长度。下载读数表示已收到的分段正文。重试时在途字节数可以回退，断点只使用已确认量。判断成功应检查 `completed`。

## 同一账号的多文件并行上传

2026-12-31，在 Mac arm64 上运行移动 SDK 共享 C++ 核心（提交 `933e2c8`），使用真实 AWS CRT、SQLite 和回环 RustFS 1.1.0。每轮从空目录开始，10 个约 6 MiB 的合成文件共享同一 scope、端点和桶，每个文件有独立任务 ID 和对象键。两个工作线程各负责一个文件，每片 5 MiB，单连接限速约 4 MiB/s。中继统计不同对象的 UploadPart 正文同时传输的累计时间。

| 场景 | 同时上传的文件峰值 | 同时发送的 PUT 峰值 | 跨文件传输重叠时间 | 结果 |
| --- | --- | --- | --- | --- |
| 每个文件同时传 1 片 | 2 | 2 | 10.303 秒 | 10 个完成 |
| 第 4 个文件的第 2 片收到一次 403 | 2 | 2 | 9.865 秒 | 其余 9 个文件先完成，重新提交失败任务后复用首片，仅补传第 2 片 |
| 每个文件同时传 2 片 | 2 | 4 | 8.681 秒 | 10 个完成 |

[三轮原生集成记录](evidence/core/mobile-core-batch.json)中，30 个文件均有分片内进度、签名 GET 逐字节校验一致、任务结果确认成功，删除后 HEAD 返回 404。此测试覆盖移动核心在本机的并发行为，不包含 RN 桥或手机内存压力。

离线复测可运行 `python3 -B -m unittest discover -s tests -p test_multipart_runtime.py -k parallel_uploads`。两个独立进程通过首片屏障确保真正重叠，核对两个独立的任务锁、同一任务库中的回执和最终文件内容。离线测试使用文件模拟远端。

## 复现与边界

- [手机界面复现步骤](../README.md#手机点击验证)。HarmonyOS 另见[原生测试记录](harmony-results.md)，Android 可用 `python3 -B scripts/test-android.py --p0` 检查进程恢复等场景。
- iOS 模拟器分别运行 `python3 -B scripts/test-ios.py --build` 和 `python3 -B scripts/test-ios.py --play`。本机测试还核对了授权过期、取消后重复清理以及下载完成前未发布文件。iOS 设备切片只完成 arm64 交叉编译，未运行 iOS 真机。
- 未覆盖三端所有系统选择器、文件提供者和授权撤销组合、真实持续后台传输、公司服务端、全部大文件及双宿主正式验收。P1、P2 继续按[实施计划](delivery-plan.md)安排。

# 预签名 GET 下载

原生 SDK 0.4.0 起，授权服务可以只返回一个完整下载链接。宿主仍负责指定私有目录、目标文件名、任务标识和稳定的业务资源标识。原有临时凭证下载和上传接口保持兼容。

| 平台 | 入口 | 示例 |
| --- | --- | --- |
| Android | `S3Transfer.Target.presigned(url, resourceId)`，交给 `S3Transfer`、`TransferQueue` 或 `ManagedTask` 下载 | [Java](../platforms/android/README.md) |
| iOS | `AWSFTTransfer` 或 `AWSFTManagedTask` 的 `downloadByURL` | [Objective-C](../platforms/ios/README.md) |
| HarmonyOS | `ResumableTransfer`、`TransferClient`、`TransferQueue` 或 `TransferManager` 的 `downloadByUrl` | [ArkTS](../platforms/harmony/README.md) |
| C | `ft_s3_download_url_observed`、`ft_s3_cleanup_url` | [函数与参数](api.md#ft_s3_download_url_observed) |

## 请求与恢复

1. 宿主交给 SDK 已编码的 HTTP 或 HTTPS 链接。URL 最长 32768 字节。客户端保留原始路径、重复查询参数、转义与顺序，直接发 GET。无需额外 HEAD、S3 密钥或二次签名。没有自动跳转，服务端应签发最终地址。建议只接受可信业务服务签发的 HTTPS 地址，明文 HTTP 会泄露临时授权和内容。
2. 用 `Range: bytes=0-0` 确定文件长度和版本。要支持并发和断点恢复，链接必须允许重复使用动态 Range，且允许发送 `If-Match`。服务端须返回 206、准确的 `Content-Range` 和强 ETag。每个分段都校验范围、实际长度、版本和响应完整性。不能把固定 Range 签入通用链接。
3. 如果服务端忽略 Range 并返回完整 200，继续读取同一响应。如果探测返回 206 但没有强 ETag，改发一次不带 Range 的 GET。完整响应需要有效的 `Content-Length`。两种情况均使用有界接收窗口和单连接顺序落盘，进度仍会回调，中断后从头下载。无强 ETag 时回传空字符串。
4. 下载只支持非空、长度已知的文件，分段大小为 256 KiB 至 8 MiB，总计不超过 10000 段。建议片数预算设为 0。单连接模式不接受小于总片数的非零预算。固定签名请求头、一次性链接和拒绝 Range 的服务不保证兼容。
5. 任务库将资源标识和目标名摘要绑定到下载记录。URL 不参与持久化和目标锁。保持同一作用域、任务 ID、目录、文件名、分段大小和 `resourceId`，允许续签更换主机或路径。宿主须确保新链接指向同一资源。已有记录的长度或版本变化会返回 `FT_CHANGED`。请勿记录链接或将其作为标识。
6. C 接口在收到明确的签名或令牌过期响应时返回 `FT_EXPIRED`，普通权限拒绝不触发续签。宿主可取得新链接重试。自动续签能力按各端接口说明使用。手动取消要先持久化取消意图，等待当前执行结束，再调用本地清理接口。清理只核对资源和临时文件身份，不请求服务端。

## 复测

在 Apple 芯片 Mac 上从仓库根目录运行。测试使用 iOS 已校验的 CRT 源码、本机 SQLite、临时目录和合成文件。`--rustfs` 额外启动仅监听本机 19640 端口的隔离存储，首次需要下载校验过的测试服务。省略该选项可单独运行 HTTP 协议测试。

```sh
bash scripts/build-ios.sh
# 如本机未在 PATH 中配置 CMake 和 Ninja，可使用 Android SDK 的工具。
export PATH="$HOME/Library/Android/sdk/cmake/3.22.1/bin:$PATH"
cmake -S tests/presigned -B .work/presigned -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build .work/presigned --parallel 5
python3 -B scripts/test-presigned.py .work/presigned/libpresigned_test.dylib --rustfs
```

测试覆盖原始地址传递、错误状态、凭证更新、断点复用、版本变化、目标保护、离线清理、错误范围、截断、单连接回退与文件内容校验。RustFS 的两组 STS 临时凭证仅供测试服务签发 URL，下载端只接收 URL。

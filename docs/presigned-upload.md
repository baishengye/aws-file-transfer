# 预签名 PUT 直传

原生 SDK 0.5.0 新增单次上传。服务端签发已编码的完整 PUT URL，并提供签名时约定的请求头。客户端只读取已授权的本地文件，不需要 STS、HEAD 或分片授权。POST 表单、创建上传会话和断点恢复不在这条路径内。

| 平台 | 使用入口 |
| --- | --- |
| Android | [S3Transfer.uploadByUrl](../platforms/android/README.md) |
| iOS | [AWSFTTransfer uploadByURL](../platforms/ios/README.md) |
| HarmonyOS | [UrlUpload.uploadByUrl](../platforms/harmony/README.md) |
| C | [ft_s3_upload_url_fd_observed](api.md#ft_s3_upload_url_fd_observed) |

## 请求约定

- 主机和原始路径必须来自可信授权服务。完整 HTTP 或 HTTPS 地址上限 32768 字节。保留重复参数、编码和顺序，不跟随重定向。明文 HTTP 会暴露授权和文件内容，生产建议使用 HTTPS。请勿记录完整 URL、签名请求头及响应正文。
- 直接发送原文件字节，SDK 填写 `Host` 和 `Content-Length`。若服务端签名时使用 `Content-Type`、元数据或校验和，请按签名值提供。C 层按名称、值交替传入，`header_count` 是字符串总数。最多 32 对，名称 1 至 128 字节，值 1 至 8192 字节可打印 ASCII，合计最多 32768 字节。拒绝重复头、身份凭据头、连接控制头及控制字符。
- 源文件长度已知、可按偏移读取。工作线程每轮最多读取 128 KiB，等发送层消费后再复用内存。这些缓冲块属于同一条 PUT 请求。允许空文件，最大文件长度受对象服务单次请求限制。调用期间保持文件及授权有效，函数不会关闭调用者的 fd，也不修改其读取位置。
- 直传共用进程内调度器，固定占用一个上传和一个请求名额。任务按目录、scope 与 task_id 互斥。目标按规范化来源和解码后的路径互斥，忽略查询串。路径式 S3 地址和同一端点下对应的 STS 对象共用目标锁。别名域名、重写路径或跨进程写入需要服务端另行约束。

## 结果与取消

1. 工作线程同步调用可将 `scheduler_ticket` 置零，由 SDK 自动申请名额。需要排队通知或执行中取消时，通过 [ft_scheduler_claim_url_upload](api.md#ft_scheduler_claim_url_upload) 登记不含查询串的地址，调用 `ft_scheduler_enqueue_ex` 和 `ft_scheduler_on_ready`，获准后将票据交给上传函数。
2. `transferred_bytes` 是已交给 HTTP 层的文件字节，约每 200 毫秒采样，等待时约每秒补报。`confirmed_bytes` 在完整发送且收到 200、201 或 204 后才置为文件大小。仅以返回 `FT_OK` 和 `completed == 1` 认定成功。服务端未返回可用 ETag 时该字段为空。分片计数均为零。
3. 等待中用 `ft_scheduler_withdraw` 撤回，已获准用 [ft_scheduler_cancel_url_upload](api.md#ft_scheduler_cancel_url_upload) 请求停止。取消确认返回 `FT_CANCELED`。调用结束后释放手动申请的票据。停止本地发送无法撤销已提交的远端对象。
4. 源文件变化返回 `FT_CHANGED`，明确过期返回 `FT_EXPIRED`。无自动重试、续签、断点、清理或结果确认记录。网络中断、取消或服务端响应丢失时，重新上传前先向业务服务核实结果，避免覆盖已存在对象。需要断点恢复的上传继续走 STS 分片接口。

## 复测

按[移动核心协议测试步骤](presigned-download.md#复测)构建后执行 `scripts/test-presigned.py`。本机回环测试校验一次 PUT、超过 8 MiB 的文件、签名路径和自定义头、进度、取消、空文件、过期与非法请求。加 `--rustfs` 时，先签发带 `Content-Type` 的 PUT，再用两个独立 GET 授权完成下载、续传及逐字节比对。

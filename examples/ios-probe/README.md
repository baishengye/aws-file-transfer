# iOS 文件传输诊断

在 Apple 芯片 Mac 上可直接运行此 UIKit 示例。Xcode 会从源码构建诊断框架，自动链接、嵌入并启动应用。无需先编译正式 SDK、运行脚本或安装第三方包。最低 iOS 15，仅支持 arm64 iPhone 模拟器。

## 手动操作

1. 用 Xcode 打开 [AWSFTProbe.xcodeproj](AWSFTProbe.xcodeproj) 或根目录的 [AWSFileTransfer.xcworkspace](../../AWSFileTransfer.xcworkspace)。在工具栏选择 **AWSFTProbe** 和本机的 iPhone 模拟器，按 **⌘R**。请勿选择内部框架 AWSFTDiagnostics。
2. 默认服务为 [MinIO Play](https://docs.min.io/aistor/developers/sdk/javascript/)，**上传内容将公开**。请只用可公开的测试文件。也可以在选文件前切换至「Mac 本地」。该模式需要另开终端在仓库根目录运行 `python3 -B scripts/harmony-fixture.py`，看到 READY 后保持运行。模拟器通过 `127.0.0.1:19640` 连接，测试结束后按 Ctrl+C 停止服务。
3. 点击「生成示例」在本轮临时目录生成 13 MiB 测试文件，或点「选择文件」从系统文件选择器打开非空本地文件。此时只进行本地检查。选定后锁定服务，清理重置后方可切换。
4. 点击「开始上传」，等待「上传成功」，再点击「下载并校验」。界面按落盘的分片回执显示进度、平均速度与预计剩余时间。最后一个分片确认后还需等待远端合并或文件发布。网络错误可在当前会话重试，合并结果不明时请先核实。
5. 查看 SHA-256 比对和清理结果。若清理未完成，请保持应用打开并重试清理。强制退出、服务异常或网络中断可能留下公开数据。即使清理成功，此前已获取内容的第三方仍可能保留副本。

文件选择器以 `asCopy:NO` 打开，应用使用系统授权的原 URL 进行只读访问。服务商可能为云端文件做本地缓存。应用只在自己的临时目录保存生成的示例、下载副本和任务库。手动页仅在当前会话保留选取结果，不持久化用户授权。外部文件提供者、真机和系统后台限制需另行验证。

## 可选的自动验证

从仓库根目录运行。脚本仅使用本机 iPhone 17 Pro 模拟器和自动生成的数据，自动创建并关闭临时 RustFS。

```sh
python3 -B scripts/test-ios.py --build
```

覆盖 13 MiB 上传与下载、分片后暂停并重启进程、进度回调、复用断点、SHA-256、取消和结果确认。额外执行 `python3 -B scripts/test-ios.py --play` 会向公共服务发送 64 KiB 合成数据，检查条件下载、内容和清理。两项测试均不读取手动页所选文件。自动用例入口见 [SelfTest.m](SelfTest.m)。

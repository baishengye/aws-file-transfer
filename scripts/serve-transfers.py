#!/usr/bin/env python3
"""为手机上的「文件传输」页面提供当前 Mac 的临时 S3 存储。"""
import argparse
from contextlib import ExitStack
from pathlib import Path
import runpy
import select
import signal
import subprocess
import sys
import time


# 复用同一份设备绑定、端口冲突检查和本机 RustFS 生命周期管理。
ANDROID = runpy.run_path(str(Path(__file__).with_name("test-android.py")))
HARMONY = ANDROID["COMMON"]
Device, Phone = HARMONY["Device"], ANDROID["Phone"]
Error, fixture = ANDROID["Error"], ANDROID["fixture"]


def status(message):
    # 终端关闭后仍须撤销映射、停止本轮临时服务。
    try:
        print(message, flush=True)
    except OSError:
        pass


def harmony_usb():
    device = Device()
    # hdc 默认列表也会列出网络连接。仅在 USB 且已授权的原设备上开放回环端口。
    rows = [line.split() for line in HARMONY["hdc"]("list", "targets", "-v").splitlines()]
    if len(rows) != 1 or rows[0][:3] != [device.key, "USB", "Connected"]:
        raise Error("需要一台已授权的 HarmonyOS USB 设备")
    return device


class Stop:
    """启动服务时允许打断下载。映射创建、核对和回收期间推迟退出，避免在中途丢失所有权。"""

    requested = False
    preparing = True

    def __call__(self, *_):
        if not self.requested:
            self.requested = True
            if self.preparing:
                raise KeyboardInterrupt


def wait(seconds, stop):
    # 定时模式允许从没有交互终端的进程启动，不会在标准输入 EOF 时提前退出。
    deadline = None if seconds is None else time.monotonic() + seconds
    while not stop.requested:
        if deadline is None:
            if select.select([sys.stdin], [], [], 0.25)[0]:
                break
        else:
            left = deadline - time.monotonic()
            if left <= 0:
                break
            time.sleep(min(left, 0.25))


def run(seconds, stop):
    devices = []
    for name, connect in (("HarmonyOS", harmony_usb), ("Android", Phone)):
        try:
            device = connect()
            # 在下载或启动 RustFS 前排除冲突，建立通道时 open() 会再次检查。
            if device.mappings():
                status(f"{name} · 19640 端口已占用，保留原映射并跳过此平台。")
                continue
            devices.append((name, device))
        except Error:
            status(f"{name} · 未找到唯一已授权的 USB 设备，跳过此平台。")
    if not devices:
        status("请结束已有的验证会话，用 USB 连接手机并允许调试，每个平台只接一台，再双击启动。")
        return 1

    closed = True

    def release(name, device):
        nonlocal closed
        try:
            device.close()
        except Error:
            closed = False
            status(f"{name} · 无法确认端口回收，请检查 USB 连接和 19640 映射。")

    status("正在准备 Mac 本机临时存储，首次运行会下载并校验 RustFS…")
    with fixture({}), ExitStack() as mappings:
        stop.preparing = False
        ready = False
        for name, device in devices:
            if stop.requested:
                break
            try:
                device.open()
            except Error:
                status(f"{name} · 无法建立 USB 通道，请检查调试授权和 19640 端口占用。已有映射将保留。")
                continue
            # 只登记新建并核对成功的映射。退出时先收回通道，再由 fixture 删除本轮数据。
            mappings.callback(release, name, device)
            ready = True
            status(f"{name} · USB 通道就绪。")
        if not ready and not stop.requested:
            return 1
        if not stop.requested:
            status("请在手机「文件传输」页先切换至「USB 本地」再选文件。默认 MinIO Play 会公开上传内容。")
            status("点击「开始上传」，成功后点击「下载并校验」。")
            status("请仅用非敏感测试文件。保持本窗口和 USB 连接，退出后 Mac 会删除本轮临时数据。")
            status("按回车或 Ctrl+C 停止。" if seconds is None else f"{seconds} 秒后自动停止，也可按 Ctrl+C。")
            wait(seconds, stop)
    status("本机临时服务已关闭，临时数据已清理。")
    return 0 if closed else 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--seconds", type=int, help="非交互模式，通道就绪后运行指定的秒数")
    seconds = parser.parse_args().seconds
    if seconds is not None and seconds < 1:
        parser.error("秒数必须为正整数")
    stop = Stop()
    for sig in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
        signal.signal(sig, stop)
    try:
        return run(seconds, stop)
    except KeyboardInterrupt:
        status("已取消启动。")
        return 130
    except (Error, OSError, subprocess.TimeoutExpired):
        status("无法确认临时服务正常运行或清理，请检查本机 19640 端口、网络和工具环境。")
        return 1


if __name__ == "__main__":
    sys.exit(main())

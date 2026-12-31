#!/usr/bin/env python3
# 为 HarmonyOS 诊断应用启动临时 RustFS 服务，仅绑定本机回环地址，禁止使用真实数据。
"""Ephemeral local RustFS test service for the HarmonyOS HAP. Never use real data."""
import argparse
import hashlib
import os
from pathlib import Path
import platform
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
import zipfile

ROOT = Path(__file__).resolve().parents[1] / ".work" / "fixture"
ADDRESS = "127.0.0.1"
PORT = 19640
ENDPOINT = f"http://{ADDRESS}:{PORT}"
BUCKET = "ft-harmony-test"
# 此处为公开的本地测试凭据，服务使用独立环境，不读取生产凭据。
LOCAL_ID = "ft-local-test"
LOCAL_KEY = "ft-local-test-only-2026"
VERSION = "1.1.0"
# https://github.com/rustfs/rustfs/releases/expanded_assets/1.1.0
URL = f"https://github.com/rustfs/rustfs/releases/download/{VERSION}/rustfs-macos-aarch64-v{VERSION}.zip"
CHECKSUM = "952482d9a68feab924efd9e42ca6c7eecca3235c53f424a1b97a12c63662efb4"


def verify(archive):
    digest = hashlib.sha256()
    with archive.open("rb") as source:
        for block in iter(lambda: source.read(1024 * 1024), b""):
            digest.update(block)
    if digest.hexdigest() != CHECKSUM:
        raise RuntimeError("RustFS archive failed SHA-256 verification")


def prepare(directory):
    if platform.system() != 'Darwin' or platform.machine() != 'arm64':
        raise RuntimeError("This host fixture requires an Apple silicon Mac")
    archive = ROOT / f"rustfs-{VERSION}.zip"
    if not archive.exists():
        # 下载中断时仅续传本轮临时文件，校验通过后才写入共享缓存。
        partial = directory / "download.zip"
        for attempt in range(3):
            result = subprocess.run(["curl", "-q", "-fsSL", "--proto", "=https",
                                     "--speed-limit", "1024", "--speed-time", "20",
                                     "--connect-timeout", "12", "--max-time", "300",
                                     "--continue-at", "-", "-o", str(partial), URL])
            if result.returncode == 0:
                break
            if result.returncode not in (18, 28, 56) or attempt == 2:
                result.check_returncode()
        verify(partial)
        partial.replace(archive)
    else:
        verify(archive)
    executable = directory / "rustfs"
    with zipfile.ZipFile(archive) as files:
        with files.open("rustfs") as source, executable.open("xb") as target:
            shutil.copyfileobj(source, target)
    executable.chmod(0o700)
    return executable


def request(method, suffix="", data=None):
    args = ["curl", "-q", "--noproxy", "*", "--silent", "--show-error", "--fail",
            "--connect-timeout", "2", "--max-time", "45", "--aws-sigv4", "aws:amz:us-east-1:s3",
            "--user", LOCAL_ID + ":" + LOCAL_KEY, "--request", method]
    if data is not None:
        args.extend(["--data-binary", "@-"])
    args.append(f"{ENDPOINT}/{BUCKET}{suffix}")
    return subprocess.run(args, input=data, stdout=subprocess.PIPE, check=True).stdout


def wait_ready(process):
    # 模拟器冷启动和交叉编译会争用主机资源，给首次就绪留出 30 秒。
    for _ in range(200):
        if process.poll() is not None:
            raise RuntimeError("RustFS terminated before startup completed")
        health = subprocess.run(["curl", "-q", "--noproxy", "*", "-s", "--max-time", "2",
                                 f"{ENDPOINT}/health"], stdout=subprocess.DEVNULL)
        if health.returncode == 0:
            return
        time.sleep(0.15)
    raise RuntimeError("RustFS did not become ready")


def serve(directory, binary):
    with socket.socket() as sock:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        sock.bind((ADDRESS, PORT))
    data = directory / "data"
    data.mkdir()
    env = {"HOME": str(directory), "TMPDIR": str(directory), "PATH": "/usr/bin:/bin",
           "RUSTFS_ACCESS_KEY": LOCAL_ID, "RUSTFS_SECRET_KEY": LOCAL_KEY,
           "RUSTFS_REGION": "us-east-1", "RUSTFS_CONSOLE_ENABLE": "false"}
    # RustFS 1.1.0 的 --console-enable 不接受参数。用环境变量禁用控制台，
    # 同时将备用监听地址限制在本机回环接口。
    args = [str(binary), "server", "--address", f"{ADDRESS}:{PORT}",
            "--console-address", "127.0.0.1:0", str(data)]
    with (directory / "server.log").open("wb") as log:
        process = subprocess.Popen(args, cwd=directory, env=env, stdin=subprocess.DEVNULL,
                                   stdout=log, stderr=subprocess.STDOUT)
        try:
            wait_ready(process)
            # 启动后核对实际监听端口，签名读写和删除均通过后才通知运行器。
            listing = subprocess.check_output(["lsof", "-nP", "-a", "-p", str(process.pid),
                                              "-iTCP", "-sTCP:LISTEN", "-Fn"], text=True)
            listeners = {line[1:] for line in listing.splitlines() if line.startswith("n")}
            if listeners != {f"{ADDRESS}:{PORT}"}:
                raise RuntimeError("Expected a single loopback S3 endpoint")
            request("PUT", data=b"")
            message = b"harmony-s3-fixture"
            request("PUT", "/smoke", message)
            if request("GET", "/smoke") != message:
                raise RuntimeError("Signed GET payload mismatch")
            request("DELETE", "/smoke")
            print(f"READY RustFS {VERSION} {ENDPOINT}/{BUCKET} SigV4 PUT/GET/DELETE OK", flush=True)
            if process.wait() != 0:
                raise RuntimeError("RustFS terminated unexpectedly")
        finally:
            # 只终止本次启动的服务，等待其退出后再由外层临时目录清理数据和日志。
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=8)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()


def stop(*_):
    raise KeyboardInterrupt


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prepare", action="store_true", help="only fetch and verify the pinned binary")
    args = parser.parse_args()
    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGHUP, stop)
    os.umask(0o077)
    ROOT.mkdir(parents=True, exist_ok=True)
    # 保留校验过的压缩包。--prepare 按需下载、校验并解包，不启动服务。
    with tempfile.TemporaryDirectory(prefix="run-", dir=ROOT) as tmp:
        binary = prepare(Path(tmp))
        if not args.prepare:
            serve(Path(tmp), binary)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        pass
    except subprocess.CalledProcessError as exc:
        sys.exit(f"Fixture failed: {exc.cmd[0]} status {exc.returncode}")
    except (OSError, RuntimeError) as exc:
        sys.exit(f"Fixture failed: {exc}")

#!/usr/bin/env python3
"""在独立的 HarmonyOS 诊断应用中测试 SQLite、SQLCipher 与 SDK 的共存。"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import secrets
import subprocess
import sys
import tempfile
import zipfile
from contextlib import contextmanager

ROOT = Path(__file__).resolve().parents[1]
WORK = ROOT / ".work"
SQLITE_SHA = "e3f5d6901e7492af4a1fc8c4d745cae84c264942524c3fbfc02b82a5ca8818c8"
CIPHER_SHA = "ea0bf0b08f688ca5d9312b2e33e7f81b3f4ae54b5016fb062ae1f2632a30a1b9"
BACKENDS = ("sqlite", "sqlcipher")
HOST = "libs/arm64-v8a/libfthost.so"
RUNNER = runpy.run_path(str(ROOT / "scripts/test-harmony.py"))
RUNNER["COUNTERS"].update({"backend", "parallel", "isolated", "reopened", "integrity", "key_checked"})
Error = RUNNER["ProbeError"]


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def native_host(build, backend):
    """为诊断应用编译独立的宿主库。SDK 两次都使用相同的私有任务库。"""
    sdk = Path(os.environ.get("DEVECO_SDK_HOME", "/Applications/DevEco-Studio.app/Contents/sdk"))
    native = sdk / "default/openharmony/native"
    tool = native / "build-tools/cmake/bin"
    llvm = native / "llvm/bin"
    cipher = backend == "sqlcipher"
    cmake = tool / "cmake"
    args = [cmake, "-S", ROOT / "probes/harmony/host", "-B", build, "-G", "Ninja",
            f"-DCMAKE_MAKE_PROGRAM={tool}/ninja", f"-DCMAKE_TOOLCHAIN_FILE={native}/build/cmake/ohos.toolchain.cmake",
            "-DOHOS_ARCH=arm64-v8a", "-DOHOS_COMPATIBLE_SDK_VERSION=12", "-DOHOS_STL=c++_static",
            "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_C_FLAGS=-Wno-unused-command-line-argument",
            "-DHOST_CIPHER=" + ("ON" if cipher else "OFF")]
    path = build / "libfthost.so"
    with (WORK / f"host-{backend}.log").open("w") as output:
        for cmd in (args, [cmake, "--build", build, "--target", "fthost", "-j", "4"],
                    [llvm / "llvm-strip", "--strip-all", path]):
            if subprocess.run(cmd, stdout=output, stderr=subprocess.STDOUT, timeout=200).returncode:
                raise Error("host native build failed")
    symbols = subprocess.check_output([llvm / "llvm-nm", "-D", "--defined-only", path], text=True)
    exports = {row.split()[-1] for row in symbols.splitlines() if row.strip()}
    if not {"sqlite3_open_v2", "ft_probe_host"} <= exports or ("sqlite3_key" in exports) != cipher:
        raise Error("unexpected host backend symbols")
    return path


@contextmanager
def staged(binary, destination):
    destination.parent.mkdir(parents=True, exist_ok=True)
    # 仅向诊断 HAP 临时加入本次编译的库。若已有同名文件则退出，清理时复核文件身份。
    with destination.open("xb") as f:
        identity = os.fstat(f.fileno())
        try:
            f.write(binary.read_bytes())
            f.flush()
            yield
        finally:
            if destination.exists() and os.path.samestat(identity, destination.stat()):
                destination.unlink()


def expected(backend, stage):
    cipher = int(backend == "sqlcipher")
    return {"host1": f"backend={cipher} parallel=1 isolated=1",
            "host2": f"backend={cipher} reopened=1 integrity=1 key_checked={cipher}",
            "hostclean": ""}[stage]


def exercise(device, run, row):
    """每个阶段由运行器重启应用。即使重开失败，也尝试清理当前轮次。"""
    def stage(name):
        status, detail = device.stage(run, name, 45)
        ok = status == "PASS" and detail == expected(row["backend"], name)
        row["stages"].append(dict(stage=name, status="PASS" if ok else "FAIL", detail=detail))
        print(row["backend"], name, "PASS" if ok else "FAIL", detail, flush=True)
        return ok

    try:
        passed = stage("host1") and stage("host2")
    finally:
        cleaned = stage("hostclean")
    return passed and cleaned


def audit(report):
    """同一份源码、同一个 SDK 核心和两种实际宿主后端必须同时通过。"""
    if not isinstance(report, dict) or report.get("status") != "PASS" or "error" in report:
        return False
    rows = report.get("backends", [])
    if not isinstance(rows, list) or any(not isinstance(row, dict) for row in rows):
        return False
    def valid(value, size=64):
        return isinstance(value, str) and re.fullmatch(f"[a-f0-9]{{{size}}}", value) is not None
    if (type(report.get("schema")) is not int or report["schema"] != 1 or
            report.get("sqlite_source_sha256") != SQLITE_SHA or report.get("sqlcipher_source_sha256") != CIPHER_SHA or
            not valid(report.get("host_crypto_sha256")) or
            [row.get("backend") for row in rows] != list(BACKENDS) or
            not valid(report.get("run"), 32)):
        return False
    for row in rows:
        if (row.get("status") != "PASS" or row.get("build") != "PASS" or row.get("build_exit") != 0 or
                any(row.get(field) is not True for field in ("har_native_verified", "host_verified",
                    "signature_verified", "installed_by_runner")) or
                any(not valid(row.get(field)) for field in
                    ("local_hap_sha256", "source_sha256", "har_sha256", "host_sha256", "core_sha256"))):
            return False
        if row.get("stages") != [dict(stage=s, status="PASS", detail=expected(row["backend"], s))
                                for s in ("host1", "host2", "hostclean")]:
            return False
    return (rows[0]["core_sha256"] == rows[1]["core_sha256"] and
            rows[0]["source_sha256"] == rows[1]["source_sha256"] and
            rows[0]["har_sha256"] == rows[1]["har_sha256"] and
            rows[0]["host_sha256"] != rows[1]["host_sha256"] and
            rows[0]["local_hap_sha256"] != rows[1]["local_hap_sha256"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--native-only", action="store_true", help="compile and check exports without a phone")
    args = parser.parse_args()
    run = secrets.token_hex(16)
    folder = WORK / "harmony-host-tests"
    folder.mkdir(parents=True, exist_ok=True)
    report = dict(schema=1, run=run, sqlcipher_source_sha256=CIPHER_SHA, start_utc=RUNNER["utc"](), backends=[], status="FAIL")
    device = None
    try:
        with tempfile.TemporaryDirectory(dir=folder) as temp:
            for script in ("build-harmony-core.sh", "prepare-harmony-host-sqlcipher.sh",
                           "prepare-harmony-host-openssl.sh"):
                subprocess.run(["bash", str(ROOT / "scripts" / script)], check=True,
                               stdout=subprocess.DEVNULL, timeout=900)
            report["sqlite_source_sha256"] = digest(WORK / "sqlite/sqlite-amalgamation-3500400/sqlite3.c")
            if digest(WORK / "host-deps/sqlcipher/sqlite3.c") != CIPHER_SHA:
                raise Error("Unexpected SQLCipher source")
            report["host_crypto_sha256"] = digest(WORK / "host-deps/openssl/lib/libcrypto.a")
            if not args.native_only:
                device = RUNNER["Device"]()
                if device.mappings():
                    raise Error("an active fixture is using this phone")
                metadata = device.shell("param get const.product.model; param get const.ohos.apiversion").splitlines()
                if len(metadata) == 2 and re.fullmatch(r"[\w. -]{1,40}", metadata[0]) and metadata[1].isdigit():
                    report.update(model=metadata[0], api=metadata[1])
            for backend in BACKENDS:
                row = dict(backend=backend, stages=[], status="FAIL")
                report["backends"].append(row)
                binary = native_host(Path(temp) / backend, backend)
                row["host_sha256"] = digest(binary)
                print(backend, "native PASS", flush=True)
                if args.native_only:
                    continue
                with staged(binary, ROOT / "examples/harmony-probe/entry" / HOST):
                    reuse = backend == "sqlcipher"
                    if reuse and digest(RUNNER["HAR"]) != report["backends"][0]["har_sha256"]:
                        raise Error("HAR changed between host builds")
                    RUNNER["prepare_hap"](row, True, reuse_har=reuse)
                package = RUNNER["HAP"]
                with zipfile.ZipFile(package) as hap:
                    if hap.namelist().count(HOST) != 1 or hap.read(HOST) != binary.read_bytes():
                        raise Error("embedded host library mismatch")
                    row["core_sha256"] = hashlib.sha256(hap.read("libs/arm64-v8a/libftcore.so")).hexdigest()
                row["host_verified"] = True
                if digest(package) != row["local_hap_sha256"]:
                    raise Error("HAP changed after verification")
                output = device.call("install", "-r", str(package), timeout=90)
                if "install bundle successfully" not in output.lower():
                    raise Error("HAP installation not confirmed")
                row["installed_by_runner"] = True
                if exercise(device, run, row):
                    row["status"] = "PASS"
            if args.native_only:
                # 只检查宿主库编译和导出符号，不安装应用，也不产生真机共存报告。
                return 0
            report["status"] = "PASS"
            if not audit(report):
                report["status"] = "FAIL"
                raise Error("host pair audit failed")
    except (OSError, subprocess.SubprocessError, zipfile.BadZipFile, Error) as error:
        report["error"] = str(error) if isinstance(error, Error) else type(error).__name__
        print(report["error"], file=sys.stderr)
        return 1
    finally:
        if not args.native_only:
            report["end_utc"] = RUNNER["utc"]()
            path = folder / f"{run}.json"
            path.write_text(json.dumps(report, indent=2) + "\n")
            print(report["status"], path.relative_to(ROOT))
    return int(report["status"] != "PASS")


if __name__ == "__main__":
    sys.exit(main())

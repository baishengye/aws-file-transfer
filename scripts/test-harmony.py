#!/usr/bin/env python3
# 在单台已授权的 HarmonyOS 手机上分阶段验证 S3 传输，按轮次保存脱敏报告。
"""Run the isolated S3 fixture against one connected HarmonyOS phone."""
import argparse
import hashlib
import json
import os
import re
import runpy
import select
import secrets
import signal
import subprocess
import sys
import tarfile
import tempfile
import time
import zipfile
from contextlib import contextmanager, nullcontext
from datetime import datetime, timezone
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
GATE = runpy.run_path(str(ROOT / "scripts/harmony-gate.py"))
COUNTERS = {"status", "http", "error", "maxrss_kib", "overlap_us", "retry_count"}
# P0 的队列和短时后台各用独立轮次，两者都要从全新的分片目录开始。
P0_EXPECTED = {
    "qseed": "paused=1 resumed=1 bytes=5242880",
    "qrun": "queued=2 canceled=1 reused=1 meters=2 verified=13631488 ack=2",
    "background": "background=1 callbacks=12 verified=13631488 ack=2",
}
P0_SCOPES = {"queue": ("qseed", "qrun", "mpfault"), "background": ("background",)}
COUNTERS.update(("queued", "meters", "background"))
for _, table in ((1, GATE["RULES"]), *GATE["VERSIONED_FIELDS"]):
    for known in table.values():
        COUNTERS.update(known)
HAP = ROOT / "examples/harmony-probe/entry/build/default/outputs/default/entry-default-signed.hap"
HAR = ROOT / ".work/harmony-sdk-test/transfer.har"
BUNDLE = "com.example.s3transferprobe"
PORT = "tcp:19640"
FAULT_PORT = "tcp:19641"
MULTIPART_STAGES = GATE["MULTIPART_STAGES"]
STAGES = ("roundtrip", "upload1", "upload2", "download1", "download2", "faults", "refresh",
          "pause", "resume", "identity", "abort", "reconnect", "small",
          *MULTIPART_STAGES, "store1", "store2", "store3")


class ProbeError(Exception):
    pass


@contextmanager
def fixture(report):
    """等待本轮 RustFS 服务就绪，结束时发送 SIGINT 并等待服务清理临时数据。"""
    server = subprocess.Popen([sys.executable, str(ROOT / "scripts/harmony-fixture.py")],
                              stdout=subprocess.PIPE, text=True, start_new_session=True)
    try:
        if not select.select([server.stdout], [], [], 1020)[0]:
            raise ProbeError("RustFS fixture startup timeout")
        ready = re.match(r"READY RustFS ([0-9.]+) http://127\.0\.0\.1:19640/ft-harmony-test ",
                         server.stdout.readline())
        if not ready or server.poll() is not None:
            raise ProbeError("RustFS fixture not ready")
        report["rustfs_version"] = ready[1]
        print("RustFS", ready[1], "ready", flush=True)
        yield
        if server.poll() is not None:
            raise ProbeError("RustFS fixture stopped early")
    finally:
        server.stdout.close()
        if server.poll() is None:
            server.send_signal(signal.SIGINT)
            try:
                server.wait(timeout=20)
            except subprocess.TimeoutExpired:
                server.terminate()
                server.wait(timeout=10)
                raise ProbeError("fixture cleanup timeout") from None
            if server.returncode != 0:
                raise ProbeError("fixture cleanup failed")


def utc():
    return datetime.now(timezone.utc).isoformat(timespec="seconds")


def source_digest():
    """计算共享源码和诊断工程配置的摘要，排除本地签名配置及构建产物。"""
    app = ROOT / "examples/harmony-probe"
    files = [app / name for name in ("build-profile.template.json", "hvigorfile.ts", "oh-package.json5",
             "entry/build-profile.json5", "entry/hvigorfile.ts", "entry/oh-package.json5",
             "entry/oh-package-lock.json5", "hvigor/hvigor-config.json5")]
    sdk = ROOT / "platforms/harmony"
    files.extend(sdk / name for name in ("build-profile.json5", "hvigorfile.ts", "oh-package.json5",
                 "transfer/build-profile.json5", "transfer/hvigorfile.ts", "transfer/oh-package.json5",
                 "transfer/oh-package-lock.json5", "transfer/Index.ets", "hvigor/hvigor-config.json5"))
    for base in (ROOT / "src", ROOT / "include", ROOT / "probes/harmony", app / "AppScope", app / "entry/src",
                 ROOT / "third_party/aws-crt", sdk / "AppScope", sdk / "native", sdk / "crt", sdk / "transfer/src"):
        files.extend(path for path in base.rglob("*") if path.is_file())
    files.extend(path for path in (ROOT / "scripts").iterdir() if path.suffix in (".sh", ".py"))
    digest = hashlib.sha256()
    for path in sorted(files):
        digest.update(path.relative_to(ROOT).as_posix().encode() + b"\0")
        digest.update(hashlib.sha256(path.read_bytes()).digest())
    return digest.hexdigest()


def verify_har(package, archive):
    """逐字节核对 HAR 与 HAP 中的两份原生库，缺失、重复或内容不符均拒绝。"""
    try:
        with zipfile.ZipFile(package) as hap, tarfile.open(archive, "r:gz") as har:
            members = har.getmembers()
            for lib in ("libftcore.so", "libfts3.so"):
                name = "libs/arm64-v8a/" + lib
                entries = [item for item in members if item.name == "package/" + name]
                if hap.namelist().count(name) != 1 or len(entries) != 1 or not entries[0].isfile():
                    raise ProbeError(f"missing or duplicate native library {lib}")
                if not entries[0].size or entries[0].size != hap.getinfo(name).file_size:
                    raise ProbeError(f"empty or mismatched native library {lib}")
                with har.extractfile(entries[0]) as source:
                    native = source.read()
                if not native.startswith(b"\x7fELF") or native != hap.read(name):
                    raise ProbeError(f"HAP and HAR native libraries differ for {lib}")
        return hashlib.sha256(archive.read_bytes()).hexdigest()
    except (OSError, KeyError, EOFError, tarfile.TarError, zipfile.BadZipFile) as exc:
        raise ProbeError("cannot verify embedded HAR") from exc


def verify_hap(package):
    studio = Path(os.getenv("DEVECO_CONTENTS", "/Applications/DevEco-Studio.app/Contents"))
    java = Path(os.getenv("DEVECO_JAVA_HOME", studio / "jbr/Contents/Home")) / "bin/java"
    signer = Path(os.getenv("DEVECO_SDK_HOME", studio / "sdk")) / "default/openharmony/toolchains/lib/hap-sign-tool.jar"
    try:
        with zipfile.ZipFile(package) as archive:
            if json.loads(archive.read("module.json"))["app"]["bundleName"] != BUNDLE:
                raise ProbeError("unexpected package bundle")
        # 验签证书和设备描述文件仅写入临时目录，签名工具的输出不进入报告。
        with tempfile.TemporaryDirectory() as tmp:
            result = subprocess.run([java, "-jar", signer, "verify-app", "-inFile", package,
                                     "-outCertChain", Path(tmp) / "chain.cer",
                                     "-outProfile", Path(tmp) / "profile.p7b"],
                                    timeout=60, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            if result.returncode:
                raise ProbeError("HAP signature verification failed")
    except (OSError, subprocess.TimeoutExpired, zipfile.BadZipFile, ValueError, KeyError) as exc:
        raise ProbeError("cannot verify signed HAP") from exc


def prepare_hap(report, build, *, reuse_har=False):
    if build:
        started = time.monotonic()
        report["build"] = "FAIL"
        previous_mtime = HAP.stat().st_mtime_ns if HAP.is_file() else 0
        try:
            command = [str(ROOT / "scripts/build-harmony-hap.sh")]
            if reuse_har:
                command.append("--reuse-har")
            result = subprocess.run(command, cwd=ROOT,
                                    stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
        except OSError as exc:
            raise ProbeError("cannot start HAP build") from exc
        finally:
            report["build_seconds"] = round(time.monotonic() - started, 3)
        report["build_exit"] = result.returncode
        if result.returncode:
            raise ProbeError("HAP build failed")
        if not HAP.is_file() or HAP.stat().st_mtime_ns <= previous_mtime:
            raise ProbeError("build did not produce a fresh signed HAP")
    if not HAP.is_file():
        raise ProbeError("build the signed diagnostic HAP first")
    unsigned = HAP.with_name("entry-default-unsigned.hap")
    if unsigned.is_file() and unsigned.stat().st_mtime_ns > HAP.stat().st_mtime_ns:
        raise ProbeError("signed HAP is older than unsigned build output")
    verify_hap(HAP)
    report["har_sha256"] = verify_har(HAP, HAR)
    report["har_native_verified"] = True
    report["signature_verified"] = True
    report["local_hap_sha256"] = hashlib.sha256(HAP.read_bytes()).hexdigest()
    if build:
        report["source_sha256"] = source_digest()
        report["build"] = "PASS"


def hdc(*args, timeout=20):
    # 错误信息不回显命令、设备标识、原始日志或未经筛选的诊断输出。
    try:
        proc = subprocess.run(["hdc", *args], text=True, errors="replace", timeout=timeout,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    except subprocess.TimeoutExpired:
        raise ProbeError("hdc timeout") from None
    except OSError:
        raise ProbeError("hdc unavailable") from None
    if proc.returncode or re.search(r"\[Fail\]|Connect server failed|No target", proc.stdout, re.I):
        raise ProbeError("hdc command failed")
    return proc.stdout.strip()


def sanitized(detail):
    """只保留允许的步骤名和已知数值字段，限制字段数量与长度。"""
    values = []
    for token in detail.split()[:24]:
        if re.fullmatch(r"step=[a-zA-Z0-9_]{1,40}", token):
            values.append(token)
        elif re.fullmatch(r"[a-z_][a-z_0-9]{0,23}=[0-9.,+-]{1,24}", token):
            if token.partition("=")[0] in COUNTERS:
                values.append(token)
    return " ".join(values)


def parse_result(logs, run, stage):
    """只接收指定应用、本轮标识和当前阶段的唯一结果，避免旧日志造成误判。"""
    pattern = (r"^\d\d-\d\d +\d\d:\d\d:\d\d\.\d+ +(\d+) +\d+ +[A-Z] +[A-Z][0-9a-fA-F]+/"
               rf"{re.escape(BUNDLE)}/S3Verify: +S3VERIFY {run} {stage} (PASS|FAIL|READY)(?:[ \t]+([^\r\n]*))?$")
    rows = re.findall(pattern, logs, re.M)
    if not rows:
        return None
    if len(rows) != 1:
        raise ProbeError("duplicate result")
    pid, status, detail = rows[0]
    if status == "READY":
        if stage != "upload1" or detail.strip() != "confirmed=1 bytes=5242880":
            raise ProbeError("unexpected interruption checkpoint")
    elif stage == "upload1" and status == "PASS":
        raise ProbeError("upload1 returned without interruption")
    cleaned = sanitized(detail)
    # 分片成功记录只允许固定字段，脱敏时丢弃的异常字段也必须导致失败。
    if status == "PASS" and (stage in MULTIPART_STAGES or stage in P0_EXPECTED) and cleaned.split() != detail.split():
        raise ProbeError("unexpected multipart evidence")
    return status, cleaned, pid


class Device:
    def __init__(self):
        targets = hdc("list", "targets").splitlines()
        if len(targets) != 1 or not re.fullmatch(r"[A-Za-z0-9._:-]+", targets[0]):
            raise ProbeError("connect one authorized HarmonyOS phone")
        self.key = targets[0]
        self.mapping = None
        self.reconnections = 0

    def call(self, *args, timeout=20):
        return hdc("-t", self.key, *args, timeout=timeout)

    def shell(self, command):
        return self.call("shell", command)

    def mappings(self, port=PORT):
        return [line.strip() for line in self.call("fport", "ls").splitlines()
                if re.search(rf"\b{re.escape(port)}\b", line)]

    def _open_mapping(self, port):
        if self.mappings(port):
            raise ProbeError(f"port {port.split(':')[-1]} already mapped, existing mapping preserved")
        self.call("rport", port, port)
        rows = self.mappings(port)
        pair = rf"\b{re.escape(port)}\s+{re.escape(port)}\b"
        if len(rows) != 1 or not re.search(pair, rows[0]) or "[Forward]" in rows[0]:
            raise ProbeError("reverse mapping not confirmed")
        return rows[0]

    def _close_mapping(self, port, mapping):
        # 仅移除本轮创建且未被改动的反向端口映射。
        if mapping is None:
            return
        current = self.mappings(port)
        if current and current != [mapping]:
            raise ProbeError("mapping changed, preserved")
        if current:
            self.call("fport", "rm", port, port)
            if mapping in self.mappings(port):
                raise ProbeError("reverse mapping removal failed")

    def open(self):
        self.mapping = self._open_mapping(PORT)

    def close(self):
        self._close_mapping(PORT, self.mapping)
        self.mapping = None

    @contextmanager
    def temporary_mapping(self, port):
        """用同一台设备临时转发额外端口，保留主隧道的重连状态。"""
        mapping = self._open_mapping(port)
        try:
            yield
        finally:
            self._close_mapping(port, mapping)

    def restore(self):
        # 仅重连原设备。映射未变时复用，已消失时重建，遇到其他映射则保留并退出。
        if self.mapping is None or self.reconnections >= 2:
            raise ProbeError("no further reconnection permitted")
        self.reconnections += 1
        for _ in range(10):
            try:
                current = self.mappings()
            except ProbeError:
                time.sleep(1)
                continue
            if current == [self.mapping]:
                return
            if current:
                raise ProbeError("mapping changed, preserved")
            self.open()
            return
        raise ProbeError("target unavailable")

    def stop(self, expected_pid=None):
        # 仅当 pidof 返回 1 才确认进程已退出，避免将命令执行失败误判为终止成功。
        live = f"pidof {BUNDLE} | grep -wq {expected_pid} && " if expected_pid else ""
        output = self.shell(
            f"{live}aa force-stop {BUNDLE} && "
            f"for n in 1 2 3 4 5; do pidof {BUNDLE} >/dev/null; "
            "if [ $? -eq 1 ]; then echo PROBE_STOPPED; break; fi; sleep 1; done"
        )
        if "PROBE_STOPPED" not in output:
            raise ProbeError("force-stop not confirmed")

    def stage(self, run, stage, timeout):
        self.stop()
        launch = self.shell(f"aa start -a EntryAbility -b {BUNDLE} --ps probeStage {stage} --ps probeRun {run}")
        if "start ability successfully" not in launch.lower():
            raise ProbeError("start failed")
        end = time.monotonic() + timeout
        if stage == "reconnect":
            return self.link_test(run, end)
        while time.monotonic() < end:
            time.sleep(2 if stage in ("large", "huge") else 1)
            try:
                output = self.shell(f"hilog -x -T S3Verify | grep -F '/{BUNDLE}/S3Verify: S3VERIFY {run} {stage} ' | tail -2")
            except ProbeError:
                if stage not in ("large", "huge"):
                    raise
                self.restore()
                continue
            result = parse_result(output, run, stage)
            if result:
                status, detail, pid = result
                if status == "READY":
                    # 首片已提交。核对进程号并确认强制终止后，才记录真实中断。
                    self.stop(expected_pid=pid)
                    return "PASS", detail + " interrupted=1"
                return status, detail
        raise ProbeError("stage timeout")

    def link_test(self, run, end):
        # 断连测试仅拆建本轮隧道，保留 Wi-Fi、飞行模式和其他 HDC 转发设置。
        if not self.mapping:
            raise ProbeError("test tunnel unavailable")
        pid, restored = None, False
        marker = (r"^\d\d-\d\d +\d\d:\d\d:\d\d\.\d+ +(\d+) +\d+ +I +[A-Z][0-9a-fA-F]+/"
                  rf"{re.escape(BUNDLE)}/S3Verify: +S3VERIFY {run} reconnect (ARMED|REFUSED)$")
        try:
            while time.monotonic() < end:
                time.sleep(.4)
                logs = self.shell(f"hilog -x -T S3Verify | grep -F '/{BUNDLE}/S3Verify: S3VERIFY {run} reconnect ' | tail -4")
                signals = re.findall(marker, logs, re.M)
                result = parse_result(logs, run, "reconnect")
                if result:
                    status, detail, source = result
                    if status != "PASS":
                        return status, detail
                    if not restored or source != pid:
                        raise ProbeError("missing tunnel interruption evidence")
                    return status, detail + " tunnel_restored=1"
                if pid is None and len(signals) == 1 and signals[0][1] == "ARMED":
                    if self.mappings() != [self.mapping]:
                        raise ProbeError("mapping changed, preserved")
                    pid = signals[0][0]
                    self.close()
                elif pid and not restored and signals == [(pid, "ARMED"), (pid, "REFUSED")]:
                    self.open()
                    restored = True
            raise ProbeError("reconnect timeout")
        finally:
            if pid and self.mapping is None:
                self.open()


def fault_stage(device, run, limit, observed):
    """仅在 mpfault 期间启用故障服务，并独立核对本机实际收到的请求。"""
    expected = GATE["FAULT_COUNTS"]
    try:
        with runpy.run_path(str(ROOT / "scripts/harmony_faults.py"))["serve"](run) as server:
            try:
                with device.temporary_mapping(FAULT_PORT):
                    status, detail = device.stage(run, "mpfault", limit)
            finally:
                counts = server.counts()
                # 不打印未知键、布尔值、异常文本或原始请求信息。
                if isinstance(counts, dict):
                    for key in expected:
                        value = counts.get(key)
                        if type(value) is int and 0 <= value <= 999999:
                            observed[key] = value
    except (OSError, ValueError, RuntimeError, KeyError) as error:
        raise ProbeError("fault service unavailable") from error
    if status == "PASS" and (observed != expected or counts != expected):
        raise ProbeError("fault service count mismatch")
    return status, detail


def execute(device, report, timeout, save, large=False, huge=False, small_only=False, multipart_only=False):
    """逐阶段校验并保存证据。失败后停止后续传输，仍尝试清理本轮数据和端口映射。"""
    def test(name):
        started = time.monotonic()
        entry = {"stage": name, "start_utc": utc(), "status": "FAIL"}
        report["stages"].append(entry)
        observed = {}
        try:
            limit = max(timeout, {"large": 300, "huge": 900}.get(name, 0))
            if name == "mpfault":
                entry["status"], entry["detail"] = fault_stage(device, report["run"], limit, observed)
            else:
                entry["status"], entry["detail"] = device.stage(report["run"], name, limit)
            if name in P0_EXPECTED and entry["status"] == "PASS":
                if entry["detail"] != P0_EXPECTED[name]:
                    entry.update(status="FAIL", error="invalid P0 evidence")
            elif "schema" in report and entry["status"] == "PASS":
                failures = GATE["evidence"](name, entry, report["schema"])
                if failures:
                    entry.update(status="FAIL", error="invalid evidence " + ",".join(failures))
        except ProbeError as error:
            entry["error"] = str(error)
        finally:
            entry["seconds"] = round(time.monotonic() - started, 3)
            print(name, entry["status"], entry.get("error") or entry.get("detail", ""), flush=True)
            if name == "mpfault" and entry["status"] != "PASS":
                print("mpfault server", *(f"{k}={observed.get(k, '?')}" for k in GATE["FAULT_COUNTS"]), flush=True)
            save()
        return entry["status"] == "PASS"

    try:
        device.open()
        try:
            if report.get("scope") in P0_SCOPES:
                stages = P0_SCOPES[report["scope"]]
            elif small_only:
                stages = ("small",)
            elif multipart_only:
                # 每次独立启动应用。首片预算用完后正常返回 PASS，下一阶段再接管同一任务。
                stages = MULTIPART_STAGES
            else:
                stages = STAGES + (("large",) if large or huge else ()) + (("huge",) if huge else ())
            passed = all(test(stage) for stage in stages)
        finally:
            cleaned = test("cleanup")
        return passed and cleaned
    finally:
        report["reconnections"] = device.reconnections
        device.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", action="store_true", help="build, verify and install a fresh signed HAP")
    parser.add_argument("--install", action="store_true", help="install the locally signed diagnostic HAP first")
    parser.add_argument("--fixture", action="store_true", help="start and clean up the local RustFS fixture")
    parser.add_argument("--large", action="store_true", help="also test 200 MiB")
    parser.add_argument("--huge", action="store_true", help="include --large and the over-2-GiB test")
    subset = parser.add_mutually_exclusive_group()
    subset.add_argument("--small-only", action="store_true",
                        help="test the public small-object API and cleanup only, no full audit")
    subset.add_argument("--multipart-only", action="store_true",
                        help="test public multipart transfers, control, faults and cleanup only, no full audit")
    subset.add_argument("--p0", choices=tuple(P0_SCOPES), help="P0 development checks, one isolated run per scope")
    parser.add_argument("--timeout", type=int, default=100, help="timeout per stage in seconds")
    args = parser.parse_args()
    partial_scope = "small" if args.small_only else "multipart" if args.multipart_only else args.p0
    if partial_scope and (args.large or args.huge):
        parser.error(f"partial scope {partial_scope} cannot include --large or --huge")
    if args.timeout < 1:
        parser.error("--timeout must be positive")
    run = secrets.token_hex(16)
    folder = ROOT / ".work/harmony-tests"
    folder.mkdir(parents=True, exist_ok=True)
    path = folder / f"{run}.json"
    report = {"schema": GATE["CURRENT_SCHEMA"], "run": run, "start_utc": utc(), "status": "FAIL", "stages": [],
              "scope": partial_scope or ("huge" if args.huge else "large" if args.large else "base"),
              "installed_by_runner": False, "build": "SKIPPED"}

    def save():
        temporary = path.with_suffix(".tmp")
        temporary.write_text(json.dumps(report, indent=2) + "\n")
        os.replace(temporary, path)

    try:
        version = hdc("-v")
        report["hdc"] = version if re.fullmatch(r"[\w.: ()-]{1,70}", version) else "unknown"
        if args.install or args.build:
            prepare_hap(report, args.build)
        elif HAP.is_file():
            report["local_hap_sha256"] = hashlib.sha256(HAP.read_bytes()).hexdigest()
        device = Device()
        hardware = device.shell("param get const.product.model; param get const.ohos.apiversion")
        fields = hardware.splitlines()
        if len(fields) == 2 and re.fullmatch(r"[\w. -]{1,40}", fields[0]) and fields[1].strip().isdigit():
            report["model"], report["api"] = fields[0].strip(), fields[1].strip()
        if args.install or args.build:
            if hashlib.sha256(HAP.read_bytes()).hexdigest() != report["local_hap_sha256"]:
                raise ProbeError("signed HAP changed after verification")
            output = device.call("install", "-r", str(HAP), timeout=90)
            if "install bundle successfully" not in output.lower():
                raise ProbeError("HAP installation not confirmed")
            report["installed_by_runner"] = True
        with fixture(report) if args.fixture else nullcontext():
            passed = execute(device, report, args.timeout, save, args.large, args.huge,
                             args.small_only, args.multipart_only)
        if passed:
            report["status"] = "PASS"
            # 仅完整流程可进入审核，单项验证即使成功也不能作为全量证据。
            if args.fixture and report["installed_by_runner"] and not partial_scope:
                review = GATE["audit"](report, args.large, args.huge, run)
                report["audit"] = review["status"]
                print("audit", review["status"])
                if review["status"] != "PASS":
                    report["status"] = "FAIL"
                    raise ProbeError("invalid report " + ",".join(review["failed"]))
    except (ProbeError, KeyboardInterrupt) as error:
        report["error"] = str(error) or "interrupted"
        print(report["error"], file=sys.stderr)
    finally:
        report["end_utc"] = utc()
        save()
        print(report["status"], path.relative_to(ROOT))
    return int(report["status"] != "PASS")


if __name__ == "__main__":
    sys.exit(main())

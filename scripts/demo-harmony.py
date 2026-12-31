#!/usr/bin/env python3
"""在一台 HarmonyOS 真机上演示跨进程分片续传，并生成本轮的离线回放。"""
import argparse
from datetime import datetime
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import secrets
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
RUNNER = runpy.run_path(str(ROOT / "scripts/test-harmony.py"))
GATE, Device, ProbeError = RUNNER["GATE"], RUNNER["Device"], RUNNER["ProbeError"]
BUNDLE, HAP, utc = RUNNER["BUNDLE"], RUNNER["HAP"], RUNNER["utc"]
prepare_hap, fixture, hdc = RUNNER["prepare_hap"], RUNNER["fixture"], RUNNER["hdc"]
SCHEMA = 10
# 演示只复用回归门禁的单项指标，不构成全量真机回归证据。
PHASES = {
    "flowup1": ("mpup1", range(4), "上传首片"),
    "flowup2": ("mpup2", range(4, 9), "重启后续传并合并"),
    "flowdown1": ("mpdown1", range(9, 12), "下载首段"),
    "flowdown2": ("mpdown2", range(12, 19), "重启后续传并核对全文"),
    "flowclean": ("cleanup", range(19, 20), "清理本轮测试对象"),
}
MODEL = r"[\w. ()-]{1,64}"
API = r"[1-9][0-9]{0,4}"
MARKER = "__FLOW_REPORT__"


def valid_stage(phase, row):
    stage = PHASES[phase][0]
    # 原生清理在 getrusage 成功时附带峰值内存。仍严格检查 404、指标范围和字段顺序。
    return (isinstance(row, dict) and row.get("stage") == phase
            and not GATE["evidence"](stage, row, SCHEMA)
            and (stage != "cleanup" or GATE["matches"](row["detail"], r"deleted=404(?: maxrss_kib=[1-9][0-9]*)?")))


def audit(report):
    """离线核对演示报告。只校验归档内容，不能从相对时间重建原始日志或设备身份。"""
    if not isinstance(report, dict) or report.get("status") != "PASS" or "error" in report:
        return False
    if (type(report.get("schema")) is not int or report["schema"] != SCHEMA
            or report.get("scope") != "flow" or not GATE["audit_ok"](report)):
        return False
    if not all(report.get(key) is True for key in ("signature_verified", "har_native_verified", "installed_by_runner")):
        return False
    formats = {"run": r"[0-9a-f]{32}", "model": MODEL, "api": API,
               "rustfs_version": r"[0-9]+\.[0-9]+\.[0-9]+",
               "local_hap_sha256": r"[0-9a-f]{64}", "har_sha256": r"[0-9a-f]{64}"}
    if report.get("build") == "PASS":
        if type(report.get("build_exit")) is not int or report["build_exit"] != 0:
            return False
        formats["source_sha256"] = r"[0-9a-f]{64}"
    elif report.get("build") != "SKIPPED" or "build_exit" in report:
        return False
    if any(not GATE["matches"](report.get(key), pattern) for key, pattern in formats.items()):
        return False
    if not report["model"].strip():
        return False
    try:
        start, end = (datetime.fromisoformat(report.get(name)) for name in ("start_utc", "end_utc"))
        if not start.tzinfo or not end.tzinfo or start > end:
            return False
    except (TypeError, ValueError):
        return False
    rows, events = report.get("stages"), report.get("events")
    return (isinstance(rows, list) and len(rows) == len(PHASES)
            and all(valid_stage(phase, row) for phase, row in zip(PHASES, rows))
            and isinstance(events, list) and len(events) == 20 and events[0] == 0
            and all(type(value) is int and 0 <= value < 10**13 for value in events)
            and events == sorted(events))


def read_events(device, run, phase, detail):
    """将当前阶段的事件绑定到同一条成功记录的进程。绝对时钟与 PID 只在内存中使用。"""
    verify = f"/{BUNDLE}/S3Verify: S3VERIFY {run} {phase} "
    output = device.shell(f"hilog -x -T S3Verify | grep -F '{verify}' | tail -2")
    result = RUNNER["parse_result"](output, run, phase)
    # flow 名称不在通用运行器的分片名单中。对照原文，拒绝脱敏时丢弃的多余字段。
    if (not result or result[:2] != ("PASS", detail) or len(output.splitlines()) != 1
            or not output.endswith(verify + "PASS " + detail)):
        raise ProbeError("阶段结果不唯一或包含异常字段")
    pid = result[2]
    marker = f"/{BUNDLE}/S3Flow: S3FLOW {run} {phase} "
    logs = device.shell(f"hilog -x -T S3Flow | grep -F '{marker}'")
    pattern = (rf"[0-9]{{2}}-[0-9]{{2}} +[0-9]{{2}}:[0-9]{{2}}:[0-9]{{2}}\.[0-9]+ +{pid} +"
               rf"[0-9]+ +I +[A-Z][0-9a-fA-F]+{re.escape(marker)}(0|[1-9][0-9]?) ([1-9][0-9]{{12}})")
    expected = PHASES[phase][1]
    times = []
    for line in logs.splitlines():
        if marker not in line:
            continue
        match = re.fullmatch(pattern, line)
        if not match or len(times) >= len(expected) or int(match[1]) != expected[len(times)]:
            raise ProbeError("事件来源、编号或顺序错误")
        times.append(int(match[2]))
    if len(times) != len(expected) or times != sorted(times):
        raise ProbeError("事件缺失或时间倒退")
    return times


def execute(device, report, timeout, save):
    """沿用运行器的强停、拉起与端口保护，只使用本轮 19640 映射。最后保留手机回放页。"""
    origin = None
    events = report["events"]

    def step(phase, collect=True):
        nonlocal origin
        _, indices, title = PHASES[phase]
        started = time.monotonic()
        row = dict(stage=phase, status="FAIL", start_utc=utc())
        report["stages"].append(row)
        print(f"第 {len(report['stages'])} 步，{title}。正在重启应用…", flush=True)
        try:
            status, detail = device.stage(report["run"], phase, timeout)
            row["detail"] = detail
            if not valid_stage(phase, dict(row, status=status)):
                raise ProbeError("手机未报告成功或指标不符合要求")
            if collect:
                times = read_events(device, report["run"], phase, detail)
                if origin is None:
                    origin = times[0]
                if len(events) != indices.start or (events and times[0] - origin < events[-1]):
                    raise ProbeError("跨阶段事件不连续或时间倒退")
                events.extend(value - origin for value in times)
            row["status"] = "PASS"
            metrics = dict(token.split("=", 1) for token in detail.split())
            progress = (f"已确认 {int(metrics['bytes']) // 1048576}/13 MiB，复用 {metrics['reused']} 片"
                        if "bytes" in metrics else "测试对象已清理")
            print(f"  {progress}，已核对 {len(events)}/20 个手机事件。", flush=True)
        except ProbeError as exc:
            row["error"] = str(exc)
            print(f"  {title}失败，{exc}", file=sys.stderr, flush=True)
        finally:
            row["seconds"] = round(time.monotonic() - started, 3)
            save()
        return row["status"] == "PASS"

    try:
        device.open()
        passed = False
        try:
            passed = all(step(phase) for phase in tuple(PHASES)[:-1])
        finally:
            # 中途失败仍清理资源，此时应用不发第 19 号事件，禁止补造回放。
            cleaned = step("flowclean", collect=passed)
        return passed and cleaned
    finally:
        device.close()


def render(report, template):
    """只向页面注入回放所需字段，避免报告细节或原始日志进入 HTML。"""
    if not audit(report) or template.count(MARKER) != 1:
        raise ProbeError("演示报告或回放模板校验失败")
    public = {name: report[name] for name in ("events", "model", "api", "run", "start_utc")}
    payload = json.dumps(public, ensure_ascii=True, separators=(",", ":"))
    payload = payload.replace("<", r"\u003c").replace(">", r"\u003e").replace("&", r"\u0026")
    return template.replace(MARKER, payload)


def write(path, content):
    temporary = path.with_suffix(path.suffix + ".tmp")
    temporary.write_text(content, encoding="utf-8")
    os.replace(temporary, path)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--install", action="store_true", help="跳过构建，重新验签并安装现有 HAP")
    parser.add_argument("--timeout", type=int, default=100, help="每个阶段的超时秒数，默认 100")
    args = parser.parse_args()
    if args.timeout < 1:
        parser.error("超时秒数必须为正整数")
    run = secrets.token_hex(16)
    folder = ROOT / ".work/harmony-flows"
    folder.mkdir(parents=True, exist_ok=True)
    path = folder / f"{run}.json"
    report = dict(schema=SCHEMA, scope="flow", run=run, start_utc=utc(), stages=[], events=[],
                  status="FAIL", build="SKIPPED", installed_by_runner=False)

    def save():
        write(path, json.dumps(report, indent=2, ensure_ascii=False) + "\n")

    try:
        version = hdc("-v")
        report["hdc"] = version if re.fullmatch(r"[\w.: ()-]{1,70}", version) else "unknown"
        print("正在验签现有 HAP…" if args.install else "正在构建并验签新的 HAP…", flush=True)
        prepare_hap(report, not args.install)
        device = Device()
        fields = device.shell("param get const.product.model; param get const.ohos.apiversion").splitlines()
        if len(fields) != 2 or not re.fullmatch(MODEL, fields[0].strip()) or not re.fullmatch(API, fields[1].strip()):
            raise ProbeError("无法确认手机型号和 API 版本")
        report["model"], report["api"] = fields[0].strip(), fields[1].strip()
        if hashlib.sha256(HAP.read_bytes()).hexdigest() != report["local_hap_sha256"]:
            raise ProbeError("验签后安装包发生变化")
        print(f"正在向 {report['model']} 安装诊断应用…", flush=True)
        result = device.call("install", "-r", str(HAP), timeout=90)
        if "install bundle successfully" not in result.lower():
            raise ProbeError("未能确认应用安装成功")
        report["installed_by_runner"] = True
        with fixture(report):
            if not execute(device, report, args.timeout, save):
                raise ProbeError("演示未完成")
        report.update(status="PASS", end_utc=utc())
        page = render(report, (ROOT / "docs/flow-template.html").read_text(encoding="utf-8"))
        save()
        write(path.with_suffix(".html"), page)
    except (ProbeError, OSError, UnicodeError, KeyboardInterrupt) as exc:
        message = str(exc) if isinstance(exc, ProbeError) else "演示中断或本地文件读写失败"
        report.update(status="FAIL", error=message, end_utc=utc())
        save()
        print(f"{message}，诊断记录见 {path.relative_to(ROOT)}", file=sys.stderr)
        return 1
    print(f"演示完成，手机保留回放页。记录见 {path.relative_to(ROOT)}，回放见 {path.with_suffix('.html').relative_to(ROOT)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())

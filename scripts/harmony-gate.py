#!/usr/bin/env python3
# 离线审核单份 RustFS 真机测试报告，审核结果不会自动开放其他平台的开发。
"""Audit one local RustFS test report offline. No platform is enabled by this check."""
import argparse
import json
import re
import sys
from pathlib import Path

RUNS = Path(__file__).resolve().parents[1] / ".work/harmony-tests"
CURRENT_SCHEMA = 10
MULTIPART_STAGES = ("mpup1", "mpup2", "mpdown1", "mpdown2", "mpcontrol", "mpverify", "mpfault")
# 这六项应同时由本机回环服务独立计数，其他字段来自手机端。
FAULT_COUNTS = dict(ignored=1, expired=2, denied=1, drop=1, recovered=3, renewed=3)
# upload1 在首片事务提交后、传输函数返回前被强制终止。cleanup 使用本地测试凭据。
# 这两个阶段和本地任务库检查均不要求 STS 指标。
RULES = {
    "roundtrip": dict(bytes=65536, anonymous=403, deleted=404, offset64=1, sts=1),
    "upload1": dict(confirmed=1, bytes=5242880, interrupted=1),
    "upload2": dict(reused=1, sent="2,3", pages=3, peak=2, sts=1),
    "download1": dict(confirmed="1,3", missing=2, bytes=8388608, sts=1),
    "download2": dict(repaired=2, verified=13631488, changed=412, rejected=200, sts=1),
    "faults": dict(reused=3, repaired="1,2", verified=13631488, sts=1),
    "refresh": dict(workers=2, refreshes=1, stale=1, refused=1, sts=1),
    "pause": dict(confirmed=1, paused=1, stale=1, sts=1),
    "resume": dict(resumed=1, repaired=2, canceled=1, stale=1, listed=404, sts=1),
    "identity": dict(known_digest=1, reopened=1, changed_same_size=1, nonseekable=1),
    "abort": dict(serial=2, peak=1, aborted=204, listed=404, sts=1),
    "reconnect": dict(refused=1, retry_count=1, verified=5242880, tunnel_restored=1, sts=1),
    "small": dict(bytes=65536, stale=1, unchanged=1, sts=1),
    "mpup1": dict(bytes=5242880, sent=1, reused=0, complete=0, peak=1, sts=1),
    "mpup2": dict(bytes=13631488, sent=2, reused=1, complete=1, peak=2, sts=1),
    "mpdown1": dict(bytes=5242880, sent=1, reused=0, complete=0, peak=1, sts=1),
    "mpdown2": dict(bytes=13631488, sent=2, reused=1, complete=1, peak=2, sts=1, verified=13631488, ack=2),
    "mpcontrol": dict(paused=2, resumed=2, canceled=2, cleaned=2, protected=1, uncertain=1, sts=1),
    "mpverify": dict(reused=3, sent=0, verified=13631488, ack=1, sts=1),
    "mpfault": dict(**FAULT_COUNTS, refreshes=1, verified=13631488, busy=1, closed=1, sts=1),
    "store1": dict(isolated=1, confirmed=5242880, duplicate=1, rollback=1),
    "store2": dict(reopened=1, stale=1, pending=1, isolated=1),
    "store3": dict(acknowledged=1, idempotent=1, isolated=1),
    "large": dict(verified=200 * 1024**2, parts=25, peak=1, sts=1),
    "huge": dict(verified=2049 * 1024**2, parts=257, peak=1, sts=1),
    "cleanup": dict(deleted=404),
}
STAGE_MIN_SCHEMA = {
    "faults": 2, "refresh": 2,
    "pause": 3, "resume": 3,
    "store1": 4, "store2": 4, "store3": 4,
    "identity": 5,
    "reconnect": 7,
    "small": 8,
    **dict.fromkeys(MULTIPART_STAGES, 9),
}
V2_FIELDS = {
    "download1": dict(peak=2),
    "download2": dict(missing_refetch=3),
    "faults": dict(recovered_complete=1),
    "huge": dict(high_offset=1),
}
V3_FIELDS = {
    "download2": dict(enospc=1, sync_error=1),
    "abort": dict(blocked=1),
}
V6_FIELDS = {
    "download2": dict(durable=1, published=1, reset_epoch=3),
    "store3": dict(download_ack=1),
    "large": dict(limit_bytes=16777216, after_limit=1),
}
# 首轮从零开始，续跑从首片已确认的字节数开始。完整传输必须收到成功终态回调。
V10_FIELDS = {
    "small": dict(callbacks=5, final=2),
    "mpup1": dict(callbacks=2, initial=0),
    "mpup2": dict(callbacks=4, initial=5242880, final=1),
    "mpdown1": dict(callbacks=2, initial=0),
    "mpdown2": dict(callbacks=4, initial=5242880, final=1),
    "mpfault": dict(progress=1, unsubscribed=1),
}
VERSIONED_FIELDS = ((2, V2_FIELDS), (3, V3_FIELDS), (6, V6_FIELDS), (10, V10_FIELDS))
PROGRESS_KEYS = {key for metrics in V10_FIELDS.values() for key in metrics}


def unique(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError("duplicate key")
        result[key] = value
    return result


def matches(value, pattern):
    return isinstance(value, str) and re.fullmatch(pattern, value) is not None


def audit_ok(record):
    prior = record.get("audit", "PASS")
    if isinstance(prior, dict):
        return prior.get("status") == "PASS" and not prior.get("failed")
    return prior == "PASS"


def evidence(stage, row, schema):
    if row.get("status") != "PASS" or "error" in row or not audit_ok(row):
        return ["status"]
    detail = row.get("detail")
    if not isinstance(detail, str):
        return ["detail"]
    try:
        fields = unique(token.split("=", 1) for token in detail.split())
    except ValueError:
        return ["detail"]
    expected = RULES[stage].copy()
    failures = []
    # 旧版报告中出现新版专属字段时拒绝通过，避免下调版本号绕过审核。
    for minimum, rules in VERSIONED_FIELDS:
        versioned = rules.get(stage, {})
        if schema is not None and schema >= minimum:
            expected.update(versioned)
        elif fields.keys() & versioned.keys() and "schema" not in failures:
            failures.append("schema")
    failures.extend(k for k, value in expected.items() if fields.get(k) != str(value))
    # 分片成功证据只允许该版本、该阶段的固定字段。进度字段不能移至其他阶段。
    extra = fields.keys() - expected.keys()
    if extra and (stage in MULTIPART_STAGES or extra & PROGRESS_KEYS):
        failures.append("unexpected_fields")
    if schema is not None and schema >= 10 and stage in V10_FIELDS:
        suffix = tuple(V10_FIELDS[stage])
        if tuple(fields)[-len(suffix):] != suffix:
            failures.append("progress_order")
    if schema is not None and schema >= 2:
        if stage in ("large", "huge") and not matches(fields.get("retry_count"), r"0|[1-9][0-9]*"):
            failures.append("retry_count")
    elif "retry_count" in fields and "schema" not in failures:
        failures.append("schema")
    if stage == "upload2" and not matches(fields.get("overlap_us"), r"[1-9][0-9]*"):
        failures.append("overlap_us")
    # 部分构建不提供资源统计。报告中如有峰值内存，必须为正整数。
    if "maxrss_kib" in fields and not matches(fields["maxrss_kib"], r"[1-9][0-9]*"):
        failures.append("maxrss_kib")
    if "error" in fields or "step" in fields or not audit_ok(fields):
        failures.append("error")
    return failures


def audit(report, large=False, huge=False, expected_run=None):
    """仅检查报告内部一致性。JSON 本身无法证明设备身份或替代签名验证。"""
    passed, failed = [], {}

    def check(label, ok):
        if ok:
            passed.append(label)
        else:
            failed[label] = ["missing_or_invalid"]

    if not isinstance(report, dict):
        report = {}
    schema = report.get("schema", 1)
    if type(schema) is not int or not 1 <= schema <= CURRENT_SCHEMA:
        schema = None
    has_har = "har_sha256" in report or "har_native_verified" in report
    check("schema", schema is not None and (not has_har or schema >= 4))
    run = report.get("run")
    valid_run = matches(run, r"[0-9a-f]{32}")
    check("run", valid_run and (expected_run is None or expected_run == run))
    check("status", report.get("status") == "PASS" and "error" not in report)
    check("audit", audit_ok(report))
    check("signature_verified", report.get("signature_verified") is True)
    check("installed_by_runner", report.get("installed_by_runner") is True)
    check("local_hap_sha256", matches(report.get("local_hap_sha256"), r"[0-9a-f]{64}"))
    if schema is not None and schema >= 4:
        check("har_sha256", matches(report.get("har_sha256"), r"[0-9a-f]{64}"))
        check("har_native_verified", report.get("har_native_verified") is True)
    check("rustfs_version", matches(report.get("rustfs_version"), r"[0-9]+\.[0-9]+\.[0-9]+"))
    check("build", (report.get("build") == "SKIPPED" and "build_exit" not in report) or
          (report.get("build") == "PASS" and type(report.get("build_exit")) is int and report["build_exit"] == 0))
    rows = report.get("stages")
    if not isinstance(rows, list):
        rows = []
    names = [row.get("stage") if isinstance(row, dict) else None for row in rows]
    # 命令行指定最低覆盖范围，报告中额外出现的大文件阶段也要逐项审核。
    scope = report.get("scope", "base")
    check("scope", scope in ("base", "large", "huge"))
    huge = huge or "huge" in names or scope == "huge"
    large = large or huge or "large" in names or scope == "large"
    optional = {"large": large, "huge": huge}
    required = [name for name in RULES if STAGE_MIN_SCHEMA.get(name, 1) <= (schema or 1)
                and optional.get(name, True)]
    check("stage_order", names == required)
    for stage in required:
        records = [row for row, name in zip(rows, names) if name == stage]
        errors = evidence(stage, records[0], schema) if len(records) == 1 else ["missing_or_duplicate"]
        if errors:
            failed[stage] = errors
        else:
            passed.append(stage)

    # 单项测试保留其原始范围，不能因审核失败被误读为一份基础回归报告。
    reviewed = scope if scope in ("small", "multipart") else "huge" if huge else "large" if large else "base"
    return {"status": "FAIL" if failed else "PASS", "run": run if valid_run else None,
            "schema": schema, "scope": reviewed,
            "passed": passed, "failed": failed}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("report", help="report JSON path or its 32-character run ID")
    parser.add_argument("--large", action="store_true", help="require 200 MiB evidence")
    parser.add_argument("--huge", action="store_true", help="require 200 MiB and 2049 MiB evidence")
    args = parser.parse_args()
    path = RUNS / (args.report + ".json") if matches(args.report, r"[0-9a-f]{32}") else Path(args.report)
    expected = path.stem if matches(path.stem, r"[0-9a-f]{32}") else None
    try:
        report = json.loads(path.read_text(encoding="utf-8"), object_pairs_hook=unique)
    except (OSError, ValueError, RecursionError):
        print(json.dumps({"status": "FAIL", "passed": [], "failed": {"report": ["unreadable_or_invalid"]}}))
        return 2
    result = audit(report, args.large, args.huge, expected)
    print("PASS", ", ".join(result["passed"]) or "-", file=sys.stderr)
    for name, reasons in result["failed"].items():
        print("FAIL", name, ", ".join(reasons), file=sys.stderr)
    print(json.dumps(result, indent=2))
    return int(result["status"] != "PASS")


if __name__ == "__main__":
    sys.exit(main())

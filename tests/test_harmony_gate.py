"""审核规则的离线测试无需手机、网络和应用签名。"""
import importlib.util
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

SOURCE = Path(__file__).resolve().parents[1] / "scripts/harmony-gate.py"
spec = importlib.util.spec_from_file_location("gate", SOURCE)
gate = importlib.util.module_from_spec(spec)
spec.loader.exec_module(gate)

# 单独维护期望值，避免审核规则本身的错误被测试复用。
DETAILS = {
    "roundtrip": "bytes=65536 anonymous=403 deleted=404 offset64=1 sts=1 maxrss_kib=87052",
    "upload1": "confirmed=1 bytes=5242880 interrupted=1",
    "upload2": "reused=1 sent=2,3 pages=3 peak=2 overlap_us=162214 sts=1 maxrss_kib=86476",
    "download1": "confirmed=1,3 missing=2 bytes=8388608 sts=1 maxrss_kib=100328",
    "download2": "repaired=2 verified=13631488 changed=412 rejected=200 sts=1 maxrss_kib=87480",
    "abort": "serial=2 peak=1 aborted=204 listed=404 sts=1 maxrss_kib=89244",
    "large": "verified=209715200 parts=25 peak=1 sts=1 maxrss_kib=89912",
    "huge": "verified=2148532224 parts=257 peak=1 sts=1 maxrss_kib=90502",
    "cleanup": "deleted=404 maxrss_kib=81212",
}
STORE_DETAILS = {
    "store1": "isolated=1 confirmed=5242880 duplicate=1 rollback=1",
    "store2": "reopened=1 stale=1 pending=1 isolated=1",
    "store3": "acknowledged=1 idempotent=1 isolated=1",
}
MULTIPART_DETAILS = {
    "mpup1": "bytes=5242880 sent=1 reused=0 complete=0 peak=1 sts=1",
    "mpup2": "bytes=13631488 sent=2 reused=1 complete=1 peak=2 sts=1",
    "mpdown1": "bytes=5242880 sent=1 reused=0 complete=0 peak=1 sts=1",
    "mpdown2": "bytes=13631488 sent=2 reused=1 complete=1 peak=2 sts=1 verified=13631488 ack=2",
    "mpcontrol": "paused=2 resumed=2 canceled=2 cleaned=2 protected=1 uncertain=1 sts=1",
    "mpverify": "reused=3 sent=0 verified=13631488 ack=1 sts=1",
    "mpfault": ("ignored=1 expired=2 denied=1 drop=1 recovered=3 renewed=3 "
                "refreshes=1 verified=13631488 busy=1 closed=1 sts=1"),
}
PROGRESS = {
    "small": "callbacks=5 final=2",
    "mpup1": "callbacks=2 initial=0",
    "mpup2": "callbacks=4 initial=5242880 final=1",
    "mpdown1": "callbacks=2 initial=0",
    "mpdown2": "callbacks=4 initial=5242880 final=1",
    "mpfault": "progress=1 unsubscribed=1",
}


def example(**overrides):
    report = dict(status="PASS", run="a" * 32, local_hap_sha256="b" * 64, rustfs_version="1.1.0",
                  build="SKIPPED", installed_by_runner=True, signature_verified=True,
                  stages=[dict(stage=name, status="PASS", detail=text) for name, text in DETAILS.items()])
    report.update(overrides)
    return report


def example_v2():
    report = example(schema=2)
    rows = report["stages"]
    rows[3]["detail"] += " peak=2"
    rows[4]["detail"] += " missing_refetch=3"
    rows[6]["detail"] += " retry_count=0"
    rows[7]["detail"] += " retry_count=2 high_offset=1"
    rows[5:5] = [
        dict(stage="faults", status="PASS", detail="reused=3 repaired=1,2 verified=13631488 sts=1 recovered_complete=1"),
        dict(stage="refresh", status="PASS", detail="workers=2 refreshes=1 stale=1 refused=1 sts=1"),
    ]
    return report


def example_v3():
    report = example_v2()
    report["schema"] = 3
    rows = report["stages"]
    abort = next(i for i, row in enumerate(rows) if row["stage"] == "abort")
    rows[abort]["detail"] += " blocked=1"
    next(row for row in rows if row["stage"] == "download2")["detail"] += " enospc=1 sync_error=1"
    rows[abort:abort] = [
        dict(stage="pause", status="PASS", detail="confirmed=1 paused=1 stale=1 sts=1"),
        dict(stage="resume", status="PASS", detail="resumed=1 repaired=2 canceled=1 stale=1 listed=404 sts=1"),
    ]
    return report


def example_v4():
    report = example_v3()
    report.update(schema=4, har_sha256="1c" * 32, har_native_verified=True)
    rows = report["stages"]
    start = next(i for i, row in enumerate(rows) if row["stage"] == "abort") + 1
    rows[start:start] = [dict(stage=name, status="PASS", detail=text) for name, text in STORE_DETAILS.items()]
    return report


def example_v7():
    report = example_v4()
    report["schema"] = 7
    rows = report["stages"]
    stages = {row["stage"]: row for row in rows}
    rows.insert(rows.index(stages["abort"]), dict(stage="identity", status="PASS",
                detail="known_digest=1 reopened=1 changed_same_size=1 nonseekable=1"))
    rows.insert(rows.index(stages["store1"]), dict(stage="reconnect", status="PASS",
                detail="refused=1 verified=5242880 retry_count=1 sts=1 tunnel_restored=1"))
    stages["download2"]["detail"] += " durable=1 published=1 reset_epoch=3"
    stages["store3"]["detail"] += " download_ack=1"
    stages["large"]["detail"] += " limit_bytes=16777216 after_limit=1"
    return report


def example_v9():
    report = example_v7()
    report["schema"] = 9
    rows = report["stages"]
    index = next(i for i, row in enumerate(rows) if row["stage"] == "store1")
    extra = {"small": "bytes=65536 stale=1 unchanged=1 sts=1", **MULTIPART_DETAILS}
    rows[index:index] = [dict(stage=name, status="PASS", detail=text) for name, text in extra.items()]
    return report


def example_v10():
    report = example_v9()
    report["schema"] = 10
    for row in report["stages"]:
        if row["stage"] in PROGRESS:
            row["detail"] += " " + PROGRESS[row["stage"]]
    return report


class GateTests(unittest.TestCase):
    def test_schema_ten_uses_progress_for_all_scopes_and_keeps_previous_checks(self):
        report = example_v10()
        for scope, omit in (("huge", ()), ("large", ("huge",)), ("base", ("huge", "large"))):
            report["scope"] = scope
            report["stages"] = [r for r in report["stages"] if r["stage"] not in omit]
            review = gate.audit(report)
            self.assertEqual((review["status"], review["scope"], review["schema"]), ("PASS", scope, 10))
        row = next(r for r in report["stages"] if r["stage"] == "mpdown2")
        row["detail"] = row["detail"].replace("ack=2", "ack=1")
        self.assertIn("ack", gate.audit(report)["failed"]["mpdown2"])

    def test_schema_ten_progress_must_be_exact_and_at_the_end(self):
        report = example_v10()
        for row in report["stages"]:
            stage = row["stage"]
            if stage not in PROGRESS:
                row["detail"] += " callbacks=2"
                self.assertIn("unexpected_fields", gate.audit(report)["failed"][stage])
                row["detail"] = row["detail"].removesuffix(" callbacks=2")
                continue
            detail = row["detail"]
            suffix = PROGRESS[stage]
            for token in suffix.split():
                key, value = token.split("=")
                for replacement in ("", key + "=9", key + "=0" + value, key + "=1.0"):
                    with self.subTest(stage=stage, replacement=replacement):
                        row["detail"] = detail.replace(token, replacement)
                        self.assertIn(key, gate.audit(report)["failed"][stage])
                row["detail"] = detail + " " + token
                self.assertIn("detail", gate.audit(report)["failed"][stage])
            base = detail.removesuffix(" " + suffix)
            for misplaced in (suffix + " " + base, base + " " + " ".join(reversed(suffix.split()))):
                row["detail"] = misplaced
                self.assertIn("progress_order", gate.audit(report)["failed"][stage])
            row["detail"] = detail

    def test_schema_ten_progress_cannot_be_downgraded_or_inferred_from_schema_nine(self):
        report = example_v10()
        report["schema"] = 9
        failed = gate.audit(report)["failed"]
        for name in PROGRESS:
            self.assertIn("schema", failed[name])
        report = example_v9()
        report["schema"] = 10
        self.assertEqual(set(gate.audit(report)["failed"]), set(PROGRESS))

    def test_archived_schema_nine_large_report_still_passes(self):
        path = SOURCE.parents[1] / "docs/evidence/1df5d6d7537bfa2145b987ed81a4aa7a.json"
        report = json.loads(path.read_text(encoding="utf-8"), object_pairs_hook=gate.unique)
        review = gate.audit(report, large=True, expected_run=path.stem)
        self.assertEqual((review["status"], review["schema"], review["scope"]), ("PASS", 9, "large"))

    def test_schema_nine_multipart_order_coverage_and_downgrade(self):
        report = example_v9()
        self.assertEqual(gate.audit(report, huge=True)["status"], "PASS")
        rows = [row for row in report["stages"] if row["stage"] not in ("large", "huge")]
        report["stages"] = rows
        self.assertEqual(gate.audit(report)["status"], "PASS")
        first = next(i for i, row in enumerate(rows) if row["stage"] == "mpup1")
        for i in range(first - 1, first + len(MULTIPART_DETAILS)):
            rows[i], rows[i + 1] = rows[i + 1], rows[i]
            self.assertIn("stage_order", gate.audit(report)["failed"])
            rows[i], rows[i + 1] = rows[i + 1], rows[i]
        for name in MULTIPART_DETAILS:
            report["stages"] = [row for row in rows if row["stage"] != name]
            self.assertIn(name, gate.audit(report)["failed"])
        report.update(stages=rows, schema=8)
        self.assertIn("stage_order", gate.audit(report)["failed"])
        report["stages"] = [row for row in rows if row["stage"] not in MULTIPART_DETAILS]
        self.assertEqual(gate.audit(report)["status"], "PASS")

    def test_schema_nine_checks_every_multipart_metric(self):
        report = example_v9()
        for row in report["stages"]:
            name = row["stage"]
            if name not in MULTIPART_DETAILS:
                continue
            detail = row["detail"]
            for token in detail.split():
                key, value = token.split("=")
                for replacement in ("", key + "=0" if value != "0" else key + "=1"):
                    with self.subTest(stage=name, key=key, replacement=replacement):
                        row["detail"] = detail.replace(token, replacement)
                        self.assertIn(key, gate.audit(report)["failed"][name])
            for suffix in (" ack=2", " sts=1", " unknown=1"):
                row["detail"] = detail + suffix
                self.assertIn(name, gate.audit(report)["failed"])
            row["detail"] = detail
            row["status"] = "READY"
            self.assertIn(name, gate.audit(report)["failed"])
            row["status"] = "PASS"

    def test_partial_scope_never_counts_as_full_even_with_all_stages(self):
        report = example_v9()
        for scope in ("small", "multipart"):
            report["scope"] = scope
            result = gate.audit(report)
            self.assertEqual(result["scope"], scope)
            self.assertEqual(result["status"], "FAIL")
            self.assertIn("scope", result["failed"])

    def test_schema_eight_requires_small_after_reconnect_before_store(self):
        report = example_v7()
        self.assertEqual(gate.audit(report)["status"], "PASS")
        report["schema"] = 8
        self.assertIn("small", gate.audit(report)["failed"])
        rows = report["stages"]
        index = next(i for i, r in enumerate(rows) if r["stage"] == "store1")
        detail = "bytes=65536 stale=1 unchanged=1 sts=1"
        small = dict(stage="small", status="PASS", detail=detail)
        rows.insert(index, small)
        self.assertEqual(gate.audit(report, huge=True)["status"], "PASS")
        for token in detail.split():
            key = token.split("=")[0]
            for replacement in ("", key + "=0"):
                with self.subTest(key=key, replacement=replacement):
                    small["detail"] = detail.replace(token, replacement)
                    self.assertIn(key, gate.audit(report)["failed"]["small"])
        small["detail"] = detail
        for neighbor in (index - 1, index + 1):
            rows[index], rows[neighbor] = rows[neighbor], rows[index]
            self.assertIn("stage_order", gate.audit(report)["failed"])
            rows[index], rows[neighbor] = rows[neighbor], rows[index]
        report["schema"] = 7
        self.assertIn("stage_order", gate.audit(report)["failed"])

    def test_schema_five_requires_full_identity_checks(self):
        report = example_v4()
        report["schema"] = 5
        self.assertIn("identity", gate.audit(report)["failed"])
        rows = report["stages"]
        position = next(i for i, row in enumerate(rows) if row["stage"] == "abort")
        row = dict(stage="identity", status="PASS",
                   detail="known_digest=1 reopened=1 changed_same_size=1 nonseekable=1")
        rows.insert(position, row)
        self.assertEqual(gate.audit(report)["status"], "PASS")
        report["schema"] = 6
        self.assertIn("download_ack", gate.audit(report)["failed"]["store3"])
        self.assertIn("durable", gate.audit(report)["failed"]["download2"])
        next(r for r in rows if r["stage"] == "download2")["detail"] += " durable=1 published=1 reset_epoch=3"
        next(r for r in rows if r["stage"] == "store3")["detail"] += " download_ack=1"
        self.assertIn("limit_bytes", gate.audit(report)["failed"]["large"])
        next(r for r in rows if r["stage"] == "large")["detail"] += " limit_bytes=16777216 after_limit=1"
        self.assertEqual(gate.audit(report)["status"], "PASS")
        report["schema"] = 7
        self.assertIn("reconnect", gate.audit(report)["failed"])
        position = next(i for i, r in enumerate(rows) if r["stage"] == "store1")
        retry = dict(stage="reconnect", status="PASS", detail="refused=1 verified=5242880 retry_count=1 sts=1")
        rows.insert(position, retry)
        self.assertIn("tunnel_restored", gate.audit(report)["failed"]["reconnect"])
        retry["detail"] += " tunnel_restored=1"
        self.assertEqual(gate.audit(report)["status"], "PASS")
        row["detail"] = row["detail"].replace("changed_same_size=1", "changed_same_size=0")
        self.assertIn("changed_same_size", gate.audit(report)["failed"]["identity"])

    def test_schema_four_requires_stores_in_order_for_every_scope(self):
        report = example_v4()
        rows = report["stages"]
        self.assertEqual(gate.audit(report, huge=True)["status"], "PASS")
        start = next(i for i, row in enumerate(rows) if row["stage"] == "store1")
        for i in range(start - 1, start + 3):
            rows[i], rows[i + 1] = rows[i + 1], rows[i]
            self.assertIn("stage_order", gate.audit(report)["failed"])
            rows[i], rows[i + 1] = rows[i + 1], rows[i]
        report["stages"] = [r for r in rows if r["stage"] != "huge"]
        self.assertEqual(gate.audit(report, large=True)["status"], "PASS")
        base = [r for r in rows if r["stage"] not in {"large", "huge"}]
        report["stages"] = base
        self.assertEqual(gate.audit(report)["status"], "PASS")
        for name in STORE_DETAILS:
            report["stages"] = [r for r in base if r["stage"] != name]
            self.assertIn(name, gate.audit(report)["failed"])

    def test_schema_four_checks_store_and_inherited_metrics(self):
        metrics = dict(STORE_DETAILS, download2="enospc=1", abort="blocked=1",
                       resume="listed=404", huge="high_offset=1 retry_count=2")
        for stage, tokens in metrics.items():
            for token in tokens.split():
                key = token.split("=")[0]
                for replacement in ("", key + "=-1"):
                    with self.subTest(stage=stage, key=key, replacement=replacement):
                        report = example_v4()
                        row = next(r for r in report["stages"] if r["stage"] == stage)
                        row["detail"] = row["detail"].replace(token, replacement)
                        self.assertIn(key, gate.audit(report)["failed"][stage])

    def test_schema_four_requires_har_and_signed_hap(self):
        for key, invalid in {
            "har_sha256": (None, "A" * 64, "a" * 63, "a" * 65, "g" * 64, 123),
            "har_native_verified": (None, False, 1, "true"),
            "signature_verified": (False,),
            "local_hap_sha256": ("",),
        }.items():
            report = example_v4()
            del report[key]
            self.assertIn(key, gate.audit(report)["failed"])
            for value in invalid:
                with self.subTest(key=key, value=value):
                    report[key] = value
                    self.assertIn(key, gate.audit(report)["failed"])

    def test_schema_four_cannot_be_downgraded(self):
        report = example_v4()
        report["schema"] = 3
        self.assertIn("stage_order", gate.audit(report)["failed"])
        report["stages"] = [r for r in report["stages"] if r["stage"] not in STORE_DETAILS]
        for key in ("har_sha256", "har_native_verified"):
            self.assertIn("schema", gate.audit(report)["failed"])
            del report[key]
        self.assertEqual(gate.audit(report)["status"], "PASS")

    def test_schema_three_requires_pause_and_resume_in_order(self):
        report = example_v3()
        self.assertEqual(gate.audit(report, huge=True)["status"], "PASS")
        rows = report["stages"] = [r for r in report["stages"] if r["stage"] not in {"large", "huge"}]
        self.assertEqual(gate.audit(report)["status"], "PASS")
        pause = next(i for i, row in enumerate(rows) if row["stage"] == "pause")
        for i in (pause - 1, pause, pause + 1):
            rows[i], rows[i + 1] = rows[i + 1], rows[i]
            self.assertIn("stage_order", gate.audit(report)["failed"])
            rows[i], rows[i + 1] = rows[i + 1], rows[i]
        for name in ("pause", "resume"):
            report["stages"] = [r for r in rows if r["stage"] != name]
            self.assertIn(name, gate.audit(report)["failed"])

    def test_schema_three_checks_pause_cancel_errors_and_inherited_metrics(self):
        for stage, tokens in {
            "pause": "confirmed=1 paused=1 stale=1 sts=1",
            "resume": "resumed=1 repaired=2 canceled=1 stale=1 listed=404 sts=1",
            "abort": "blocked=1",
            "download2": "enospc=1 sync_error=1 missing_refetch=3",
            "download1": "peak=2",
            "faults": "recovered_complete=1",
            "huge": "retry_count=2 high_offset=1",
        }.items():
            for token in tokens.split():
                key = token.split("=")[0]
                for replacement in ("", key + "=-1"):
                    with self.subTest(stage=stage, key=key, replacement=replacement):
                        report = example_v3()
                        row = next(r for r in report["stages"] if r["stage"] == stage)
                        row["detail"] = row["detail"].replace(token, replacement)
                        self.assertIn(key, gate.audit(report)["failed"][stage])

    def test_schema_three_evidence_cannot_be_downgraded(self):
        report = example_v3()
        report["schema"] = 2
        self.assertIn("stage_order", gate.audit(report)["failed"])
        report["stages"] = [r for r in report["stages"] if r["stage"] not in {"pause", "resume"}]
        failed = gate.audit(report)["failed"]
        self.assertIn("schema", failed["abort"])
        self.assertIn("schema", failed["download2"])

    def test_schema_two_requires_missing_refetch_and_ordered_faults_and_refresh(self):
        self.assertEqual(gate.audit(example())["schema"], 1)
        report = example(schema=2)
        failed = gate.audit(report)["failed"]
        self.assertIn("missing_refetch", failed["download2"])
        self.assertIn("faults", failed)
        self.assertIn("refresh", failed)
        report = example_v2()
        rows = report["stages"]
        self.assertEqual(gate.audit(report, huge=True)["status"], "PASS")
        rows[5], rows[6] = rows[6], rows[5]
        self.assertIn("stage_order", gate.audit(report)["failed"])
        rows[5], rows[6] = rows[6], rows[5]
        rows[5]["detail"] = rows[5]["detail"].replace("repaired=1,2", "repaired=2")
        rows[6]["detail"] = rows[6]["detail"].replace("refreshes=1", "refreshes=2")
        failed = gate.audit(report)["failed"]
        self.assertIn("repaired", failed["faults"])
        self.assertIn("refreshes", failed["refresh"])
        for invalid in (0, 11, "2", True, None):
            self.assertIn("schema", gate.audit(example(schema=invalid))["failed"])

    def test_schema_two_evidence_cannot_be_downgraded(self):
        for schema in (None, 1):
            report = example_v2()
            if schema is None:
                del report["schema"]
            else:
                report["schema"] = schema
            self.assertEqual(gate.audit(report)["status"], "FAIL")
            report["stages"] = [r for r in report["stages"] if r["stage"] not in {"faults", "refresh"}]
            self.assertIn("download1", gate.audit(report)["failed"])
        for failure in ("FAIL", {"status": "FAIL"}, {"status": "PASS", "failed": {"large": ["bytes"]}}):
            self.assertIn("audit", gate.audit(example(audit=failure))["failed"])

    def test_schema_two_concurrency_recovery_retry_counts_and_high_offset(self):
        for name, token in [("download1", "peak=2"), ("faults", "recovered_complete=1"),
                            ("large", "retry_count=0"), ("huge", "retry_count=2"),
                            ("huge", "high_offset=1")]:
            key = token.split("=")[0]
            for replacement in ("", key + "=-1", key + "=0.5"):
                with self.subTest(name=name, replacement=replacement):
                    report = example_v2()
                    row = next(r for r in report["stages"] if r["stage"] == name)
                    row["detail"] = row["detail"].replace(token, replacement)
                    self.assertIn(key, gate.audit(report)["failed"][name])

    def test_unknown_malformed_or_duplicated_stages_are_rejected(self):
        for extra in (None, {}, {"stage": ["x"]}, dict(stage="new_stage", status="PASS"),
                      dict(stage="large", status="PASS", detail=DETAILS["large"])):
            report = example()
            report["stages"].insert(1, extra)
            self.assertIn("stage_order", gate.audit(report)["failed"])

    def test_historical_schema_one_and_reported_scope(self):
        report = example(build="PASS", build_exit=0)
        for args in ({}, {"large": True}, {"huge": True}):
            result = gate.audit(report, **args)
            self.assertEqual(result["status"], "PASS")
            self.assertEqual(result["scope"], "huge")
            self.assertIn("huge", result["passed"])

    def test_base_audit_checks_all_reported_stages(self):
        report = example()
        report["stages"] = [s for s in report["stages"] if s["stage"] != "large"]
        self.assertIn("large", gate.audit(report)["failed"])
        report["stages"] = [s for s in report["stages"] if s["stage"] != "huge"]
        self.assertEqual(gate.audit(report)["scope"], "base")
        self.assertEqual(gate.audit(report)["status"], "PASS")
        self.assertIn("large", gate.audit(report, large=True)["failed"])
        self.assertIn("large", gate.audit(report, huge=True)["failed"])
        report["scope"] = "huge"
        self.assertIn("huge", gate.audit(report)["failed"])
        report = example()
        report["stages"][-2]["detail"] = DETAILS["large"]
        self.assertIn("huge", gate.audit(report, large=True)["failed"])
        self.assertIn("huge", gate.audit(report, huge=True)["failed"])
        report["stages"][-3]["status"] = "FAIL"
        self.assertIn("large", gate.audit(report)["failed"])
        self.assertIn("huge", gate.audit(report)["failed"])

    def test_pass_without_evidence_is_rejected(self):
        report = example()
        for row in report["stages"]:
            del row["detail"]
        self.assertEqual(set(gate.audit(report, huge=True)["failed"]), set(DETAILS))
        for missing in ("signature_verified", "installed_by_runner", "local_hap_sha256", "rustfs_version"):
            report = example()
            del report[missing]
            self.assertIn(missing, gate.audit(report)["failed"])
        self.assertIn("signature_verified", gate.audit(example(signature_verified=1))["failed"])
        self.assertIn("build", gate.audit(example(build="PASS", build_exit=1))["failed"])
        self.assertIn("status", gate.audit(example(status="FAIL"))["failed"])

    def test_self_reported_pass_cannot_hide_inconsistent_metrics(self):
        for stage, token in [("roundtrip", "anonymous=403"), ("upload1", "interrupted=1"),
                             ("upload2", "peak=2"), ("upload2", "overlap_us=162214"),
                             ("upload2", "pages=3"), ("download1", "bytes=8388608"),
                             ("download2", "changed=412"), ("download2", "rejected=200"),
                             ("abort", "peak=1"), ("large", "sts=1"), ("huge", "parts=257"),
                             ("cleanup", "deleted=404")]:
            with self.subTest(stage=stage, token=token):
                report = example()
                key = token.split("=")[0]
                row = next(s for s in report["stages"] if s["stage"] == stage)
                row["detail"] = row["detail"].replace(token, key + "=0")
                self.assertIn(key, gate.audit(report, huge=True)["failed"][stage])

    def test_missing_cleanup_duplicate_reordered_or_failing_stage(self):
        rows = example()["stages"]
        self.assertIn("cleanup", gate.audit(example(stages=rows[:-1]))["failed"])
        self.assertIn("stage_order", gate.audit(example(stages=list(reversed(rows))))["failed"])
        self.assertIn("upload1", gate.audit(example(stages=rows + [rows[1]]))["failed"])
        rows[1]["detail"] += " interrupted=1"
        rows[2]["status"] = "FAIL"
        failed = gate.audit(example(stages=rows))["failed"]
        self.assertIn("upload1", failed)
        self.assertIn("upload2", failed)

    def test_cli_outputs_json_and_rejects_invalid_or_mismatched_reports(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / ("a" * 32 + ".json")
            for text, expected in [(json.dumps(example()), 0), (json.dumps(example(run="c" * 32)), 1),
                                   ('{"status":"PASS","status":"FAIL"}', 2), ('{', 2)]:
                path.write_text(text)
                result = subprocess.run([sys.executable, str(SOURCE), str(path), "--huge"],
                                        capture_output=True, text=True)
                self.assertEqual(result.returncode, expected)
                self.assertEqual(json.loads(result.stdout)["status"], "PASS" if expected == 0 else "FAIL")


if __name__ == "__main__":
    unittest.main()

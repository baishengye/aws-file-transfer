"""离线复核已保存的真机报告，失败案例也要保持原有结论。"""
import json
from pathlib import Path
import re
import runpy
import unittest

ROOT = Path(__file__).resolve().parents[1]
RUNNER = runpy.run_path(str(ROOT / "scripts/test-harmony.py"))
GATE = RUNNER["GATE"]


class ArchivedEvidence(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.reports = {f.stem: json.loads(f.read_text(), object_pairs_hook=GATE["unique"])
                       for f in (ROOT / "docs/evidence").glob("*.json")}

    def test_archived_results_still_audit_at_recorded_scope(self):
        self.assertTrue(self.reports)
        for run, report in self.reports.items():
            with self.subTest(run=run):
                self.assertEqual(report["run"], run)
                review = GATE["audit"](report, expected_run=run)
                self.assertEqual(review["status"], report["status"])
                if report["status"] == "FAIL":
                    failures = [r["stage"] for r in report["stages"] if r["status"] == "FAIL"]
                    self.assertTrue(failures)
                    self.assertTrue(set(failures).issubset(review["failed"]))

    def test_archives_keep_only_diagnostic_metadata_and_filtered_counters(self):
        allowed = set(("schema run source_sha256 signature_verified hdc stages reconnections model "
                       "local_hap_sha256 build_exit status end_utc audit scope api rustfs_version har_sha256 "
                       "build start_utc build_seconds installed_by_runner har_native_verified").split())
        for run, report in self.reports.items():
            with self.subTest(run=run):
                self.assertTrue(report.keys() <= allowed)
                for key in ("model", "hdc", "api", "rustfs_version"):
                    self.assertTrue(re.fullmatch(r"[a-zA-Z0-9_ .:()\-]{1,70}", report.get(key, "unknown")))
                for digest in ("local_hap_sha256", "source_sha256", "har_sha256"):
                    if digest in report:
                        self.assertTrue(re.fullmatch("[0-9a-f]{64}", report[digest]))
                for row in report["stages"]:
                    self.assertTrue(row.keys() <= {"seconds", "stage", "status", "error", "start_utc", "detail"})
                    self.assertIn(row["stage"], GATE["RULES"])
                    if "error" in row:
                        self.assertTrue(row["error"] in {"stage timeout", "hdc command failed"})
                    detail = row.get("detail", "")
                    # 检查不通过时也不要把原始字段写进持续集成日志。
                    self.assertTrue(RUNNER["sanitized"](detail) == detail)

"""双后端的验收条件和失败清理。这里不会启动设备、编译器或数据库。"""
import json
from pathlib import Path
import runpy
import tempfile
import unittest
from unittest.mock import Mock

ROOT = Path(__file__).resolve().parents[1]
HOST = runpy.run_path(str(ROOT / "scripts/test-harmony-host.py"))
API = runpy.run_path(str(ROOT / "docs/generate-api.py"))


def pair():
    rows = []
    for i, backend in enumerate(("sqlite", "sqlcipher")):
        stages = [dict(stage=s, status="PASS", detail=HOST["expected"](backend, s))
                  for s in ("host1", "host2", "hostclean")]
        rows.append(dict(backend=backend, build="PASS", status="PASS", stages=stages, build_exit=0,
                         host_sha256=str(1+i)*64, local_hap_sha256=str(3+i)*64,
                         core_sha256="5"*64, source_sha256="6"*64, har_sha256="7"*64,
                         signature_verified=True, har_native_verified=True, host_verified=True,
                         installed_by_runner=True))
    return dict(schema=1, run="c"*32, status="PASS", sqlite_source_sha256=HOST["SQLITE_SHA"],
                sqlcipher_source_sha256=HOST["CIPHER_SHA"], host_crypto_sha256="8"*64, backends=rows)


class HostTests(unittest.TestCase):
    def test_two_backends_same_core_source_and_archive(self):
        self.assertTrue(HOST["audit"](pair()))
        for field in ("core_sha256", "source_sha256", "har_sha256", "host_sha256", "local_hap_sha256"):
            report = pair()
            a, b = report["backends"]
            b[field] = a[field] if a[field] != b[field] else "a"*64
            self.assertFalse(HOST["audit"](report), field)

    def test_requires_both_signed_hosts_and_correct_key_evidence(self):
        for field in ("signature_verified", "host_verified", "installed_by_runner", "har_native_verified"):
            report = pair()
            report["backends"][1][field] = False
            self.assertFalse(HOST["audit"](report))
        report = pair()
        report["backends"][1]["stages"][1]["detail"] = "backend=1 reopened=1 integrity=1 key_checked=0"
        self.assertFalse(HOST["audit"](report))
        report["backends"].pop()
        self.assertFalse(HOST["audit"](report))

    def test_failure_still_cleans_up_only_the_run(self):
        device = Mock()
        device.stage.side_effect = [("FAIL", "step=host_open"), ("PASS", "")]
        row = dict(backend="sqlite", stages=[])
        self.assertFalse(HOST["exercise"](device, "a"*32, row))
        self.assertEqual([r["stage"] for r in row["stages"]], ["host1", "hostclean"])

    def test_staging_never_overwrites_developer_files(self):
        with tempfile.TemporaryDirectory() as d:
            target, binary = Path(d)/"target", Path(d)/"lib"
            binary.write_bytes(b"host")
            with self.assertRaises(RuntimeError), HOST["staged"](binary, target):
                raise RuntimeError()
            self.assertFalse(target.exists())
            target.write_bytes(b"existing")
            with self.assertRaises(FileExistsError), HOST["staged"](binary, target):
                self.fail("existing target must be preserved")
            self.assertEqual(target.read_bytes(), b"existing")

    def test_published_host_evidence(self):
        for path in (ROOT / "docs/host-evidence").glob("*.json"):
            report = json.loads(path.read_text())
            self.assertEqual(report["run"], path.stem)
            self.assertTrue(HOST["audit"](report))

    def test_chinese_api_reference_matches_headers_and_arkts(self):
        self.assertEqual(API["generate"](), API["OUTPUT"].read_text())
        with self.assertRaises(ValueError):
            API["render"]("示例。\n * @param old 原参数。", ["new"])

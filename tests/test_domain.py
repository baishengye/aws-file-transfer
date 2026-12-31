"""在真机回归前离线检查恢复规则与凭证刷新。"""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


class DomainContract(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        work = ROOT / ".work"
        work.mkdir(exist_ok=True)
        temp = tempfile.TemporaryDirectory(prefix="domain-", dir=work)
        cls.addClassCleanup(temp.cleanup)
        cls.exe = Path(temp.name) / "contract"
        subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-pthread",
                        "-I", str(ROOT / "src"), "-I", str(ROOT / "probes/harmony"),
                        str(ROOT / "tests/domain_contract.cpp"), "-o", str(cls.exe)],
                       cwd=temp.name, env=dict(os.environ, TMPDIR=temp.name), check=True, timeout=90)

    def exercise(self, case):
        subprocess.run([str(self.exe), case], cwd=self.exe.parent, check=True, timeout=10)

    def test_part_sizes_and_64_bit_boundary(self):
        self.exercise("parts")

    def test_range_requires_exact_status_version_length_and_bounds(self):
        self.exercise("ranges")

    def test_upload_reconciles_only_confirmed_remote_matches(self):
        self.exercise("upload")

    def test_download_requires_receipts_even_at_final_length(self):
        self.exercise("download")

    def test_pause_cancel_reopen_and_stale_receipts(self):
        self.exercise("control")

    def test_concurrent_expiry_denial_target_change_and_stop(self):
        self.exercise("credentials")

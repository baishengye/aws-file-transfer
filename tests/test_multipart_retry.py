"""分片请求故障恢复，离线验证操作白名单、响应码、限流和退避预算。"""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class MultipartRetryTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        work = ROOT / ".work"
        work.mkdir(exist_ok=True)
        temp = tempfile.TemporaryDirectory(prefix="multipart-retry-", dir=work)
        cls.addClassCleanup(temp.cleanup)
        cls.exe = Path(temp.name) / "contract"
        subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                        "-I", str(ROOT / "src"), str(ROOT / "tests/multipart_retry_contract.cpp"),
                        "-o", str(cls.exe)], cwd=temp.name, env=dict(os.environ, TMPDIR=temp.name),
                       check=True, timeout=90)

    def exercise(self, case):
        subprocess.run([str(self.exe), case], cwd=self.exe.parent, check=True, timeout=10)

    def test_only_repeatable_multipart_operations(self):
        self.exercise("operations")

    def test_http_status_takes_priority_over_crt_error(self):
        self.exercise("status")

    def test_interruption_does_not_reuse_a_partial_body(self):
        self.exercise("interrupted")

    def test_honor_bounded_retry_after_or_stop(self):
        self.exercise("throttled")

    def test_backoff_budget_and_expiration_during_wait(self):
        self.exercise("budget")


if __name__ == "__main__":
    unittest.main()

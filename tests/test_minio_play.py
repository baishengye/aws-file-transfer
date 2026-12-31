"""独立编译诊断公共服务协议，使用内存中的请求队列，无网络和设备依赖。"""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


class MinioPlayContract(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        work = ROOT / ".work"
        work.mkdir(exist_ok=True)
        temp = tempfile.TemporaryDirectory(prefix="minio-play-", dir=work)
        cls.addClassCleanup(temp.cleanup)
        cls.exe = Path(temp.name) / "contract"
        cls.compiler = ["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                        "-I", str(ROOT), "-I", str(ROOT / "src"),
                        str(ROOT / "tests/minio_play_contract.cpp")]
        cls.env = dict(os.environ, TMPDIR=temp.name)
        subprocess.run([*cls.compiler, "-DFT_PLAY_DIAGNOSTIC", "-o", str(cls.exe)],
                       cwd=temp.name, env=cls.env, check=True, timeout=90)

    def exercise(self, case):
        subprocess.run([str(self.exe), case], cwd=self.exe.parent, check=True, timeout=10)

    def test_production_build_cannot_include_play(self):
        result = subprocess.run([*self.compiler, "-fsyntax-only"], cwd=self.exe.parent,
                                env=self.env, capture_output=True, text=True, timeout=90)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("MinIO Play is only available in the diagnostic applications", result.stderr)

    def test_invalid_targets_send_nothing(self):
        self.exercise("targets")

    def test_invalid_grants_never_reach_bucket_or_expose_secrets(self):
        self.exercise("grants")

    def test_create_conflict_and_credential_refresh(self):
        self.exercise("create")

    def test_only_this_object_and_bucket_are_removed(self):
        self.exercise("remove")

    def test_abort_and_partial_cleanup_can_be_retried(self):
        self.exercise("retry")


if __name__ == "__main__":
    unittest.main()

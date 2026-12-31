"""在本机用模拟传输实现验证小对象 C 接口的行为。"""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


class SmallObjectTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        work = ROOT / ".work"
        work.mkdir(exist_ok=True)
        build = tempfile.TemporaryDirectory(prefix="small-object-", dir=work)
        cls.addClassCleanup(build.cleanup)
        cls.root = Path(build.name).resolve()
        cls.programs = {}
        for mode, flags in (("default", []), ("probe", ["-DFT_PROBE_LOOPBACK"])):
            exe = cls.root / mode
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", *flags,
                            "-I", str(ROOT / "include"), "-I", str(ROOT / "src"),
                            str(ROOT / "tests/small_object_contract.cpp"),
                            str(ROOT / "src/api/file_transfer_s3.cpp"), "-o", str(exe)],
                           cwd=cls.root, check=True, env=dict(os.environ, TMPDIR=str(cls.root)), timeout=90)
            cls.programs[mode] = exe

    def exercise(self, case):
        for mode, exe in self.programs.items():
            with self.subTest(mode=mode):
                subprocess.run([str(exe), case], cwd=self.root, timeout=15, check=True)

    def test_https_ca_and_explicit_probe_loopback(self):
        self.exercise("endpoints")

    def test_invalid_abi_targets_and_credentials_make_no_request(self):
        self.exercise("invalid")

    def test_put_encoded_path_binary_body_and_borrowed_fd(self):
        self.exercise("put")

    def test_conditional_get_preserves_fd_position(self):
        self.exercise("get")

    def test_empty_objects_reused_etag_and_put_failures(self):
        self.exercise("empty")

    def test_invalid_download_response_never_writes_or_retries(self):
        self.exercise("responses")

    def test_staging_file_must_be_empty_private_and_writable(self):
        self.exercise("staging")

    def test_inclusive_byte_limit_for_both_directions(self):
        self.exercise("limits")


if __name__ == "__main__":
    unittest.main()

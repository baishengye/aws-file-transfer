"""在临时目录独立验证 S3 分片 XML 协议，不链接网络库或访问设备。"""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class MultipartXmlContract(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        work = ROOT / ".work"
        work.mkdir(exist_ok=True)
        temp = tempfile.TemporaryDirectory(prefix="multipart-xml-", dir=work)
        cls.addClassCleanup(temp.cleanup)
        cls.exe = Path(temp.name) / "contract"
        subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                        "-I", str(ROOT / "src"), str(ROOT / "tests/multipart_xml_contract.cpp"),
                        str(ROOT / "src/adapters/aws_crt/multipart_xml.cpp"), "-o", str(cls.exe)],
                       cwd=temp.name, env=dict(os.environ, TMPDIR=temp.name), check=True, timeout=90)

    def exercise(self, case):
        subprocess.run([str(self.exe), case], cwd=self.exe.parent, check=True, timeout=10)

    def test_upload_id_and_entity_encoding(self):
        self.exercise("id")

    def test_etag_and_completion_body(self):
        self.exercise("completion")

    def test_xml_structure_error_envelopes_and_resource_limits(self):
        self.exercise("xml")

    def test_list_sparse_parts_pagination_and_empty_results(self):
        self.exercise("pages")

    def test_list_rejects_invalid_numeric_values_fields_and_receipts(self):
        self.exercise("parts")

    def test_invalid_markers_or_session_do_not_mutate_output(self):
        self.exercise("markers")


if __name__ == "__main__":
    unittest.main()

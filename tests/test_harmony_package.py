import io
import json
import runpy
import tarfile
import tempfile
import unittest
from pathlib import Path

verify = runpy.run_path(str(Path(__file__).resolve().parents[1] / "scripts/package-harmony-har.py"))["verify"]


class PackageIsolation(unittest.TestCase):
    def test_symbol_check_separates_weak_imports_and_versioned_exports(self):
        stats = runpy.run_path(str(Path(__file__).with_name("check_harmony_sqlite_symbols.py")))["stats"]
        row = stats(" U sqlite3_close\n w sqlite3_open_v2\n001 T sqlite3_key_v2@@HOST\n002 T ft_store_get")
        self.assertEqual(row, {"imports": 2, "exports": 1, "key_api_visible": True})
        self.assertEqual(stats("003 T ft_store_get")["exports"], 0)


    def check(self, probe=False, marker=b"", wrong_version=False, extra=False, wrong_mode=False):
        with tempfile.TemporaryDirectory() as temp:
            folder = Path(temp)
            sources = {lib: folder / lib for lib in ("libftcore", "libfts3")}
            sources["libftcore"].write_bytes(b"\x7fELFcore")
            sources["libfts3"].write_bytes(b"\x7fELFs3" + marker)
            version = "0.1.0-probe" if probe != wrong_mode else "0.1.0"
            archive = folder / "sample.har"
            with tarfile.open(archive, "w:gz") as har:
                def put(name, body):
                    entry = tarfile.TarInfo("package/" + name)
                    entry.size = len(body)
                    har.addfile(entry, io.BytesIO(body))

                put("Index.ets", b"entry")
                put("oh-package.json5", json.dumps({"version": "old" if wrong_version else version}).encode())
                for name, path in sources.items():
                    put(f"src/main/cpp/types/{name}/Index.d.ts", b"decl")
                    put(f"libs/arm64-v8a/{name}.so", path.read_bytes())
                if extra:
                    put("libs/arm64-v8a/libcrtprobe.so", b"\x7fELFtest")
            verify(archive, version, sources, probe)

    def test_no_required_loopback_literal_in_either_package(self):
        for probe in (False, True):
            self.check(probe=probe)
            self.check(probe=probe, marker=b"http://")

    def test_no_fixture_wrong_version_or_extra_library_in_either_package(self):
        for probe in (False, True):
            for marker in (b"ft-local-test", b"ft-harmony-test", b"play.min.io",
                           b"http://127.0.0.1:19640", b"http://127.0.0.1:19641"):
                with self.subTest(probe=probe, marker=marker), self.assertRaisesRegex(ValueError, "Fixture data"):
                    self.check(probe=probe, marker=marker)
            for defect in ("wrong_mode", "wrong_version", "extra"):
                with self.subTest(probe=probe, defect=defect), self.assertRaises(ValueError):
                    self.check(probe=probe, **{defect: True})

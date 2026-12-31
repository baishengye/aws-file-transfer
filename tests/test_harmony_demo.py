"""隔离 HDC、签名包和 RustFS，离线核对真机演示的事件与归档边界。"""
from contextlib import contextmanager, redirect_stderr, redirect_stdout
from copy import deepcopy
import hashlib
import importlib.util
import io
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import MagicMock, patch


SOURCE = Path(__file__).resolve().parents[1] / "scripts/demo-harmony.py"
spec = importlib.util.spec_from_file_location("demo", SOURCE)
demo = importlib.util.module_from_spec(spec)
spec.loader.exec_module(demo)
RUN = "ab" * 16
START = 1798670000000
DETAILS = {
    "flowup1": "bytes=5242880 sent=1 reused=0 complete=0 peak=1 sts=1 callbacks=2 initial=0",
    "flowup2": "bytes=13631488 sent=2 reused=1 complete=1 peak=2 sts=1 callbacks=4 initial=5242880 final=1",
    "flowdown1": "bytes=5242880 sent=1 reused=0 complete=0 peak=1 sts=1 callbacks=2 initial=0",
    "flowdown2": ("bytes=13631488 sent=2 reused=1 complete=1 peak=2 sts=1 "
                  "verified=13631488 ack=2 callbacks=4 initial=5242880 final=1"),
    "flowclean": "deleted=404",
}
INDICES = dict(zip(DETAILS, (range(4), range(4, 9), range(9, 12), range(12, 19), range(19, 20))))


def prefix(phase):
    pid = 51000 + list(DETAILS).index(phase)
    return f"12-30 21:10:00.234 {pid} 52081 I A00000/com.example.s3transferprobe/"


def verify(phase):
    return f"{prefix(phase)}S3Verify: S3VERIFY {RUN} {phase} PASS {DETAILS[phase]}"


def flow(phase, n):
    # 同一毫秒内可收到多个事件。
    return f"{prefix(phase)}S3Flow: S3FLOW {RUN} {phase} {n} {START + n // 2 * 73}"


class DemoTests(unittest.TestCase):
    def test_published_replay_matches_the_archived_run(self):
        # 归档页只能由同轮通过的报告和当前模板生成，避免改了页面后示例悄悄过期。
        docs = SOURCE.parents[1] / "docs"
        template = (docs / "flow-template.html").read_text(encoding="utf-8")
        page = (docs / "harmony-flow.html").read_text(encoding="utf-8")
        reports = list((docs / "flow-evidence").glob("*.json"))
        self.assertTrue(reports)
        matched = []
        for path in reports:
            record = json.loads(path.read_text(encoding="utf-8"), object_pairs_hook=demo.GATE["unique"])
            self.assertEqual(path.stem, record["run"])
            if demo.render(record, template) == page:
                matched.append(path.stem)
        self.assertEqual(len(matched), 1)

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.hap = self.root / "signed.hap"
        self.hap.write_bytes(b"signed")
        self.template = self.root / "docs/flow-template.html"
        self.template.parent.mkdir()
        self.template.write_text("回放\n__FLOW_REPORT__", encoding="utf-8")
        self.path = self.root / ".work/harmony-flows" / (RUN + ".json")
        self.html = self.path.with_suffix(".html")
        self.active, self.mapped, self.stops = False, False, 0
        self.started = []
        self.results = {name: verify(name) for name in DETAILS}
        self.events = {name: [flow(name, n) for n in indices] for name, indices in INDICES.items()}
        self.fail_close = self.fail_fixture = False
        self.log = io.StringIO()

    def package(self, report, build):
        report.update(local_hap_sha256=hashlib.sha256(b"signed").hexdigest(), har_sha256="f" * 64,
                      signature_verified=True, har_native_verified=True)
        if build:
            report.update(build="PASS", build_exit=0, source_sha256="e" * 64)

    @contextmanager
    def fixture(self, report):
        self.assertTrue(report["installed_by_runner"])
        report["rustfs_version"] = "1.1.0"
        self.active = True
        try:
            yield
        finally:
            self.active = False
            if self.fail_fixture:
                raise demo.ProbeError("fixture cleanup failed")

    def hdc(self, *args, **kwargs):
        if args == ("list", "targets"):
            return "DEV"
        self.assertEqual(args[:2], ("-t", "DEV"))
        command = args[2:]
        if command == ("install", "-r", str(self.hap)):
            return "install bundle successfully"
        if command == ("shell", "param get const.product.model; param get const.ohos.apiversion"):
            return "测试 手机-1\n22"
        self.assertTrue(self.active)
        if command == ("fport", "ls"):
            other = "DEV tcp:19641 tcp:19641 [Reverse]"
            return other + ("\nDEV tcp:19640 tcp:19640 [Reverse]" if self.mapped else "")
        if command == ("rport", "tcp:19640", "tcp:19640"):
            self.assertFalse(self.mapped)
            self.mapped = True
            return "[Success]"
        self.assertTrue(self.mapped)
        if command == ("fport", "rm", "tcp:19640", "tcp:19640"):
            if self.fail_close:
                raise demo.ProbeError("mapping changed, preserved")
            self.mapped = False
            return "[Success]"
        self.assertEqual(command[0], "shell")
        cmd = command[1]
        if cmd.startswith("aa force-stop "):
            self.assertEqual(self.stops, len(self.started))
            self.stops += 1
            return "PROBE_STOPPED"
        if cmd.startswith("aa start "):
            self.assertEqual(self.stops, len(self.started) + 1)
            phase, run = cmd.split("--ps probeStage ")[1].split(" --ps probeRun ")
            self.assertEqual(run, RUN)
            self.assertIn(phase, DETAILS)
            self.started.append(phase)
            return "start ability successfully."
        phase = self.started[-1]
        self.assertIn(f"{RUN} {phase} ", cmd)
        if cmd.startswith("hilog -x -T S3Verify "):
            return self.results[phase]
        self.assertTrue(cmd.startswith("hilog -x -T S3Flow "))
        return "\n".join(self.events[phase])

    def invoke(self, *args, success=False):
        # run_path 的导出字典是副本，直接在 Device 方法的全局命名空间替换外部命令。
        with patch.dict(demo.Device.call.__globals__, hdc=self.hdc), patch.object(demo.time, "sleep"), \
             patch.object(demo, "ROOT", self.root), patch.object(demo, "HAP", self.hap), \
             patch.object(demo, "prepare_hap", side_effect=self.package) as prepare, \
             patch.object(demo, "hdc", return_value="1.0"), patch.object(demo, "fixture", self.fixture), \
             patch.object(demo.secrets, "token_hex", return_value=RUN), \
             patch.object(demo.sys, "argv", [str(SOURCE), *args]), redirect_stdout(self.log), redirect_stderr(self.log):
            self.assertEqual(demo.main(), 0 if success else 1, self.log.getvalue())
            self.assertEqual(prepare.call_args.args[1], "--install" not in args)
        report = json.loads(self.path.read_text(encoding="utf-8"))
        self.assertEqual(report["status"], "PASS" if success else "FAIL")
        self.assertEqual(demo.audit(report), success)
        self.assertEqual(self.html.exists(), success)
        self.assertFalse(self.active)
        self.assertEqual(self.mapped, self.fail_close)
        self.assertEqual(self.stops, len(self.started))
        return report

    def test_build_install_order_restarts_evidence_and_public_replay(self):
        report = self.invoke("--timeout", "50", success=True)
        self.assertEqual(self.started, list(DETAILS))
        self.assertEqual([row["stage"] for row in report["stages"]], self.started)
        self.assertEqual(report["events"], [i // 2 * 73 for i in range(20)])
        self.assertEqual(report["build"], "PASS")
        self.assertIn("5/13 MiB", self.log.getvalue())
        self.assertIn("20/20", self.log.getvalue())
        page = self.html.read_text(encoding="utf-8")
        self.assertEqual(json.loads(page.split("\n")[1]),
                         {key: report[key] for key in ("events", "model", "api", "run", "start_utc")})
        for private in (str(START), "S3FLOW ", "51000", "DEV", "token="):
            self.assertNotIn(private, self.path.read_text(encoding="utf-8") + page + self.log.getvalue())

    def test_reuse_package_still_installs_and_verifies(self):
        report = self.invoke("--install", success=True)
        self.assertEqual(report["build"], "SKIPPED")
        self.assertTrue(report["installed_by_runner"] and report["signature_verified"])
        self.assertNotIn("source_sha256", report)

    def test_changed_package_never_installed(self):
        self.hap.write_bytes(b"changed")
        report = self.invoke("--install")
        self.assertFalse(report["installed_by_runner"])
        self.assertFalse(self.started)

    def test_first_failure_still_cleans_without_inventing_event_19(self):
        self.results["flowup2"] = verify("flowup2").split(" PASS ")[0] + " FAIL step=send secret=private"
        self.events["flowclean"] = []
        report = self.invoke()
        self.assertEqual(self.started, ["flowup1", "flowup2", "flowclean"])
        self.assertEqual([row["status"] for row in report["stages"]], ["PASS", "FAIL", "PASS"])
        self.assertEqual(len(report["events"]), 4)
        self.assertNotIn("secret", self.log.getvalue() + json.dumps(report))

    def test_sanitization_cannot_hide_extra_pass_fields(self):
        self.results["flowup1"] += " secret=private"
        report = self.invoke()
        self.assertEqual(self.started, ["flowup1", "flowclean"])
        self.assertNotIn("private", self.log.getvalue() + json.dumps(report))

    def test_partial_event_sequence_triggers_cleanup(self):
        self.events["flowdown1"].pop()
        report = self.invoke()
        self.assertEqual(self.started, ["flowup1", "flowup2", "flowdown1", "flowclean"])
        self.assertEqual(len(report["events"]), 9)

    def test_cross_phase_clock_reversal_rejected(self):
        self.events["flowup2"][0] = flow("flowup2", 4).replace(str(START + 146), str(START))
        report = self.invoke()
        self.assertEqual(len(report["events"]), 4)

    def test_missing_last_event_rejects_html(self):
        self.events["flowclean"] = []
        report = self.invoke()
        self.assertEqual(report["stages"][-1]["status"], "FAIL")
        self.assertEqual(len(report["events"]), 19)

    def test_cleanup_accepts_optional_native_memory_metric_only(self):
        self.results["flowclean"] += " maxrss_kib=136268"
        report = self.invoke(success=True)
        for suffix in (" maxrss_kib=0", " maxrss_kib=1 extra=1", " maxrss_kib=1 maxrss_kib=2"):
            report["stages"][-1]["detail"] = "deleted=404" + suffix
            self.assertFalse(demo.audit(report))

    def test_cleanup_failure_rejects_html(self):
        self.results["flowclean"] = verify("flowclean").replace("deleted=404", "deleted=200")
        self.invoke()

    def test_service_shutdown_failure_rejects_html(self):
        self.fail_fixture = True
        self.invoke()

    def test_mapping_cleanup_failure_rejects_html(self):
        self.fail_close = True
        self.invoke()

    def test_template_must_have_one_marker(self):
        self.template.write_text("__FLOW_REPORT__ __FLOW_REPORT__", encoding="utf-8")
        self.invoke()

    def test_flow_must_belong_to_result_process_and_arrive_in_exact_order(self):
        device = MagicMock()
        first, second, third, fourth = self.events["flowup1"]
        for events in ([second, first, third, fourth], [first, first, second, third, fourth],
                       [first, second, third], [first, second, fourth, fourth],
                       [first, second, third, fourth, fourth]):
            device.shell.side_effect = [verify("flowup1"), "\n".join(events)]
            with self.subTest(events=events), self.assertRaises(demo.ProbeError):
                demo.read_events(device, RUN, "flowup1", DETAILS["flowup1"])
        for bad in (first.replace("51000", "51001"), first.replace("com.example", "com.foreign"),
                    first.replace(RUN, "f" * 32), first.replace("flowup1", "flowup2"),
                    first.replace(" 0 ", " 00 "), first[:-1], first + "9", first + " extra",
                    first.replace(str(START), str(START + 1))):
            device.shell.side_effect = [verify("flowup1"), "\n".join([bad, second, third, fourth])]
            with self.subTest(line=bad), self.assertRaises(demo.ProbeError):
                demo.read_events(device, RUN, "flowup1", DETAILS["flowup1"])
        device.shell.side_effect = [verify("flowup1").replace("51000", "51999"), "\n".join(self.events["flowup1"])]
        with self.assertRaises(demo.ProbeError):
            demo.read_events(device, RUN, "flowup1", DETAILS["flowup1"])

    def test_audit_rejects_forged_event_order_metrics_and_metadata(self):
        report = self.invoke(success=True)
        for key in ("model", "api", "start_utc", "end_utc", "local_hap_sha256", "signature_verified",
                    "installed_by_runner", "har_native_verified", "rustfs_version", "source_sha256", "har_sha256"):
            with self.subTest(key=key):
                self.assertFalse(demo.audit(dict(report, **{key: None})))
        for update in (dict(status="FAIL"), dict(schema=9), dict(scope="base"), dict(build_exit=False),
                       dict(audit="FAIL"), dict(run="z" * 32), dict(model="</script>"), dict(error="bad"),
                       dict(events=[0] * 19), dict(events=[1] * 20), dict(events=[0] * 19 + [True]),
                       dict(events=[0, 1] + [0] * 18), dict(events=[0] * 19 + [1.0]),
                       dict(stages=report["stages"][::-1]), dict(stages=report["stages"][:-1])):
            with self.subTest(update=update):
                self.assertFalse(demo.audit(dict(report, **update)))
        for i, detail in enumerate(DETAILS.values()):
            for value in (detail.rsplit(" ", 1)[0] if " " in detail else "", detail + " extra=1"):
                bad = deepcopy(report)
                bad["stages"][i]["detail"] = value
                self.assertFalse(demo.audit(bad))
        with self.assertRaises(demo.ProbeError):
            demo.render(report, "missing")


if __name__ == "__main__":
    unittest.main()

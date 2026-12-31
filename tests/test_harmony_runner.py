"""用模拟响应验证运行器，不调用真实 hdc、手机或网络。"""
import importlib.util
import io
import json
from pathlib import Path
import signal
import tempfile
import unittest
import warnings
from unittest.mock import MagicMock, patch

SOURCE = Path(__file__).resolve().parents[1] / "scripts/test-harmony.py"
spec = importlib.util.spec_from_file_location("runner", SOURCE)
runner = importlib.util.module_from_spec(spec)
spec.loader.exec_module(runner)
RUN = "a" * 32
PREFIX = "12-30 18:01:10.572 51883 52081 I A00000/com.example.s3transferprobe/S3Verify: S3VERIFY"
READY = f"{PREFIX} {RUN} upload1 READY confirmed=1 bytes=5242880"
MULTIPART = {
    "mpup1": "bytes=5242880 sent=1 reused=0 complete=0 peak=1 sts=1 callbacks=2 initial=0",
    "mpup2": "bytes=13631488 sent=2 reused=1 complete=1 peak=2 sts=1 callbacks=4 initial=5242880 final=1",
    "mpdown1": "bytes=5242880 sent=1 reused=0 complete=0 peak=1 sts=1 callbacks=2 initial=0",
    "mpdown2": ("bytes=13631488 sent=2 reused=1 complete=1 peak=2 sts=1 verified=13631488 ack=2 "
                "callbacks=4 initial=5242880 final=1"),
    "mpcontrol": "paused=2 resumed=2 canceled=2 cleaned=2 protected=1 uncertain=1 sts=1",
    "mpverify": "reused=3 sent=0 verified=13631488 ack=1 sts=1",
    "mpfault": ("ignored=1 expired=2 denied=1 drop=1 recovered=3 renewed=3 "
                "refreshes=1 verified=13631488 busy=1 closed=1 sts=1 progress=1 unsubscribed=1"),
}
FAULT_COUNTS = dict(ignored=1, expired=2, denied=1, drop=1, recovered=3, renewed=3)


class RunnerTests(unittest.TestCase):
    def setUp(self):
        # 故障服务以模拟对象替代，整个测试过程不加载服务脚本、不监听端口。
        self.serve = MagicMock()
        self.server = self.serve.return_value.__enter__.return_value
        self.server.counts.return_value = FAULT_COUNTS.copy()
        loader = patch.object(runner.runpy, "run_path", return_value={"serve": self.serve})
        self.load_faults = loader.start()
        self.addCleanup(loader.stop)

    def test_p0_isolated_runs_and_strict_counters(self):
        for scope, stages in runner.P0_SCOPES.items():
            with self.subTest(scope=scope):
                device = MagicMock()
                table = dict(runner.P0_EXPECTED, cleanup="deleted=404", mpfault=MULTIPART["mpfault"])
                device.stage.side_effect = lambda run, phase, limit: ("PASS", table[phase])
                report = dict(run=RUN, stages=[], scope=scope, schema=10)
                self.assertTrue(runner.execute(device, report, 10, lambda: None))
                self.assertEqual([entry["stage"] for entry in report["stages"]], [*stages, "cleanup"])
                self.assertIn("scope", runner.GATE["audit"](report)["failed"])
                for phase in stages:
                    line = f"{PREFIX} {RUN} {phase} PASS {table[phase]}"
                    self.assertEqual(runner.parse_result(line, RUN, phase)[1], table[phase])
                    with self.assertRaises(runner.ProbeError):
                        runner.parse_result(line + " extra=1", RUN, phase)
                table[stages[0]] = "callbacks=1"
                report["stages"] = []
                self.assertFalse(runner.execute(device, report, 10, lambda: None))
                self.assertEqual([entry["stage"] for entry in report["stages"]], [stages[0], "cleanup"])

    def test_har_must_supply_both_libraries_in_the_signed_package(self):
        valid = [("libs/arm64-v8a/libftcore.so", b"\x7fELFcore"),
                 ("libs/arm64-v8a/libfts3.so", b"\x7fELFs3io")]
        with tempfile.TemporaryDirectory() as temp:
            har = Path(temp) / "transfer.har"
            hap = Path(temp) / "example.hap"

            def package(har_entries, hap_entries):
                with runner.tarfile.open(har, "w:gz") as archive:
                    for name, data in har_entries:
                        entry = runner.tarfile.TarInfo("package/" + name)
                        entry.size = len(data)
                        archive.addfile(entry, io.BytesIO(data))
                with warnings.catch_warnings(), runner.zipfile.ZipFile(hap, "w") as signed:
                    warnings.filterwarnings("ignore", message="Duplicate name:", category=UserWarning)
                    for name, data in hap_entries:
                        signed.writestr(name, data)

            package(valid, valid)
            self.assertEqual(runner.verify_har(hap, har), runner.hashlib.sha256(har.read_bytes()).hexdigest())
            for name, data in valid:
                other = [pair for pair in valid if pair[0] != name]
                for bad in (other, valid + [(name, data)], other + [(name, b"\x7fELFxxxx")]):
                    for items in ((bad, valid), (valid, bad)):
                        with self.subTest(lib=name, items=items), self.assertRaises(runner.ProbeError):
                            package(*items)
                            runner.verify_har(hap, har)
                for bad_data in (b"", b"not-elf"):
                    bad = other + [(name, bad_data)]
                    with self.subTest(lib=name, data=bad_data), self.assertRaises(runner.ProbeError):
                        package(bad, bad)
                        runner.verify_har(hap, har)

    def test_small_stage_uses_probe_har_and_preserves_evidence(self):
        self.assertEqual(runner.HAR, runner.ROOT / ".work/harmony-sdk-test/transfer.har")
        index = runner.STAGES.index("reconnect")
        self.assertEqual(runner.STAGES[index:index + 3 + len(MULTIPART)], ("reconnect", "small", *MULTIPART, "store1"))
        detail = "bytes=65536 stale=1 unchanged=1 sts=1"
        line = f"{PREFIX} {RUN} small PASS {detail} token=123"
        self.assertEqual(runner.parse_result(line, RUN, "small"), ("PASS", detail, "51883"))

    @patch.object(runner, "verify_har", return_value="a" * 64)
    @patch.object(runner, "verify_hap")
    @patch.object(runner.subprocess, "run")
    def test_build_failure_and_stale_package_stop_before_install(self, invoke, verify, har):
        with tempfile.TemporaryDirectory() as temp, patch.object(runner, "HAP", Path(temp) / "signed.hap"):
            runner.HAP.write_bytes(b"old")
            runner.os.utime(runner.HAP, (1, 1))
            report = {}
            invoke.return_value.returncode = 1
            with self.assertRaisesRegex(runner.ProbeError, "build failed"):
                runner.prepare_hap(report, True)
            self.assertEqual(report["build"], "FAIL")
            invoke.return_value.returncode = 0
            with self.assertRaisesRegex(runner.ProbeError, "fresh signed HAP"):
                runner.prepare_hap(report, True)
            verify.assert_not_called()

            def rebuild(*args, **kwargs):
                runner.HAP.write_bytes(b"fresh")
                return invoke.return_value

            invoke.side_effect = rebuild
            runner.prepare_hap(report, True)
            verify.assert_called_once_with(runner.HAP)
            self.assertEqual(report["build"], "PASS")
            self.assertTrue(report["signature_verified"])

    @patch.object(runner.select, "select", return_value=([1], [], []))
    @patch.object(runner.subprocess, "Popen")
    def test_fixture_ready_and_stop_after_error(self, popen, select):
        process = popen.return_value
        process.poll.return_value = None
        process.returncode = 0
        process.stdout = io.StringIO("READY RustFS 1.1.0 http://127.0.0.1:19640/ft-harmony-test OK\n")
        report = {}
        with self.assertRaisesRegex(runner.ProbeError, "aborted"):
            with runner.fixture(report):
                raise runner.ProbeError("aborted")
        self.assertEqual(report["rustfs_version"], "1.1.0")
        process.send_signal.assert_called_once_with(signal.SIGINT)
        process.wait.assert_called_once()

    @patch.object(runner.select, "select", return_value=([1], [], []))
    @patch.object(runner.subprocess, "Popen")
    def test_wrong_fixture_endpoint_blocks_device_stages(self, popen, select):
        process = popen.return_value
        process.poll.return_value = None
        process.returncode = 0
        process.stdout = io.StringIO("READY RustFS 1.1.0 http://0.0.0.0:19640/ft-harmony-test OK\n")
        with self.assertRaisesRegex(runner.ProbeError, "not ready"):
            with runner.fixture({}):
                self.fail("invalid service readiness")
        process.send_signal.assert_called_once_with(signal.SIGINT)

    def test_parse_only_this_run_and_stage(self):
        logs = f"""{PREFIX} {RUN} upload1 PASS x=1
{PREFIX} {'b' * 32} upload2 PASS x=2
{PREFIX.replace(runner.BUNDLE, "com.example.other")} {RUN} upload2 PASS x=3
{PREFIX} {RUN} upload2 FAIL step=list_part_2 status=403 uploadId=123 secret=dummy"""
        self.assertEqual(runner.parse_result(logs, RUN, "upload2"),
                         ("FAIL", "step=list_part_2 status=403", "51883"))
        self.assertIsNone(runner.parse_result(logs, RUN, "abort"))
        with self.assertRaises(runner.ProbeError):
            runner.parse_result(logs + "\n" + logs, RUN, "upload2")

    def test_evidence_excludes_unrecognized_data(self):
        text = ("step=xml_ETag status=412 http=0 error=1051 id=123 local_path=998 uri=777 "
                "token=123 payload=ABC arbitrary=999 key=1 filename=test.txt")
        self.assertEqual(runner.sanitized(text), "step=xml_ETag status=412 http=0 error=1051")

    def test_each_stage_counter_survives_sanitization(self):
        for table in ("RULES", "V2_FIELDS", "V3_FIELDS", "V6_FIELDS", "V10_FIELDS"):
            for rules in runner.GATE[table].values():
                text = " ".join(f"{key}={value}" for key, value in rules.items())
                self.assertEqual(runner.sanitized(text), text)

    def test_only_first_part_confirmation_can_interrupt(self):
        self.assertEqual(runner.parse_result(READY, RUN, "upload1")[0], "READY")
        for sample, stage in [(READY.replace("upload1", "abort"), "abort"),
                              (READY.replace("confirmed=1", "confirmed=2"), "upload1"),
                              (READY.replace("READY", "PASS"), "upload1")]:
            with self.assertRaises(runner.ProbeError):
                runner.parse_result(sample, RUN, stage)

    @patch.object(runner, "hdc", return_value="DEV")
    @patch.object(runner.time, "sleep")
    def test_ready_without_confirmed_stop_cannot_pass(self, sleep, hdc):
        device = runner.Device()
        hdc.side_effect = ["PROBE_STOPPED", "start ability successfully.", READY, ""]
        with self.assertRaisesRegex(runner.ProbeError, "force-stop"):
            device.stage(RUN, "upload1", 50)
        stop_cmd = hdc.call_args.args[-1]
        self.assertIn("pidof com.example.s3transferprobe | grep -wq 51883 && aa force-stop", stop_cmd)

    @patch.object(runner, "hdc", return_value="DEV")
    def test_preserve_existing_forward(self, hdc):
        device = runner.Device()
        hdc.return_value = "DEV tcp:19640 tcp:19640 [Reverse]"
        with self.assertRaises(runner.ProbeError):
            runner.execute(device, {}, 1, lambda: None)
        for call in hdc.call_args_list:
            self.assertNotIn("rm", call.args)
            self.assertNotIn("rport", call.args)

    @patch.object(runner, "hdc", return_value="DEV")
    def test_preserve_changed_mapping(self, hdc):
        device = runner.Device()
        hdc.side_effect = ["[Empty]", "[Success]", "DEV tcp:19640 tcp:19640 [Reverse]",
                           "DEV tcp:19640 tcp:12345 [Reverse]"]
        device.open()
        with self.assertRaises(runner.ProbeError):
            device.close()
        for call in hdc.call_args_list:
            self.assertNotIn("rm", call.args)

    @patch.object(runner, "hdc", return_value="DEV")
    @patch.object(runner.time, "sleep")
    def test_reconnect_only_original_target_and_tunnel(self, sleep, hdc):
        device = runner.Device()
        mapping = "DEV tcp:19640 tcp:19640 [Reverse]"
        device.mapping = mapping
        hdc.side_effect = [runner.ProbeError("offline"), "[Empty]", "[Empty]", "[Success]", mapping,
                           mapping]
        device.restore()
        self.assertEqual(device.mapping, mapping)
        device.restore()
        with self.assertRaisesRegex(runner.ProbeError, "no further"):
            device.restore()
        calls = hdc.call_args_list[1:]
        self.assertTrue(all(call.args[:2] == ("-t", "DEV") for call in calls))
        self.assertEqual(sum("rport" in call.args for call in calls), 1)
        self.assertFalse(any("rm" in call.args for call in calls))

    @patch.object(runner, "hdc", return_value="DEV")
    def test_reconnect_refuses_changed_tunnel(self, hdc):
        device = runner.Device()
        device.mapping = "DEV tcp:19640 tcp:19640 [Reverse]"
        hdc.return_value = "DEV tcp:19640 tcp:12345 [Reverse]"
        with self.assertRaisesRegex(runner.ProbeError, "mapping changed"):
            device.restore()
        self.assertFalse(any("rm" in call.args or "rport" in call.args for call in hdc.call_args_list))

    @patch.object(runner, "hdc", return_value="DEV")
    @patch.object(runner.time, "sleep")
    def test_link_test_failures_restore_only_its_own_tunnel(self, sleep, hdc):
        device = runner.Device()
        mapping = "DEV tcp:19640 tcp:19640 [Reverse]"
        device.mapping = mapping
        prefix = f"{PREFIX} {RUN} reconnect "
        hdc.side_effect = [prefix + "ARMED", mapping, mapping, "[Success]", "[Empty]",
                           prefix + "FAIL step=disconnect", "[Empty]", "[Success]", mapping]
        self.assertEqual(device.link_test(RUN, runner.time.monotonic() + 5), ("FAIL", "step=disconnect"))
        self.assertEqual(device.mapping, mapping)
        hdc.side_effect = [prefix + "PASS refused=1 verified=5242880"]
        with self.assertRaisesRegex(runner.ProbeError, "interruption evidence"):
            device.link_test(RUN, runner.time.monotonic() + 5)

    @patch.object(runner, "hdc", return_value="DEV")
    def test_small_only_cleans_up_and_cannot_pass_full_audit(self, hdc):
        device = runner.Device()
        for detail, expected in (("bytes=65536 stale=1 unchanged=1 sts=1", True), ("bytes=65536", False)):
            report = {"schema": 8, "scope": "small", "run": RUN, "stages": []}
            with patch.object(device, "open"), patch.object(device, "close"), \
                 patch.object(device, "stage", side_effect=[("PASS", detail), ("PASS", "deleted=404")]):
                self.assertEqual(runner.execute(device, report, 30, lambda: None, small_only=True), expected)
            self.assertEqual([row["stage"] for row in report["stages"]], ["small", "cleanup"])
            self.assertIn("scope", runner.GATE["audit"](report)["failed"])
        self.load_faults.assert_not_called()

    @patch.object(runner, "hdc", return_value="DEV")
    @patch.object(runner.time, "sleep")
    def test_multipart_only_restarts_each_stage_and_never_uses_ready(self, sleep, hdc):
        device = runner.Device()
        report = {"schema": 10, "scope": "multipart", "run": RUN, "stages": []}
        details = {**MULTIPART, "cleanup": "deleted=404"}
        responses = []
        for name, detail in details.items():
            with self.assertRaises(runner.ProbeError):
                runner.parse_result(f"{PREFIX} {RUN} {name} READY {detail}", RUN, name)
            responses.extend(["PROBE_STOPPED", "start ability successfully.",
                              f"{PREFIX} {RUN} {name} PASS {detail}"])
        hdc.reset_mock()
        hdc.side_effect = responses
        with patch.object(device, "open"), patch.object(device, "close"), \
             patch.object(device, "temporary_mapping") as tunnel:
            self.assertTrue(runner.execute(device, report, 30, lambda: None, multipart_only=True))
        tunnel.assert_called_once_with("tcp:19641")
        self.load_faults.assert_called_once_with(str(runner.ROOT / "scripts/harmony_faults.py"))
        self.serve.assert_called_once_with(RUN)
        self.serve.return_value.__exit__.assert_called_once()
        self.server.counts.assert_called_once_with()
        self.assertEqual([row["stage"] for row in report["stages"]], list(details))
        self.assertEqual([row["detail"] for row in report["stages"]], list(details.values()))
        self.assertEqual(hdc.call_count, 3 * len(details))
        for i, name in enumerate(details):
            stop, launch, poll = hdc.call_args_list[i * 3:i * 3 + 3]
            self.assertIn("aa force-stop", stop.args[-1])
            self.assertIn(f"--ps probeStage {name} --ps probeRun {RUN}", launch.args[-1])
            self.assertIn(f"S3VERIFY {RUN} {name} ", poll.args[-1])

    @patch.object(runner, "hdc", return_value="DEV")
    def test_multipart_invalid_evidence_stops_but_still_cleans(self, hdc):
        device = runner.Device()
        report = {"schema": 10, "scope": "multipart", "run": RUN, "stages": []}
        answers = [("PASS", MULTIPART["mpup1"]), ("PASS", MULTIPART["mpup2"].replace("peak=2", "peak=1")),
                   ("PASS", "deleted=404")]
        with patch.object(device, "open"), patch.object(device, "close"), \
             patch.object(device, "stage", side_effect=answers):
            self.assertFalse(runner.execute(device, report, 30, lambda: None, multipart_only=True))
        self.assertEqual([row["stage"] for row in report["stages"]], ["mpup1", "mpup2", "cleanup"])
        self.assertIn("peak", report["stages"][1]["error"])
        self.assertEqual(report["stages"][-1]["status"], "PASS")
        self.load_faults.assert_not_called()

    def test_multipart_pass_cannot_hide_malformed_fields_during_sanitization(self):
        line = f"{PREFIX} {RUN} mpdown2 PASS {MULTIPART['mpdown2']}"
        for extra in ("audit=FAIL", "ack=bad", "unexpected=42"):
            with self.assertRaisesRegex(runner.ProbeError, "^unexpected multipart evidence$"):
                runner.parse_result(f"{line} {extra}", RUN, "mpdown2")

    def test_old_or_incomplete_progress_stops_current_run_and_still_cleans(self):
        for stage, field in (("mpup1", "callbacks"), ("mpup2", "initial"), ("mpdown1", "initial"),
                             ("mpdown2", "final"), ("mpfault", "progress"), ("mpfault", "unsubscribed")):
            with self.subTest(stage=stage, field=field):
                device = MagicMock()
                details = dict(MULTIPART, cleanup="deleted=404")
                details[stage] = " ".join(t for t in details[stage].split() if not t.startswith(field + "="))
                device.stage.side_effect = lambda run, name, limit: ("PASS", details[name])
                report = {"schema": 10, "scope": "multipart", "run": RUN, "stages": []}
                with patch.object(runner.sys, "stdout", io.StringIO()):
                    self.assertFalse(runner.execute(device, report, 30, lambda: None, multipart_only=True))
                failed, cleanup = report["stages"][-2:]
                self.assertEqual((failed["stage"], failed["status"]), (stage, "FAIL"))
                self.assertIn(field, failed["error"])
                self.assertEqual((cleanup["stage"], cleanup["status"]), ("cleanup", "PASS"))

    def run_fault_failure(self, device, result):
        """沿用分片专项流程，检查故障阶段失败后仍独立完成 cleanup。"""
        report = {"schema": 10, "run": RUN, "stages": []}
        output = io.StringIO()

        def stage(run, name, timeout):
            if name == "mpfault":
                if isinstance(result, Exception):
                    raise result
                return result
            return "PASS", "deleted=404" if name == "cleanup" else MULTIPART[name]

        with patch.object(device, "stage", side_effect=stage), patch.object(runner.sys, "stdout", output):
            self.assertFalse(runner.execute(device, report, 30, lambda: None, multipart_only=True))
        fault, cleanup = report["stages"][-2:]
        self.assertEqual((fault["stage"], fault["status"]), ("mpfault", "FAIL"))
        self.assertEqual((cleanup["stage"], cleanup["status"]), ("cleanup", "PASS"))
        self.assertIn("mpfault server", output.getvalue())
        return fault, output.getvalue()

    @patch.object(runner, "Device")
    def test_fault_counts_are_exact_and_failure_output_is_redacted(self, device):
        for counts in (dict(FAULT_COUNTS, expired=1), dict(FAULT_COUNTS, ignored=True),
                       dict(FAULT_COUNTS, renewed=3.0), dict(FAULT_COUNTS, private_key="private_value"),
                       dict(FAULT_COUNTS, recovered="private_value"), {"drop": 1}, None):
            with self.subTest(counts=counts):
                self.server.counts.return_value = counts
                row, output = self.run_fault_failure(device.return_value, ("PASS", MULTIPART["mpfault"]))
                self.assertEqual(row["error"], "fault service count mismatch")
                self.assertNotIn("private", output + json.dumps(row))
                self.assertIn("drop=1" if counts else "drop=?", output)
        self.assertEqual(self.serve.return_value.__exit__.call_count, 7)

    @patch.object(runner, "Device")
    def test_fault_failure_counts_include_device_failure_and_malformed_evidence(self, device):
        for result in (("FAIL", "step=retry"), ("PASS", MULTIPART["mpfault"].replace("busy=1", "busy=0"))):
            _, output = self.run_fault_failure(device.return_value, result)
            self.assertIn("mpfault server ignored=1 expired=2 denied=1 drop=1 recovered=3 renewed=3", output)

    @patch.object(runner, "Device")
    def test_fault_server_start_failure_does_not_open_secondary_tunnel(self, device):
        self.serve.return_value.__enter__.side_effect = OSError("private service details")
        row, output = self.run_fault_failure(device.return_value, ("PASS", MULTIPART["mpfault"]))
        self.assertEqual(row["error"], "fault service unavailable")
        self.assertNotIn("private", output + json.dumps(row))
        device.return_value.temporary_mapping.assert_not_called()
        device.return_value.close.assert_called_once()

    @patch.object(runner, "hdc", return_value="DEV")
    def test_fault_timeout_closes_both_owned_tunnels_in_order(self, hdc):
        device = runner.Device()
        main = "DEV tcp:19640 tcp:19640 [Reverse]"
        both = main + "\nDEV tcp:19641 tcp:19641 [Reverse]"
        hdc.side_effect = ["[Empty]", "[Success]", main, main, "[Success]", both,
                           both, "[Success]", main, main, "[Success]", "[Empty]"]
        row, output = self.run_fault_failure(device, runner.ProbeError("stage timeout"))
        self.assertEqual(row["error"], "stage timeout")
        self.assertIn("mpfault server ignored=1", output)
        self.assertEqual([c.args for c in hdc.call_args_list if "rm" in c.args],
                         [("-t", "DEV", "fport", "rm", "tcp:19641", "tcp:19641"),
                          ("-t", "DEV", "fport", "rm", "tcp:19640", "tcp:19640")])
        self.serve.return_value.__exit__.assert_called_once()

    @patch.object(runner, "hdc", return_value="DEV")
    def test_preserve_preexisting_or_changed_fault_tunnel(self, hdc):
        main = "DEV tcp:19640 tcp:19640 [Reverse]"
        both = main + "\nDEV tcp:19641 tcp:19641 [Reverse]"
        changed = main + "\nDEV tcp:19641 tcp:12345 [Reverse]"
        device = runner.Device()
        for replies, error in (([both], "already mapped"), ([main, "[Success]", both, changed], "mapping changed"),
                               ([main, "[Success]", changed], "not confirmed")):
            with self.subTest(error=error):
                hdc.reset_mock()
                hdc.side_effect = ["[Empty]", "[Success]", main, *replies, changed, "[Success]", changed.splitlines()[1]]
                row, _ = self.run_fault_failure(device, ("PASS", MULTIPART["mpfault"]))
                self.assertIn(error, row["error"])
                self.assertEqual([c.args for c in hdc.call_args_list if "rm" in c.args],
                                 [("-t", "DEV", "fport", "rm", "tcp:19640", "tcp:19640")])
                if error == "already mapped":
                    self.assertFalse(any("tcp:19641" in c.args for c in hdc.call_args_list))
        self.assertEqual(self.serve.return_value.__exit__.call_count, 3)

    @patch.object(runner, "hdc", return_value="1.0")
    @patch.object(runner, "Device")
    @patch.object(runner, "fixture")
    def test_multipart_cli_is_partial_even_with_install_and_fixture(self, fixture, device, hdc):
        argv = [str(SOURCE), "--multipart-only", "--install", "--fixture", "--timeout", "50"]
        with tempfile.TemporaryDirectory() as temp, patch.object(runner, "ROOT", Path(temp)), \
             patch.object(runner, "HAP", Path(temp) / "signed.hap"), patch.object(runner.sys, "argv", argv), \
             patch.object(runner, "prepare_hap") as prepare:
            runner.HAP.write_bytes(b"mock")
            digest = runner.hashlib.sha256(b"mock").hexdigest()
            prepare.side_effect = lambda report, build: report.update(local_hap_sha256=digest)
            handset = device.return_value
            handset.reconnections = 0
            handset.shell.return_value = "Model\n12"
            handset.call.return_value = "install bundle successfully"
            details = {**MULTIPART, "cleanup": "deleted=404"}
            handset.stage.side_effect = [("PASS", detail) for detail in details.values()]
            self.assertEqual(runner.main(), 0)
            path, = (Path(temp) / ".work/harmony-tests").glob("*.json")
            report = json.loads(path.read_text())
            self.assertEqual((report["schema"], report["scope"], report["status"]), (10, "multipart", "PASS"))
            self.assertEqual([row["stage"] for row in report["stages"]], list(details))
            self.assertNotIn("audit", report)
            self.assertIn("scope", runner.GATE["audit"](report)["failed"])

    @patch.object(runner, "hdc")
    def test_multipart_only_cannot_combine_with_other_scopes(self, hdc):
        for other in ("--large", "--huge", "--small-only"):
            with patch.object(runner.sys, "argv", [str(SOURCE), "--multipart-only", other]), \
                 patch.object(runner.sys, "stderr", io.StringIO()), self.assertRaises(SystemExit) as error:
                runner.main()
            self.assertEqual(error.exception.code, 2)
        hdc.assert_not_called()

    @patch.object(runner, "hdc", return_value="DEV")
    def test_incomplete_success_blocks_further_transfers_even_before_audit(self, hdc):
        device = runner.Device()
        report = {"schema": 3, "run": RUN, "stages": []}
        with patch.object(device, "open"), patch.object(device, "close"), \
             patch.object(device, "stage", side_effect=[("PASS", "bytes=65536"), ("PASS", "deleted=404")]):
            self.assertFalse(runner.execute(device, report, 30, lambda: None, huge=True))
        self.assertEqual([row["stage"] for row in report["stages"]], ["roundtrip", "cleanup"])
        self.assertIn("anonymous", report["stages"][0]["error"])
        self.assertEqual(report["stages"][1]["status"], "PASS")

    @patch.object(runner, "hdc", return_value="DEV")
    @patch.object(runner.time, "sleep")
    def test_each_step_has_its_own_process_and_results(self, sleep, hdc):
        device = runner.Device()
        state = {"mapping": False, "fault": False, "stops": 0}

        def simulate(*args, **kwargs):
            self.assertEqual(args[:2], ("-t", "DEV"))
            command = args[2:]
            if command == ("fport", "ls"):
                rows = ["DEV tcp:19640 tcp:19640 [Reverse]"] if state["mapping"] else []
                if state["fault"]:
                    rows.append("DEV tcp:19641 tcp:19641 [Reverse]")
                return "\n".join(rows) or "[Empty]"
            if command == ("rport", "tcp:19641", "tcp:19641"):
                self.assertTrue(state["mapping"])
                self.assertEqual(state["stage"], "mpverify")
                state["fault"] = True
                return "[Success]"
            if command == ("fport", "rm", "tcp:19641", "tcp:19641"):
                self.assertTrue(state["mapping"])
                self.assertTrue(state["fault"])
                self.assertEqual(state["stage"], "mpfault")
                state["fault"] = False
                return "[Success]"
            if command == ("rport", runner.PORT, runner.PORT):
                state["mapping"] = True
                return "[Success]"
            if command == ("fport", "rm", runner.PORT, runner.PORT):
                state["mapping"] = False
                return "[Success]"
            self.assertEqual(command[0], "shell")
            if "aa force-stop " in command[1]:
                state["stops"] += 1
                return "PROBE_STOPPED"
            if command[1].startswith("aa start "):
                stage, run = command[1].split("--ps probeStage ")[1].split(" --ps probeRun ")
                self.assertEqual(run, RUN)
                self.assertTrue(state["mapping"])
                self.assertEqual(state["fault"], stage == "mpfault")
                state["stage"] = stage
                return "start ability successfully."
            self.assertTrue(command[1].startswith("hilog -x -T S3Verify"))
            if state['stage'] == "reconnect":
                state["poll"] = state.get("poll", 0) + 1
                message = f"{PREFIX} {RUN} reconnect "
                signals = [message + "ARMED", message + "REFUSED", message + "PASS ok=1"]
                self.assertEqual(state["mapping"], state["poll"] != 2)
                return "\n".join(signals[:state["poll"]])
            if state['stage'] == "upload1":
                return READY
            detail = MULTIPART.get(state["stage"], "ok=1")
            return f"{PREFIX} {RUN} {state['stage']} PASS {detail}"

        report = {"run": RUN, "stages": []}
        hdc.side_effect = simulate
        self.assertTrue(runner.execute(device, report, 1, lambda: None))
        self.assertEqual([row["stage"] for row in report["stages"]], [*runner.STAGES, "cleanup"])
        self.assertFalse(state["mapping"])
        self.assertFalse(state["fault"])
        self.assertEqual(state["stops"], len(report["stages"]) + 1)
        self.assertIn("interrupted=1", report["stages"][1]["detail"])

    @patch.object(runner, "hdc", return_value="DEV")
    def test_huge_includes_large_with_long_timeouts(self, hdc):
        device = runner.Device()
        hdc.side_effect = ["[Empty]", "[Success]", "DEV tcp:19640 tcp:19640 [Reverse]",
                           "DEV tcp:19640 tcp:19640 [Reverse]", "[Success]", "[Empty]"]
        report = {"run": RUN, "stages": []}
        with patch.object(device, "temporary_mapping"), \
             patch.object(device, "stage", return_value=("PASS", "")) as stage:
            runner.execute(device, report, 50, lambda: None, huge=True)
        self.assertEqual([call.args[1:] for call in stage.call_args_list[-4:]],
                         [("store3", 50), ("large", 300), ("huge", 900), ("cleanup", 50)])

    @patch.object(runner, "hdc", return_value="DEV")
    def test_fail_stops_sequence_but_still_cleans(self, hdc):
        device = runner.Device()
        hdc.side_effect = ["[Empty]", "[Success]", "DEV tcp:19640 tcp:19640 [Reverse]",
                           "DEV tcp:19640 tcp:19640 [Reverse]", "[Success]", "[Empty]"]
        report = {"run": RUN, "stages": []}
        with patch.object(device, "stage", side_effect=[
                ("PASS", ""), runner.ProbeError("stage timeout"), ("PASS", "")]):
            self.assertFalse(runner.execute(device, report, 1, lambda: None))
        self.assertEqual([s["stage"] for s in report["stages"]], ["roundtrip", "upload1", "cleanup"])
        self.assertEqual(report["stages"][1]["status"], "FAIL")
        self.assertIsNone(device.mapping)


if __name__ == "__main__":
    unittest.main()

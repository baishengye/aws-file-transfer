"""模拟 USB 工具和临时服务。只运行映射逻辑，不访问设备、文件或网络。"""
from contextlib import contextmanager, redirect_stdout
import importlib.util
import io
from pathlib import Path
import signal
import unittest
from unittest.mock import patch


SOURCE = Path(__file__).resolve().parents[1] / "scripts/serve-transfers.py"
spec = importlib.util.spec_from_file_location("gui_server", SOURCE)
gui = importlib.util.module_from_spec(spec)
spec.loader.exec_module(gui)
PORT = "tcp:19640"
H_ID, A_ID = "private-hdc-id", "private-adb-id"
H_MAP = f"{H_ID} {PORT} {PORT} [Reverse]"
A_MAP = f"UsbFfs {PORT} {PORT}"


class GuiServiceTests(unittest.TestCase):
    def setUp(self):
        self.h_state = "USB Connected"
        self.a_state = "device"
        self.h_map = self.a_map = ""
        self.events = []
        self.stop = gui.Stop()
        self.output = io.StringIO()
        self.during = lambda: None
        # 保留真实的 Device 和 Phone，严格限制它们可以发出的命令。
        for mock in (patch.dict(gui.Device.__init__.__globals__, {"hdc": self.hdc}),
                     patch.dict(gui.HARMONY, {"hdc": self.hdc}),
                     patch.dict(gui.Phone.__init__.__globals__, {"command": self.adb}),
                     patch.object(gui, "fixture", self.fixture),
                     patch.object(gui.subprocess, "Popen", side_effect=AssertionError("unexpected process"))):
            mock.start()
            self.addCleanup(mock.stop)

    @contextmanager
    def fixture(self, report):
        self.events.append("server+")
        try:
            yield
        finally:
            self.events.append("server-")

    def hdc(self, *args, **kwargs):
        if args == ("list", "targets"):
            return H_ID if self.h_state else "[Empty]"
        if args == ("list", "targets", "-v"):
            return H_ID + " " + self.h_state + " more private info"
        self.assertEqual(args[:2], ("-t", H_ID))
        if args[2:] == ("fport", "ls"):
            return self.h_map
        if args[2:] == ("rport", PORT, PORT):
            self.assertFalse(self.h_map)
            self.h_map = H_MAP
            self.events.append("H+")
            return ""
        self.assertEqual(args[2:], ("fport", "rm", PORT, PORT))
        self.assertEqual(self.h_map, H_MAP)
        self.h_map = ""
        self.events.append("H-")
        return ""

    def adb(self, *args, **kwargs):
        if args == ("adb", "-d", "get-state"):
            return self.a_state
        if args == ("adb", "-d", "get-serialno"):
            return A_ID
        self.assertEqual(args[:3], ("adb", "-s", A_ID))
        if args[3:] == ("reverse", "--list"):
            return self.a_map
        if args[3:] == ("reverse", "--no-rebind", PORT, PORT):
            self.assertFalse(self.a_map)
            self.a_map = A_MAP
            self.events.append("A+")
            return ""
        self.assertEqual(args[3:], ("reverse", "--remove", PORT))
        self.assertEqual(self.a_map, A_MAP)
        self.a_map = ""
        self.events.append("A-")
        return ""

    def simulate(self):
        def waiting(seconds, stop):
            self.assertEqual(seconds, 42)
            self.events.append("wait")
            self.during()
        with patch.object(gui, "wait", waiting), redirect_stdout(self.output):
            code = gui.run(42, self.stop)
        for secret in (H_ID, A_ID, "private info"):
            self.assertNotIn(secret, self.output.getvalue())
        return code

    def test_both_platforms_share_one_server_and_release_before_shutdown(self):
        self.assertEqual(self.simulate(), 0)
        self.assertEqual(self.events, ["server+", "H+", "A+", "wait", "A-", "H-", "server-"])

    def test_harmony_only(self):
        self.a_state = "unauthorized"
        self.assertEqual(self.simulate(), 0)
        self.assertEqual(self.events, ["server+", "H+", "wait", "H-", "server-"])

    def test_android_only_excludes_harmony_network_transport(self):
        self.h_state = "TCP Connected"
        self.assertEqual(self.simulate(), 0)
        self.assertEqual(self.events, ["server+", "A+", "wait", "A-", "server-"])

    def test_no_authorized_target_does_not_start_service(self):
        self.a_state = "offline"
        for self.h_state in ("", "USB Unauthorized", "USB Connected\nsecond USB Connected"):
            self.assertEqual(self.simulate(), 1)
            self.assertEqual(self.events, [])

    def test_never_reuse_or_remove_existing_mappings(self):
        self.h_map, self.a_map = H_MAP, A_MAP
        self.assertEqual(self.simulate(), 1)
        self.assertEqual(self.events, [])
        self.assertEqual((self.h_map, self.a_map), (H_MAP, A_MAP))

    def test_conflict_during_startup_still_allows_other_platform(self):
        @contextmanager
        def busy(_):
            self.h_map = H_MAP
            yield

        with patch.object(gui, "fixture", busy):
            self.assertEqual(self.simulate(), 0)
        self.assertEqual(self.events, ["A+", "wait", "A-"])
        self.assertEqual(self.h_map, H_MAP)

    def test_changed_mapping_does_not_break_cleanup_of_others(self):
        self.during = lambda: setattr(self, "a_map", f"other {PORT} tcp:3333")
        self.assertEqual(self.simulate(), 1)
        self.assertEqual(self.events, ["server+", "H+", "A+", "wait", "H-", "server-"])
        self.assertEqual(self.a_map, f"other {PORT} tcp:3333")

    def test_interrupt_during_open_defers_until_ownership_is_known(self):
        original = gui.Device.open

        def interrupted(device):
            self.stop(signal.SIGHUP, None)
            original(device)

        with patch.object(gui.Device, "open", interrupted):
            self.assertEqual(self.simulate(), 0)
        self.assertEqual(self.events, ["server+", "H+", "H-", "server-"])

    def test_wait_reacts_to_enter_and_deadline_even_without_stdin(self):
        with patch.object(gui.select, "select", return_value=([object()], [], [])) as ready:
            gui.wait(None, self.stop)
            ready.assert_called_once()
            with patch.object(gui.time, "monotonic", side_effect=(100, 100, 102)), \
                    patch.object(gui.time, "sleep") as sleep:
                gui.wait(2, self.stop)
                sleep.assert_called_once_with(.25)
                ready.assert_called_once()

    def test_stop_signal_interrupts_interactive_wait_and_closes_both_devices(self):
        def interrupted(*_):
            self.stop(signal.SIGINT, None)
            return [], [], []
        with patch.object(gui.select, "select", interrupted), redirect_stdout(self.output):
            self.assertEqual(gui.run(None, self.stop), 0)
        self.assertEqual(self.events, ["server+", "H+", "A+", "A-", "H-", "server-"])

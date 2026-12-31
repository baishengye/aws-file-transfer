"""模拟 adb、签名检查和 RustFS，验证 Android 真机运行器。测试不会启动设备命令或服务。"""
from contextlib import contextmanager, redirect_stderr, redirect_stdout
import importlib.util
import io
import itertools
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch
import zipfile


SOURCE = Path(__file__).resolve().parents[1] / 'scripts/test-android.py'
spec = importlib.util.spec_from_file_location('android_runner', SOURCE)
runner = importlib.util.module_from_spec(spec)
spec.loader.exec_module(runner)
RUN = 'ea' * 16
SERIAL = 'TEST_DEVICE_ID'
SECRET = 'PrivateToken123'
REMOTE = '/data/app/~~TEST_PACKAGE/io.awsft.probe-test/base.apk'
PORT = 'tcp:19640'
MAPPING = 'UsbFfs tcp:19640 tcp:19640'
OTHER = 'UsbFfs tcp:19642 tcp:19640'

# 独立列出基本流程，不从被测 EXPECTED 反推正确回执，也不要求可选专项参与基本回归。
FIRST = 'bytes=5242880 sent=1 reused=0 complete=0 sts=1 paused=1 callbacks=2 initial=0'
REST = 'bytes=13631488 sent=2 reused=1 complete=1 sts=1 resumed=1 callbacks=4 initial=5242880 final=1'
BASE = {'up1': FIRST, 'up2': REST, 'down1': FIRST, 'down2': REST + ' verified=13631488 ack=2',
        'cleanup': 'deleted=404 local=1'}


def log(name, pid, result=None, bits=64):
    detail = result if result is not None else 'PASS ' + BASE[name]
    if detail.startswith('PASS '):
        detail += f' bits={bits}'
    return f'I/FTProbe( {pid}): FTPROBE {RUN} {name} {detail}'


class LogTests(unittest.TestCase):
    def test_only_this_run_this_phase_and_a_unique_positive_pid(self):
        row = log('up1', 4321)
        old = row.replace(RUN, 'bc' * 16) + '\n' + log('up2', 4322)
        self.assertIsNone(runner.result_line(old, RUN, 'up1', 'arm64-v8a'))
        self.assertEqual(runner.result_line(old + '\n' + row, RUN, 'up1', 'arm64-v8a'), '4321')
        for bad in (row + '\n' + row, row + '\n' + log('up1', 4323), 'prefix ' + row,
                    row.replace('FTProbe', 'Another'), row.replace('I/', 'D/'),
                    log('up1', 0), log('up1', '04321'), log('up1', '-1')):
            with self.subTest(bad=bad), self.assertRaises(runner.Error):
                runner.result_line(bad, RUN, 'up1', 'arm64-v8a')

    def test_bytes_reuse_pause_resume_callbacks_ack_and_cleanup_must_all_match(self):
        for phase, metrics in BASE.items():
            row = log(phase, 4321)
            self.assertEqual(runner.result_line(row, RUN, phase, 'arm64-v8a'), '4321')
            for field in metrics.split():
                changed = field.split('=')[0] + '=999'
                for wrong in (row.replace(field, changed), row.replace(' ' + field, ''), row + ' ' + field):
                    with self.subTest(phase=phase, wrong=wrong), self.assertRaises(runner.Error):
                        runner.result_line(wrong, RUN, phase, 'arm64-v8a')

    def test_command_failure_does_not_include_arguments_output_or_serial(self):
        args = ('adb', '-s', SERIAL, 'shell', SECRET)
        for failure in (OSError(SECRET), subprocess.TimeoutExpired(args, 10, output=SECRET)):
            with patch.object(subprocess, 'run', side_effect=failure), self.assertRaises(runner.Error) as caught:
                runner.command(*args)
            self.assertNotIn(SECRET, str(caught.exception))
            self.assertNotIn(SERIAL, str(caught.exception))
        failed = subprocess.CompletedProcess(args, 1, stdout=SECRET, stderr=SERIAL)
        with patch.object(subprocess, 'run', return_value=failed), self.assertRaises(runner.Error) as caught:
            runner.command(*args)
        self.assertNotIn(SECRET, str(caught.exception))
        self.assertNotIn(SERIAL, str(caught.exception))


class AndroidRunnerTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.out = self.root / '.work/android'
        self.apk = self.out / 'debug/probe.apk'
        self.aar = self.out / 'sdk/aws-s3-file-transfer.aar'
        self.path = self.out / 'checks' / (RUN + '.json')
        self.package(self.apk, True)
        self.package(self.aar, False)
        self.abilist = 'arm64-v8a,armeabi-v7a,armeabi'
        self.installed_abi = None
        self.mappings = [OTHER]
        self.sequence = []
        self.started = []
        self.pids = {name: str(46972 + i) for i, name in enumerate(BASE)}
        self.logs = {name: log(name, pid) for name, pid in self.pids.items()}
        self.device_sha = runner.sha(self.apk)
        self.process = None
        self.fail_stop = self.fail_fixture = self.replace_mapping = self.drop_mapping = False
        self.race = False
        self.active = False
        self.raised = None
        self.stdout = io.StringIO()

    @staticmethod
    def library(abi, probe):
        # 独立构造小端共享库头，避免从运行器的 ABIS 直接反推预期。
        width, machine, size, offset = (1, 40, 52, 40) if abi == 'armeabi-v7a' else (2, 183, 64, 52)
        header = bytearray(size)
        header[:7] = b'\x7fELF' + bytes([width, 1, 1])
        header[16:24] = bytes([3, 0, machine, 0, 1, 0, 0, 0])
        header[offset] = size
        symbols = b'Java_io_awsft_transfer_TransferStore_nativeGet Java_io_awsft_transfer_S3Transfer_nativeParts'
        if probe:
            symbols += (b' Java_io_awsft_probe_ProbeActivity_issue Java_io_awsft_probe_ProbeActivity_deleteRemote'
                        b' Java_io_awsft_probe_ProbeActivity_playIssue Java_io_awsft_probe_ProbeActivity_playDelete'
                        b' Java_io_awsft_probe_ProbeActivity_checkSparse'
                        b' http://127.0.0.1: ft-local-test ft-harmony-test play.min.io')
        return bytes(header) + symbols

    def package(self, path, probe, abis=('armeabi-v7a', 'arm64-v8a'), override=None):
        path.parent.mkdir(parents=True, exist_ok=True)
        with zipfile.ZipFile(path, 'w') as package:
            for abi in abis:
                name = ('lib' if probe else 'jni') + '/' + abi + '/libawsft.so'
                lib = (override or {}).get(abi, self.library(abi, probe))
                package.writestr(zipfile.ZipInfo(name), lib)

    @contextmanager
    def fixture(self, report):
        self.assertTrue(report['installed_verified'])
        self.active = True
        report['rustfs_version'] = '1.1.0'
        try:
            yield
        finally:
            self.active = False
            if self.fail_fixture:
                raise runner.Error('fixture cleanup failed')

    def command(self, *args, **kwargs):
        if args[0] == 'bash':
            self.assertEqual(args[1:], ('scripts/build-android.sh', '--probe'))
            self.sequence.append('build')
            return ''
        if Path(args[0]).name == 'apksigner':
            self.assertEqual(args[1:], ('verify', '--min-sdk-version', '28', self.apk))
            self.sequence.append('verify')
            return ''
        if args == ('adb', '-d', 'get-state'):
            return 'device'
        if args == ('adb', '-d', 'get-serialno'):
            return SERIAL
        # 绑定后任何命令都必须明确指定同一台设备。
        self.assertEqual(args[:3], ('adb', '-s', SERIAL))
        cmd = args[3:]
        if cmd[:2] == ('shell', 'getprop'):
            return {'ro.product.model': 'Demo 1', 'ro.build.version.sdk': '34',
                    'ro.product.cpu.abilist': self.abilist}[cmd[2]]
        if cmd[:3] == ('install', '-r', '--abi'):
            self.assertEqual(cmd[4:], (str(self.apk),))
            self.installed_abi = cmd[3]
            self.sequence.append('install')
            return 'Performing Streamed Install\nSuccess'
        if cmd == ('shell', 'pm', 'path', runner.BUNDLE):
            return 'package:' + REMOTE
        if cmd == ('shell', 'sha256sum', REMOTE):
            return self.device_sha + '  ' + REMOTE
        self.assertTrue(self.active)
        if cmd == ('reverse', '--list'):
            return '\n'.join(self.mappings)
        if cmd == ('reverse', '--no-rebind', PORT, PORT):
            self.assertEqual(self.mappings, [OTHER])
            if self.race:
                # 列表查询和新建映射之间由外部接管端口。运行器不能删掉对方的映射。
                self.mappings.append('UsbFfs tcp:19640 tcp:19699')
                raise runner.Error('reverse conflict')
            self.sequence.append('bind')
            self.mappings.append(MAPPING)
            return ''
        if cmd == ('reverse', '--remove', PORT):
            self.assertEqual(self.mappings, [OTHER, MAPPING])
            self.sequence.append('remove')
            self.mappings.remove(MAPPING)
            return ''
        if cmd == ('shell', 'am', 'force-stop', runner.BUNDLE):
            self.sequence.append('stop')
            self.process = None
            return ''
        if cmd == ('shell', f'pidof {runner.BUNDLE} >/dev/null; echo $?'):
            return '127' if self.fail_stop else '1'
        if cmd == ('shell', 'pidof', runner.BUNDLE):
            return self.process
        if cmd[:3] == ('shell', 'am', 'start'):
            self.assertEqual(cmd[3:-1], ('-W', '-n', runner.BUNDLE + '/.ProbeActivity',
                                        '--es', 'run', RUN, '--es', 'stage'))
            name = cmd[-1]
            self.assertEqual(self.sequence[-1], 'stop')
            self.assertIn(name, self.pids)
            self.sequence.append(name)
            self.started.append(name)
            self.process = self.pids[name]
            return 'Status: ok'
        self.assertEqual(cmd, ('logcat', '-d', '-v', 'brief', '-s', 'FTProbe:I'))
        name = self.started[-1]
        if name == 'cleanup':
            if self.replace_mapping:
                self.mappings[-1] = 'UsbFfs tcp:19640 tcp:19699'
            if self.drop_mapping:
                self.mappings.pop()
        elif self.raised:
            raise self.raised
        return self.logs[name]

    def invoke(self, *args, success=False):
        with patch.multiple(runner, ROOT=self.root, OUT=self.out, APK=self.apk, AAR=self.aar,
                            command=self.command, fixture=self.fixture, source_hash=lambda: '1' * 64), \
                patch.dict(os.environ), patch.object(runner.time, 'sleep'), \
                patch.object(runner.time, 'monotonic', side_effect=itertools.count(0, 10)), \
                patch.object(runner.secrets, 'token_hex', return_value=RUN), \
                patch.object(runner.sys, 'argv', [str(SOURCE), *args]), \
                patch.object(subprocess, 'run', side_effect=AssertionError('unexpected real process')), \
                redirect_stdout(self.stdout), redirect_stderr(self.stdout):
            self.assertEqual(runner.main(), 0 if success else 1, self.stdout.getvalue())
        self.assertFalse(self.active)
        self.assertFalse(self.path.with_suffix('.tmp').exists())
        raw = self.path.read_text(encoding='utf-8')
        # PID 仅用于比对日志来源，序列号、路径、原始日志、敏感输入不应进入终端或归档。
        for value in (SERIAL, SECRET, REMOTE, 'FTPROBE ', str(self.root), *self.pids.values()):
            self.assertNotIn(value, raw + self.stdout.getvalue())
        report = json.loads(raw)
        self.assertEqual(report['status'], 'PASS' if success else 'FAIL')
        self.assertEqual([row['stage'] for row in report['stages']],
                         self.started if not self.fail_stop else ['up1', 'cleanup'])
        return report

    def test_basic_flow_verifies_before_install_and_restarts_for_each_stage(self):
        report = self.invoke(success=True)
        self.assertEqual(self.installed_abi, 'arm64-v8a')
        self.assertTrue(all(row['process_bits'] == 64 for row in report['stages']))
        self.assertCountEqual(report['packaged_abis'], ['arm64-v8a', 'armeabi-v7a'])
        self.assertEqual(self.started, list(BASE))
        self.assertEqual(self.sequence[:4], ['build', 'verify', 'install', 'bind'])
        self.assertEqual(self.sequence[-2:], ['stop', 'remove'])
        self.assertEqual(self.mappings, [OTHER])
        self.assertTrue(report['signature_verified'] and report['native_verified'] and report['installed_verified'])
        self.assertEqual([row['detail'] for row in report['stages']], list(BASE.values()))
        self.assertTrue(all(row['status'] == 'PASS' for row in report['stages']))

    def invoke_p0(self, drop):
        self.pids['p0'] = '61002'
        self.logs['p0'] = log('p0', 61002, 'PASS assets=4 small=65536 stale=1 canceled=1 meters=2 '
                             'refreshes=1 recovered=3 verified=13631488 off_t=64 sparse=4294967393')
        observed = dict(ignored=1, expired=2, denied=1, drop=drop, recovered=3, renewed=3)
        from types import SimpleNamespace
        from contextlib import nullcontext
        mock = nullcontext(SimpleNamespace(counts=lambda: observed))
        with patch.object(runner.Phone, 'faults', return_value=mock):
            report = self.invoke('--p0', success=drop == 1)
        self.assertEqual(self.started, ['up1', 'up2', 'down1', 'down2', 'p0', 'cleanup'])
        self.assertEqual(self.mappings, [OTHER])
        return report['stages'][-2]

    def test_p0_checks_server_fault_counts(self):
        self.assertEqual(self.invoke_p0(1)['counts']['expired'], 2)

    def test_missing_drop_rejected_even_if_phone_says_success(self):
        self.assertEqual(self.invoke_p0(0)['status'], 'FAIL')

    def test_existing_package_is_still_verified_and_installed(self):
        self.invoke('--install', success=True)
        self.assertEqual(self.sequence[:3], ['verify', 'install', 'bind'])

    def test_device_digest_mismatch_prevents_starting_fixture(self):
        self.device_sha = '0' * 64
        self.invoke()
        self.assertEqual(self.sequence, ['build', 'verify', 'install'])

    def test_probe_markers_are_rejected_in_public_aar(self):
        self.package(self.aar, False, override={'armeabi-v7a': self.library('armeabi-v7a', True)})
        self.invoke('--install')
        self.assertEqual(self.sequence, ['verify'])

    def test_armv7_can_be_forced_and_all_restarts_must_be_32_bit(self):
        self.logs = {name: log(name, pid, bits=32) for name, pid in self.pids.items()}
        report = self.invoke('--install', '--abi', 'armeabi-v7a', success=True)
        self.assertEqual(report['abi'], 'armeabi-v7a')
        self.assertEqual(self.installed_abi, 'armeabi-v7a')
        self.assertTrue(all(row['process_bits'] == 32 for row in report['stages']))

    def test_armv7_only_device_uses_its_own_default(self):
        self.abilist = 'armeabi-v7a,armeabi'
        self.logs = {name: log(name, pid, bits=32) for name, pid in self.pids.items()}
        self.invoke('--install', success=True)
        self.assertEqual(self.installed_abi, 'armeabi-v7a')

    def test_unsupported_device_or_explicit_abi_mismatch_before_install(self):
        for available, args in [('arm64-v8a', ['--abi', 'armeabi-v7a']), ('x86_64,x86', []), ('', [])]:
            with self.subTest(available=available):
                self.abilist = available
                self.sequence.clear()
                self.invoke('--install', *args)
                self.assertEqual(self.sequence, ['verify'])

    def test_ignored_abi_request_is_rejected_even_if_the_first_process_was_correct(self):
        self.logs['up1'] = log('up1', self.pids['up1'], bits=32)
        report = self.invoke('--install', '--abi', 'armeabi-v7a')
        self.assertEqual(self.started, ['up1', 'up2', 'cleanup'])
        self.assertEqual(report['stages'][1]['status'], 'FAIL')
        self.assertIn('位数', report['stages'][1]['error'])

    def test_old_single_abi_or_wrongly_labeled_library_rejected_before_install(self):
        for probe, path in [(False, self.aar), (True, self.apk)]:
            with self.subTest(probe=probe):
                self.sequence.clear()
                self.package(path, probe, abis=['arm64-v8a'])
                self.invoke('--install')
                self.assertEqual(self.sequence, ['verify'])
                self.sequence.clear()
                self.package(path, probe, override={'armeabi-v7a': self.library('arm64-v8a', probe)})
                self.invoke('--install')
                self.assertEqual(self.sequence, ['verify'])
                self.package(path, probe)

    def test_invalid_elf_header_or_missing_marker_rejected_per_abi(self):
        for abi in ('arm64-v8a', 'armeabi-v7a'):
            code = self.library(abi, True)
            for invalid in (code[:7], code[:5] + b'\x02' + code[6:], code[:18] + b'\x03' + code[19:],
                            code.replace(b'checkSparse', b'dummy'), code.replace(b'play.min.io', b'dummy')):
                with self.subTest(abi=abi), self.assertRaises(runner.Error):
                    runner.verify_library(invalid, abi, True)

    def test_reused_pid_cannot_confirm_a_restart(self):
        self.pids['up2'] = self.pids['up1']
        self.logs['up2'] = log('up2', self.pids['up2'])
        report = self.invoke()
        self.assertEqual(self.started, ['up1', 'up2', 'cleanup'])
        self.assertEqual([row['status'] for row in report['stages']], ['PASS', 'FAIL', 'PASS'])
        self.assertEqual(self.mappings, [OTHER])

    def test_valid_looking_log_from_another_process_is_rejected(self):
        self.logs['down1'] = log('down1', 1234)
        self.invoke()
        self.assertEqual(self.started, ['up1', 'up2', 'down1', 'cleanup'])

    def test_existing_reverse_mapping_is_preserved(self):
        self.mappings.append(MAPPING)
        self.invoke()
        self.assertEqual(self.mappings, [OTHER, MAPPING])
        self.assertEqual(self.sequence, ['build', 'verify', 'install'])

    def test_changed_reverse_mapping_is_never_removed(self):
        self.replace_mapping = True
        self.invoke()
        self.assertEqual(self.mappings, [OTHER, 'UsbFfs tcp:19640 tcp:19699'])
        self.assertNotIn('remove', self.sequence)

    def test_reverse_port_race_does_not_remove_someone_elses_mapping(self):
        self.race = True
        self.invoke()
        self.assertEqual(self.mappings, [OTHER, 'UsbFfs tcp:19640 tcp:19699'])
        self.assertEqual(self.started, [])

    def test_disappeared_mapping_prevents_success(self):
        self.drop_mapping = True
        self.invoke()
        self.assertEqual(self.mappings, [OTHER])
        self.assertNotIn('remove', self.sequence)

    def test_stop_command_error_is_not_treated_as_a_dead_process(self):
        self.fail_stop = True
        self.invoke()
        self.assertEqual(self.started, [])
        self.assertEqual(self.mappings, [OTHER])

    def test_rejected_metrics_do_not_leak_raw_data_and_still_trigger_cleanup(self):
        self.logs['up1'] += ' token=' + SECRET
        self.invoke()
        self.assertEqual(self.started, ['up1', 'cleanup'])
        self.assertEqual(self.mappings, [OTHER])

    def test_only_stale_receipts_eventually_time_out_and_cleanup(self):
        self.logs['up2'] = self.logs['up2'].replace(RUN, 'bc' * 16)
        report = self.invoke()
        self.assertEqual(self.started, ['up1', 'up2', 'cleanup'])
        self.assertEqual(report['stages'][1]['status'], 'FAIL')
        self.assertEqual(self.mappings, [OTHER])

    def test_unrecognized_failure_step_is_not_archived(self):
        self.logs['up1'] = log('up1', self.pids['up1'], 'FAIL step=' + SECRET)
        self.invoke()
        self.assertEqual(self.started, ['up1', 'cleanup'])

    def test_whitelisted_step_is_preserved(self):
        self.logs['up2'] = log('up2', self.pids['up2'], 'FAIL step=reopen')
        report = self.invoke()
        self.assertIn('reopen', report['stages'][1]['error'])
        self.assertEqual(self.started, ['up1', 'up2', 'cleanup'])

    def test_interruption_still_cleans_resources_and_hides_exception_text(self):
        self.raised = KeyboardInterrupt(SECRET)
        self.invoke()
        self.assertEqual(self.started, ['up1', 'cleanup'])
        self.assertEqual(self.mappings, [OTHER])

    def test_bad_cleanup_receipt_prevents_success(self):
        self.logs['cleanup'] = self.logs['cleanup'].replace('deleted=404', 'deleted=200')
        report = self.invoke()
        self.assertEqual(report['stages'][-1]['status'], 'FAIL')
        self.assertEqual(self.mappings, [OTHER])

    def test_fixture_shutdown_failure_prevents_success(self):
        self.fail_fixture = True
        self.invoke()
        self.assertEqual(self.started, list(BASE))
        self.assertEqual(self.mappings, [OTHER])


if __name__ == '__main__':
    unittest.main()

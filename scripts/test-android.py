#!/usr/bin/env python3
"""Android 开发验证。仅在一台已授权 USB 设备上使用本机临时 RustFS 和诊断 APK。"""
import argparse
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import secrets
import subprocess
import sys
import time
import zipfile

ROOT = Path(__file__).resolve().parents[1]
COMMON = runpy.run_path(str(ROOT / 'scripts/test-harmony.py'))
Error, fixture, utc = COMMON['ProbeError'], COMMON['fixture'], COMMON['utc']
OUT = ROOT / '.work/android'
APK = OUT / 'debug/probe.apk'
AAR = OUT / 'sdk/aws-s3-file-transfer.aar'
BUNDLE = 'io.awsft.probe'
PORT = 'tcp:19640'
# 文件夹名称不能证明打包架构。安装前需分别检查 ELF 位宽和 e_machine。
ABIS = {'arm64-v8a': (64, 183), 'armeabi-v7a': (32, 40)}
FIRST = 'bytes=5242880 sent=1 reused=0 complete=0 sts=1 paused=1 callbacks=2 initial=0'
REST = 'bytes=13631488 sent=2 reused=1 complete=1 sts=1 resumed=1 callbacks=4 initial=5242880 final=1'
EXPECTED = {'up1': FIRST, 'up2': REST, 'down1': FIRST, 'down2': REST + ' verified=13631488 ack=2',
            'p0': ('assets=4 small=65536 stale=1 canceled=1 meters=2 refreshes=1 recovered=3 '
                   'verified=13631488 off_t=64 sparse=4294967393'),
            'cleanup': 'deleted=404 local=1'}


def command(*args, timeout=30):
    # 不转发设备序列号、日志正文、本地路径或 adb 输出中的外部数据。
    try:
        proc = subprocess.run(args, capture_output=True, text=True, errors='replace', timeout=timeout, cwd=ROOT)
    except (OSError, subprocess.TimeoutExpired):
        raise Error('命令不可用或执行超时') from None
    if proc.returncode:
        raise Error('命令执行失败 ' + Path(args[0]).name)
    return proc.stdout.strip()


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def result_line(lines, run, name, abi):
    # 每个阶段都在新进程中产生一条唯一记录。原始日志与 PID 不写入归档。
    marker = f'FTPROBE {run} {name} '
    rows = [line for line in lines.splitlines() if marker in line]
    if not rows:
        return None
    hit = re.fullmatch(r'I/FTProbe\s*\(\s*([1-9][0-9]*)\):\s*' + re.escape(marker) + r'(.+)', rows[0])
    if len(rows) != 1 or hit is None:
        raise Error('重复或无法识别的诊断结果')
    detail = hit[2]
    if re.fullmatch(r'FAIL step=(?:load|directory|remote_cleanup|local_cleanup|source|reopen|resume|sts|'
                    r'upload|download|progress|pause|snapshot|digest|ack|assets|queue|fault|small|abi)', detail):
        raise Error(detail)
    # 安装请求可能被系统忽略。每个新进程都必须通过 Process.is64Bit() 自报实际位数。
    if not detail.endswith(' bits=' + str(ABIS[abi][0])):
        raise Error('应用进程位数与指定 ABI 不一致或缺少位数回执')
    if detail != f'PASS {EXPECTED[name]} bits={ABIS[abi][0]}':
        raise Error('阶段指标不符合预期')
    return hit[1]


class Phone:
    def __init__(self):
        if command('adb', '-d', 'get-state') != 'device':
            raise Error('需要一台已授权的 Android USB 设备')
        self.target = command('adb', '-d', 'get-serialno')
        if not self.target or self.target == 'unknown':
            raise Error('无法绑定原设备')
        self.owned = None

    def adb(self, *args, timeout=30):
        return command('adb', '-s', self.target, *args, timeout=timeout)

    def mappings(self, port=PORT):
        return [line for line in self.adb('reverse', '--list').splitlines()
                if len(line.split()) >= 2 and line.split()[-2] == port]

    def bind(self, port):
        if self.mappings(port):
            raise Error('手机测试端口已占用，保留原映射')
        self.adb('reverse', '--no-rebind', port, port)
        rows = self.mappings(port)
        if len(rows) != 1 or rows[0].split()[-2:] != [port, port]:
            raise Error('无法确认测试映射')
        return rows[0]

    def unbind(self, port, mapping):
        if self.mappings(port) != [mapping]:
            raise Error('映射已变化，保留现有映射')
        self.adb('reverse', '--remove', port)
        if self.mappings(port):
            raise Error('端口清理未确认')

    def open(self):
        self.owned = self.bind(PORT)

    def close(self):
        if self.owned is not None:
            self.unbind(PORT, self.owned)
            self.owned = None

    @contextmanager
    def faults(self, run):
        # 两个平台共用同一套故障注入服务。服务端必须独立核对实际请求数。
        port = 'tcp:19641'
        with runpy.run_path(str(ROOT / 'scripts/harmony_faults.py'))['serve'](run) as server:
            owned = self.bind(port)
            try:
                yield server
            finally:
                self.unbind(port, owned)

    def stop(self):
        self.adb('shell', 'am', 'force-stop', BUNDLE)
        # pidof 返回 1 才代表进程已退出。区分命令故障和无存活进程。
        for _ in range(10):
            if self.adb('shell', f'pidof {BUNDLE} >/dev/null; echo $?') == '1':
                return
            time.sleep(.15)
        raise Error('诊断进程仍在运行')

    def stage(self, run, name, abi):
        self.stop()
        launch = self.adb('shell', 'am', 'start', '-W', '-n', BUNDLE + '/.ProbeActivity',
                          '--es', 'run', run, '--es', 'stage', name)
        if 'Status: ok' not in launch or 'Error' in launch or 'Exception' in launch:
            raise Error('诊断 Activity 启动失败')
        deadline = time.monotonic() + 80
        while time.monotonic() < deadline:
            logs = self.adb('logcat', '-d', '-v', 'brief', '-s', 'FTProbe:I')
            pid = result_line(logs, run, name, abi)
            if pid:
                if self.adb('shell', 'pidof', BUNDLE) != pid:
                    raise Error('诊断结果进程不匹配')
                return pid
            time.sleep(.8)
        raise Error('未收到应用回执')


def exercise(phone, report, save):
    pids = set()

    def step(name):
        print(name, flush=True)
        row = dict(stage=name, status='FAIL', start_utc=utc())
        report['stages'].append(row)
        try:
            if name == 'p0':
                with phone.faults(report['run']) as server:
                    pid = phone.stage(report['run'], name, report['abi'])
                    counts = server.counts()
                    if counts != COMMON['GATE']['FAULT_COUNTS']:
                        raise Error('故障服务请求次数不符')
                    row['counts'] = counts
            else:
                pid = phone.stage(report['run'], name, report['abi'])
            if pid in pids:
                raise Error('阶段未使用新进程')
            pids.add(pid)
            row.update(status='PASS', detail=EXPECTED[name], process_bits=ABIS[report['abi']][0])
            print(' ', row['status'], row['detail'], flush=True)
            return True
        except Error as exc:
            row['error'] = str(exc)
            print(' ', row['error'], file=sys.stderr, flush=True)
            return False
        finally:
            save()

    try:
        phone.open()
        try:
            phases = ('up1', 'up2', 'down1', 'down2')
            if report.get('scope') == 'p0':
                phases += ('p0',)
            passed = all(step(n) for n in phases)
        finally:
            cleaned = step('cleanup')
        return passed and cleaned
    finally:
        try:
            if phone.owned is not None:
                phone.stop()
        finally:
            phone.close()


def source_hash():
    paths = [p for base in ('include', 'src', 'platforms/android', 'examples/android-probe', 'third_party/aws-crt')
             for p in (ROOT / base).rglob('*') if not set(p.parts) & {'.cxx', 'build', '.gradle', '.idea', '.kotlin'}
             and p.name not in ('.DS_Store', 'local.properties') and p.is_file()
             and p.suffix not in ('.md', '.apk', '.aar', '.so', '.iml')]
    paths.append(ROOT / 'probes/minio_play.h')
    paths.extend(ROOT / 'scripts' / name for name in ('android-env.sh', 'prepare-android-native.sh', 'harmony_faults.py',
        'build-android.sh', 'test-android.py', 'test-harmony.py', 'harmony-fixture.py', 'fetch-harmony-crt.sh',
        'prepare-harmony-sqlite.sh'))
    value = hashlib.sha256()
    for path in sorted(paths):
        value.update(path.relative_to(ROOT).as_posix().encode() + b'\0' + hashlib.sha256(path.read_bytes()).digest())
    return value.hexdigest()


def verify_library(lib, abi, probe):
    bits, machine = ABIS[abi]
    elf_class, header_size, size_offset = (2, 64, 52) if bits == 64 else (1, 52, 40)
    # 仅接收对应位宽的小端 ELF 动态库，拒绝截断或被重命名的其他架构文件。
    if (len(lib) < header_size or lib[:7] != b'\x7fELF' + bytes([elf_class, 1, 1])
            or int.from_bytes(lib[16:18], 'little') != 3
            or int.from_bytes(lib[18:20], 'little') != machine
            or int.from_bytes(lib[size_offset:size_offset+2], 'little') != header_size):
        raise Error('原生库 ELF 架构或头部错误 ' + abi)
    if not all(b'Java_io_awsft_transfer_' + symbol in lib
               for symbol in (b'TransferStore_nativeGet', b'S3Transfer_nativeParts')):
        raise Error('JNI 入口缺失 ' + abi)
    for marker in (b'Java_io_awsft_probe_', b'http://127.0.0.1:', b'ft-local-test', b'ft-harmony-test',
                   b'play.min.io'):
        if (marker in lib) != probe:
            raise Error('诊断库隔离校验失败 ' + abi)
    if probe and not all(b'Java_io_awsft_probe_ProbeActivity_' + entry in lib
                         for entry in (b'issue', b'deleteRemote', b'playIssue', b'playDelete', b'checkSparse')):
        raise Error('诊断 JNI 入口缺失 ' + abi)


def verify_packages(report):
    sdk = Path(os.getenv('ANDROID_SDK_ROOT') or os.getenv('ANDROID_HOME') or Path.home() / 'Library/Android/sdk')
    os.environ['JAVA_HOME'] = os.getenv('ANDROID_JAVA_HOME', '/Applications/Android Studio.app/Contents/jbr/Contents/Home')
    os.environ['PATH'] = str(sdk / 'platform-tools') + os.pathsep + os.environ.get('PATH', '')
    command(sdk / 'build-tools/35.0.0/apksigner', 'verify', '--min-sdk-version', '28', APK)
    for archive, folder, probe in ((AAR, 'jni', False), (APK, 'lib', True)):
        names = [f'{folder}/{abi}/libawsft.so' for abi in ABIS]
        with zipfile.ZipFile(archive) as data:
            if sorted(n for n in data.namelist() if n.endswith('.so')) != sorted(names):
                raise Error('原生库清单错误')
            for abi, name in zip(ABIS, names):
                verify_library(data.read(name), abi, probe)
    report['packaged_abis'] = list(ABIS)
    report.update(aar_sha256=sha(AAR), apk_sha256=sha(APK), signature_verified=True, native_verified=True)


def select_abi(abilist, requested):
    # 按系统声明的优先顺序选择。显式指定时不回退，避免把 64 位测试计为 ARMv7 通过。
    for abi in abilist.split(','):
        if abi in ABIS and (requested is None or requested == abi):
            return abi
    raise Error('设备未声明支持所需的 Android ABI')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--p0', action='store_true', help='增加队列、续签、断流恢复和文件描述符检查')
    parser.add_argument('--install', action='store_true', help='使用已构建的诊断 APK，仍执行验签和安装')
    parser.add_argument('--abi', choices=ABIS, help='按指定架构安装和验证，默认遵循设备支持列表顺序')
    args = parser.parse_args()
    run = secrets.token_hex(16)
    folder = OUT / 'checks'
    folder.mkdir(exist_ok=True, parents=True)
    path = folder / (run + '.json')
    report = dict(schema=1, platform='android', scope='p0' if args.p0 else 'base', run=run,
                  start_utc=utc(), status='FAIL', stages=[])

    def save():
        temp = path.with_suffix('.tmp')
        temp.write_text(json.dumps(report, ensure_ascii=False, indent=2) + '\n')
        os.replace(temp, path)

    try:
        if not args.install:
            before = source_hash()
            command('bash', 'scripts/build-android.sh', '--probe', timeout=1500)
            if before != source_hash():
                raise Error('构建期间源码已变化')
            report['source_sha256'] = before
        verify_packages(report)
        phone = Phone()
        for name, prop, rule in [('model', 'ro.product.model', r'[\w.() -]{1,64}'),
                                 ('api', 'ro.build.version.sdk', r'[0-9]{1,3}')]:
            field = phone.adb('shell', 'getprop', prop)
            if not re.fullmatch(rule, field):
                raise Error('设备型号或架构不匹配')
            report[name] = field
        report['abi'] = select_abi(phone.adb('shell', 'getprop', 'ro.product.cpu.abilist'), args.abi)
        if int(report['api']) < 28 or sha(APK) != report['apk_sha256']:
            raise Error('系统版本过低或安装文件已变化')
        print('Android', report['model'], 'API', report['api'], report['abi'], flush=True)
        if 'Success' not in phone.adb('install', '-r', '--abi', report['abi'], str(APK), timeout=100).splitlines():
            raise Error('未确认 APK 安装成功')
        installed = phone.adb('shell', 'pm', 'path', BUNDLE)
        if not re.fullmatch(r'package:/data/app/[a-zA-Z0-9_.~+/=-]+/base\.apk', installed):
            raise Error('无法核对已安装 APK')
        if not phone.adb('shell', 'sha256sum', installed[8:]).startswith(report['apk_sha256'] + ' '):
            raise Error('设备上的 APK 摘要不一致')
        report['installed_verified'] = True
        with fixture(report):
            if not exercise(phone, report, save):
                raise Error('本轮未通过')
        report['status'] = 'PASS'
    except (Error, OSError, KeyError, zipfile.BadZipFile, subprocess.TimeoutExpired, KeyboardInterrupt) as exc:
        report['error'] = str(exc) if isinstance(exc, Error) else '本地构建产物错误或中断'
        print(report['error'], file=sys.stderr)
    finally:
        report['end_utc'] = utc()
        save()
        print(report['status'], path.relative_to(ROOT))
    return int(report['status'] != 'PASS')


if __name__ == '__main__':
    sys.exit(main())

#!/usr/bin/env python3
"""仅在本机已有 iPhone 17 Pro 模拟器上执行 iOS SDK 开发验证。"""
import argparse
from contextlib import nullcontext
import hashlib
import json
from pathlib import Path
import plistlib
import re
import runpy
import secrets
from statistics import median
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / '.work/ios'
APP = OUT / 'app/Build/Products/Debug-iphonesimulator/AWSFTProbe.app'
BUNDLE = 'io.awsft.iosprobe'
MODEL = 'iPhone 17 Pro'
COMMON = runpy.run_path(str(ROOT / 'scripts/test-harmony.py'))
Error, fixture, utc = COMMON['ProbeError'], COMMON['fixture'], COMMON['utc']
FIRST = 'bytes=5242880 sent=1 reused=0 paused=1 callbacks=2'
REST = 'bytes=13631488 sent=2 reused=1 resumed=1 callbacks=4'
CHECKS = {'up1': FIRST + ' expired=1', 'up2': REST, 'down1': FIRST,
          'down2': REST + ' sha256=1 ack=2', 'cancel': 'canceled=1 cleanup=2',
          'small': 'bytes=65536 stale=1 sha256=1', 'cleanup': 'deleted=404 local=1'}
FAILURES = set('directory source reopen resume expiry upload download progress pause early_publish '
               'snapshot digest pending ack cancel put stale get sts marker unconfirmed '
               'remote_cleanup local_cleanup'.split())


def prepare(build):
    """构建目标始终固定为 iOS Simulator，安装前检查应用身份与平台。"""
    actions = ['clean', 'build'] if build else ['build']
    subprocess.run(['xcodebuild', '-quiet', '-project', 'examples/ios-probe/AWSFTProbe.xcodeproj',
                    '-scheme', 'AWSFTProbe', '-configuration', 'Debug', '-sdk', 'iphonesimulator',
                    '-destination', 'generic/platform=iOS Simulator', '-derivedDataPath', OUT / 'app',
                    *actions], cwd=ROOT, check=True, timeout=600)
    info = plistlib.loads((APP / 'Info.plist').read_bytes())
    if info.get('CFBundleIdentifier') != BUNDLE or info.get('CFBundleSupportedPlatforms') != ['iPhoneSimulator']:
        raise Error('诊断应用的目标平台或标识不符')
    return hashlib.sha256((APP / 'Frameworks/AWSFTDiagnostics.framework/AWSFTDiagnostics').read_bytes()).hexdigest()


def sim(*args, timeout=60):
    result = subprocess.run(['xcrun', 'simctl', *args], cwd=ROOT, capture_output=True,
                            text=True, timeout=timeout, check=False)
    if result.returncode:
        raise Error('simctl ' + args[0] + ' 执行失败')
    return result.stdout.strip()


def simulator():
    # 只枚举 CoreSimulator 中已安装且可用的设备，不接受任意 UDID 或物理设备。
    choices = []
    for runtime, devices in json.loads(sim('list', 'devices', 'available', '--json'))['devices'].items():
        match = re.fullmatch(r'com\.apple\.CoreSimulator\.SimRuntime\.iOS-([0-9]+(?:-[0-9]+)*)', runtime)
        if not match:
            continue
        version = tuple(map(int, match[1].split('-')))
        for device in devices:
            if (device.get('isAvailable') and device['name'] == MODEL and version[0] >= 15
                    and device['state'] in ('Booted', 'Shutdown', 'Booting')
                    and re.fullmatch(r'[A-Fa-f0-9-]{36}', device['udid'])):
                choices.append((version, device['state'] == 'Booted', device['udid']))
    if not choices:
        raise Error('本机找不到可用的 iPhone 17 Pro 模拟器')
    version, _, device = max(choices)
    sim('bootstatus', device, '-b', timeout=300)
    sim('install', device, APP, timeout=120)
    return device, '.'.join(map(str, version))


def live_progress(samples):
    """只统计首片内未确认的进度，排除起点、整片确认、合并与发布事件。"""
    if not isinstance(samples, list) or not 3 <= len(samples) <= 64:
        raise Error('首个 5 MiB 分片内缺少连续进度')
    last_ms = last_bytes = 0
    intervals = []
    for point in samples:
        if not isinstance(point, list) or len(point) != 2 or any(type(n) is not int for n in point):
            raise Error('进度回执格式错误')
        ms, moved = point
        if not 0 < moved < 5 * 1024 * 1024 or moved < last_bytes or not last_ms < ms <= 90000:
            raise Error('首片采样越界或未递增')
        if last_ms:
            intervals.append(ms - last_ms)
        last_ms, last_bytes = point
    # 缓冲时允许补报相同读数，但必须实测至少三个不同的分片内位置。
    distinct = len({row[1] for row in samples})
    if distinct < 3:
        raise Error('首片缺少不同的实测字节数')
    # 采样周期约 200 ms。系统批量发送时可多等几轮，1 秒补报允许少量调度误差。
    typical = median(intervals)
    if min(intervals) < 100 or not 150 <= typical <= 1050 or max(intervals) > 1150:
        print('在途样本（毫秒，字节）', samples, flush=True)
        raise Error('分片内进度回调间隔异常')
    return dict(count=len(samples), distinct=distinct, median_ms=typical, max_interval_ms=max(intervals),
                confirmed_bytes=0, elapsed_ms_and_bytes=samples)


def stage(device, folder, run, mode, name, pids):
    # 按唯一轮次、阶段和进程号验收原子写入的回执，避免误把旧结果当成本次通过。
    path = folder / ('awsft-' + run + '-' + name + '.json')
    if path.exists():
        raise Error('本轮回执已存在')
    line = sim('launch', '--terminate-running-process', device, BUNDLE, '--awsft-self-test', run, name, mode)
    match = re.fullmatch(re.escape(BUNDLE) + r':\s*([1-9][0-9]*)', line)
    if not match or int(match[1]) in pids:
        raise Error('无法确认阶段使用独立进程')
    pid = int(match[1])
    pids.add(pid)
    deadline = time.monotonic() + (360 if mode == 'play' else 90)
    while not path.is_file():
        if time.monotonic() >= deadline:
            raise Error('等待模拟器应用回执超时')
        time.sleep(.25)
    measure = mode == 'live' and name in ('up1', 'down1')
    if path.is_symlink() or path.stat().st_size > (2048 if measure else 1024):
        raise Error('无效回执文件')
    row = json.loads(path.read_text())
    status = row.pop('status', None)
    samples = row.pop('samples', None) if measure else None
    if row != dict(run=run, stage=name, pid=pid, mode=mode):
        raise Error('回执与本轮启动记录不符')
    path.unlink()
    if status != 'PASS':
        raise Error('未通过 ' + (status if status in FAILURES else 'unknown'))
    return live_progress(samples) if measure else None


def exercise(device, report):
    mode = report['mode']
    folder = Path(sim('get_app_container', device, BUNDLE, 'data')) / 'Library/Caches'
    pids = set()

    def check(name):
        row = dict(stage=name, status='FAIL', start_utc=utc())
        report['stages'].append(row)
        print(name, flush=True)
        try:
            live = stage(device, folder, report['run'], mode, name, pids)
            if live:
                row['live'] = live
                print(' 首片在途回调', live['count'], '中位间隔', live['median_ms'], 'ms', flush=True)
        except Error as exc:
            row['error'] = str(exc)
            print(' FAIL', exc, file=sys.stderr, flush=True)
            return False
        row.update(status='PASS', checks=CHECKS[name])
        print(' PASS', row['checks'], flush=True)
        return True

    phases = ('small',) if mode == 'play' else ('up1', 'up2', 'down1', 'down2', 'cancel', 'small')
    try:
        passed = all(check(name) for name in phases)
    finally:
        # 无论哪个阶段失败都尝试清理，随后恢复该诊断应用的手动页。
        try:
            cleaned = check('cleanup')
        finally:
            sim('launch', '--terminate-running-process', device, BUNDLE)
    return passed and cleaned


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', action='store_true', help='先清理再由 Xcode 构建诊断应用及依赖')
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--play', action='store_true', help='仅在公共 MinIO Play 上测试 64 KiB 合成数据')
    mode.add_argument('--live', action='store_true', help='通过本机限速中继核对上传和下载的分片内进度')
    args = parser.parse_args()
    report = dict(schema=1, platform='ios-simulator', model=MODEL,
                  mode='play' if args.play else 'live' if args.live else 'local',
                  run=secrets.token_hex(16), start_utc=utc(), status='FAIL', stages=[])
    folder = OUT / 'checks'
    folder.mkdir(exist_ok=True, parents=True)
    path = folder / (report['run'] + '.json')
    try:
        report['probe_framework_sha256'] = prepare(args.build)
        device, report['ios'] = simulator()
        print(MODEL, 'Simulator', report['ios'], report['mode'], flush=True)
        with nullcontext() if args.play else fixture(report):
            relay = nullcontext()
            if args.live:
                limiter = runpy.run_path(str(ROOT / 'scripts/ios_live.py'))
                report['bytes_per_second_per_connection'] = limiter['RATE']
                relay = limiter['throttle']()
            with relay:
                passed = exercise(device, report)
        if passed:
            report['status'] = 'PASS'
    except Error as exc:
        print(exc, file=sys.stderr)
    except (OSError, ValueError, subprocess.SubprocessError) as exc:
        print('构建或模拟器调用异常', type(exc).__name__, file=sys.stderr)
    finally:
        report['end_utc'] = utc()
        path.write_text(json.dumps(report, ensure_ascii=False, indent=2) + '\n')
        print(report['status'], path.relative_to(ROOT))
    return 0 if report['status'] == 'PASS' else 1


if __name__ == '__main__':
    sys.exit(main())

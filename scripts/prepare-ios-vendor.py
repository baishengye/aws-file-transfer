#!/usr/bin/env python3
"""维护用：由固定校验的上游归档构建 iOS 私有依赖。Xcode 工程无需运行本脚本。"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import zipfile

ROOT = Path(__file__).resolve().parents[1]
LOCK = ROOT / 'third_party/aws-crt'
DEST = ROOT / 'platforms/ios/Vendor'
SQLITE = 'sqlite-amalgamation-3500400'
SQLITE_SHA = '1d3049dd0f830a025a53105fc79fd2ab9431aea99e137809d064d8ee8356b032'
MODULES = 'aws-c-common aws-c-cal aws-c-io aws-c-compression aws-c-http aws-c-sdkutils aws-c-auth aws-checksums aws-c-s3'.split()
LIB = 'libAWSFTDependencies.a'
FRAMEWORK = 'AWSFTDependencies.xcframework'

# 构建目录只收录上游 C 代码。核心、ObjC 接口和调试入口由 Xcode 单独编译。
CMAKE = r"""
cmake_minimum_required(VERSION 3.22)
project(AWSFTDependencies LANGUAGES C CXX ASM)
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(IN_SOURCE_BUILD ON CACHE BOOL "" FORCE)
set(AWS_USE_SECITEM ON CACHE BOOL "" FORCE)
set(USE_S2N OFF CACHE BOOL "" FORCE)
set(HAS_MOUTLINE_ATOMICS OFF CACHE BOOL "" FORCE)
set(DEPS "${CMAKE_CURRENT_SOURCE_DIR}/deps")
add_compile_options(-mno-outline-atomics "-ffile-prefix-map=${CMAKE_CURRENT_SOURCE_DIR}=AWSFTDependencies")
list(APPEND CMAKE_MODULE_PATH "${DEPS}/aws-c-common/cmake")
foreach(lib IN LISTS MODULES)
  add_subdirectory("${DEPS}/${lib}" "${lib}" EXCLUDE_FROM_ALL)
endforeach()
include("${LOCK_DIR}/limit.cmake")
add_library(private_sqlite STATIC sqlite3.c)
target_compile_definitions(private_sqlite PRIVATE SQLITE_OMIT_LOAD_EXTENSION SQLITE_THREADSAFE=1)
"""


def call(*args):
    subprocess.run(args, check=True)


def output(*args):
    return subprocess.check_output(args, text=True).strip()


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def check(path, expected):
    if not path.is_file() or digest(path) != expected:
        raise ValueError(f'缺少锁定归档或校验失败 {path.name}')


def prepare(base, cache):
    revisions = dict(row.split() for row in (LOCK / 'sources.lock').read_text().splitlines())
    hashes = {name: sha for sha, name in (row.split() for row in (LOCK / 'archive.sha256').read_text().splitlines())}
    sources = {}
    for name in MODULES:
        archive = cache / 'ohos-crt' / f'{name}-{revisions[name]}.tar.gz'
        check(archive, hashes[archive.name])
        sources[name] = {'revision': revisions[name], 'sha256': hashes[archive.name]}
        target = base / 'deps' / name
        target.mkdir(parents=True)
        call('tar', '-xzf', archive, '--strip-components=1', '-C', target)
    sqlite_zip = cache / 'sqlite/sqlite.zip'
    check(sqlite_zip, SQLITE_SHA)
    with zipfile.ZipFile(sqlite_zip) as archive:
        for item in ('sqlite3.c', 'sqlite3.h'):
            (base / item).write_bytes(archive.read(SQLITE + '/' + item))
    sources['sqlite'] = {'revision': SQLITE, 'sha256': SQLITE_SHA}
    (base / 'CMakeLists.txt').write_text(CMAKE)
    return sources


def build(base, platform):
    build_dir = base / platform
    call('cmake', '-S', base, '-B', build_dir, '-G', 'Ninja', '-DCMAKE_SYSTEM_NAME=iOS',
         '-DCMAKE_OSX_SYSROOT=' + output('xcrun', '--sdk', platform, '--show-sdk-path'),
         '-DCMAKE_SYSTEM_PROCESSOR=arm64', '-DCMAKE_OSX_ARCHITECTURES=arm64',
         '-DCMAKE_OSX_DEPLOYMENT_TARGET=15.0', '-DCMAKE_BUILD_TYPE=Release',
         '-DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY', '-DMODULES=' + ';'.join(MODULES),
         '-DLOCK_DIR=' + str(LOCK))
    call('cmake', '--build', build_dir, '--target', 'aws-c-s3', 'private_sqlite', '--parallel', '8')
    # CRT 内含多个同名对象文件。给每个成员加上唯一序号，避免直接解包时覆盖。
    objects = build_dir / 'members'
    objects.mkdir()
    paths = []
    for name in MODULES + ['private_sqlite']:
        folder = build_dir if name == 'private_sqlite' else build_dir / name
        part = sorted((folder / 'CMakeFiles' / (name + '.dir')).rglob('*.o'))
        if not part:
            raise ValueError(f'{name} 没有产生对象文件')
        for item in part:
            dst = objects / f'{len(paths):04}-{item.name}'
            shutil.copyfile(item, dst)
            paths.append(dst)
    archive = build_dir / LIB
    call('xcrun', 'libtool', '-static', '-D', '-o', archive, *paths)
    validate_archive(archive)
    if os.fsencode(base.name) in archive.read_bytes():
        raise ValueError(f'{platform} 中存在本机构建路径')
    return archive


def validate_archive(path):
    symbols = set(output('xcrun', 'nm', '-gUj', path).splitlines())
    if (not {'_aws_s3_library_init', '_sqlite3_open_v2'} <= symbols or
            any(sym.startswith(('_ft_', '_OBJC_CLASS_$_AWSFT')) for sym in symbols)):
        raise ValueError(f'包含 SDK 业务符号或缺少依赖符号 {path}')


def verify():
    info = json.loads((DEST / 'manifest.json').read_text())
    for name, sha in info['patchSha256'].items():
        check(LOCK / name, sha)
    for name, sha in info['sha256'].items():
        check(DEST / name, sha)
    for sdk in ('ios-arm64', 'ios-arm64-simulator'):
        validate_archive(DEST / FRAMEWORK / sdk / LIB)
    print('iOS Vendor 依赖及响应大小限制校验通过')


def metadata(base, vendor, sources):
    # 附带上游许可和修改说明。iOS 使用系统 TLS，不包含 aws-lc 和 s2n。
    notices = ['AWS CRT dependencies for iOS',
               'The aws-c-s3 HTTP paths are modified to bound response sizes and report upload and download progress.']
    for name in MODULES:
        folder = base / 'deps' / name
        notices.append(f"===== {name} {sources[name]['revision']} =====")
        notices.append('LICENSE\n' + (folder / 'LICENSE').read_text())
        for doc in ('NOTICE', 'THIRD-PARTY-LICENSES.txt'):
            if (folder / doc).is_file():
                notices.append(doc + '\n' + (folder / doc).read_text())
    with (base / 'sqlite3.c').open() as f:
        sqlite = f.read(4096)
    begin = sqlite.index('** The author disclaims')
    notices.extend(['===== SQLite 3.50.4 =====', sqlite[begin:sqlite.index('********', begin)]])
    (vendor / 'THIRD-PARTY-NOTICES.txt').write_text('\n\n'.join(notices) + '\n')
    info = {
        'iosMinimum': '15.0',
        'xcode': output('xcodebuild', '-version').splitlines()[0],
        'sources': sources,
        'patchSha256': {name: digest(LOCK / name) for name in ('limit.cmake', 'response_limit.inc', 'transfer_progress.inc')},
        'sha256': {path.relative_to(vendor).as_posix(): digest(path)
                   for path in sorted(vendor.rglob('*')) if path.is_file() and path.name != 'manifest.json'},
    }
    (vendor / 'manifest.json').write_text(json.dumps(info, indent=2) + '\n')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cache', type=Path, default=ROOT / '.work', help='含 ohos-crt 和 sqlite 的本地校验归档目录')
    parser.add_argument('--scratch', type=Path, help='独立构建临时目录的父目录')
    parser.add_argument('--check', action='store_true', help='仅校验当前依赖和补丁，不重新构建')
    args = parser.parse_args()
    if args.check:
        return verify()
    if not shutil.which('cmake') or not shutil.which('ninja'):
        android = Path(os.environ.get('ANDROID_SDK_ROOT', Path.home() / 'Library/Android/sdk'))
        os.environ['PATH'] = str(android / 'cmake/3.22.1/bin') + os.pathsep + os.environ['PATH']
    with tempfile.TemporaryDirectory(prefix='awsft-vendor-', dir=args.scratch) as temp:
        base = Path(temp).resolve()
        sources = prepare(base, args.cache)
        inputs = []
        for platform in ('iphonesimulator', 'iphoneos'):
            inputs.extend(['-library', build(base, platform)])
        vendor = base / 'Vendor'
        vendor.mkdir()
        call('xcodebuild', '-create-xcframework', *inputs, '-output', vendor / FRAMEWORK)
        headers = vendor / 'Headers'
        for name in MODULES:
            shutil.copytree(base / 'deps' / name / 'include', headers, dirs_exist_ok=True)
        config = 'aws-c-common/generated/include/aws/common/config.h'
        check(base / 'iphoneos' / config, digest(base / 'iphonesimulator' / config))
        shutil.copyfile(base / 'iphoneos' / config, headers / 'aws/common/config.h')
        shutil.copyfile(base / 'sqlite3.h', headers / 'sqlite3.h')
        metadata(base, vendor, sources)
        shutil.copytree(vendor, DEST, dirs_exist_ok=True)
        verify()


if __name__ == '__main__':
    main()

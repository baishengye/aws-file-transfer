# 将任务库和 S3 库打入 HAR，分别核验默认版和诊断版的版本、依赖及测试代码隔离。
"""Stage isolated Hvigor inputs. The test library must never enter the SDK project."""
import argparse
import hashlib
import json
import os
import shutil
import subprocess
import tarfile
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
WORK = ROOT / ".work"
SDK = ROOT / "platforms/harmony"


def populate(project, probe):
    # 诊断版只复制源码和配置到临时工程，构建中断也不会将测试库或锁文件留在 SDK 工程中。
    version = json.loads((SDK / "transfer/oh-package.json5").read_text())["version"]
    if probe:
        version += "-probe"
        for name in ("AppScope", "hvigor", "transfer/src"):
            shutil.copytree(SDK / name, project / name)
        for name in ("build-profile.json5", "hvigorfile.ts", "oh-package.json5",
                     "transfer/Index.ets", "transfer/oh-package-lock.json5",
                     "transfer/build-profile.json5", "transfer/hvigorfile.ts"):
            shutil.copyfile(SDK / name, project / name)
        manifest = Path("transfer/oh-package.json5")
        info = json.loads((SDK / manifest).read_text())
        info["version"] = version
        (project / manifest).write_text(json.dumps(info))
    mode = "fts3_test" if probe else "fts3_sdk"
    native = {"libftcore": WORK / "ohos-core/libftcore.so",
              "libfts3": WORK / "ohos-crt/transfer" / mode / "stripped.so"}
    destination = project / "transfer/libs/arm64-v8a"
    destination.mkdir(parents=True, exist_ok=True)
    for name, source in native.items():
        shutil.copyfile(source, destination / (name + ".so"))
    return version, native


def verify(archive, version, native, probe):
    """核对入口、类型声明、版本和原生库内容，两种包均不得嵌入诊断库或固定测试目标。"""
    with tarfile.open(archive, "r:gz") as har:
        def read(name):
            entries = [m for m in har.getmembers() if m.name == "package/" + name]
            if len(entries) != 1 or not entries[0].isfile() or not entries[0].size:
                raise ValueError("Missing or invalid HAR entry " + name)
            return har.extractfile(entries[0]).read()

        read("Index.ets")
        if version.endswith("-probe") != probe or json.loads(read("oh-package.json5"))["version"] != version:
            raise ValueError("Wrong HAR profile")
        expected = {"package/libs/arm64-v8a/" + lib + ".so" for lib in native}
        if {m.name for m in har.getmembers() if m.name.endswith(".so")} != expected:
            raise ValueError("Unexpected HAR shared libraries")
        for name, source in native.items():
            read("src/main/cpp/types/" + name + "/Index.d.ts")
            data = read("libs/arm64-v8a/" + name + ".so")
            if data != source.read_bytes() or not data.startswith(b"\x7fELF"):
                raise ValueError("Wrong native library " + name)
            # 编译器和 CMake 可能分别使用 /private/tmp 与 /tmp，两个拼法都要检查。
            source_root = str(ROOT)
            if any(os.fsencode(path + "/") in data for path in {source_root, source_root.removeprefix("/private")}):
                raise ValueError("Build path in HAR " + name)
            # 诊断目标由独立 HAP 提供。协议支持由端点测试检查，不从二进制的 URL 字面量推断。
            if any(marker in data for marker in (b"ft-local-test", b"ft-harmony-test", b"play.min.io",
                                                 b"http://127.0.0.1:19640", b"http://127.0.0.1:19641")):
                raise ValueError("Fixture data in HAR")


def build(project, out, probe):
    version, native = populate(project, probe)
    subprocess.run(["ohpm", "install"], cwd=project, check=True)
    hvigor = Path(os.environ["NODE_HOME"]).parent / "hvigor/bin/hvigorw.js"
    subprocess.run(["node", str(hvigor), "--mode", "module", "-p", "module=transfer@default",
                    "-p", "product=default", "-p", "buildMode=release", "assembleHar",
                    "--no-daemon", "--no-incremental"], cwd=project, check=True)
    archive = project / "transfer/build/default/outputs/default/transfer.har"
    verify(archive, version, native, probe)
    output = out / "transfer.har"
    # 校验通过后在同一目录原子替换，避免下游读到复制中的归档。
    staging = out / "transfer.har.tmp"
    shutil.copyfile(archive, staging)
    sha = hashlib.sha256(staging.read_bytes()).hexdigest()
    checksum = out / "transfer.har.sha256.tmp"
    checksum.write_text(f"{sha}  {output.name}\n", encoding="ascii")
    staging.replace(output)
    checksum.replace(out / "transfer.har.sha256")
    print(version, sha, output)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--probe", action="store_true")
    args = parser.parse_args()
    out = WORK / ("harmony-sdk-test" if args.probe else "harmony-sdk")
    out.mkdir(exist_ok=True)
    if args.probe:
        with tempfile.TemporaryDirectory(dir=out) as temp:
            build(Path(temp), out, True)
    else:
        build(SDK, out, False)

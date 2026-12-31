"""只读检查已有的 arm64 宿主库和 HarmonyOS HAR，核对数据库符号隔离。"""
import argparse
import json
import os
from pathlib import Path
import subprocess
import tarfile
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def stats(output):
    names = {"imports": set(), "exports": set()}
    for line in output.splitlines():
        columns = line.split()
        if len(columns) < 2:
            continue
        name = columns[-1].split("@", 1)[0]
        if name == "sqlite3" or name.startswith(("sqlite3_", "sqlcipher_")):
            names["imports" if columns[-2] in ("U", "w", "v") else "exports"].add(name)
    return {"exports": len(names["exports"]), "imports": len(names["imports"]),
            "key_api_visible": bool((names["exports"] | names["imports"]) &
                                    {"sqlite3_key", "sqlite3_key_v2", "sqlite3_rekey", "sqlite3_rekey_v2"})}


def inspect(tool, path):
    with path.open("rb") as handle:
        header = handle.read(20)
    if len(header) != 20 or header[:6] != b"\x7fELF\x02\x01" or header[18:20] != b"\xb7\x00":
        raise ValueError("Expected arm64 ELF")
    result = subprocess.run([str(tool), "-D", str(path.resolve())], check=True,
                            capture_output=True, text=True, timeout=20)
    if not result.stdout.strip():
        raise ValueError("No dynamic symbol table")
    return stats(result.stdout)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("host", type=Path, help="独立测试宿主 arm64 共享库")
    parser.add_argument("--har", type=Path, default=ROOT / ".work/harmony-sdk/transfer.har")
    args = parser.parse_args()
    sdk = Path(os.environ.get("DEVECO_SDK_HOME", "/Applications/DevEco-Studio.app/Contents/sdk"))
    nm = sdk / "default/openharmony/native/llvm/bin/llvm-nm"
    try:
        result = {"host": inspect(nm, args.host)}
        with tempfile.TemporaryDirectory() as temp, tarfile.open(args.har, "r:gz") as har:
            for name in ("libftcore.so", "libfts3.so"):
                path = Path(temp) / name
                entries = [m for m in har.getmembers() if m.name == "package/libs/arm64-v8a/" + name]
                if len(entries) != 1 or not entries[0].isfile() or not 0 < entries[0].size <= 64 * 1024**2:
                    raise ValueError("Unexpected HAR layout")
                path.write_bytes(har.extractfile(entries[0]).read())
                result[name] = inspect(nm, path)
    except (ValueError, OSError, tarfile.TarError, subprocess.SubprocessError) as exc:
        parser.error("Unable to check arm64 libraries (" + type(exc).__name__ + ")")
    result["sdk_symbols_isolated"] = all(not s["imports"] and not s["exports"]
                                         for name, s in result.items() if name != "host")
    print(json.dumps(result, indent=2))
    return int(not result["sdk_symbols_isolated"])


if __name__ == "__main__":
    raise SystemExit(main())

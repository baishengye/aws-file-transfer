"""从已校验的原生依赖归档收集随包分发的上游声明，无需访问网络。"""
from pathlib import Path, PurePosixPath
import hashlib
import tarfile

ROOT = Path(__file__).resolve().parents[1]
LOCK = ROOT / "third_party/aws-crt"
WORK = ROOT / ".work"


def collect():
    digests = {name: sha for sha, name in
               (row.split() for row in (LOCK / "archive.sha256").read_text().splitlines())}
    texts = ["AWS CRT dependencies\nThe aws-c-s3 HTTP paths are modified to bound response sizes and report upload and download progress."]
    for row in (LOCK / "sources.lock").read_text().splitlines():
        project, revision = row.split()
        path = WORK / "ohos-crt" / f"{project}-{revision}.tar.gz"
        if hashlib.sha256(path.read_bytes()).hexdigest() != digests[path.name]:
            raise ValueError(f"归档校验失败 {project}")
        texts.append(f"===== {project} {revision} =====")
        with tarfile.open(path) as archive:
            files = {PurePosixPath(entry.name).name: entry for entry in archive
                     if entry.isfile() and len(PurePosixPath(entry.name).parts) == 2}
            if "LICENSE" not in files:
                raise ValueError(f"未找到 LICENSE {project}")
            for name in ("LICENSE", "NOTICE", "THIRD-PARTY-LICENSES.txt"):
                if name in files:
                    texts.append(name + "\n" + archive.extractfile(files[name]).read().decode())
    sqlite = (WORK / "sqlite/sqlite-amalgamation-3500400/sqlite3.c").read_text()[:4096]
    begin = sqlite.index("** The author disclaims")
    texts.extend(["===== SQLite 3.50.4 =====", sqlite[begin:sqlite.index("********", begin)]])
    # 项目许可与上游组件声明分开交付，保留各自的原文。
    (WORK / "LICENSE").write_bytes((ROOT / "LICENSE").read_bytes())
    (WORK / "THIRD-PARTY-NOTICES.txt").write_text("\n\n".join(texts) + "\n")


if __name__ == "__main__":
    collect()

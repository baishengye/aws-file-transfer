#!/usr/bin/env bash
# 在 .work 下准备固定版本的 SQLite 合并源码，校验归档后再解压。
set -euo pipefail
cd "$(dirname "$0")/.."
sqlite="$PWD/.work/sqlite"
mkdir -p "$sqlite"
if [[ ! -f "$sqlite/sqlite.zip" ]]; then
  curl -fLSs --max-time 120 https://www.sqlite.org/2025/sqlite-amalgamation-3500400.zip -o "$sqlite/sqlite.zip.part"
  mv "$sqlite/sqlite.zip.part" "$sqlite/sqlite.zip"
fi
(cd "$sqlite" && echo "1d3049dd0f830a025a53105fc79fd2ab9431aea99e137809d064d8ee8356b032  sqlite.zip" | shasum -a 256 -c -)
unzip -oq "$sqlite/sqlite.zip" -d "$sqlite"

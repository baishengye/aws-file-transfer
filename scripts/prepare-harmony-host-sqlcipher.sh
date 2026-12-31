#!/usr/bin/env bash
# 仅供诊断宿主。SDK 自身和普通 SQLite 构建都不需要 SQLCipher。
set -euo pipefail
cd "$(dirname "$0")/.."
base="$PWD/.work/host-deps"
version=4.14.0
archive="$base/sqlcipher-$version.tar.gz"
src="$base/sqlcipher-source"
gen="$base/sqlcipher"
mkdir -p "$src" "$gen"
if [[ ! -f "$archive" ]]; then
  curl -fLsS --retry 2 --connect-timeout 15 --max-time 180 \
    "https://codeload.github.com/sqlcipher/sqlcipher/tar.gz/refs/tags/v$version" -o "$archive.part"
  mv "$archive.part" "$archive"
fi
echo "67fb27e967a4a6968c0905691c89c908e7250dddc581b887c19ef981c737e473  $archive" | shasum -a 256 -c -
# 主机只负责生成合并源码。后续用 OHOS 工具链编译并链接到测试宿主。
if [[ ! -s "$gen/sqlite3.c" || ! -s "$gen/sqlite3.h" ]]; then
  tar -xzf "$archive" --strip-components=1 -C "$src"
  (cd "$gen" && export TMPDIR="$gen" && "$src/configure" --disable-shared --disable-tcl && make -j 4 sqlite3.c)
fi
echo "ea0bf0b08f688ca5d9312b2e33e7f81b3f4ae54b5016fb062ae1f2632a30a1b9  $gen/sqlite3.c" | shasum -a 256 -c -
echo "91190701218669c31d2f56835c98882074ad051f2d38afee9f5b9c35d8406149  $gen/sqlite3.h" | shasum -a 256 -c -

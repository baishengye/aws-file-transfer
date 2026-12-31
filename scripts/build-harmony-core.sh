#!/usr/bin/env bash
# 交叉编译 HarmonyOS 任务库，检查动态库只导出版本查询和任务存储接口。
set -euo pipefail
cd "$(dirname "$0")/.."
studio="${DEVECO_CONTENTS:-/Applications/DevEco-Studio.app/Contents}"
native="${DEVECO_SDK_HOME:-$studio/sdk}/default/openharmony/native"
tools="$native/build-tools/cmake/bin"
out="$PWD/.work/ohos-core"
bash scripts/prepare-harmony-sqlite.sh
"$tools/cmake" -S platforms/harmony/native -B "$out/build" -G Ninja \
  "-DCMAKE_MAKE_PROGRAM=$tools/ninja" "-DCMAKE_TOOLCHAIN_FILE=$native/build/cmake/ohos.toolchain.cmake" \
  -DOHOS_ARCH=arm64-v8a -DOHOS_COMPATIBLE_SDK_VERSION=12 -DOHOS_STL=c++_static -DCMAKE_BUILD_TYPE=Release
"$tools/cmake" --build "$out/build" --target ftcore -j 4
"$native/llvm/bin/llvm-strip" --strip-all -o "$out/libftcore.so" "$out/build/libftcore.so"
"$native/llvm/bin/llvm-nm" -D --defined-only "$out/libftcore.so" > "$out/exports.txt"
grep -q ' T ft_store_open$' "$out/exports.txt"
if grep -vE ' T ft_(abi_version|store_[a-z_]+)$' "$out/exports.txt"; then
  echo "Unexpected native exports" >&2
  exit 1
fi

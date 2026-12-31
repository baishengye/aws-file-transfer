#!/usr/bin/env bash
# 编译基于 AWS CRT 的 S3 动态库。仅 --probe 额外构建独立的诊断库。
set -euo pipefail
cd "$(dirname "$0")/.."
# macOS 的 /private/tmp 与 /tmp 可能同时出现在编译器输入中。
# DEPS 必须与 CMake 解析的源码路径一致，正式制品不保留开发机绝对路径。
root="$PWD"
if [[ "$root" == /private/tmp/* ]]; then root="${root#/private}"; fi
dir="$root/.work/ohos-crt"
map_flags="-ffile-prefix-map=\"$root\"=aws-file-transfer"
if [[ "$root" != "$(pwd -P)" ]]; then
  map_flags+=" -ffile-prefix-map=\"$(pwd -P)\"=aws-file-transfer"
fi
case "$#:${1:-}" in
  0:) mode=fts3_sdk; probe=OFF; targets=(fts3_sdk) ;;
  1:--probe) mode=fts3_test; probe=ON; targets=(crtprobe fts3_test) ;;
  *) echo "Usage: $0 [--probe]" >&2; exit 2 ;;
esac
native="${DEVECO_SDK_HOME:-/Applications/DevEco-Studio.app/Contents/sdk}/default/openharmony/native"
tools="$native/build-tools/cmake/bin"
# 先刷新任务库，确保分片传输链接的是本次构建的 C ABI。
bash scripts/build-harmony-core.sh
scripts/fetch-harmony-crt.sh
while read -r project rev; do
  destination="$dir/src/$project"
  if [[ ! -e "$destination/.$rev" ]]; then
    mkdir -p "$destination"
    tar -xzf "$dir/$project-$rev.tar.gz" --strip-components 1 -C "$destination"
    touch "$destination/.$rev"
  fi
done < third_party/aws-crt/sources.lock
# 为 OHOS 选用 Linux/POSIX 的 epoll 实现，保留 CMake 的 OHOS 目标平台。
io="$dir/src/aws-c-io/CMakeLists.txt"
if ! grep -q 'STREQUAL "OHOS"' "$io"; then
  sed 's/OR CMAKE_SYSTEM_NAME STREQUAL "Android")/OR CMAKE_SYSTEM_NAME STREQUAL "Android" OR CMAKE_SYSTEM_NAME STREQUAL "OHOS")/' "$io" > "$io.tmp"
  mv "$io.tmp" "$io"
  grep -q 'STREQUAL "OHOS"' "$io"
fi
opts=(-G Ninja "-DCMAKE_MAKE_PROGRAM=$tools/ninja" "-DCMAKE_TOOLCHAIN_FILE=$native/build/cmake/ohos.toolchain.cmake"
  -DOHOS_ARCH=arm64-v8a -DOHOS_COMPATIBLE_SDK_VERSION=12 -DCMAKE_BUILD_TYPE=Release
  "-DCMAKE_C_FLAGS=-Wno-unused-command-line-argument $map_flags" "-DCMAKE_CXX_FLAGS=$map_flags"
  -DCMAKE_POSITION_INDEPENDENT_CODE=ON)
# s2n 配置时会通过 try_compile 试链接，需先构建并安装目标平台的 AWS-LC。
"$tools/cmake" -S "$dir/src/aws-lc" -B "$dir/lc" "${opts[@]}" \
  -DBUILD_TESTING=OFF -DBUILD_TOOL=OFF -DBUILD_LIBSSL=OFF -DDISABLE_GO=ON \
  -DCMAKE_INSTALL_PREFIX="$dir/prefix" -DCMAKE_INSTALL_LIBDIR=lib
"$tools/cmake" --build "$dir/lc" -j 6 --target install
"$tools/cmake" -S platforms/harmony/crt -B "$dir/transfer" "-DFT_BUILD_PROBE=$probe" "${opts[@]}" \
  -DCMAKE_FIND_PACKAGE_PREFER_CONFIG=ON -Dcrypto_DIR="$dir/prefix/lib/crypto/cmake" -DDEPS="$dir/src"
"$tools/cmake" --build "$dir/transfer" -j 6 --target "${targets[@]}"
out="$dir/transfer/$mode"
"$native/llvm/bin/llvm-strip" --strip-all -o "$out/stripped.so" "$out/libfts3.so"
"$native/llvm/bin/llvm-nm" -D --defined-only "$out/stripped.so" > "$out/exports.txt"
grep -q ' T ft_s3_put_fd$' "$out/exports.txt"
grep -q ' T ft_s3_get_fd$' "$out/exports.txt"
grep -q ' T ft_s3_upload_fd$' "$out/exports.txt"
grep -q ' T ft_s3_verify_upload_fd$' "$out/exports.txt"
grep -q ' T ft_s3_download_file$' "$out/exports.txt"
grep -q ' T ft_s3_cleanup_cancelled$' "$out/exports.txt"
grep -q ' T ft_s3_upload_fd_observed$' "$out/exports.txt"
grep -q ' T ft_s3_upload_url_fd_observed$' "$out/exports.txt"
grep -q ' T ft_s3_download_file_observed$' "$out/exports.txt"
grep -q ' T ft_s3_download_url_observed$' "$out/exports.txt"
grep -q ' T ft_s3_cleanup_url$' "$out/exports.txt"
for method in configure configure_ex stats claim claim_url_upload cancel_url_upload enqueue enqueue_ex on_ready withdraw finish release; do
  grep -q " T ft_scheduler_${method}$" "$out/exports.txt"
done
if grep -vE ' T ft_(s3_((get|put|verify_upload)_fd|(upload_fd|download_file)(_observed)?|cleanup_cancelled|upload_url_fd_observed|download_url_observed|cleanup_url)|scheduler_(configure|configure_ex|stats|claim|claim_url_upload|cancel_url_upload|enqueue|enqueue_ex|on_ready|withdraw|finish|release))$' "$out/exports.txt"; then
  echo "Unexpected S3 native exports" >&2
  exit 1
fi
"$native/llvm/bin/llvm-readelf" -d "$out/stripped.so" > "$out/dependencies.txt"
if grep -Eq 'libc\+\+_shared\.so|\((RPATH|RUNPATH)\)' "$out/dependencies.txt" ||
    ! grep -Fq '[libftcore.so]' "$out/dependencies.txt"; then
  echo "Invalid S3 dependencies or embedded build path" >&2
  exit 1
fi

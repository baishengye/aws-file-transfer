#!/usr/bin/env bash
# 复用相同的锁定源码归档，源码解压和所有 Android 目标文件独立存放。
set -euo pipefail
source "$(dirname "$0")/android-env.sh"
# 两端共享校验后的源码，各自持有独立的 CMake、静态库及完成标记。
case "${1:-}" in arm64-v8a|armeabi-v7a) abi="$1" ;; *) echo "Unknown Android ABI" >&2; exit 2 ;; esac
[[ "${2:-}" =~ ^[0-9a-f]{16}$ ]] || exit 2
native="$out/native/$2/$abi"
# 配置使用已下载的锁定版本。首次运行或锁文件变化时重新校验并准备 Android 专用依赖。
key="$(cat third_party/aws-crt/{archive.sha256,sources.lock} scripts/{prepare-harmony-sqlite.sh,prepare-android-native.sh} "$ndk/source.properties" | shasum -a 256 | cut -d' ' -f1)"
if [[ -e "$native/ready-$key" && -f "$native/prefix/lib/libcrypto.a" && -f "$out/deps/aws-c-s3/CMakeLists.txt" &&
      -f .work/sqlite/sqlite-amalgamation-3500400/sqlite3.c ]]; then
  exit 0
fi
bash scripts/prepare-harmony-sqlite.sh
bash scripts/fetch-harmony-crt.sh
deps="$out/deps"
while read -r project rev; do
  destination="$deps/$project"
  if [[ ! -e "$destination/.$rev" ]]; then
    mkdir -p "$destination"
    tar -xzf ".work/ohos-crt/$project-$rev.tar.gz" --strip-components 1 -C "$destination"
    touch "$destination/.$rev"
  fi
done < third_party/aws-crt/sources.lock
opts=(-G Ninja "-DCMAKE_MAKE_PROGRAM=$tools/ninja" "-DCMAKE_TOOLCHAIN_FILE=$ndk/build/cmake/android.toolchain.cmake"
  "-DANDROID_ABI=$abi" -DANDROID_PLATFORM=android-28 -DANDROID_STL=c++_static
  "-DCMAKE_C_FLAGS=-D_FILE_OFFSET_BITS=64 \"-ffile-prefix-map=$root=aws-file-transfer\""
  -DANDROID_SUPPORT_FLEXIBLE_PAGE_SIZES=ON -DCMAKE_BUILD_TYPE=Release -DCMAKE_POSITION_INDEPENDENT_CODE=ON)
# s2n 配置期即需要用目标平台的 libcrypto 做试链接。
"$tools/cmake" -S "$deps/aws-lc" -B "$native/lc" "${opts[@]}" \
  -DBUILD_TESTING=OFF -DBUILD_TOOL=OFF -DBUILD_LIBSSL=OFF -DDISABLE_GO=ON \
  -DCMAKE_INSTALL_PREFIX="$native/prefix" -DCMAKE_INSTALL_LIBDIR=lib
"$tools/cmake" --build "$native/lc" -j 6 --target install
touch "$native/ready-$key"

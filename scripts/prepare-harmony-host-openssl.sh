#!/usr/bin/env bash
# 静态 libcrypto 只供独立的 SQLCipher 测试宿主链接。
set -euo pipefail
cd "$(dirname "$0")/.."
root="$PWD/.work/host-deps"
tag=openssl-3.5.4
sha=758b69feed5787dc12d34b0eb29b60d3c9d73d5a64760c62d93a6d26b344d65d
src="$root/$tag"
prefix="$root/openssl"
archive="$src.tar.gz"
sdk="${DEVECO_SDK_HOME:-/Applications/DevEco-Studio.app/Contents/sdk}"
native="$sdk/default/openharmony/native"
bin="$native/llvm/bin"
target=(--target=aarch64-linux-ohos "--sysroot=$native/sysroot")
mkdir -p "$root"

verify() {
  echo "$sha  $1" | shasum -a 256 -c -
}
if [[ ! -f "$archive" ]]; then
  curl -q -fsSL --proto '=https' --retry 2 --connect-timeout 12 --max-time 240 \
    "https://codeload.github.com/openssl/openssl/tar.gz/refs/tags/$tag" -o "$archive.part"
  verify "$archive.part"
  mv "$archive.part" "$archive"
else
  verify "$archive"
fi

# OpenSSL 的 linux-aarch64 仅用于选择 ARM64 和 POSIX 配置。
# 目标平台由 DevEco 的 OHOS 编译器、系统头文件、链接器和归档工具确定。
export CC="$bin/clang ${target[*]}"
export AR="$bin/llvm-ar" RANLIB="$bin/llvm-ranlib" NM="$bin/llvm-nm"
unset CROSS_COMPILE CFLAGS CPPFLAGS LDFLAGS
if [[ ! -f "$src/.extracted-$sha" ]]; then
  mkdir -p "$src"
  tar -xzf "$archive" --strip-components=1 -C "$src"
  touch "$src/.extracted-$sha"
fi
cd "$src"
if [[ ! -f Makefile ]] || ! grep -Fq "CC=\$(CROSS_COMPILE)$CC" Makefile; then
  perl Configure linux-aarch64 no-shared no-tests no-apps no-module no-dso no-docs \
    no-engine no-afalgeng -fPIC -fvisibility=hidden
fi
make -j6 build_generated >gen.log 2>&1 || { tail -n 30 gen.log >&2; exit 1; }
make -j6 libcrypto.a >build.log 2>&1 || { tail -n 30 build.log >&2; exit 1; }

# 先验证实际依赖的 OpenSSL 接口在 arm64 目标上可链接，再复制给 CMake 使用。
cat >link-check.c <<'EOF'
#include <openssl/evp.h>
void ft_host_link_check(void) {
    EVP_MAC *mac = EVP_MAC_fetch(NULL, "HMAC", NULL);
    EVP_MAC_free(mac);
}
EOF
"$bin/clang" "${target[@]}" -fPIC -shared -Wl,--no-undefined -Wl,--exclude-libs,ALL \
  -Iinclude link-check.c libcrypto.a -lm -o link-check.so
"$bin/llvm-readelf" -h link-check.so | grep -E 'Machine: +AArch64'
mkdir -p "$prefix/include/openssl" "$prefix/lib"
cp -p include/openssl/*.h "$prefix/include/openssl/"
cp -p libcrypto.a "$prefix/lib/libcrypto.a"
echo "HarmonyOS arm64-v8a $tag: $prefix/lib/libcrypto.a"

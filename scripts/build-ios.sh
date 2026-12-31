#!/usr/bin/env bash
# 仅生成 iOS 产物。诊断版只允许构建为模拟器切片。
set -euo pipefail
cd "$(dirname "$0")/.."
case "${1:-}" in ''|--probe) ;; *) echo "用法: bash scripts/build-ios.sh [--probe]" >&2; exit 2;; esac
work="$PWD/.work/ios"
# CMake 缓存含绝对路径。移动仓库后，打包命令自动使用新目录，保留原失效缓存。
cache="$work/cmake/$(printf '%s' "$PWD" | shasum -a 256 | cut -c1-16)"
if ! command -v cmake >/dev/null || ! command -v ninja >/dev/null; then
  export PATH="${ANDROID_SDK_ROOT:-$HOME/Library/Android/sdk}/cmake/3.22.1/bin:$PATH"
fi
mkdir -p "$work/deps"
bash scripts/fetch-harmony-crt.sh
bash scripts/prepare-harmony-sqlite.sh
while read -r project rev; do
  case "$project" in aws-lc|s2n) continue;; esac
  dep="$work/deps/$project"
  if [[ ! -f "$dep/.$rev" ]]; then
    tmp=$(mktemp -d "$work/deps/.extract.XXXXXX")
    tar -xzf ".work/ohos-crt/$project-$rev.tar.gz" -C "$tmp" --strip-components=1
    touch "$tmp/.$rev"
    if [[ -d "$dep" ]]; then mv "$dep" "$tmp.previous"; fi
    mv "$tmp" "$dep"
  fi
done < third_party/aws-crt/sources.lock
build_slice() {
  local platform="$1" variant="$2" dest="$3" dir="$cache/$1" sdk
  sdk=$(xcrun --sdk "$platform" --show-sdk-path)
  cmake -G Ninja -S platforms/ios -B "$dir" \
    -DCMAKE_SYSTEM_NAME=iOS -DCMAKE_OSX_SYSROOT="$sdk" -DCMAKE_SYSTEM_PROCESSOR=arm64 \
    -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=15.0 \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY
  cmake --build "$dir" --target "$variant" --parallel 8
  python3 -B scripts/package-ios.py "$dir" "$variant" "$dest"
}
if [[ "${1:-}" == --probe ]]; then
  build_slice iphonesimulator probe "$work/probe"
else
  build_slice iphonesimulator sdk "$work/simulator"
  build_slice iphoneos sdk "$work/device"
  output=$(mktemp -d "$work/.package.XXXXXX")
  xcodebuild -create-xcframework -framework "$work/simulator/AWSFT.framework" \
    -framework "$work/device/AWSFT.framework" -output "$output/AWSFT.xcframework"
  if [[ -d "$work/AWSFT.xcframework" ]]; then mv "$work/AWSFT.xcframework" "$output/previous"; fi
  mv "$output/AWSFT.xcframework" "$work/"
  (cd "$work" && ditto -c -k --keepParent AWSFT.xcframework "$output/AWSFT.xcframework.zip" &&
    mv "$output/AWSFT.xcframework.zip" . && shasum -a 256 AWSFT.xcframework.zip > AWSFT.xcframework.zip.sha256)
  echo "$work/AWSFT.xcframework"
fi

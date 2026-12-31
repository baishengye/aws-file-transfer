#!/usr/bin/env bash
# 与 Android Studio 走相同的 Gradle 模块，额外核对 JNI 动态库、测试标记和签名。
set -euo pipefail
source "$(dirname "$0")/android-env.sh"
case "$#:${1:-}" in
  0:) probe=0 ;;
  1:--probe) probe=1 ;;
  *) echo 'Usage: bash scripts/build-android.sh [--probe]' >&2; exit 2 ;;
esac
opts=(--console=plain)
if [[ "${FT_GRADLE_OFFLINE:-0}" = 1 ]]; then opts+=(--offline); fi
(cd platforms/android && ./gradlew "${opts[@]}" :transfer:assembleRelease)
jni="$ndk/toolchains/llvm/prebuilt/darwin-x86_64/bin"
aar="platforms/android/transfer/build/outputs/aar/transfer-release.aar"

# 不仅核对 ZIP 路径，还要验证真实 ELF 类型，防止两份目录误打进同一架构的库。
verify_libraries() {
  local package="$1" folder="$2" kind="$3" abi where so elf machine marker entries
  entries=$(unzip -Z1 "$package" | grep -E '\.so$' | LC_ALL=C sort)
  if [[ "$entries" != "$(printf '%s\n' "$folder/arm64-v8a/libawsft.so" "$folder/armeabi-v7a/libawsft.so")" ]]; then
    echo "Unexpected Android libraries: $kind" >&2; exit 1
  fi
  for abi in arm64-v8a armeabi-v7a; do
    where="$out/$kind/$abi"
    mkdir -p "$where"
    so="$where/libawsft.so"
    unzip -p "$package" "$folder/$abi/libawsft.so" > "$so"
    if [[ "$abi" == arm64-v8a ]]; then
      elf=ELF64; machine=AArch64
    else
      elf=ELF32; machine=ARM
    fi
    "$jni/llvm-readelf" -h "$so" > "$where/header"
    grep -Eq "Class:[[:space:]]+$elf$" "$where/header"
    grep -Eq "Machine:[[:space:]]+$machine$" "$where/header"
    "$jni/llvm-nm" -D --defined-only "$so" > "$where/symbols"
    grep -q ' Java_io_awsft_transfer_TransferStore_nativeGet$' "$where/symbols"
    grep -q ' Java_io_awsft_transfer_S3Transfer_nativeParts$' "$where/symbols"
    grep -q ' Java_io_awsft_transfer_S3Transfer_nativeByUrl$' "$where/symbols"
    if [[ "$kind" == sdk ]]; then
      if grep -vE ' T Java_io_awsft_transfer_(S3Transfer|TransferStore)_[A-Za-z0-9_]+$' "$where/symbols" ||
         LC_ALL=C grep -aqE 'ft-local-test|ft-harmony-test|http://127.0.0.1:|Java_io_awsft_probe_|play\.min\.io' "$so"; then
        echo "Invalid Android SDK exports or endpoint policy: $abi" >&2; exit 1
      fi
    else
      for marker in issue deleteRemote playIssue playDelete checkSparse; do
        grep -q " Java_io_awsft_probe_ProbeActivity_$marker$" "$where/symbols"
      done
    fi
    "$jni/llvm-readelf" -d "$so" > "$where/needed"
    if grep -Eq 'libc\+\+_shared|libsqlite|\((RPATH|RUNPATH)\)' "$where/needed"; then
      echo "Unexpected dependencies: $abi" >&2; exit 1
    fi
    echo "$kind $abi $elf $machine OK"
  done
}
verify_libraries "$aar" jni sdk
cp "$aar" "$out/sdk/aws-s3-file-transfer.aar"
(cd "$out/sdk" && shasum -a 256 aws-s3-file-transfer.aar > aws-s3-file-transfer.aar.sha256)
echo 'SDK OK .work/android/sdk/aws-s3-file-transfer.aar'
if [[ "$probe" == 0 ]]; then exit 0; fi
(cd examples/android-probe && ./gradlew "${opts[@]}" :app:assembleDebug)
apk="examples/android-probe/app/build/outputs/apk/debug/app-debug.apk"
"$bt/apksigner" verify --min-sdk-version 28 "$apk"
verify_libraries "$apk" lib debug
cp "$apk" "$out/debug/probe.apk"
echo 'Probe OK .work/android/debug/probe.apk'

#!/bin/bash
# Finder 双击时工作目录和 PATH 可能不同于开发终端。
set -eu
cd "$(dirname "$0")"
studio="${DEVECO_CONTENTS:-/Applications/DevEco-Studio.app/Contents}"
harmony="${DEVECO_SDK_HOME:-$studio/sdk}"
android="${ANDROID_SDK_ROOT:-${ANDROID_HOME:-$HOME/Library/Android/sdk}}"
export PATH="$harmony/default/openharmony/toolchains:$android/platform-tools:${PATH:-/usr/bin:/bin}:/usr/sbin:/sbin:/opt/homebrew/bin:/usr/local/bin"
exec python3 -B -u scripts/serve-transfers.py "$@"

#!/usr/bin/env bash
# 编译任务库和 S3 库，再打包并核对 HAR。默认版和 --probe 诊断版分目录输出。
set -euo pipefail

root="$(cd "$(dirname "$0")/.." && pwd)"
studio="${DEVECO_CONTENTS:-/Applications/DevEco-Studio.app/Contents}"
export DEVECO_SDK_HOME="${DEVECO_SDK_HOME:-$studio/sdk}"
export JAVA_HOME="${DEVECO_JAVA_HOME:-$studio/jbr/Contents/Home}"
export NODE_HOME="$studio/tools/node"
export PATH="$NODE_HOME/bin:$studio/tools/ohpm/bin:$PATH"
export HVIGOR_USER_HOME="${HVIGOR_USER_HOME:-$root/.work/hvigor}"

bash "$root/scripts/build-harmony-crt.sh" "$@"
python3 -B "$root/scripts/package-harmony-har.py" "$@"

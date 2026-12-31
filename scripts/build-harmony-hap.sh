#!/usr/bin/env bash
# 使用诊断版 HAR 和本地签名配置构建真机测试 HAP。
set -euo pipefail

root="$(cd "$(dirname "$0")/.." && pwd)"
studio="${DEVECO_CONTENTS:-/Applications/DevEco-Studio.app/Contents}"
export DEVECO_SDK_HOME="${DEVECO_SDK_HOME:-$studio/sdk}"
export JAVA_HOME="${DEVECO_JAVA_HOME:-$studio/jbr/Contents/Home}"
export NODE_HOME="$studio/tools/node"
export PATH="$NODE_HOME/bin:$studio/tools/ohpm/bin:$PATH"
export HVIGOR_USER_HOME="${HVIGOR_USER_HOME:-$root/.work/hvigor}"
# 共存验收的第二个宿主必须复用首个宿主的 HAR，避免归档时间改变 OHPM 锁文件。
case "$#:${1:-}" in
  0:) bash "$root/scripts/build-harmony-har.sh" --probe ;;
  1:--reuse-har) test -s "$root/.work/harmony-sdk-test/transfer.har" ;;
  *) echo "Usage: $0 [--reuse-har]" >&2; exit 2 ;;
esac
cd "$root/examples/harmony-probe"
if [[ ! -f build-profile.json5 ]]; then
  cp build-profile.template.json build-profile.json5
fi
ohpm install
# 禁用增量构建，确保本次生成新的签名 HAP，供运行器核对时间和签名。
node "$studio/tools/hvigor/bin/hvigorw.js" --mode module -p module=entry@default \
  -p product=default -p buildMode=debug assembleHap --no-daemon --no-incremental

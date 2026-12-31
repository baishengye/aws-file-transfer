#!/usr/bin/env bash
# 按锁文件并行下载 AWS CRT 依赖，下载和复用缓存时均校验归档的 SHA-256。
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p .work/ohos-crt
fetch() {
  local project="$1" rev="$2" repo="awslabs/$1" target=".work/ohos-crt/$1-$2.tar.gz"
  case "$project" in
    aws-lc) repo=aws/aws-lc ;;
    s2n) repo=aws/s2n-tls ;;
  esac
  if [[ ! -f "$target" ]]; then
    echo "Fetching $repo"
    curl -fLsS --retry 1 --connect-timeout 10 --max-time 150 "https://codeload.github.com/$repo/tar.gz/$rev" -o "$target.part"
    mv "$target.part" "$target"
  fi
  grep -F "  ${target##*/}" third_party/aws-crt/archive.sha256 | (cd .work/ohos-crt && shasum -a 256 -c -)
}
export -f fetch
xargs -P 4 -n 2 bash -ec 'fetch "$1" "$2"' _ < third_party/aws-crt/sources.lock

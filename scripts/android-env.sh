# 供本项目的 Android 构建脚本共用。优先采用本机已有的 Android Studio 工具链。
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$root"
sdk="${ANDROID_SDK_ROOT:-${ANDROID_HOME:-$HOME/Library/Android/sdk}}"
# 未打开过 Android Studio 的工程没有 local.properties，Gradle 也需使用同一 SDK。
export ANDROID_HOME="$sdk"
ndk="${ANDROID_NDK_HOME:-$sdk/ndk/29.0.14033849}"
tools="$sdk/cmake/3.22.1/bin"
bt="$sdk/build-tools/35.0.0"
export JAVA_HOME="${ANDROID_JAVA_HOME:-/Applications/Android Studio.app/Contents/jbr/Contents/Home}"
export PATH="$JAVA_HOME/bin:$sdk/platform-tools:$PATH"
out="$root/.work/android"
mkdir -p "$out"

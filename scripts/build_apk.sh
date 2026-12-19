#!/usr/bin/env bash
# 构建压缩 App（Kotlin + JNI 纯 C，无第三方 Gradle 依赖）
set -e
cd "$(dirname "$0")/../android"

: "${JAVA_HOME:?请先 export JAVA_HOME=/path/to/jdk17}"
: "${ANDROID_HOME:?请先 export ANDROID_HOME=/path/to/android-sdk}"
export ANDROID_SDK_ROOT="$ANDROID_HOME"
GRADLE="${GRADLE:-gradle}"

echo "sdk.dir=$ANDROID_HOME" > local.properties
rm -rf app/build app/.cxx          # C 代码改过必须全量，否则 native 会 UP-TO-DATE
"$GRADLE" --offline :app:assembleRelease -x lint --console=plain

ls -la app/build/outputs/apk/release/*.apk

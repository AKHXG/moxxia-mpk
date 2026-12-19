#!/usr/bin/env bash
# 编译桌面 CLI（无第三方依赖，只要有 gcc 和 libm）
set -e
cd "$(dirname "$0")/.."
gcc -O2 -Icore -o mpkbuild tools/mpkbuild.c core/*.c -lm -lpthread
echo "OK -> ./mpkbuild"

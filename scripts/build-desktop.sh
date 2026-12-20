#!/bin/sh
# 编出单文件桌面版 CLI（Linux/macOS/WSL）：scripts/build-desktop.sh [输出名]
set -e
cd "$(dirname "$0")/.."
OUT="${1:-mpk}"
gcc -O2 -static -Icore -o "$OUT" tools/mpkbuild.c core/*.c -lm -lpthread || \
  gcc -O2 -Icore -o "$OUT" tools/mpkbuild.c core/*.c -lm -lpthread
echo "已生成 $OUT"; "$OUT" help | head -3

#!/bin/sh
# 编出桌面应用：./build.sh  →  mpk-app
set -e
cd "$(dirname "$0")"
python3 embed.py ui.html ui_html.h
CC="${CC:-gcc}"
# 先试静态链接，失败退回动态（macOS 默认不给 -static）
$CC -O2 -static -I../core -o mpk-app app.c aster.c ../core/*.c -lm -lpthread 2>/dev/null || \
$CC -O2 -I../core -o mpk-app app.c aster.c ../core/*.c -lm -lpthread
echo "已生成 $(pwd)/mpk-app"

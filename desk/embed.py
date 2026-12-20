#!/usr/bin/env python3
"""把 ui.html 转成 C 头文件（不依赖 xxd，Windows 上也能跑）"""
import sys
src, dst = sys.argv[1], sys.argv[2]
data = open(src, 'rb').read()
with open(dst, 'w', encoding='utf-8') as f:
    f.write('/* 由 embed.py 从 ui.html 生成，别手改 */\n')
    f.write('static const char UI_HTML[] = {\n')
    for i in range(0, len(data), 20):
        f.write('  ' + ','.join(str(b) for b in data[i:i+20]) + ',\n')
    f.write('  0\n};\n')
print(f'{src} -> {dst} ({len(data)} bytes)')

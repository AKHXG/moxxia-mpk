#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""mpk_batch.py —— 桌面端批量打包驱动（只用 Python 标准库）

用法：
  python3 tools/mpk_batch.py <PDF 目录> [--out 输出目录] [--preset balanced|high|extreme|ultra]
                            [--jobs 4] [--keep-pdf] [--verify-only]

依赖：仅需先编译好的 mpkbuild（同目录或 PATH 中）。
  gcc -O2 -Icore -o mpkbuild tools/mpkbuild.c core/*.c -lm -lpthread
"""
import argparse
import os
import subprocess
import sys
import time
import shutil

PRESET_DESC = {
    "ultra": "超极限 1080px / Q56（约 1/5）",
    "extreme": "极限 1280px / Q64（约 1/3）",
    "balanced": "均衡 1600px / Q74（约 1/2）",
    "high": "高清 2000px / Q82（约 4/5）",
}


def find_tool():
    here = os.path.dirname(os.path.abspath(__file__))
    for cand in (os.path.join(here, "mpkbuild"), os.path.join(here, "..", "mpkbuild"), "mpkbuild"):
        if shutil.which(cand) or os.path.isfile(cand):
            return cand
    sys.exit("找不到 mpkbuild，请先编译：gcc -O2 -Icore -o mpkbuild tools/mpkbuild.c core/*.c -lm -lpthread")


def human(n):
    for unit, base in (("GB", 1 << 30), ("MB", 1 << 20), ("KB", 1 << 10)):
        if n >= base:
            return "%.2f %s" % (n / base, unit)
    return "%d B" % n


def collect(root):
    out = []
    for dirpath, _dirnames, filenames in os.walk(root):
        for f in filenames:
            if f.lower().endswith(".pdf"):
                out.append(os.path.join(dirpath, f))
    out.sort()
    return out


def main():
    ap = argparse.ArgumentParser(description="MPK 墨匣批量打包")
    ap.add_argument("src", help="PDF 文件或包含 PDF 的目录（会递归）")
    ap.add_argument("--out", default=None, help="输出目录，默认 <src>/mpk_out")
    ap.add_argument("--preset", default="balanced", choices=list(PRESET_DESC), help="画质档位")
    ap.add_argument("--jobs", type=int, default=1, help="并行打包的文件数")
    ap.add_argument("--list", action="store_true", help="只列出将处理的文件")
    args = ap.parse_args()

    tool = find_tool()
    files = collect(args.src) if os.path.isdir(args.src) else [args.src]
    if not files:
        sys.exit("没有找到 PDF")

    out_dir = args.out or os.path.join(args.src if os.path.isdir(args.src) else os.path.dirname(args.src) or ".", "mpk_out")
    os.makedirs(out_dir, exist_ok=True)

    total_in = sum(os.path.getsize(f) for f in files)
    print("共 %d 个 PDF，合计 %s" % (len(files), human(total_in)))
    print("档位：%s" % PRESET_DESC[args.preset])
    print("输出：%s\n" % out_dir)
    if args.list:
        for f in files:
            print("  %s  %s" % (human(os.path.getsize(f)), f))
        return

    t0 = time.time()
    total_out = 0
    ok = fail = 0
    procs = []
    results = {}

    def report(path, code, outpath):
        nonlocal total_out, ok, fail
        if code == 0 and os.path.exists(outpath):
            size = os.path.getsize(outpath)
            total_out += size
            ok += 1
            src = os.path.getsize(path)
            pct = 100.0 * size / src if src else 0
            print("  [完成] %-50s %s → %s (%.1f%%)" % (os.path.basename(path), human(src), human(size), pct))
        else:
            fail += 1
            print("  [失败] %-50s" % os.path.basename(path))

    # 简单的并行：最多 jobs 个 mpkbuild 子进程
    queue = list(files)
    running = []
    while queue or running:
        while queue and len(running) < max(1, args.jobs):
            f = queue.pop(0)
            base = os.path.splitext(os.path.basename(f))[0]
            outpath = os.path.join(out_dir, base + ".mpk")
            p = subprocess.Popen([tool, "pack", f, outpath, "--preset", args.preset],
                                 stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            running.append((p, f, outpath))
        p, f, outpath = running.pop(0)
        p.wait()
        report(f, p.returncode, outpath)

    dt = time.time() - t0
    print("\n完成：成功 %d，失败 %d，用时 %.1fs" % (ok, fail, dt))
    if total_in:
        print("合计 %s → %s（%.1f%%，省 %.0f%%）" % (
            human(total_in), human(total_out), 100.0 * total_out / total_in,
            100.0 - 100.0 * total_out / total_in))


if __name__ == "__main__":
    main()

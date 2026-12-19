# MoXia MPK

**English** · [简体中文](README.zh-CN.md) · [日本語](README.ja.md)

MPK (墨匣 / “ink box”) is a page container for **comic and scanned PDFs** that trades resolution for size
while keeping every page visually identical. A 100 MB+ book usually lands around 7–12 MB, and a full
3000-page run of 800 MB typically lands around 30–40 MB.

Everything here is **pure C (core) + Kotlin (Android app)**, with **zero third-party dependencies**:
no libjpeg, no zlib, no OpenCV, no SQLite, no Python runtime. JPEG encode/decode, inflate, SHA-256,
CRC32 and the PDF object parser are all implemented in this repository.

- Format spec: [`spec/MPK-1.0.md`](spec/MPK-1.0.md)
- Test report (numbers, curves, corruption tests): [`reports/测试报告.md`](reports/测试报告.md)
- Reference viewer (not in the app): [`viewer/`](viewer/)

---

## 1. What you get

| Artifact | Location | Notes |
|---|---|---|
| Android app — compression only | release APK | batch, 3 target modes, per-file verification, export to any folder |
| C core | `core/` | pack / verify / read / target-size search |
| CLI | `tools/mpkbuild.c` | `pack` · `verify` · `info` · `pages` |
| Spec | `spec/MPK-1.0.md` | byte-level, write your own reader |
| Viewer reference | `viewer/` | `ReaderActivity.kt` to merge into your own app |
| Reports | `reports/` | ratios, speed, memory, PSNR, corruption recovery |

## 2. App usage (two steps)

1. **Step 1 — pick the source folder.** The app walks the tree (up to 8 levels) and lists every `.pdf`
   it finds with total size. You can also add individual PDFs.
2. **Step 2 — set the target and pick the output folder.** Tap `输出目录` to choose any folder via SAF.
   Then `开始批量导出`: for each file it decodes pages → re-encodes → writes the container →
   **runs the 4-level integrity check** → copies the result to your folder.

Target modes:

- **Ratio** — 5 % / 7 % / 9 % / 12 % of each file's own size.
- **Target size (MB)** — e.g. `7`; every file is pushed toward that size.
- **Manual preset** — 2000 px/Q82 … 760 px/Q34, seven rungs.

If a file fails verification it is marked red and never exported.

## 3. How the target-size mode works

Not "compress the whole book repeatedly", but **sample → size model → at most two trial runs**:

1. Take 12 sample pages, compress at the baseline rung (1200 px/Q60) → average bytes per page.
2. Use the measured model `bytes ∝ long_side^2.2` (exponent is 2.2, not 1.1) to derive the long side
   that fits the target.
3. Pick the nearest rung, run the whole file once.
4. If the result is more than ~7 % off and the file has ≤ 1200 pages, re-derive from measured size and
   run once more — the second run normally lands on target.

Measured: 76.75 MB / 360 pages → target 7 MB hit **6.70 MB (8.7 %)** in one trial run, 53.5 s,
4-level check passed.

## 4. Speed and stability (v3)

| Case | Before | Now |
|---|---|---|
| 40 pages, 8.57 MB, ratio 9 % | 7.5 s | **1.73 s** (4.3×) |
| 1200 pages, 272 MB, target 7 MB | 390 s | **122 s** (3.2×) |
| 10 000 pages, 329 MB | — | **52 s**, 75 MB peak RAM |
| 300 000 pages, 79 MB | OOM risk | **runs to completion**, ~170 MB RAM |

Three changes made this possible:

1. **DCT-domain 1/2 downscale.** When the page needs to be at most half its size, the decoder keeps only
   the 4×4 low-frequency part of each block. The trick is that a `2×2` box average of the 8×8 IDCT is
   *exactly* representable: the frequencies `u` and `8-u` fold onto the same 4-point basis with opposite
   signs. Result: ~200 multiply-adds instead of 1024, and PSNR **61 dB** against a full decode + box
   average (mean error 0.04 levels) — no ghosting, no ringing.
2. **`mpk_pdf_reset` costs O(this page), not O(all objects).** Pages parsed during a page are recorded in a
   small temp table, so a 300 000-page book no longer slows down as it progresses.
3. **Page-tree walk frees as it goes.** The walk used to keep every page dictionary parsed (~31 allocations
   per page). It now releases each leaf immediately: peak RAM for 300 000 pages dropped from **2.25 GB to
   ~170 MB**.

## 5. "Never corrupt" engineering

- **Streamed write to `*.part`, then atomic rename** — a crash never leaves a half file under the final name.
- **Index written twice** (primary + backup immediately after) with a CRC32 over the whole table.
- **Full header copy at the end of the file**, so a destroyed byte-0 header is recoverable.
- **Page-level CRC32** on every page; if an index entry is damaged, the reader re-fetches that entry from
  the backup index and retries.
- **4 verification levels**: header → index → per-page CRC32 → whole-file SHA-256.
- Measured recovery (40-page file):
  - header zeroed → all 40 pages still readable;
  - 700 bytes of the primary index overwritten → all 40 pages still recovered via backup;
  - file truncated by 1000 bytes → all 40 pages still readable.

Per-page SHA-256 (`--no-sha` to disable) and identical-page dedup are stored in the container flags.

## 6. CLI

```bash
gcc -O2 -Icore -o mpkbuild tools/mpkbuild.c core/*.c -lm -lpthread

./mpkbuild pack comic.pdf out.mpk                    # balanced preset
./mpkbuild pack comic.pdf out.mpk --target-mb 7      # aim at 7 MB
./mpkbuild pack comic.pdf out.mpk --target-ratio 9   # 9 % of original
./mpkbuild pack comic.pdf out.mpk --preset bone      # manual rung
./mpkbuild pack ./comics --outdir ./out              # whole folder
./mpkbuild verify out.mpk --level 4                  # integrity check
./mpkbuild info out.mpk
./mpkbuild pages out.mpk ./pages                     # dump pages to JPEG
```

Return codes: `0` ok, `-10` needs rasterisation (vector/text pages — the app falls back to
`PdfRenderer`), `-11` open failed, `-12` write failed, `-3` out of memory, `-2` progressive JPEG.

## 7. Size floor (be honest with yourself)

The lowest rung (580 px / Q21) costs **11–12 KB per page**. That means:

- 3000 pages ≈ 33–36 MB at the floor;
- 800 MB / 3000 pages → 7 MB is **2.3 KB per page** and is physically impossible for raster pages;
- target mode will stop at the floor and report the real landing size instead of lying.

## 8. Build the app

```bash
cd android
export JAVA_HOME=/path/to/jdk17 ANDROID_HOME=/path/to/android-sdk
gradle --offline :app:assembleRelease
```

NDK builds `libmpk.so` for `arm64-v8a` and `armeabi-v7a`. No network dependency, no Maven artifacts
beyond the Android Gradle plugin already present in your SDK.

## 9. License

MIT — see [LICENSE](LICENSE).

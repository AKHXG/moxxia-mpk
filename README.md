# MoXia MPK

**English** · [简体中文](README.zh-CN.md) · [日本語](README.ja.md)

MPK (墨匣 / “ink box”) is a page container for **comic and scanned PDFs** that trades resolution for size
while keeping every page visually identical. Measured: **254 MB / 1200 pages → 23.92 MB (9.4 %)** in 73 s,
**8.57 MB / 40 pages → 826 KB (9.4 %)** in 1.7 s, and a 800 MB / 3000-page book lands around 30–40 MB.
4.0 makes **“at least 10× smaller”** the default mode.

Everything here is **pure C (core) + Kotlin (Android app)**, with **zero third-party dependencies**:
no libjpeg, no zlib, no OpenCV, no SQLite, no Python runtime. JPEG encode/decode, inflate, SHA-256,
CRC32 and the PDF object parser are all implemented in this repository.

- Format spec: [`spec/MPK-1.0.md`](spec/MPK-1.0.md)
- Test report (numbers, curves, corruption tests): [`reports/测试报告.md`](reports/测试报告.md)
- Reference viewer (not in the app): [`viewer/`](viewer/)

**Source policy from 4.0:** the C engine, CLI, spec and reports are open (MIT). The Android app itself is
**not** published — the APK is the deliverable, and `android/` is not in this repository. Settings → engine
prints the core version string, so you can always check what the APK is running.

---

## 1. What you get

| Artifact | Location | Notes |
|---|---|---|
| Android app — compression only | release APK (source not published) | batch folders, ≥10× / target size / ratio / manual, per-file verification, export to any folder |
| C core | `core/` | pack / verify / read / target-size search |
| CLI | `tools/mpkbuild.c` | `pack` · `verify` · `info` · `pages` |
| Spec | `spec/MPK-1.0.md` | byte-level, write your own reader |
| Viewer reference | `viewer/` | `ReaderActivity.kt` to merge into your own app |
| Reports | `reports/` | ratios, speed, memory, PSNR, corruption recovery |

## 2. App usage (two steps, light liquid glass)

1. **Step 1 — pick the source folder.** The app walks the tree (10 levels) and lists every `.pdf`, `.jpg`,
   `.png`, `.webp`, `.bmp` it finds with total size. Individual files work too.
2. **Step 2 — pick compression and the output folder.** Nothing is remembered between runs: you choose the
   destination folder every time. Then `开始批量导出`: decode → re-encode → write container →
   **4-level integrity check** → copy into your folder.

Modes:

- **≥10× (default)** — every file is pushed to at most one tenth of its size. 8.57 MB → 826 KB,
  254 MB → 23.9 MB, 40 MB → 3.9 MB. If the raster floor (≈3–4 KB/page) is reached first, the app reports the
  real ratio instead of pretending.
- **Target size (MB)** — e.g. `7`; each file aims at that size.
- **Percent of original** — 5 / 8 / 10 / 15 / 20 %.
- **Manual preset** — 2000 px/Q82 … 580 px/Q21, seven rungs.

Settings (⚙, top right): engine string, thread count (auto ≤ 4), verification level (4 / 2 / off),
duplicate-page dedup, output filename suffix. A crash writes a log and shows a light dialog on next launch.

**Background conversion.** The batch runs in a foreground service: leave the app, switch apps or lock the
screen and it keeps going. The notification shows `3/12 · name` and carries a **Stop** action. Android 13+
asks for notification permission at first launch. File access works two ways: SAF (you grant the folder each
run with `takePersistableUriPermission`, so the service can still read it after the UI is gone) **or** the
built-in path browser — that one asks for storage permission, and on Android 11+ for “All files access”
(`MANAGE_EXTERNAL_STORAGE`) when you actually want to walk `/sdcard` directly. Nothing is requested silently:
every grant is explained in a light dialog first. The queue is also written to `files/queue.tsv`, so an
interrupted batch resumes where it stopped.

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

| Case | Before (2.0) | Now (3.0) |
|---|---|---|
| 40 pages, 8.98 MB, target ratio 9 % | 7.5 s | **3.2 s** |
| 40 pages, floor rung (bone) | — | **1.2 s**, 0.81 MB (9.1 %) |
| 1200 pages, 254.6 MB, target 10 MB | 390 s (and overshot) | **31.3 s → 10.01 MB** (3.9 %) |
| 100 000 pages, 27 MB | — | **180 s**, 138 MB peak |
| 300 000 pages, 78.8 MB | OOM risk (2.25 GB) | **8.9 min, flat 345 MB**, 4-level check passed |

What changed:

1. **Downscaling is now an area average (box), not bilinear.** Line art and screentone aliased badly
   before; the same rung went from 30.1 dB to **36.7 dB** PSNR at the same file size.
2. **DCT-domain 1/2 decode is mathematically exact** (frequencies `u` and `8-u` fold onto one 4-point basis
   with opposite signs, `u=4` contributes 0 → `W8[u]=0.5·c(u)·cos(uπ/16)`), verified at **61.16 dB** against
   a full decode + box average. It is **off by default** because pre-averaging still costs 5–7 dB versus a
   single-pass box at equal size; `MPK_HALF_R=2.5` re-enables it for speed experiments.
3. **`mpk_pdf_reset` is O(this page)** and **the page-tree walk frees each leaf immediately** — the walk used
   to keep every page dictionary resident (~31 allocations per page): 300 000-page peak **2.25 GB → 345 MB**,
   and RSS is a straight line from page 0 to page 300 000.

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

The lowest rung is now **430 px / Q13 ≈ 3–4 KB per page** (the classic floor, 580 px / Q21, is 11–12 KB and
is one of 21 rungs). That means:

- 1200 pages ≈ 4–5 MB; **254 MB / 1200 pages → 10 MB works** (measured 10.01 MB);
- 3000 pages ≈ 10–12 MB at the floor;
- 800 MB / 3000 pages → 7 MB is **2.3 KB per page** and is physically impossible for raster pages;
- target mode stops at the floor and reports the real landing size instead of lying.

## 8. Build the engine (the app is not open source)

```bash
gcc -O2 -Icore -o mpkbuild tools/mpkbuild.c core/*.c -lm -lpthread
```

That is the whole toolchain: a C99 compiler and libm/pthread. The Android app is **not published** from 4.0;
`android/` is not part of this repository. The APK is the only app artifact, and its Settings screen shows
the core string (`MPK 4.0 engine / container 1.1 / pure C / zero deps`).

## 9. What changed in 4.0

- **≥10× guarantee.** `mpk_pack_pdf_guaranteed()` jumps straight to a rung derived from the
  `bytes ∝ side^2.2` model, then re-derives at most 3 times until the file is at or under `original / 10`.
- **Images are inputs too.** JPG/PNG/WebP/BMP are decoded once by the platform, handed to the engine as RGB
  frames and packed exactly like pages.
- **Light liquid-glass UI** drawn in code, no UI framework: gradient sky with soft light blobs, translucent
  cards with an inner highlight, 1 px bright edge, a slow specular sweep, and real elevation shadows through
  an outline provider.
- **Crash guard.** Uncaught exceptions write thread + engine + device into `files/last_crash.txt`; the next
  launch shows a light dialog with copy / delete.
- **Faster.** Sampling drops from 12 to 8 pages, the model jump removes trial runs, threads cap at 4
  (`MPK_THREADS` overrides), and queued files are processed concurrently.
- **Wrap-up.** Output naming (`name` / `name_date` / `name_size`), a batch summary after finishing
  (in → out, ratio, elapsed, seconds per file, copyable), and the temp cache is wiped when the batch ends.

- **Page range.** Compress only pages `a-b` (`1-100` / `5-` / `-50`). That path rasterizes the
  selected pages; the size target is computed from the whole original, so the result is only smaller.
- **Clear list / auto-retry.** Clear everything or just finished items from the list footer; a failed
  file is retried once in a fresh cache dir before being marked failed.

- **Mirrored output.** When the source folder has subfolders, matching subfolders are created inside the
  output directory (rows show a 📁 tag); SAF output creates them level by level via `DocumentsContract`.

- **Manifest.** Each batch drops `墨匣清单.tsv` (BOM included, opens cleanly in Excel) into the output
  folder: file, subfolder, pages, original/output size, ratio, time, integrity, notes — easy to audit
  thousands of files. The summary dialog's "Copy details" pastes straight into chat.

- **CBZ / ZIP input.** Images inside are taken in natural name order (1,2,10 rather than 1,10,2),
  skipping `__MACOSX/` and dotfiles, then packed exactly like PDF pages; the page range also applies.

- **Quality pass (4.12).** A 3×3 unsharp pass after downscale (default 0.35, switchable) buys ~+0.3dB at
  equal size with visibly crisper lines; an optional 4:4:4 chroma mode helps colour comics (+10~15% size).
  Measurements show resolution beats JPEG quality at equal bytes, which is how the ladder is ordered.

- **4.13 fix.** A shadowed loop variable inside the raster fallback made every PDF that the C extractor
  cannot pull a page image from fail outright, with nonsense progress numbers; fixed, and the fallback now
  renders at 2000px.

- **4.14 fixes (important).** The inflate core kept its Huffman tables in `static` storage, so two worker
  threads decompressing at the same time overwrote each other's tables — big Flate-heavy PDFs died with a
  random "FlateDecode failed" (reproduced on a 35-page doujin PDF, page 3). The tables are now per-call.
  The fixed-table distance codes 30/31 are legitimately unused, so their "incomplete tree" result is no
  longer treated as a corrupt stream. JPEG's DCT basis, resample tables and entropy tables now initialise
  through `pthread_once`.

- **Transparent pages (SMask).** Pages whose image is split into a colour layer plus a `/SMask` were
  previously rejected (`-2`) and had to be re-rendered by the platform. The engine now decodes the mask,
  resamples it to the colour layer and composites `out = img*a + 255*(1-a)`, so they pack directly — faster
  and closer to the original than rendering. Settings has a switch: *direct composite (default)* vs
  *system render* as a fallback.

- **Desktop build.** `mpk` is a single static binary for Linux/macOS/WSL with the same engine:
  `mpk pack <pdf|dir> --outdir <dir> --guarantee 10`, plus `verify` / `info` / `pages` and a
  `批量压缩.sh` wrapper.

## 11. Desktop app (5.0)

`desk/` builds `mpk-app`, a single self-contained program (no toolkit, no frameworks): it serves its
own UI on `127.0.0.1` and opens it in a Chromium `--app` window, so it looks like a normal desktop app.
Three tabs: **pack** (pick a folder, pick an output folder, batch → `.mpk` with live page-level progress),
**view** (open an `.mpk`, thumbnail grid, full page, arrow keys — pages are served as the original JPEG
bytes straight out of the container), and **Aster packages** (read-only parsing of `ASPA .asp`,
`ASEPKG1 .ase`, `AUP1 .aup` and `.xn` sources: name/title, version, category, body length, recomputed
CRC32, EX3 fingerprint, layout sanity). Nothing is repacked or rewritten.

- **4.15.** Progress now shows **pages per second and the estimated time left** (current file by measured page
  rate, remaining files by the average of finished ones); the foreground notification appends the batch
  percentage; the summary dialog gains **copy output path**; the default worker count is raised to the core
  count (max 4 instead of 3), which is where the SMask fast path now pays off.

- **4.16 内核提速 13%，画质反而涨了。** 审计后动了五处：① `mpk_img_fit` 改成每趟边界预算（缩放 0.73s → 0.33s，2.2 倍）；② 锐化改定点运算（0.34s → 0.25s）；③ 修掉一个真缺陷 —— `fit` 内部和编码器**各锐化了一次**，等于同一页被锐两遍，同一档位输出从 7.11MB 掉到 6.60MB、PSNR 从 23.98dB 升到 **26.14dB**，白底黑边的毛刺也消失了；④ `idct8x8` 换连续访存写法；⑤ 编码器加「整块同色直接出 DC」的快速路径（黑白漫画白底受益）。整条管线 4.6s → 4.0s；一本 35 页 / 71.7MB 的漫画 PDF：**2.9s、6.60MB（9.2%）、峰值 49MB、4 级校验通过**，1/2/4/8 线程各 3 个样本全过。

- **4.17 两个新档：原画质 / 无损，外加画质守卫。** 你要"颜色和画质都不能变"，那就把选择权摊开讲清楚 —— 无损和高压缩比在物理上不能同时满足，所以给了两条真能兑现的路：
  **原画质**（原分辨率 + 4:4:4 + Q92 + 画质守卫 38dB）：71.74MB → **23.75MB（33.1%，3.0 倍）**，PSNR **40.22dB**，2.7s —— 色度不再下采样，彩色边缘不渗色，肉眼看不出与原件的差别。
  **无损·零误差**（原图码流直通，JPEG 和 Flate 两种源都支持）：逐像素比对 **35/35 页 0 差异**，71.74MB → 71.65MB（99.9%，只省掉 PDF 结构开销），1.2s，比压缩档快一倍多，适合归档。
  实测 4:4:4 只比 4:2:0 多 4% 体积（同 Q88：23.05MB vs 22.06MB），这点代价换颜色准确很划算。
  另外：**画质守卫**按页量 PSNR，低于阈值自动提质量重编（+8/+16 点，最多两轮），仍不够可让这一页改走原图直通兜底 —— 不会再出现"某一页糊但没人知道"。扫描件里常见的那种**全 255 的 SMask** 也不再阻挡直通（这本 35 页的蒙版全是 255，等于白占 2.2MB/页）。

- **4.18 视频也进墨匣了。** 自研引擎里没有 H.264 编码器（那是一个独立的长期项目），所以视频分两条真路：
  **MJPEG 真压缩**（AVI、MOV/MP4 里的 MJPG/jpeg 轨，很多相机和老片就是这种）：逐帧用自研 JPEG 管线重编码，帧数/帧率/时长一个都不少。实测 1280×1795 / 35 帧 / 8fps：**23.75MB → 2.69MB（8.84 倍）**，1.8s；ffmpeg 出的 MJPEG MOV：18.43MB → 3.14MB（5.87 倍）。10 倍档装不下会按 856→760→680 自动再降，最多试三次。
  **其它编码零误差直通**（H.264/HEVC/AV1…）：原始码流一位不改装进容器，11.39MB → 11.39MB（只多几百字节头），0.3s，导出回来 cmp 逐字节一致 —— 归档、校验、统一索引靠这条。
  容器层面：页=帧，头部加 VIDEO 标记，帧率×1000 存进保留字段；`mpk vinfo <视频>` 看容器/编码/宽高/帧数/帧率/时长/能否重压缩，`mpk vextract` 把直通式视频原样导回。App 选 AVI/MOV/MP4 直接进流程，桌面版同一套逻辑。

- **4.19 视频画质不能压缩。** 4.18 的视频默认走 10 倍档（856px/Q40），画质掉得厉害、还会把彩色帧转灰（35 帧里 33 帧）。这一版加了**帧级画质守卫**：每帧重编码后立刻解码回来跟原帧比 PSNR，低于 38dB 就自动提质量重编（+8/+16，上限 95，最多两轮）。
  视频**不再跟随档位降分辨率**，一律「原画质」：原分辨率 · Q88 · 4:2:0 · 守卫 38dB —— 实测 23.75MB → **21.05MB（88.6%）**，平均 **40.51dB**、最低 **39.04dB**，35 帧全彩，肉眼与原件无差。
  再往上提质量纯亏：原分辨率 Q93/4:4:4 守卫40 反而涨到 **109%**（原片帧本身已是高质量 JPEG），已废弃。要绝对零误差就选「无损（零误差）」档：MJPEG 也直通，**100.0%**，逐字节保留原帧，0.6s。
  掉画质是可选的：Q80 是 69.3% / 37.08dB，Q75 是 64.6% / 35.29dB，命令行 `--quality` 自己定，App 里不提供这些档。

- **4.20 按原视频比例 + 改名。** 手机竖拍和老片常出现「存储宽高 ≠ 显示宽高」，硬压就会变形。现在读 MP4 `tkhd` 旋转矩阵与 `pasp` 像素比：90/270 真转像素（宽高互换）、180 转两次、非方形像素按 SAR 横向重采样到显示宽度，缩放统一走面积平均，比例不走样。`mpk vinfo` 会报显示旋转与像素比，宽高按显示后算。实测 640×360 竖拍标 90° → 输出 360×640 且方向正确（与 PIL 参照 46.6dB）、pasp 2:1 → 1280×360。
  另加一条兜底：原片本身已经压得比自研编码器更紧时（重编码 ≥ 原体积），自动丢弃重编码、改零误差直通，并写明原因 —— 不为了「压」而赔画质。实测 1240×700/0.28MB 的 Q3 MJPEG 现在 0.29MB 逐字节保留；高质量原片仍能到 88.6% / 40.51dB。
  App 名字与界面标题统一改成 **墨匣**（原来叫墨匣压缩 / 墨匣 MPK），副标题补上视频。

- **4.21 视频更快、不丢声音。** 视频重编码改成多线程（每批 N 帧并行，主线程按序写容器）：25MB / 120 帧样本 1 线程 8.98s → 2 线程 **4.70s（1.9×）**，输出**逐字节一致**；安卓端默认吃到 4 线程。
  带音轨的 MJPEG 一律**零误差直通**，不偷偷去声音（AVI 现在认 `auds` 流与 PCM/MP3/AAC 标记，`mpk vinfo` 报「音频 PCM」，App 任务行也显示）。实测 MJPEG+PCM 5.86MB → 5.86MB 直通，备注写明原因。
  另外「手动画质档」对视频生效了：你主动指定 900px / Q75 就按你的来（5.47MB → 1.82MB，33.3%），默认档位仍然不动画质。

- **4.22 画质能拿数字证明了。** 新增 `mpk vcmp <原视频> <容器>`：把容器每帧解码出来和原帧逐像素比 PSNR，报平均/最低。App 和桌面端在真重编码后会顺手跑一遍，任务行直接写「· 画质 41.05dB（最低 41.05）」；零误差直通的不显示（没什么可比）。
  实测 big.avi 5.47MB → 手工档 1000px Q80 → 2.46MB（45%）、**41.05dB**；25MB 长视频 1000px Q78 → 8.04MB（32%）、40.54dB。
  代价是多一遍解码，单文件耗时约翻倍，App 里超过 900 帧就不比了，免得干等。

## 10. License

MIT — see [LICENSE](LICENSE).

- **4.23 no more whole-file memory.** The container writer used to slurp the source, so a few hundred MB
  already hurt and a multi-GB video got the process killed. Writing is now **streamed in 1 MB chunks**
  (SHA-256 computed incrementally), the per-page CRC read-back and the full-file SHA / `verify --level 4`
  are chunked too, and video probing only maps the header and indexes with `mmap`. Measured on a 1.4 GB
  MP4 pass-through: 21.7 s with a **1.9 MB peak RSS** (1.4 GB before), `verify --level 4` dropped from
  1425 MB to **2 MB**, `cmp` byte-identical. `mpk vextract` streams as well, so exporting a 1.4 GB
  container no longer mallocs it whole.
- **Progress and cancel during pass-through.** The kernel reports a percentage every 1 MB: the app's video
  row shows `(42%)`, the CLI refreshes one line, and "stop" aborts at the next 1 MB boundary (the partial
  container is discarded).
- **MJPEG cap.** Frame-table parsing still needs the whole file, so MJPEG inputs above 512 MB now refuse
  with "use lossless pass-through" instead of being OOM-killed on a phone.

- **4.24 hashing speed-up.** With memory already at 1.9 MB, the pass-through bottleneck became pure compute:
  CRC32 moved to slice-by-8 (346 → **1835 MB/s**) and SHA-256 now uses x86 SHA-NI / ARMv8 SHA2
  (163 → **1345 MB/s**, with a boot self-test that silently falls back to C; `MPK_NOSHA=1` forces C),
  while the C path itself got a copy-free 64-round unroll (163 → 249 MB/s). A 1.56 GB MP4 pass-through
  now takes **7.5 s** (≈24 s at that size before), `verify --level 4` **3.39 s**, `vextract` **2.96 s**,
  peak RSS still 1.9 MB, `cmp` byte-identical.
- **Optimisation notes published.** `docs/优化清单.md` lists all 29 optimisations grouped by
  quality / size / speed / memory / integrity / video, each with measured numbers and report section.
- **4.25 validation in one pass, engine made visible.** `mpk_writer_end` used to read the payload twice
  (per-page CRC32, then a whole-file pass for SHA-256); it now walks the file once in layout order and emits
  both the page CRCs and the whole-file SHA. Two bugs surfaced and were fixed on the way: the 16-byte
  alignment padding between pages was skipped by the hash (symptom: everything OK except "whole-file
  SHA-256 mismatch"), and deduplicated pages were fed to the hash more than once (a shared block is stored
  once but visited by several pages). New `mpk_sha_engine_name()` is surfaced by `mpk info`, the Android
  settings card and the desktop header, so you can see whether `x86 SHA-NI` / `ARMv8 SHA2` is actually in
  use or the portable C path took over. Measured: PDF 71.74 MB / 35 pages → 6.60 MB in 3.0 s, level 4 OK;
  dedup sample level 4 OK; 1.56 GB MP4 pass-through 8.4 s, `verify --level 4` 3.7 s, peak RSS 1.9 MB,
  `cmp` byte-identical.
- **4.26 Android "every file failed" fix + pre-flight checks.** The report was 10 files / 954.9 MB all
  failing with a truncated "retry failed: /storage/emulated/0/…". Root cause: sources were opened only via
  `contentResolver.openInputStream(uri)`, but files added through the path browser carry `file://` URIs,
  which throw `EACCES` under Android 11 scoped storage; on top of that every source was first copied into
  the internal cache (a 403 MB file can easily run out of space). Now `file://` is read in place, only
  `content://` is staged (with a free-space check); the full failure reason is kept (tap a row for the whole
  text / copy it) and written to `墨匣失败清单.txt`; and before a batch starts three pre-flight checks run —
  a real write probe in the output folder, a read check on the sources, and a cache-space check — each one
  failing with a dialog that offers the actual fix instead of a silent all-fail.
- **4.27 open failures are now pinpointable, with an automatic fallback.** After 4.26 the remaining failure
  was "engine -11: cannot open PDF, rc=-1", and rc=-1 alone cannot tell permission denied from missing file
  or a short read. `mpk_pdf_open` now records the failing stage and errno, so the report reads
  `cannot open PDF rc=-1 (open() errno=13 (Permission denied))`; on Android an -11 additionally retries once
  from a copy in the app's private cache (for devices where Java can read but native `open()` gets EACCES)
  and labels the row "retried from internal cache" on success.
- **4.28 the real culprit: `canRead()` lies.** The 4.27 error message gave it away — not only did the
  engine's `open()` fail with `errno=13`, even Java's `FileInputStream` got `EACCES`, yet the 4.26
  `canRead()` pre-flight passed. That is Android 11's FUSE: `stat()`/`canRead()` only look at permission
  bits and still return true without scoped-storage grants; the actual `open()` is what gets denied. Every
  readability check now does a **real 1-byte read**, and source acquisition degrades in three steps —
  read in place → look the file up in `MediaStore` and stage its `content://` stream into the app cache
  (plain `READ_EXTERNAL_STORAGE` is enough) → throw a fully detailed error. The pre-flight no longer blocks:
  it offers "open all-files access", "continue (auto staging)", or "cancel".

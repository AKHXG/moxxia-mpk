/* mpkbuild —— MPK 批量打包 / 校验 / 查看工具（纯 C，无第三方依赖） */
#define _GNU_SOURCE
#include "mpk_core.h"
#include "mpk_pack.h"
#include "mpk_media.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <dirent.h>
#include <sys/stat.h>
#include <pthread.h>
#include <unistd.h>

static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static void human(uint64_t b, char *o, size_t cap) {
    if (b >= (1ull << 30)) snprintf(o, cap, "%.2f GB", b / 1073741824.0);
    else if (b >= (1u << 20)) snprintf(o, cap, "%.2f MB", b / 1048576.0);
    else if (b >= 1024) snprintf(o, cap, "%.1f KB", b / 1024.0);
    else snprintf(o, cap, "%llu B", (unsigned long long)b);
}

static int has_suffix(const char *s, const char *suf) {
    size_t a = strlen(s), b = strlen(suf);
    if (a < b) return 0;
    for (size_t i = 0; i < b; i++) {
        char c = s[a - b + i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (c != suf[i]) return 0;
    }
    return 1;
}

static void mkdirs(const char *p) {
    char buf[4096];
    snprintf(buf, sizeof buf, "%s", p);
    for (char *q = buf + 1; *q; q++) {
        if (*q == '/') { *q = 0; mkdir(buf, 0755); *q = '/'; }
    }
    mkdir(buf, 0755);
}


/* 峰值内存（kB -> MB）：读 /proc/self/status 的 VmHWM，失败返回 0 */
static int peak_rss_mb(void) {
    FILE *f = fopen("/proc/self/status", "r");
    if (!f) return 0;
    char line[256]; int kb = 0;
    while (fgets(line, sizeof line, f)) {
        if (strncmp(line, "VmHWM:", 6) == 0) { kb = atoi(line + 6); break; }
    }
    fclose(f);
    return kb / 1024;
}

static int pack_one_t(const char *in, const char *out, const mpk_preset *pr, int quiet,
                      double target_ratio, double target_mb, int guarantee) {
    struct stat st_in;
    if (stat(in, &st_in)) { printf("[跳过] 无法读取 %s\n", in); return 1; }
    double t0 = now_s();
    mpk_stats st;
    memset(&st, 0, sizeof st);
    char rep[512] = {0};
    int rc;
    if (guarantee >= 2) {
        rc = mpk_pack_pdf_guaranteed(in, out, guarantee, pr->gray, pr->dedup, pr->sha,
                                     &st, rep, sizeof rep, NULL, NULL);
    } else if (target_ratio > 0 || target_mb > 0) {
        uint64_t tb = target_mb > 0 ? (uint64_t)(target_mb * 1048576.0)
                                    : (uint64_t)((double)st_in.st_size * target_ratio / 100.0);
        rc = mpk_pack_pdf_target(in, out, tb, pr->gray, pr->dedup, pr->sha, &st, rep, sizeof rep, NULL, NULL);
    } else {
        rc = mpk_pack_pdf(in, out, pr, &st, rep, sizeof rep, NULL, NULL);
    }
    double dt = now_s() - t0;
    if (rc) {
        printf("[失败] %s\n        %s\n", in, rep);
        return 1;
    }
    /* 立即全量校验 */
    char vrep[512] = {0};
    int v = mpk_verify(out, 4, vrep, sizeof vrep);
    struct stat st_out;
    stat(out, &st_out);
    char a[32], b[32];
    human((uint64_t)st_in.st_size, a, sizeof a);
    human((uint64_t)st_out.st_size, b, sizeof b);
    double ratio = st_in.st_size ? (double)st_out.st_size / st_in.st_size : 0;
    if (!quiet)
        printf("[完成] %s\n        %s → %s  压缩到 %.1f%%（省 %.0f%%）  去重 %d 页  %.1fs  峰值内存 %dMB  %s\n",
               in, a, b, ratio * 100, (1 - ratio) * 100, st.dedup_saved, dt, peak_rss_mb(),
               v == 0 ? "校验通过" : "校验异常!");
    else
        printf("%s\t%llu\t%llu\t%d\t%d\n", in, (unsigned long long)st_in.st_size,
               (unsigned long long)st_out.st_size, st.dedup_saved, v);
    return v == 0 ? 0 : 2;
}

static int pack_one(const char *in, const char *out, const mpk_preset *pr, int quiet) {
    return pack_one_t(in, out, pr, quiet, 0, 0, 0);
}

static int cmd_pack(int argc, char **argv) {
    const char *in = NULL, *out = NULL, *outdir = NULL;
    mpk_preset pr; mpk_preset_balanced(&pr);
    int quiet = 0;
    double target_mb = 0, target_ratio = 0;
    int guarantee = 0;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--preset") && i + 1 < argc) {
            i++;
            if (!strcmp(argv[i], "high")) mpk_preset_high(&pr);
            else if (!strcmp(argv[i], "extreme")) mpk_preset_extreme(&pr);
            else if (!strcmp(argv[i], "ultra")) mpk_preset_ultra(&pr);
            else if (!strcmp(argv[i], "economy")) mpk_preset_economy(&pr);
            else if (!strcmp(argv[i], "extreme2")) mpk_preset_extreme2(&pr);
            else if (!strcmp(argv[i], "bone")) mpk_preset_bone(&pr);
            else if (!strcmp(argv[i], "lossless")) mpk_preset_lossless(&pr);
            else if (!strcmp(argv[i], "maxq")) mpk_preset_maxq(&pr);
            else mpk_preset_balanced(&pr);
        }
        else if (!strcmp(argv[i], "--max-dim") && i + 1 < argc) pr.max_dim = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--quality") && i + 1 < argc) pr.quality = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--gray") && i + 1 < argc) {
            const char *g = argv[++i];
            pr.gray = !strcmp(g, "on") ? 1 : (!strcmp(g, "off") ? 0 : 2);
        } else if (!strcmp(argv[i], "--no-dedup")) pr.dedup = 0;
        else if (!strcmp(argv[i], "--no-sha")) pr.sha = 0;
        else if (!strcmp(argv[i], "--outdir") && i + 1 < argc) outdir = argv[++i];
        else if (!strcmp(argv[i], "--target-mb") && i + 1 < argc) target_mb = atof(argv[++i]);
        else if (!strcmp(argv[i], "--target-ratio") && i + 1 < argc) target_ratio = atof(argv[++i]);
        else if (!strcmp(argv[i], "--guarantee") && i + 1 < argc) guarantee = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--lossless")) { pr.lossless = 1; }
        else if (!strcmp(argv[i], "--min-psnr") && i + 1 < argc) pr.min_psnr = atof(argv[++i]);
        else if (!strcmp(argv[i], "--no-guard-fallback")) pr.passthrough_fallback = 0;
        else if (!strcmp(argv[i], "--chroma")) {
            const char *v = (i + 1 < argc) ? argv[++i] : "420";
            pr.subsample = (!strcmp(v, "444") || !strcmp(v, "4:4:4")) ? 0 : 1;
        }
        else if (!strcmp(argv[i], "--quiet")) quiet = 1;
        else if (!in) in = argv[i];
        else if (!out) out = argv[i];
    }
    if (!in) {
        fprintf(stderr, "用法: mpkbuild pack <输入.pdf|目录> [输出.mpk|输出目录] [--preset balanced|high|extreme|ultra]\n"
                        "            [--max-dim N] [--quality Q] [--gray auto|on|off] [--no-dedup] [--no-sha]\n"
                        "            [--target-mb 7] [--target-ratio 9]（按目标体积/百分比自动选档）\n"
                        "            [--outdir 目录] [--quiet]\n");
        return 64;
    }
    struct stat sb;
    if (stat(in, &sb)) { fprintf(stderr, "找不到 %s\n", in); return 66; }

    if (S_ISDIR(sb.st_mode)) {
        const char *od = outdir ? outdir : (out ? out : "mpk_out");
        mkdirs(od);
        DIR *dp = opendir(in);
        if (!dp) { perror("opendir"); return 66; }
        char **files = NULL; int nf = 0, cap = 0;
        struct dirent *de;
        while ((de = readdir(dp))) {
            if (de->d_name[0] == '.') continue;
            if (!has_suffix(de->d_name, ".pdf")) continue;
            if (nf == cap) { cap = cap ? cap * 2 : 64; files = realloc(files, (size_t)cap * sizeof(char *)); }
            char p[4096];
            snprintf(p, sizeof p, "%s/%s", in, de->d_name);
            files[nf++] = strdup(p);
        }
        closedir(dp);
        if (!nf) { printf("目录里没有 PDF\n"); return 0; }
        printf("发现 %d 个 PDF，开始批量打包（%d 线程）…\n", nf, (int)sysconf(_SC_NPROCESSORS_ONLN));
        double t0 = now_s();
        uint64_t sin = 0, sout = 0; int okc = 0, failc = 0;
        for (int i = 0; i < nf; i++) {
            const char *base = strrchr(files[i], '/'); base = base ? base + 1 : files[i];
            char op[4096];
            snprintf(op, sizeof op, "%s/%.*s.mpk", od, (int)(strlen(base) - 4), base);
            printf("[%d/%d] ", i + 1, nf); fflush(stdout);
            int r = pack_one_t(files[i], op, &pr, quiet, target_ratio, target_mb, guarantee);
            struct stat a1, a2;
            if (!r && !stat(files[i], &a1) && !stat(op, &a2)) { sin += (uint64_t)a1.st_size; sout += (uint64_t)a2.st_size; }
            if (r) failc++; else okc++;
        }
        char a[32], b[32];
        human(sin, a, sizeof a); human(sout, b, sizeof b);
        printf("\n批量完成：成功 %d，失败 %d，用时 %.1fs\n合计 %s → %s（%.2f%%）\n", okc, failc, now_s() - t0,
               a, b, sin ? 100.0 * sout / sin : 0);
        return failc ? 1 : 0;
    }

    const char *op = out;
    char tmp[4096];
    if (!op && outdir) {          /* 单文件也认 --outdir：放进去，名字不变 */
        const char *base = strrchr(in, '/');
        base = base ? base + 1 : in;
        snprintf(tmp, sizeof tmp, "%s/%s", outdir, base);
        char *dot = strrchr(tmp, '.');
        if (dot && dot > tmp + strlen(outdir)) *dot = 0;
        strncat(tmp, ".mpk", sizeof tmp - strlen(tmp) - 1);
        mkdirs(outdir);
        op = tmp;
    }
    if (!op) {
        snprintf(tmp, sizeof tmp, "%s", in);
        char *dot = strrchr(tmp, '.');
        if (dot && has_suffix(tmp, ".pdf")) *dot = 0;
        strncat(tmp, ".mpk", sizeof tmp - strlen(tmp) - 1);
        op = tmp;
    }
    return pack_one_t(in, op, &pr, quiet, target_ratio, target_mb, guarantee);
}

static int cmd_verify(int argc, char **argv) {
    int level = 4;
    const char *f = NULL;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--level") && i + 1 < argc) level = atoi(argv[++i]);
        else f = argv[i];
    }
    if (!f) { fprintf(stderr, "用法: mpkbuild verify <file.mpk> [--level 1-4]\n"); return 64; }
    double t0 = now_s();
    char rep[8192] = {0};
    int rc = mpk_verify(f, level, rep, sizeof rep);
    printf("%s\n", rep);
    printf("level=%d  %s  (%.3fs)  文件: %s\n", level,
           rc == 0 ? "完整" : "损坏", now_s() - t0, f);
    return rc ? 1 : 0;
}

static int cmd_info(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "用法: mpkbuild info <file.mpk>\n"); return 64; }
    mpk_meta h;
    if (mpk_meta_get(argv[2], &h)) { printf("不是 MPK 文件或已损坏\n"); return 1; }
    uint64_t sz = h.file_size;
    char *nm = h.src_name;
    printf("MPK 版本      %u\n", h.version);
    printf("页数          %u\n", h.page_count);
    printf("原文件        %s\n", nm[0] ? nm : "(未知)");
    char a[32], b[32];
    human(h.src_size, a, sizeof a); human((uint64_t)sz, b, sizeof b);
    printf("原始大小      %s\n", a);
    printf("MPK 大小      %s\n", b);
    printf("哈希引擎      %s\n", mpk_sha_engine_name());
    printf("压缩比        %.2f%%\n", h.src_size ? 100.0 * sz / h.src_size : 0);
    printf("标志          %s%s%s\n", (h.flags & MPK_FLAG_PAGE_SHA) ? "PAGE_SHA " : "",
           (h.flags & MPK_FLAG_DEDUP) ? "DEDUP " : "", (h.flags & 0xfffffffc) ? "?" : "");
    int n = mpk_page_count(argv[2]);
    if (n > 0) {
        int maxdim = 0; double sumdim = 0; int gray = 0;
        for (int i = 0; i < n; i++) {
            mpk_entry e;
            if (!mpk_index_entry(argv[2], i, &e)) {
                int d = e.width > e.height ? e.width : e.height;
                if (d > maxdim) maxdim = d;
                sumdim += d;
                if (e.cs == MPK_CS_GRAY) gray++;
            }
        }
        printf("页面尺寸      平均最长边 %.0fpx，最大 %dpx，灰度页 %d/%d\n", n ? sumdim / n : 0, maxdim, gray, n);
    }
    return 0;
}

static int cmd_pages(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "用法: mpkbuild pages <file.mpk> <输出目录> [页数上限]\n"); return 64; }
    const char *f = argv[2], *od = argv[3];
    int lim = argc > 4 ? atoi(argv[4]) : 0x7fffffff;
    mkdirs(od);
    int n = mpk_page_count(f);
    if (n <= 0) { printf("无法打开\n"); return 1; }
    for (int i = 0; i < n && i < lim; i++) {
        mpk_entry e;
        void *buf = NULL;
        uint64_t len = 0;
        if (mpk_index_entry(f, i, &e)) { printf("索引 %d 读取失败\n", i); continue; }
        if (mpk_read_page(f, i, &buf, &len, NULL, NULL, NULL, NULL, NULL, NULL)) { printf("读取 %d 失败\n", i); continue; }
        char p[4096];
        snprintf(p, sizeof p, "%s/p%05d.jpg", od, i);
        FILE *g = fopen(p, "wb");
        if (g) { fwrite(buf, 1, len, g); fclose(g); }
        mpk_free(buf);
    }
    printf("已导出 %d 页到 %s\n", n < lim ? n : lim, od);
    return 0;
}


/* ---------------- 视频 ---------------- */
static int cmd_vinfo(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "用法: mpk vinfo <video>\n"); return 64; }
    mpk_video_info vi; char e[160] = {0};
    if (mpk_video_probe(argv[2], &vi, e, sizeof e)) { fprintf(stderr, "探测失败: %s\n", e); return 1; }
    printf("容器     %s\n", vi.kind);
    printf("视频编码 %s  %dx%d\n", vi.vcodec, vi.w, vi.h);
    printf("音频      %s\n", vi.acodec[0] ? vi.acodec : "无");
    printf("帧数      %u\n", vi.frames);
    printf("帧率      %.2f fps\n", vi.fps);
    printf("时长      %.2f s\n", vi.duration);
    printf("文件      %.2f MB\n", vi.file_bytes / 1048576.0);
    printf("可重压缩  %s\n", vi.mjpeg ? "是（每帧就是 JPEG，走自研管线）"
                                     : "否（H.264/HEVC 等，只能零误差直通）");
    return 0;
}

/* 直通 / 逐帧重编码时的终端进度：同一行刷新百分比，不刷屏 */
static int cli_vprog(int cur, int total, void *ud) {
    int quiet = ud ? *(int *)ud : 0;
    if (!quiet && total > 0) {
        int pct = cur * 100 / total;
        fprintf(stderr, "\r  %3d%% ", pct);
        if (cur >= total) fprintf(stderr, "\r       \r");
        fflush(stderr);
    }
    return 1;
}

static int cmd_vpack(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "用法: mpk vpack <video> [输出.mpk] [--lossless] [--preset vmaxq|maxq|balanced] [--max-dim N] [--quality Q] [--chroma 420|444]\n"); return 64; }
    const char *in = argv[2], *out = NULL;
    mpk_preset pr; mpk_preset_vmaxq(&pr);   /* 默认原画质（不降分辨率、不降画质） */
    int lossless = 0, quiet = 0;
    for (int i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "--lossless")) lossless = 1;
        else if (!strcmp(argv[i], "--preset") && i + 1 < argc) {
            const char *pn = argv[++i];
            if (!strcmp(pn, "vmaxq") || !strcmp(pn, "maxq")) mpk_preset_vmaxq(&pr);
            else if (!strcmp(pn, "lossless")) lossless = 1;
            else if (!strcmp(pn, "balanced")) mpk_preset_balanced(&pr);
            else if (!strcmp(pn, "high")) mpk_preset_high(&pr);
        }
        else if (!strcmp(argv[i], "--quiet")) quiet = 1;
        else if (!strcmp(argv[i], "--max-dim") && i + 1 < argc) pr.max_dim = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--quality") && i + 1 < argc) pr.quality = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--gray") && i + 1 < argc) {
            const char *g = argv[++i];
            pr.gray = !strcmp(g, "on") ? 1 : (!strcmp(g, "off") ? 0 : 2);
        } else if (!strcmp(argv[i], "--chroma") && i + 1 < argc) {
            pr.subsample = (!strcmp(argv[++i], "444")) ? 0 : 1;
        } else if (argv[i][0] != '-') out = argv[i];
    }
    char autoout[4096];
    if (!out) {
        snprintf(autoout, sizeof autoout, "%s.mpk", in);
        out = autoout;
    }
    mpk_stats st; memset(&st, 0, sizeof st);
    char rep[512] = {0};
    double t0 = (double)clock() / CLOCKS_PER_SEC;
    int rc = mpk_vpack(in, out, &pr, lossless, &st, rep, sizeof rep, cli_vprog, &quiet);
    double dt = (double)clock() / CLOCKS_PER_SEC - t0;
    if (rc) { fprintf(stderr, "[失败] %s\n        %s\n", in, rep); return 1; }
    struct stat s1, s2;
    stat(in, &s1); stat(out, &s2);
    double ratio = s2.st_size ? (double)s1.st_size / (double)s2.st_size : 0;
    printf("[完成] %s\n        %.2f MB → %.2f MB  压缩到 %.1f%%（%.2f 倍）  %.1fs  %s\n",
           in, s1.st_size / 1048576.0, s2.st_size / 1048576.0,
           100.0 * s2.st_size / (s1.st_size ? s1.st_size : 1), ratio, dt, rep);
    if (!quiet) {
        char vrep[512] = {0};
        int vr = mpk_verify(out, 3, vrep, sizeof vrep);
        printf("        校验%s\n", vr ? "失败" : "通过");
    }
    return 0;
}

static int cmd_vextract(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "用法: mpk vextract <video.mpk> <输出文件>\n"); return 64; }
    uint64_t len = 0;
    int rc = mpk_extract_page_file(argv[2], 0, argv[3], &len);
    if (rc) {
        fprintf(stderr, "导出失败（rc=%d，不是直通式视频容器？）\n", rc);
        return 1;
    }
    printf("已导出 %s（%llu 字节，与原文件逐字节一致）\n", argv[3], (unsigned long long)len);
    return 0;
}

static int cmd_vcmp(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "用法: mpk vcmp <原视频> <容器.mpk>\n"); return 64; }
    double avg = 0, mn = 0; uint32_t n = 0; char err[256] = {0};
    int rc = mpk_vcompare(argv[2], argv[3], &avg, &mn, &n, err, sizeof err);
    if (rc) { fprintf(stderr, "[失败] %s\n", err[0] ? err : "比对失败"); return 1; }
    printf("比对 %u 帧：平均 %.2f dB，最低 %.2f dB\n", n, avg, mn);
    if (err[0]) printf("（%s）\n", err);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2 || !strcmp(argv[1], "help") || !strcmp(argv[1], "--help") || !strcmp(argv[1], "-h")) {
        printf("墨匣 MPK 命令行 4.25（纯 C 零依赖，Linux / macOS / Windows-MSYS）\n"
               "\n"
               "用法：\n"
               "  mpk pack <输入.pdf|目录> [输出.mpk|输出目录] [选项]\n"
               "  mpk verify <file.mpk> [--level 1-4]      完整性校验（1 快 4 最严）\n"
               "  mpk info <file.mpk>                      查看页数/体积/校验\n"
               "  mpk pages <file.mpk> <目录>              导出页面为 PPM\n"
               "  mpk vinfo <video>                        看视频的编码/帧数/帧率/时长\n"
               "  mpk vpack <video> [out.mpk] [--lossless] 视频入库：MJPEG 真压缩，其它零误差直通\n"
               "  mpk vextract <video.mpk> <输出文件>      直通式视频原样导回（逐字节一致）\n"
               "  mpk vcmp <原视频> <video.mpk>            逐帧比 PSNR，看画质到底动了多少\n"
               "\n"
               "常用选项：\n"
               "  --guarantee 10        至少压到原来的 1/10（推荐，够不到会报实际倍数）\n"
               "  --target-ratio 9      压到原体积 9%%\n"
               "  --target-mb 7         压到目标总体积（约 7MB）\n"
               "  --max-dim N           最长边像素上限（默认按预设）\n"
                        "  --lossless            无损：原图 JPEG 一位不改（零误差，体积基本不降）\n"
                        "  --chroma 420|444      色度：420 体积小 / 444 颜色不渗色\n"
                        "  --min-psnr N          画质守卫：单页低于 N dB 自动提质量，仍不够改直通原图\n"
               "  --quality Q           JPEG 质量 1-100\n"
               "  --gray auto|on|off    黑白页灰度化（扫描漫画默认 auto）\n"
               "  --preset balanced|high|extreme|ultra\n"
               "  --outdir 目录         目录批量输出位置\n"
               "  --quiet               只报错误\n"
               "\n"
               "例：mpk pack ~/漫画 --outdir ~/输出 --guarantee 10\n"
               "环境变量：MPK_THREADS 线程数 / MPK_SHARP 锐化(0 关) / MPK_SMASK 0 关闭透明页直通\n");
        return argc < 2 ? 64 : 0;
    }
    if (!strcmp(argv[1], "pack")) { int rc = cmd_pack(argc, argv); mpk_pack_dump_stage_times(); return rc; }
    if (!strcmp(argv[1], "verify")) return cmd_verify(argc, argv);
    if (!strcmp(argv[1], "info")) return cmd_info(argc, argv);
    if (!strcmp(argv[1], "pages")) return cmd_pages(argc, argv);
    if (!strcmp(argv[1], "vinfo")) return cmd_vinfo(argc, argv);
    if (!strcmp(argv[1], "vpack")) return cmd_vpack(argc, argv);
    if (!strcmp(argv[1], "vextract")) return cmd_vextract(argc, argv);
    if (!strcmp(argv[1], "vcmp")) return cmd_vcmp(argc, argv);
    fprintf(stderr, "未知命令 %s\n", argv[1]);
    return 64;
}

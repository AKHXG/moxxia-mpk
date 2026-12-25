/* MPK 打包实现 */
#include "mpk_pack.h"
#include <time.h>
#include <stdio.h>
#include "mpk_pdf.h"
#include "mpk_jpeg.h"
#include <stdio.h>
#include <math.h>
#include <sys/stat.h>
#include <unistd.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

static int g_sub = 1;   /* 1 = 4:2:0（默认，体积小）；0 = 4:4:4（彩色细节更利落） */

void mpk_preset_balanced(mpk_preset *p) { p->max_dim = 1600; p->quality = 74; p->subsample = g_sub; p->gray = 2; p->dedup = 1; p->sha = 1; p->lossless = 0; p->min_psnr = 0; p->passthrough_fallback = 1; }
void mpk_preset_high(mpk_preset *p)     { p->max_dim = 2000; p->quality = 82; p->subsample = 1; p->gray = 2; p->dedup = 1; p->sha = 1; p->lossless = 0; p->min_psnr = 0; p->passthrough_fallback = 1; }
void mpk_preset_extreme(mpk_preset *p)  { p->max_dim = 1280; p->quality = 64; p->subsample = 1; p->gray = 2; p->dedup = 1; p->sha = 1; p->lossless = 0; p->min_psnr = 0; p->passthrough_fallback = 1; }
void mpk_preset_ultra(mpk_preset *p)    { p->max_dim = 1080; p->quality = 56; p->subsample = 1; p->gray = 2; p->dedup = 1; p->sha = 1; p->lossless = 0; p->min_psnr = 0; p->passthrough_fallback = 1; }
void mpk_preset_economy(mpk_preset *p)  { p->max_dim = 960;  p->quality = 48; p->subsample = 1; p->gray = 2; p->dedup = 1; p->sha = 1; p->lossless = 0; p->min_psnr = 0; p->passthrough_fallback = 1; }
void mpk_preset_extreme2(mpk_preset *p) { p->max_dim = 880;  p->quality = 40; p->subsample = g_sub; p->gray = 2; p->dedup = 1; p->sha = 1; p->lossless = 0; p->min_psnr = 0; p->passthrough_fallback = 1; }
void mpk_preset_maxq(mpk_preset *p)     { p->max_dim = 99999; p->quality = 92; p->subsample = 0; p->gray = 2; p->dedup = 1; p->sha = 1; p->lossless = 0; p->min_psnr = 38; p->passthrough_fallback = 0; }
void mpk_preset_vmaxq(mpk_preset *p)    { p->max_dim = 99999; p->quality = 88; p->subsample = 1; p->gray = 0; p->dedup = 1; p->sha = 1; p->lossless = 0; p->min_psnr = 38; p->passthrough_fallback = 0; }
void mpk_preset_lossless(mpk_preset *p) { p->max_dim = 0; p->quality = 95; p->subsample = 0; p->gray = 0; p->dedup = 1; p->sha = 1; p->lossless = 1; p->min_psnr = 0; p->passthrough_fallback = 1; }
void mpk_preset_bone(mpk_preset *p)     { p->max_dim = 760;  p->quality = 34; p->subsample = 1; p->gray = 2; p->dedup = 1; p->sha = 1; p->lossless = 0; p->min_psnr = 0; p->passthrough_fallback = 1; }

/* 判断是否近似灰度图 */
static int nearly_gray(const mpk_img *im) {
    if (!im || !im->pix) return 1;
    long step = (long)im->w * im->h / 4000;
    if (step < 1) step = 1;
    long n = 0;
    double acc = 0;
    for (long i = 0; i < (long)im->w * im->h; i += step) {
        const uint8_t *p = im->pix + (size_t)i * 3;
        int mx = p[0] > p[1] ? (p[0] > p[2] ? p[0] : p[2]) : (p[1] > p[2] ? p[1] : p[2]);
        int mn = p[0] < p[1] ? (p[0] < p[2] ? p[0] : p[2]) : (p[1] < p[2] ? p[1] : p[2]);
        acc += mx - mn;
        n++;
    }
    if (!n) return 1;
    return (acc / n) < 6.0;
}

static void to_gray(mpk_img *im) {
    for (long i = 0; i < (long)im->w * im->h; i++) {
        uint8_t *p = im->pix + (size_t)i * 3;
        int y = (int)(0.299f * p[0] + 0.587f * p[1] + 0.114f * p[2] + 0.5f);
        p[0] = p[1] = p[2] = (uint8_t)y;
    }
}

/* ---------------- 多线程打包引擎 ----------------
   每个工作线程持有独立的 mpk_pdf 句柄（各自 mmap，互不干扰），
   自己解析/解码/缩放/编码一页，把成品 JPEG 放进"有序槽位"；
   主线程按页序取走并写入容器（容器写入本身必须串行）。
   内存占用 = 槽位数 × 单页体积，与总页数无关。 */

typedef struct {
    uint8_t *jpg;
    size_t   len;
    int      w, h, gray;
    int      codec;      /* MPK_CODEC_JPEG / MPK_CODEC_DEFLATE */
    int      ncomp;      /* DEFLATE 时 = 1 或 3 */
    uint32_t dpi;
    double   px;
    int      state;      /* 0 空 / 1 就绪 / 2 失败 */
    char     err[96];
} mt_slot;

typedef struct {
    const char *path;
    mpk_preset  pr;
    int         n, tcount;
    int         next, stop, bad, spawned;
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    mt_slot    *slots;
    int         cap;
    mpk_pdf    *d0;      /* 主线程已打开的句柄，交给 0 号线程复用 */
} mt_ctx;

/* 解析 + 解码 + 缩放 + 编码一页，结果写进 slot。返回 0 / -10(需栅格化) / -3(内存) */

/* 调试用：读峰值/常驻内存 */
static int pk_rss(void) {
    FILE *f = fopen("/proc/self/status", "r");
    if (!f) return 0;
    char l[256]; int kb = 0;
    while (fgets(l, sizeof l, f)) if (!strncmp(l, "VmRSS:", 6)) { kb = atoi(l + 6); break; }
    fclose(f);
    return kb / 1024;
}

/* 分阶段计时（MPK_PACK_DBG=1 时汇总打印，用来找瓶颈） */
static double g_t_dec, g_t_fit, g_t_enc, g_t_sharp;
static int    g_t_n;
static int    g_guard_fix, g_guard_pass, g_guard_fail;
static double now_s(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

/* 单页 PSNR：把重编码出来的 JPEG 解回来，跟源像素比 */
static double page_psnr(const uint8_t *jpg, size_t jlen, const mpk_img *src) {
    mpk_img dec; memset(&dec, 0, sizeof dec);
    if (mpk_jpeg_decode(jpg, jlen, &dec)) return 0.0;
    if (dec.w != src->w || dec.h != src->h) { mpk_img_free(&dec); return 0.0; }
    double se = 0; long n = 0;
    for (long i = 0; i < (long)src->w * src->h; i++) {
        const uint8_t *a = src->pix + (size_t)i * 3, *b = dec.pix + (size_t)i * 3;
        for (int c = 0; c < 3; c++) { int dv = (int)a[c] - (int)b[c]; se += (double)dv * dv; n++; }
    }
    mpk_img_free(&dec);
    if (!n || se == 0) return 99.0;
    return 10.0 * log10(255.0 * 255.0 / (se / n));
}

/* 把某页原图 JPEG 原样拷出来当页数据（零误差） */
static int take_passthrough(mpk_pdf *d, int i, const mpk_page *pi, mt_slot *s) {
    const uint8_t *buf = NULL; size_t len = 0; int pw = 0, ph = 0, kind = 0, nc = 3;
    char err[128] = {0};
    int rc = mpk_pdf_page_stream2(d, i, &buf, &len, &pw, &ph, &kind, &nc, err, sizeof err);
    if (rc) {
        snprintf(s->err, sizeof s->err, "第 %d 页无法无损直通：%s", i + 1, err[0] ? err : "不支持");
        return -10;
    }
    uint8_t *cp = (uint8_t *)malloc(len ? len : 1);
    if (!cp) return -3;
    memcpy(cp, buf, len);
    double dpi = 72.0 * pw / (pi->w_pt > 1 ? pi->w_pt : 612.0);
    s->dpi = (uint32_t)(dpi > 65535 ? 65535 : dpi);
    s->px = (uint32_t)(pw > ph ? pw : ph);
    s->w = pw; s->h = ph; s->gray = 0;
    s->codec = kind ? MPK_CODEC_DEFLATE : MPK_CODEC_JPEG;
    s->ncomp = kind ? nc : 3;
    s->jpg = cp; s->len = len;
    return 0;
}

static int encode_one(mpk_pdf *d, int i, const mpk_preset *pr, mt_slot *s) {
    double t_dec0 = now_s();
    mpk_page pi;
    if (mpk_pdf_page(d, i, &pi)) {
        snprintf(s->err, sizeof s->err, "第 %d 页解析失败", i + 1);
        return -10;
    }
    if (!pi.full_image) {
        snprintf(s->err, sizeof s->err, "第 %d 页：%s", i + 1, pi.why);
        return -10;
    }
    if (pr->lossless) return take_passthrough(d, i, &pi, s);
    mpk_img im;
    memset(&im, 0, sizeof im);
    char err[128] = {0};
    if (mpk_pdf_page_image(d, i, &im, err, sizeof err)) {
        snprintf(s->err, sizeof s->err, "第 %d 页：%s", i + 1, err[0] ? err : "图像解码失败");
        return -10;
    }
    double t_dec1 = now_s();
    mpk_img fit;
    memset(&fit, 0, sizeof fit);
    if (im.w <= pr->max_dim && im.h <= pr->max_dim) {
        fit = im;                       /* 解码阶段已经缩到位，省一次全图拷贝 */
        memset(&im, 0, sizeof im);
    } else if (mpk_img_fit(&im, pr->max_dim, &fit)) {
        mpk_img_free(&im); return -3;
    }
    mpk_img_free(&im);

    double t_fit1 = now_s();
    /* 解码阶段已经缩过（DCT 域降采样），补一层反锐化，线条更利落 */
    if (pi.img_w > 0 && (double)pi.img_w / (fit.w > 0 ? fit.w : 1) > 1.15)
        mpk_img_sharpen(&fit, mpk_sharp_default());
    double t_sh1 = now_s();

    int use_gray = pr->gray == 1 || (pr->gray == 2 && nearly_gray(&fit));
    if (use_gray && pr->gray != 1) to_gray(&fit);

    uint8_t *jpg = NULL;
    size_t jlen = 0;
    int e2 = mpk_jpeg_encode(fit.pix, fit.w, fit.h, pr->quality, pr->subsample, use_gray, &jpg, &jlen);
    double dpi = 72.0 * fit.w / (pi.w_pt > 1 ? pi.w_pt : 612.0);
    s->dpi = (uint32_t)(dpi > 65535 ? 65535 : dpi);
    s->px = (fit.w > fit.h ? fit.w : fit.h);
    s->w = fit.w; s->h = fit.h; s->gray = use_gray;
    mpk_img_free(&fit);
    if (e2) { snprintf(s->err, sizeof s->err, "第 %d 页：JPEG 编码失败", i + 1); return -10; }
    /* 画质守卫：不达标就提质量重编，最多两轮；仍不达标且允许兜底时，这一页改用原图直通（零误差） */
    if (pr->min_psnr > 0 && !pr->lossless) {
        double ps = page_psnr(jpg, jlen, &fit);
        for (int k = 0; k < 2 && ps < pr->min_psnr; k++) {
            int q = pr->quality + (k + 1) * 8;
            if (q > 95) q = 95;
            uint8_t *j2 = NULL; size_t l2 = 0;
            if (mpk_jpeg_encode(fit.pix, fit.w, fit.h, q, pr->subsample, use_gray, &j2, &l2)) break;
            double ps2 = page_psnr(j2, l2, &fit);
            if (ps2 > ps) { free(jpg); jpg = j2; jlen = l2; ps = ps2; g_guard_fix++; }
            else free(j2);
        }
        if (ps < pr->min_psnr && pr->passthrough_fallback) {
            mt_slot tmp; memset(&tmp, 0, sizeof tmp);
            if (take_passthrough(d, i, &pi, &tmp) == 0) {
                mpk_img_free(&fit);
                free(jpg);
                *s = tmp;
                g_guard_pass++;
                return 0;
            }
        }
        if (ps < pr->min_psnr) g_guard_fail++;
    }
    s->jpg = jpg;
    s->len = jlen;
    s->codec = MPK_CODEC_JPEG;
    s->ncomp = use_gray ? 1 : 3;
    {
        double t3 = now_s();
        g_t_dec += t_dec1 - t_dec0; g_t_fit += t_fit1 - t_dec1;
        g_t_sharp += t_sh1 - t_fit1; g_t_enc += t3 - t_sh1; g_t_n++;
    }
    return 0;
}

void mpk_pack_dump_stage_times(void) {
    if (!g_t_n || !getenv("MPK_PACK_DBG")) return;
    if (g_guard_fix || g_guard_pass || g_guard_fail)
        fprintf(stderr, "[guard] 提质量重编 %d 页  直通兜底 %d 页  仍不达标 %d 页\n",
                g_guard_fix, g_guard_pass, g_guard_fail);
    fprintf(stderr, "[stage] n=%d 解压+解码 %.2fs  缩放 %.2fs  锐化 %.2fs  JPEG编码 %.2fs\n",
            g_t_n, g_t_dec, g_t_fit, g_t_sharp, g_t_enc);
}

static void *mt_worker(void *arg) {
    mt_ctx *c = (mt_ctx *)arg;
    mpk_pdf *d = NULL;
    pthread_mutex_lock(&c->mu);
    int tid = c->spawned++;
    if (tid == 0 && c->d0) d = c->d0;
    pthread_mutex_unlock(&c->mu);
    if (!d && mpk_pdf_open(&d, c->path)) d = NULL;
    if (d) mpk_pdf_set_maxdim(d, c->pr.max_dim);

    for (;;) {
        int i = -1;
        pthread_mutex_lock(&c->mu);
        for (;;) {
            if (c->stop) break;
            if (!d || c->next >= c->n) break;
            int cand = c->next;
            if (c->slots[cand % c->cap].state == 0) { i = cand; c->next = cand + 1; break; }
            pthread_cond_wait(&c->cv, &c->mu);   /* 该槽还没被主线程取走 */
        }
        pthread_mutex_unlock(&c->mu);
        if (i < 0) break;

        mt_slot *s = &c->slots[i % c->cap];
        int rc = encode_one(d, i, &c->pr, s);
        if (d) mpk_pdf_reset(d);

        pthread_mutex_lock(&c->mu);
        s->state = rc ? 2 : 1;
        if (rc) { c->stop = 1; if (!c->bad) c->bad = rc; }
        pthread_cond_broadcast(&c->cv);
        pthread_mutex_unlock(&c->mu);
        if (rc) break;
    }
    if (d && d != c->d0) mpk_pdf_close(d);
    return NULL;
}

void mpk_set_subsample(int v) { g_sub = v ? 1 : 0; }
int  mpk_get_subsample(void) { return g_sub; }

static int g_threads = 0;   /* 0 = 自动 */

void mpk_set_threads(int n) { g_threads = n > 0 ? (n > 8 ? 8 : n) : 0; }

int mpk_get_threads(void) { return g_threads; }

static int auto_threads(void) {
    if (g_threads > 0) return g_threads;
    const char *e = getenv("MPK_THREADS");
    if (e) { int t = atoi(e); if (t > 0 && t <= 8) return t; }
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n < 1) n = 1;
    if (n > 4) n = 4;      /* 每线程各开一个 PDF 句柄，4 线程是内存/速度的平衡点 */
    return (int)n;
}

static void make_tmp(char *dst, size_t cap, const char *out) {
    snprintf(dst, cap, "%s.part", out);
}

/* threads<=0 表示按 CPU 核数自动 */
int mpk_pack_pdf_threads(const char *pdf_path, const char *out_path, const mpk_preset *pr,
                         int threads, mpk_stats *st, char *rep, size_t cap,
                         mpk_progress_fn cb, void *ud) {
    mpk_pdf *d0 = NULL;
    int rc = mpk_pdf_open(&d0, pdf_path);
    if (rc) { if (rep) snprintf(rep, cap, "打开 PDF 失败 rc=%d（%s）", rc, mpk_pdf_last_error()); return -11; }
    mpk_pdf_set_maxdim(d0, pr->max_dim);
    int n = mpk_pdf_page_count(d0);
    if (n <= 0) { mpk_pdf_close(d0); if (rep) snprintf(rep, cap, "PDF 没有页面"); return -11; }

    uint32_t flags = 0;
    if (pr->sha) flags |= MPK_FLAG_PAGE_SHA;
    if (pr->dedup) flags |= MPK_FLAG_DEDUP;
    const char *base = strrchr(pdf_path, '/');
    base = base ? base + 1 : pdf_path;

    if (threads <= 0) threads = auto_threads();
    if (threads > n) threads = n;
    if (threads < 1) threads = 1;

    /* 先写 .part，全部成功后再原子改名：任何中途失败都不会留下可被误开的半成品 */
    char tmp[1200];
    make_tmp(tmp, sizeof tmp, out_path);
    remove(tmp);
    mpk_writer *w = NULL;
    rc = mpk_writer_begin(&w, tmp, base, mpk_pdf_size(d0), flags, (uint32_t)n);
    if (rc) { mpk_pdf_close(d0); if (rep) snprintf(rep, cap, "创建输出失败 rc=%d", rc); return -12; }

    mt_ctx c;
    memset(&c, 0, sizeof c);
    c.path = pdf_path;
    c.pr = *pr;
    c.n = n;
    c.tcount = threads;
    c.cap = threads * 3;
    c.d0 = d0;
    c.slots = (mt_slot *)calloc((size_t)c.cap, sizeof(mt_slot));
    if (!c.slots) { mpk_writer_abort(w); remove(tmp); mpk_pdf_close(d0); return -3; }
    pthread_mutex_init(&c.mu, NULL);
    pthread_cond_init(&c.cv, NULL);

    pthread_t *th = (pthread_t *)calloc((size_t)threads, sizeof(pthread_t));
    int started = 0;
    if (th) for (int t = 0; t < threads; t++)
        if (pthread_create(&th[t], NULL, mt_worker, &c) == 0) started++;

    int wrote = 0, bad = (started == 0);
    char first_bad[160] = {0};
    double px_sum = 0;
    for (int i = 0; i < n; i++) {
        mt_slot shot;
        memset(&shot, 0, sizeof shot);
        pthread_mutex_lock(&c.mu);
        for (;;) {
            if (c.slots[i % c.cap].state == 1) {
                shot = c.slots[i % c.cap];
                c.slots[i % c.cap].state = 0;
                c.slots[i % c.cap].jpg = NULL;
                pthread_cond_broadcast(&c.cv);
                break;
            }
            if (c.stop || c.slots[i % c.cap].state == 2) {
                if (!first_bad[0] && c.slots[i % c.cap].state == 2)
                    snprintf(first_bad, sizeof first_bad, "%s", c.slots[i % c.cap].err);
                break;
            }
            pthread_cond_wait(&c.cv, &c.mu);
        }
        pthread_mutex_unlock(&c.mu);
        if (shot.state != 1) { bad = 1; break; }

        mpk_entry e;
        memset(&e, 0, sizeof e);
        e.page_id = (uint32_t)i;
        e.width = (uint32_t)shot.w;
        e.height = (uint32_t)shot.h;
        e.dpi = (uint16_t)shot.dpi;
        e.codec = (uint8_t)(shot.codec ? shot.codec : MPK_CODEC_JPEG);
        if (shot.codec == MPK_CODEC_DEFLATE) e.cs = (uint8_t)(shot.ncomp == 1 ? MPK_CS_GRAY : MPK_CS_RGB);
        else e.cs = shot.gray ? MPK_CS_GRAY : MPK_CS_RGB;
        e.data = shot.jpg;
        e.len = shot.len;
        px_sum += shot.px;
        int prc = mpk_writer_put(w, &e);
        free(shot.jpg);
        if (prc) { bad = 1; if (!first_bad[0]) snprintf(first_bad, sizeof first_bad, "写入第 %d 页失败 rc=%d", i + 1, prc); rc = prc; break; }
        wrote++;
        if (getenv("MPK_PACK_DBG") && (i % 1000) == 0) fprintf(stderr, "[pack] %d rss=%dMB\n", i, pk_rss());
        if (cb && cb(i + 1, n, ud)) { bad = 1; if (!first_bad[0]) snprintf(first_bad, sizeof first_bad, "已取消"); break; }
    }

    pthread_mutex_lock(&c.mu);
    c.stop = 1;
    pthread_cond_broadcast(&c.cv);
    pthread_mutex_unlock(&c.mu);
    for (int t = 0; t < started; t++) pthread_join(th[t], NULL);
    free(th);
    pthread_mutex_destroy(&c.mu);
    pthread_cond_destroy(&c.cv);
    for (int k = 0; k < c.cap; k++) if (c.slots[k].state == 1 && c.slots[k].jpg) free(c.slots[k].jpg);
    free(c.slots);

    if (bad) {
        mpk_writer_abort(w);
        remove(tmp);
        if (rep) snprintf(rep, cap, "%s%s", first_bad, strstr(first_bad, "页：") && strstr(first_bad, "页：")[0] ? "。这类页面需要栅格化：App 内会自动用系统渲染器补上。" : "");
        mpk_pdf_close(d0);
        return rc == -3 ? -3 : -10;
    }

    rc = mpk_writer_end(w, st);
    mpk_pdf_close(d0);
    if (rc) { remove(tmp); if (rep) snprintf(rep, cap, "写容器失败 rc=%d", rc); return -12; }
    if (rename(tmp, out_path) != 0) { remove(tmp); if (rep) snprintf(rep, cap, "输出改名失败"); return -12; }
    if (rep) snprintf(rep, cap, "%d 页，平均最长边 %.0fpx，%d 线程", n, n ? px_sum / n : 0, threads);
    (void)wrote;
    return 0;
}

int mpk_pack_pdf(const char *pdf_path, const char *out_path, const mpk_preset *pr,
                 mpk_stats *st, char *rep, size_t cap, mpk_progress_fn cb, void *ud) {
    return mpk_pack_pdf_threads(pdf_path, out_path, pr, 0, st, rep, cap, cb, ud);
}

/* 抽样估算：返回样本页平均字节数，失败返回 -1 */
static double sample_avg_bytes(mpk_pdf *d, int n, const mpk_preset *pr, double *dup_out) {
    int samples = n < 8 ? n : 8;
    double sum = 0;
    int got = 0;
    uint8_t dig[32][12];      /* 样本页像素的 SHA-256，用来估"不同页比例" */
    int ndig = 0;
    for (int k = 0; k < samples; k++) {
        int idx = samples == 1 ? 0 : (int)((double)k * (n - 1) / (samples - 1));
        mpk_img im;
        memset(&im, 0, sizeof im);
        char err[128] = {0};
        if (mpk_pdf_page_image(d, idx, &im, err, sizeof err)) { mpk_pdf_reset(d); continue; }
        mpk_img fit;
        memset(&fit, 0, sizeof fit);
        if (mpk_img_fit(&im, pr->max_dim, &fit)) { mpk_img_free(&im); mpk_pdf_reset(d); continue; }
        mpk_img_free(&im);
        int use_gray = pr->gray == 1 || (pr->gray == 2 && nearly_gray(&fit));
        if (use_gray && pr->gray != 1) to_gray(&fit);
        uint8_t *jpg = NULL;
        size_t jlen = 0;
        if (mpk_jpeg_encode(fit.pix, fit.w, fit.h, pr->quality, pr->subsample, use_gray, &jpg, &jlen) == 0) {
            sum += (double)jlen;
            got++;
            free(jpg);
        }
        /* 缩略像素做指纹：重复页在成品里只存一份，估算时要按"去重后页数"折算 */
        {
            mpk_img thumb;
            memset(&thumb, 0, sizeof thumb);
            if (mpk_img_fit(&fit, 64, &thumb) == 0) {
                uint8_t hh[32];
                mpk_sha256(thumb.pix, (size_t)thumb.w * thumb.h * 3, hh);
                int dup = 0;
                for (int q = 0; q < ndig; q++) if (!memcmp(dig[q], hh, 32)) dup = 1;
                if (!dup && ndig < 12) memcpy(dig[ndig++], hh, 32);
                mpk_img_free(&thumb);
            }
        }
        mpk_img_free(&fit);
        mpk_pdf_reset(d);
    }
    if (dup_out) *dup_out = got > 0 && ndig > 0 ? (double)ndig / (double)got : 1.0;
    return got ? sum / got : -1;
}

/* 预估：抽样 8 页按当前档位真压一遍，外推整本体积。返回预计字节数；<0 为错误码 */
double mpk_estimate_pdf(const char *pdf_path, const mpk_preset *pr, int *pages_out, double *dup_out) {
    mpk_pdf *d = NULL;
    if (mpk_pdf_open(&d, pdf_path)) return -11;
    mpk_pdf_set_maxdim(d, pr->max_dim);
    int n = mpk_pdf_page_count(d);
    if (n <= 0) { mpk_pdf_close(d); return -10; }
    double dup = 1.0;
    double avg = sample_avg_bytes(d, n, pr, &dup);
    mpk_pdf_close(d);
    if (avg < 0) return -10;
    if (pages_out) *pages_out = n;
    if (dup_out) *dup_out = dup;
    double eff = (double)n * dup;
    if (eff < 1) eff = (double)n;
    return avg * eff;
}

static const int MPK_LADDER[][2] = {
    {2000, 82}, {1700, 76}, {1500, 70}, {1350, 66}, {1200, 60},
    {1080, 54}, { 990, 50}, { 930, 46}, { 880, 43}, { 840, 41},
    { 800, 38}, { 770, 36}, { 740, 33}, { 710, 31}, { 680, 29},
    { 650, 27}, { 620, 24}, { 580, 21},
    /* 极限档：只给"不怕糊、只怕大"的场景（100MB 级扫本想塞进 10MB） */
    { 520, 18}, { 470, 15}, { 430, 13},
    /* 保底档：保证"任何源都能压到 10 倍以内"（约 2~2.5KB/页） */
    { 380, 11}, { 340, 9}
};
static const int MPK_LADDER_N = (int)(sizeof MPK_LADDER / sizeof MPK_LADDER[0]);

static void rung_preset(int i, int gray_mode, int dedup, int sha, mpk_preset *p) {
    mpk_preset_balanced(p);
    p->subsample = g_sub;
    p->max_dim = MPK_LADDER[i][0];
    p->quality = MPK_LADDER[i][1];
    p->gray = gray_mode;
    p->subsample = g_sub;
    p->dedup = dedup;
    p->sha = sha;
}

/* 体积模型：同一套页面，字节数 ≈ k · 边长^2.2（实测：1200px 57KB/页 → 740px 19.4KB/页） */
#define MPK_EXPO 2.2

static int rung_by_dim(double dim) {
    int best = 0; double bd = 1e18;
    for (int i = 0; i < MPK_LADDER_N; i++) {
        double dd = fabs(log((double)MPK_LADDER[i][0] / dim));
        if (dd < bd) { bd = dd; best = i; }
    }
    return best;
}

int mpk_pack_pdf_target(const char *pdf_path, const char *out_path, uint64_t target_bytes,
                        int gray_mode, int dedup, int sha, mpk_stats *st,
                        char *rep, size_t cap, mpk_progress_fn cb, void *ud) {
    mpk_pdf *d = NULL;
    int rc = mpk_pdf_open(&d, pdf_path);
    if (rc) { if (rep) snprintf(rep, cap, "打开 PDF 失败 rc=%d（%s）", rc, mpk_pdf_last_error()); return -11; }
    int n = mpk_pdf_page_count(d);
    if (n <= 0) { mpk_pdf_close(d); if (rep) snprintf(rep, cap, "PDF 没有页面"); return -11; }
    if (!target_bytes) target_bytes = 1;

    /* 1) 只在一个基准档位抽样（省时间），再按体积模型一次算出该用的边长 */
    int base = 4;                                     /* 1200px/Q60 */
    mpk_preset bp;
    rung_preset(base, gray_mode, dedup, sha, &bp);
    mpk_pdf_set_maxdim(d, bp.max_dim);
    double dup = 1.0;
    double avg = sample_avg_bytes(d, n, &bp, &dup);
    mpk_pdf_close(d);
    if (dup < 0.02) dup = 0.02;
    int pick;
    if (avg <= 0) {
        pick = MPK_LADDER_N / 2;                       /* 抽样失败就取中间档 */
    } else {
        double est = avg * (double)n * dup;            /* 按抽样看到的"不同页比例"折算重复页 */
        double dim = (double)bp.max_dim * pow((double)target_bytes / est, 1.0 / MPK_EXPO);
        if (dim > MPK_LADDER[0][0]) dim = MPK_LADDER[0][0];
        if (dim < MPK_LADDER[MPK_LADDER_N - 1][0]) dim = MPK_LADDER[MPK_LADDER_N - 1][0];
        pick = rung_by_dim(dim);
        if (getenv("MPK_TGT_DBG"))
            fprintf(stderr, "[est] base=%dpx avg=%.1fKB dup=%.2f est=%.2fMB -> dim=%.0f rung=%d\n",
                    bp.max_dim, avg / 1024.0, dup, est / 1048576.0, dim, pick);
    }

    /* 2) 真打一次；偏差大就按实测体积反推边长再打一次（第二次直接采纳） */
    int used_rung = pick, rung2 = -1;
    uint64_t size1 = 0;
    mpk_stats st1; memset(&st1, 0, sizeof st1);
    char rep1[256] = {0};
    for (int attempt = 0; attempt < 2; attempt++) {
        mpk_preset pr;
        rung_preset(pick, gray_mode, dedup, sha, &pr);
        char tmp_rep[256] = {0};
        mpk_stats st2; memset(&st2, 0, sizeof st2);
        int r = mpk_pack_pdf(pdf_path, out_path, &pr, &st2, tmp_rep, sizeof tmp_rep, cb, ud);
        if (r) { if (rep) snprintf(rep, cap, "%s", tmp_rep); return r; }
        struct stat sb;
        uint64_t sz = stat(out_path, &sb) == 0 ? (uint64_t)sb.st_size : st2.out_bytes;
        if (getenv("MPK_TGT_DBG"))
            fprintf(stderr, "[tgt] attempt=%d rung=%d(%dpx/Q%d) size=%.2fMB ratio=%.3f\n",
                    attempt, pick, MPK_LADDER[pick][0], MPK_LADDER[pick][1],
                    sz / 1048576.0, (double)sz / (double)target_bytes);
        if (attempt == 0) {
            used_rung = pick; size1 = sz; st1 = st2; snprintf(rep1, sizeof rep1, "%s", tmp_rep);
            double ratio = (double)sz / (double)target_bytes;
            if (ratio >= 0.94 && ratio <= 1.01) break;      /* 一次到位 */
            if (n > 1200) break;                            /* 页数太多，二次打样代价过高，直接交付首轮 */
            /* 目标定在 0.97 倍，宁可略小也不要超出 */
            double dim = (double)MPK_LADDER[pick][0] * pow(0.97 / ratio, 1.0 / MPK_EXPO);
            if (dim > MPK_LADDER[0][0]) dim = MPK_LADDER[0][0];
            if (dim < MPK_LADDER[MPK_LADDER_N - 1][0]) dim = MPK_LADDER[MPK_LADDER_N - 1][0];
            int nx = rung_by_dim(dim);
            if (nx == pick) break;
            rung2 = nx; pick = nx;
        } else {
            if (sz > target_bytes && size1 && size1 <= target_bytes) {
                /* 第二遍超出了目标而第一遍达标，回退用第一遍的档位再打一次（只在这种情况多花一次时间） */
                mpk_preset pr1;
                rung_preset(used_rung, gray_mode, dedup, sha, &pr1);
                char tmp2[256] = {0};
                mpk_stats st3; memset(&st3, 0, sizeof st3);
                int r2 = mpk_pack_pdf(pdf_path, out_path, &pr1, &st3, tmp2, sizeof tmp2, cb, ud);
                if (r2 == 0) { st1 = st3; snprintf(rep1, sizeof rep1, "%s", tmp2); }
                rung2 = -1;
            } else {
                used_rung = pick; st1 = st2; snprintf(rep1, sizeof rep1, "%s", tmp_rep);
            }
        }
    }

    if (st) *st = st1;
    if (rep) {
        struct stat sb2;
        uint64_t fs = stat(out_path, &sb2) == 0 ? (uint64_t)sb2.st_size : 0;
        snprintf(rep, cap, "%s · 目标 %.2f MB → %.2f MB · %dpx/Q%d",
                 rep1, target_bytes / 1048576.0, fs / 1048576.0,
                 MPK_LADDER[used_rung][0], MPK_LADDER[used_rung][1]);
    }
    return 0;
}

/* 保证压缩比：目标 = 原文件 / ratio，宁可多打几轮也要压到目标以下（压不动就停在最低档并如实回报） */
int mpk_pack_pdf_guaranteed(const char *pdf_path, const char *out_path, int ratio, int gray_mode,
                            int dedup, int sha, mpk_stats *st, char *rep, size_t cap,
                            mpk_progress_fn cb, void *ud) {
    if (ratio < 2) ratio = 2;
    struct stat sb;
    if (stat(pdf_path, &sb) != 0) return -11;
    uint64_t src = (uint64_t)sb.st_size;
    uint64_t target = src / (uint64_t)ratio;
    if (!target) target = 1;

    int pick = MPK_LADDER_N - 1;
    mpk_pdf *d = NULL;
    if (mpk_pdf_open(&d, pdf_path) == 0) {
        int n = mpk_pdf_page_count(d);
        mpk_preset bp; mpk_preset_balanced(&bp);
        double dup = 1.0;
        double avg = n > 0 ? sample_avg_bytes(d, n, &bp, &dup) : -1;
        mpk_pdf_close(d);
        if (avg > 0) {
            if (dup < 0.02) dup = 0.02;
            double est = avg * (double)n * dup;
            double dim = (double)bp.max_dim * pow((double)target / est, 1.0 / MPK_EXPO);
            pick = rung_by_dim(dim);
        }
    }

    uint64_t sz = 0;
    int rc = 0;
    for (int t = 0; t < 4; t++) {
        mpk_preset pr;
        rung_preset(pick, gray_mode, dedup, sha, &pr);
        mpk_stats s2;
        memset(&s2, 0, sizeof s2);
        rc = mpk_pack_pdf(pdf_path, out_path, &pr, &s2, rep, cap, cb, ud);
        if (rc) return rc;
        struct stat ob;
        sz = stat(out_path, &ob) == 0 ? (uint64_t)ob.st_size : s2.out_bytes;
        if (st) *st = s2;
        if (getenv("MPK_PACK_DBG"))
            fprintf(stderr, "[guar] t=%d pick=%d dim=%d q=%d sz=%lluKB target=%lluKB\n",
                    t, pick, MPK_LADDER[pick][0], MPK_LADDER[pick][1],
                    (unsigned long long)(sz / 1024), (unsigned long long)(target / 1024));
        if (sz <= target || pick >= MPK_LADDER_N - 1) break;
        /* 按实测体积一次性跳到该去的档（体积 ∝ 边长^2.2），比一档一档试快得多 */
        double k = pow((double)target / (double)sz, 1.0 / MPK_EXPO);
        double nd = (double)MPK_LADDER[pick][0] * k;
        int nx = rung_by_dim(nd);
        if (nx <= pick) nx = pick + 1;             /* 至少往下走一档，保证收敛 */
        if (nx > MPK_LADDER_N - 1) nx = MPK_LADDER_N - 1;
        pick = nx;
    }
    if (rep) {
        char tmp[256];
        snprintf(tmp, sizeof tmp, "%s", rep);
        snprintf(rep, cap, "%s · 保证 ≥%d× → %.2fMB / 原 %.2fMB = %.1f×",
                 tmp, ratio, sz / 1048576.0, (double)src / 1048576.0,
                 sz ? (double)src / (double)sz : 0.0);
    }
    return 0;
}

int mpk_pack_rgbdir(const char *dir, int count, const char *out_path, const char *src_name,
                    uint64_t src_size, const mpk_preset *pr, mpk_stats *st,
                    char *rep, size_t cap, mpk_progress_fn cb, void *ud) {
    if (!dir || count <= 0) return -1;
    uint32_t flags = 0;
    if (pr->sha) flags |= MPK_FLAG_PAGE_SHA;
    if (pr->dedup) flags |= MPK_FLAG_DEDUP;
    mpk_writer *w = NULL;
    int rc = mpk_writer_begin(&w, out_path, src_name, src_size, flags, (uint32_t)count);
    if (rc) { if (rep) snprintf(rep, cap, "创建输出失败 rc=%d", rc); return -12; }
    for (int i = 0; i < count; i++) {
        char path[1024];
        snprintf(path, sizeof path, "%s/p%05d.rgb", dir, i);
        FILE *f = fopen(path, "rb");
        if (!f) { if (rep) snprintf(rep, cap, "缺少第 %d 页栅格", i + 1); mpk_writer_abort(w); remove(out_path); return -10; }
        uint32_t hdr[2];
        if (fread(hdr, 4, 2, f) != 2) { fclose(f); mpk_writer_abort(w); remove(out_path); return -10; }
        int iw = (int)hdr[0], ih = (int)hdr[1];
        if (iw <= 0 || ih <= 0 || iw > 30000 || ih > 30000) { fclose(f); mpk_writer_abort(w); remove(out_path); return -10; }
        mpk_img im = { iw, ih, (uint8_t *)malloc((size_t)iw * ih * 3) };
        if (!im.pix) { fclose(f); mpk_writer_abort(w); remove(out_path); return -3; }
        if (fread(im.pix, 1, (size_t)iw * ih * 3, f) != (size_t)iw * ih * 3) {
            fclose(f); free(im.pix); mpk_writer_abort(w); remove(out_path); return -10;
        }
        fclose(f);
        mpk_img fit;
        memset(&fit, 0, sizeof fit);
        if (mpk_img_fit(&im, pr->max_dim, &fit)) { free(im.pix); mpk_writer_abort(w); remove(out_path); return -3; }
        free(im.pix);
        int use_gray = pr->gray == 1 || (pr->gray == 2 && nearly_gray(&fit));
        if (use_gray && pr->gray != 1) to_gray(&fit);
        uint8_t *jpg = NULL;
        size_t jlen = 0;
        int e2 = mpk_jpeg_encode(fit.pix, fit.w, fit.h, pr->quality, pr->subsample, use_gray, &jpg, &jlen);
        mpk_entry e;
        memset(&e, 0, sizeof e);
        e.page_id = (uint32_t)i;
        e.width = (uint32_t)fit.w;
        e.height = (uint32_t)fit.h;
        e.dpi = 0;
        e.codec = MPK_CODEC_JPEG;
        e.cs = use_gray ? MPK_CS_GRAY : MPK_CS_RGB;
        mpk_img_free(&fit);
        if (e2) { mpk_writer_abort(w); remove(out_path); if (rep) snprintf(rep, cap, "第 %d 页编码失败", i + 1); return -10; }
        e.data = jpg;
        e.len = jlen;
        int prc = mpk_writer_put(w, &e);
        free(jpg);
        if (prc) { mpk_writer_abort(w); remove(out_path); return -12; }
        if (cb && cb(i + 1, count, ud)) break;
    }
    rc = mpk_writer_end(w, st);
    if (rc) { remove(out_path); if (rep) snprintf(rep, cap, "写容器失败 rc=%d", rc); return -12; }
    if (rep) snprintf(rep, cap, "%d 页（栅格化）", count);
    return 0;
}

int mpk_pack_from_jpegs(const char *out_path, const char *src_name, uint64_t src_size,
                        char **blobs, size_t *lens, int *ws, int *hs, int n,
                        const mpk_preset *pr, mpk_stats *st) {
    if (n <= 0) return -1;
    mpk_entry *ents = (mpk_entry *)calloc((size_t)n, sizeof(mpk_entry));
    if (!ents) return -3;
    for (int i = 0; i < n; i++) {
        ents[i].page_id = (uint32_t)i;
        ents[i].width = (uint32_t)ws[i];
        ents[i].height = (uint32_t)hs[i];
        ents[i].dpi = 0;
        ents[i].codec = MPK_CODEC_JPEG;
        ents[i].cs = MPK_CS_RGB;
        ents[i].data = blobs[i];
        ents[i].len = lens[i];
    }
    uint32_t flags = 0;
    if (pr->sha) flags |= MPK_FLAG_PAGE_SHA;
    if (pr->dedup) flags |= MPK_FLAG_DEDUP;
    int rc = mpk_pack(out_path, ents, (uint32_t)n, src_name, src_size, flags, st);
    free(ents);
    return rc;
}

/* ---------------- 栅格目录：按目标体积自动选档 ---------------- */

static double rgb_sample_avg(const char *dir, int count, const mpk_preset *pr) {
    int n = count < 8 ? count : 8;
    double sum = 0;
    int got = 0;
    for (int k = 0; k < n; k++) {
        int idx = n == 1 ? 0 : (int)((double)k * (count - 1) / (n - 1));
        char path[1024];
        snprintf(path, sizeof path, "%s/p%05d.rgb", dir, idx);
        FILE *f = fopen(path, "rb");
        if (!f) continue;
        uint32_t hdr[2];
        if (fread(hdr, 4, 2, f) != 2) { fclose(f); continue; }
        int iw = (int)hdr[0], ih = (int)hdr[1];
        if (iw <= 0 || ih <= 0 || iw > 30000 || ih > 30000) { fclose(f); continue; }
        mpk_img im = { iw, ih, (uint8_t *)malloc((size_t)iw * ih * 3) };
        if (!im.pix) { fclose(f); continue; }
        if (fread(im.pix, 1, (size_t)iw * ih * 3, f) != (size_t)iw * ih * 3) {
            free(im.pix); fclose(f); continue;
        }
        fclose(f);
        mpk_img fit;
        memset(&fit, 0, sizeof fit);
        if (mpk_img_fit(&im, pr->max_dim, &fit)) { free(im.pix); continue; }
        free(im.pix);
        int use_gray = pr->gray == 1 || (pr->gray == 2 && nearly_gray(&fit));
        if (use_gray && pr->gray != 1) to_gray(&fit);
        uint8_t *jpg = NULL;
        size_t jlen = 0;
        if (mpk_jpeg_encode(fit.pix, fit.w, fit.h, pr->quality, pr->subsample, use_gray, &jpg, &jlen) == 0) {
            sum += (double)jlen;
            got++;
            free(jpg);
        }
        mpk_img_free(&fit);
    }
    return got ? sum / got : -1;
}

int mpk_pack_rgbdir_target(const char *dir, int count, const char *out_path, const char *src_name,
                           uint64_t src_size, uint64_t target_bytes, int gray_mode, int dedup, int sha,
                           mpk_stats *st, char *rep, size_t cap, mpk_progress_fn cb, void *ud) {
    if (!dir || count <= 0) return -1;
    if (!target_bytes) target_bytes = 1;
    int base = 4;                                   /* 1200px/Q60 作为抽样基准 */
    mpk_preset bp;
    rung_preset(base, gray_mode, dedup, sha, &bp);
    double avg = rgb_sample_avg(dir, count, &bp);
    int pick;
    if (avg <= 0) {
        pick = MPK_LADDER_N / 2;
    } else {
        double est = avg * (double)count;
        double dim = (double)bp.max_dim * pow((double)target_bytes / est, 1.0 / MPK_EXPO);
        if (dim > MPK_LADDER[0][0]) dim = MPK_LADDER[0][0];
        if (dim < MPK_LADDER[MPK_LADDER_N - 1][0]) dim = MPK_LADDER[MPK_LADDER_N - 1][0];
        pick = rung_by_dim(dim);
        if (getenv("MPK_TGT_DBG"))
            fprintf(stderr, "[rgb-est] avg=%.1fKB est=%.2fMB dim=%.0f rung=%d\n",
                    avg / 1024.0, est / 1048576.0, dim, pick);
    }
    int used = pick;
    for (int attempt = 0; attempt < 3; attempt++) {
        mpk_preset pr;
        rung_preset(pick, gray_mode, dedup, sha, &pr);
        char tmp[256] = {0};
        mpk_stats s2;
        memset(&s2, 0, sizeof s2);
        int r = mpk_pack_rgbdir(dir, count, out_path, src_name, src_size, &pr, &s2, tmp, sizeof tmp, cb, ud);
        if (r) { if (rep) snprintf(rep, cap, "%s", tmp); return r; }
        struct stat sb;
        uint64_t sz = stat(out_path, &sb) == 0 ? (uint64_t)sb.st_size : s2.out_bytes;
        used = pick;
        if (st) *st = s2;
        double ratio = (double)sz / (double)target_bytes;
        if (getenv("MPK_TGT_DBG"))
            fprintf(stderr, "[rgb-tgt] attempt=%d %dpx/Q%d %.2fMB ratio=%.3f\n",
                    attempt, MPK_LADDER[pick][0], MPK_LADDER[pick][1], sz / 1048576.0, ratio);
        if (ratio >= 0.93 && ratio <= 1.01) break;
        double dim = (double)MPK_LADDER[pick][0] * pow(0.97 / ratio, 1.0 / MPK_EXPO);
        if (dim > MPK_LADDER[0][0]) dim = MPK_LADDER[0][0];
        if (dim < MPK_LADDER[MPK_LADDER_N - 1][0]) dim = MPK_LADDER[MPK_LADDER_N - 1][0];
        int nx = rung_by_dim(dim);
        if (nx == pick) break;
        pick = nx;
    }
    if (rep) {
        struct stat sb2;
        uint64_t fs = stat(out_path, &sb2) == 0 ? (uint64_t)sb2.st_size : 0;
        snprintf(rep, cap, "%d 页（栅格化） · 目标 %.2f MB → %.2f MB · %dpx/Q%d", count,
                 target_bytes / 1048576.0, fs / 1048576.0,
                 MPK_LADDER[used][0], MPK_LADDER[used][1]);
    }
    return 0;
}

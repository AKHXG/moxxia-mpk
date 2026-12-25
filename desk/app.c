/* 墨匣 MPK 桌面版 5.0 —— 应用窗口（本地 HTTP + 内嵌界面）
 * 纯 C，零第三方依赖：只用 POSIX socket / pthread / dirent。
 * 功能：批量压缩（选源目录 → 选输出目录）、.mpk 浏览查看、Aster-OS 包格式查看。 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <errno.h>
#include <time.h>
#include <sys/wait.h>

#include "mpk_core.h"
#include "mpk_pack.h"
#include "mpk_media.h"
#include "mpk_pdf.h"
#include "mpk_jpeg.h"
#include "aster.h"
#include "ui_html.h"

/* ---------------- 任务状态 ---------------- */
typedef struct { char name[192]; int ok; long long in, out; double sec; char note[192]; } result_t;

static struct {
    pthread_mutex_t mu;
    int running, cancel;
    int done, total;           /* 文件数 */
    int page_cur, page_total;  /* 当前文件页进度 */
    char cur_name[192];
    char msg[192];
    result_t *res;
    int nres, capres;
    long long bytes_in, bytes_out;
    double t0;
} J = { PTHREAD_MUTEX_INITIALIZER, 0, 0, 0, 0, 0, 0, "", "", NULL, 0, 0, 0, 0 };

static void job_add_result(const result_t *r) {
    pthread_mutex_lock(&J.mu);
    if (J.nres == J.capres) {
        J.capres = J.capres ? J.capres * 2 : 16;
        J.res = (result_t *)realloc(J.res, sizeof(result_t) * J.capres);
    }
    J.res[J.nres++] = *r;
    J.bytes_in += r->in; J.bytes_out += r->out;
    if (r->ok) J.done++;
    pthread_mutex_unlock(&J.mu);
}

static int pack_progress(int cur, int total, void *ud) {
    (void)ud;
    pthread_mutex_lock(&J.mu);
    J.page_cur = cur; J.page_total = total;
    int c = J.cancel;
    pthread_mutex_unlock(&J.mu);
    return c;
}

/* ---------------- 小工具 ---------------- */
static void json_esc(const char *s, char *o, size_t cap) {
    size_t k = 0;
    for (; *s && k + 8 < cap; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') { o[k++] = '\\'; o[k++] = (char)c; }
        else if (c == '\n') { o[k++] = '\\'; o[k++] = 'n'; }
        else if (c == '\r') { o[k++] = '\\'; o[k++] = 'r'; }
        else if (c == '\t') { o[k++] = '\\'; o[k++] = 't'; }
        else if (c < 0x20) { k += (size_t)snprintf(o + k, cap - k, "\\u%04x", c); }
        else o[k++] = (char)c;
    }
    o[k] = 0;
}

static void url_decode(const char *s, char *o, size_t cap) {
    size_t k = 0;
    for (; *s && k + 1 < cap; s++) {
        if (*s == '%' && s[1] && s[2]) {
            char h[3] = { s[1], s[2], 0 };
            o[k++] = (char)strtol(h, NULL, 16);
            s += 2;
        } else if (*s == '+') o[k++] = ' ';
        else o[k++] = *s;
    }
    o[k] = 0;
}

static const char *ext_of(const char *name) {
    const char *d = strrchr(name, '.');
    return d ? d + 1 : "";
}

static int ext_is(const char *name, const char *e) {
    const char *x = ext_of(name);
    return strlen(x) == strlen(e) && !strcasecmp(x, e);
}

static int sort_cmp(const void *a, const void *b) { return strcasecmp(*(char *const *)a, *(char *const *)b); }

static const char *mime_of(const char *name) {
    const char *x = ext_of(name);
    if (!strcasecmp(x, "html")) return "text/html; charset=utf-8";
    if (!strcasecmp(x, "css")) return "text/css; charset=utf-8";
    if (!strcasecmp(x, "js")) return "application/javascript; charset=utf-8";
    if (!strcasecmp(x, "png")) return "image/png";
    if (!strcasecmp(x, "jpg") || !strcasecmp(x, "jpeg")) return "image/jpeg";
    if (!strcasecmp(x, "md") || !strcasecmp(x, "txt") || !strcasecmp(x, "xn")) return "text/plain; charset=utf-8";
    return "application/octet-stream";
}

static ssize_t send_all(int fd, const void *buf, size_t n) {
    const char *p = (const char *)buf;
    size_t off = 0;
    while (off < n) {
        ssize_t w = send(fd, p + off, n - off, MSG_NOSIGNAL);
        if (w <= 0) return off ? (ssize_t)off : -1;
        off += (size_t)w;
    }
    return (ssize_t)off;
}

static void send_hdr(int fd, int code, const char *ctype, long len) {
    char h[512];
    const char *why = code == 200 ? "OK" : code == 404 ? "Not Found" : code == 400 ? "Bad Request" : "Error";
    int n = snprintf(h, sizeof h,
        "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %ld\r\n"
        "Cache-Control: no-store\r\nConnection: close\r\n\r\n", code, why, ctype, len);
    send_all(fd, h, (size_t)n);
}

static void send_mem(int fd, int code, const char *ctype, const void *data, size_t len) {
    send_hdr(fd, code, ctype, (long)len);
    if (len) send_all(fd, data, len);
}

static void send_str(int fd, int code, const char *ctype, const char *s) { send_mem(fd, code, ctype, s, strlen(s)); }

/* ---------------- 目录浏览 ---------------- */
static void api_ls(int fd, const char *rawpath) {
    char path[2048];
    if (!rawpath || !*rawpath) snprintf(path, sizeof path, "%s", getenv("HOME") ? getenv("HOME") : "/");
    else url_decode(rawpath, path, sizeof path);

    DIR *d = opendir(path);
    if (!d) {
        char b[256]; snprintf(b, sizeof b, "{\"ok\":false,\"err\":\"打不开 %s\"}", path);
        send_str(fd, 200, "application/json; charset=utf-8", b);
        return;
    }
    char **dirs = NULL, **files = NULL;
    int nd = 0, nf = 0, cd = 0, cf = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".")) continue;
        char full[4096]; snprintf(full, sizeof full, "%s/%s", path, e->d_name);
        struct stat sb;
        if (lstat(full, &sb)) continue;
        if (S_ISDIR(sb.st_mode)) {
            if (e->d_name[0] == '.') continue;
            if (nd == cd) { cd = cd ? cd * 2 : 32; dirs = realloc(dirs, sizeof(char *) * cd); }
            dirs[nd++] = strdup(e->d_name);
        } else if (S_ISREG(sb.st_mode)) {
            if (nf == cf) { cf = cf ? cf * 2 : 64; files = realloc(files, sizeof(char *) * cf); }
            char *line = malloc(strlen(e->d_name) + 32);
            snprintf(line, strlen(e->d_name) + 32, "%s\t%lld", e->d_name, (long long)sb.st_size);
            files[nf++] = line;
        }
    }
    closedir(d);
    if (nd) qsort(dirs, nd, sizeof(char *), sort_cmp);
    if (nf) qsort(files, nf, sizeof(char *), sort_cmp);

    char *out = malloc(1 << 20);
    size_t k = 0;
    char esc[2048], esc2[512];
    json_esc(path, esc, sizeof esc);
    k += (size_t)snprintf(out + k, (1 << 20) - k, "{\"ok\":true,\"path\":\"%s\",\"dirs\":[", esc);
    for (int i = 0; i < nd; i++) {
        json_esc(dirs[i], esc2, sizeof esc2);
        k += (size_t)snprintf(out + k, (1 << 20) - k, "%s\"%s\"", i ? "," : "", esc2);
        free(dirs[i]);
    }
    k += (size_t)snprintf(out + k, (1 << 20) - k, "],\"files\":[");
    for (int i = 0; i < nf; i++) {
        char name[512]; long long sz = 0;
        char *tab = strchr(files[i], '\t');
        if (tab) { *tab = 0; sz = atoll(tab + 1); }
        snprintf(name, sizeof name, "%s", files[i]);
        json_esc(name, esc2, sizeof esc2);
        k += (size_t)snprintf(out + k, (1 << 20) - k, "%s{\"n\":\"%s\",\"s\":%lld}", i ? "," : "", esc2, sz);
        free(files[i]);
    }
    k += (size_t)snprintf(out + k, (1 << 20) - k, "]}");
    free(dirs); free(files);
    send_mem(fd, 200, "application/json; charset=utf-8", out, k);
    free(out);
}

/* ---------------- .mpk 查看 ---------------- */
static void api_mpk(int fd, const char *rawpath) {
    char path[2048];
    url_decode(rawpath ? rawpath : "", path, sizeof path);
    mpk_meta m;
    char *out = malloc(1 << 20);
    size_t k = 0;
    char esc[2048];
    if (mpk_meta_get(path, &m)) {
        json_esc(path, esc, sizeof esc);
        k = (size_t)snprintf(out, 1 << 20, "{\"ok\":false,\"err\":\"打不开或不是 MPK 文件\",\"path\":\"%s\"}", esc);
        send_mem(fd, 200, "application/json; charset=utf-8", out, k);
        free(out);
        return;
    }
    char rep[2048] = {0};
    int bad = mpk_verify(path, 3, rep, sizeof rep);
    json_esc(m.src_name, esc, sizeof esc);
    k += (size_t)snprintf(out + k, (1 << 20) - k,
        "{\"ok\":true,\"pages\":%u,\"size\":%llu,\"src\":\"%s\",\"src_size\":%llu,\"verify\":%d,\"dims\":[",
        m.page_count, (unsigned long long)m.file_size, esc, (unsigned long long)m.src_size, bad);
    for (uint32_t i = 0; i < m.page_count; i++) {
        mpk_entry e;
        if (mpk_index_entry(path, i, &e)) break;
        k += (size_t)snprintf(out + k, (1 << 20) - k, "%s[%u,%u,%llu]", i ? "," : "", e.width, e.height,
                              (unsigned long long)e.len);
    }
    k += (size_t)snprintf(out + k, (1 << 20) - k, "]}");
    send_mem(fd, 200, "application/json; charset=utf-8", out, k);
    free(out);
}

static void send_page(int fd, const char *rawpath, const char *rawi) {
    char path[2048];
    url_decode(rawpath ? rawpath : "", path, sizeof path);
    int idx = rawi ? atoi(rawi) : 0;
    void *data = NULL; uint64_t len = 0; uint32_t w, h; uint8_t codec, cs; uint16_t dpi; uint32_t pid;
    if (mpk_read_page(path, (uint32_t)idx, &data, &len, &w, &h, &codec, &cs, &dpi, &pid)) {
        send_str(fd, 404, "text/plain; charset=utf-8", "没有这一页");
        return;
    }
    if (codec == MPK_CODEC_JPEG) {
        send_mem(fd, 200, "image/jpeg", data, (size_t)len);
        mpk_free(data);
        return;
    }
    mpk_free(data);
    /* 无损档存的是原始像素（zlib），这里解成 BMP 给浏览器 */
    mpk_img im; memset(&im, 0, sizeof im);
    if (mpk_page_rgb(path, idx, &im)) { send_str(fd, 415, "text/plain; charset=utf-8", "这一页解不开"); return; }
    size_t sz = 54 + (size_t)im.w * im.h * 3;
    uint8_t *b = malloc(sz);
    if (!b) { mpk_img_free(&im); send_str(fd, 500, "text/plain", "内存不足"); return; }
    memset(b, 0, 54);
    b[0] = 'B'; b[1] = 'M';
    uint32_t fsz = (uint32_t)sz, off = 54, ih = 40; int32_t ww = im.w, hh = -im.h;
    uint16_t one = 1, bpp = 24;
    memcpy(b + 2, &fsz, 4); memcpy(b + 10, &off, 4); memcpy(b + 14, &ih, 4);
    memcpy(b + 18, &ww, 4); memcpy(b + 22, &hh, 4); memcpy(b + 26, &one, 2); memcpy(b + 28, &bpp, 2);
    memcpy(b + 54, im.pix, (size_t)im.w * im.h * 3);
    send_mem(fd, 200, "image/bmp", b, sz);
    free(b);
    mpk_img_free(&im);
}

/* ---------------- Aster 包 / 文本 ---------------- */
static void api_pkg(int fd, const char *rawpath) {
    char path[2048], esc[2048], e2[512], e3[512], e4[512], e5[512], e6[512], e7[512];
    url_decode(rawpath ? rawpath : "", path, sizeof path);
    aster_pkg p;
    char *out = malloc(1 << 18);
    size_t k;
    if (aster_probe(path, &p)) {
        json_esc(path, esc, sizeof esc);
        k = (size_t)snprintf(out, 1 << 18, "{\"ok\":false,\"err\":\"不是 ASPA / ASEPKG1 / AUP1 / .xn\",\"path\":\"%s\"}", esc);
    } else {
        json_esc(p.kind, e2, sizeof e2); json_esc(p.name, e3, sizeof e3); json_esc(p.version, e4, sizeof e4);
        json_esc(p.category, e5, sizeof e5); json_esc(p.desc, e6, sizeof e6); json_esc(p.note, e7, sizeof e7);
        json_esc(p.ex3, esc, sizeof esc);
        k = (size_t)snprintf(out, 1 << 18,
            "{\"ok\":true,\"kind\":\"%s\",\"name\":\"%s\",\"version\":\"%s\",\"category\":\"%s\","
            "\"desc\":\"%s\",\"ex3\":\"%s\",\"hdr\":%u,\"body\":%llu,\"file\":%llu,\"crc\":%d,\"layout\":%d,\"note\":\"%s\"}",
            e2, e3, e4, e5, e6, esc, p.hdr_len, (unsigned long long)p.body_len,
            (unsigned long long)p.file_len, p.crc_ok, p.layout_ok, e7);
    }
    send_mem(fd, 200, "application/json; charset=utf-8", out, k);
    free(out);
}

static void send_text(int fd, const char *rawpath) {
    char path[2048];
    url_decode(rawpath ? rawpath : "", path, sizeof path);
    FILE *f = fopen(path, "rb");
    if (!f) { send_str(fd, 404, "text/plain; charset=utf-8", "打不开"); return; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n > 256 * 1024) n = 256 * 1024;
    char *buf = malloc((size_t)n + 1);
    size_t got = fread(buf, 1, (size_t)n, f);
    fclose(f);
    buf[got] = 0;
    send_str(fd, 200, "text/plain; charset=utf-8", buf);
    free(buf);
}

/* ---------------- 打包 ---------------- */
typedef struct {
    char src[2048], out[2048];
    int mode;          /* 0=至少N倍 1=目标体积MB 2=目标百分比 3=指定画质档 */
    double ratio, target_mb, pct;
    int dim, quality, gray, threads, sharp, smask, chroma;
} pcfg;

static void mkdirs(const char *p) {
    char tmp[2048];
    snprintf(tmp, sizeof tmp, "%s", p);
    for (char *q = tmp + 1; *q; q++) {
        if (*q == '/') { *q = 0; mkdir(tmp, 0755); *q = '/'; }
    }
    mkdir(tmp, 0755);
}

static void mkdirs_parent(const char *filepath) {
    char p[2048];
    snprintf(p, sizeof p, "%s", filepath);
    char *slash = strrchr(p, '/');
    if (!slash || slash == p) return;
    *slash = 0;
    mkdirs(p);
}

static int walk_collect(const char *dir, const char *outdir, char ***list, int *n, int *cap) {
    DIR *d = opendir(dir);
    if (!d) return -1;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char full[4096];
        snprintf(full, sizeof full, "%s/%s", dir, e->d_name);
        struct stat sb;
        if (stat(full, &sb)) continue;
        if (S_ISDIR(sb.st_mode)) {
            char sub[4096];
            snprintf(sub, sizeof sub, "%s/%s", outdir, e->d_name);
            mkdirs(sub);
            walk_collect(full, sub, list, n, cap);
        } else if (S_ISREG(sb.st_mode) && (ext_is(e->d_name, "pdf") || ext_is(e->d_name, "avi") ||
                   ext_is(e->d_name, "mov") || ext_is(e->d_name, "mp4") || ext_is(e->d_name, "m4v"))) {
            if (*n == *cap) { *cap = *cap ? *cap * 2 : 64; *list = realloc(*list, sizeof(char *) * (*cap)); }
            (*list)[(*n)++] = strdup(full);
        }
    }
    closedir(d);
    return 0;
}

static void *worker(void *ud) {
    pcfg *c = (pcfg *)ud;
    mpk_set_threads(c->threads);
    mpk_pdf_set_smask(c->smask);
    mpk_set_sharp(c->sharp ? 0.35 : 0.0);

    char **list = NULL;
    int n = 0, cap = 0;
    struct stat sb;
    mkdirs(c->out);
    if (stat(c->src, &sb) == 0 && S_ISDIR(sb.st_mode)) {
        char base[2048];
        snprintf(base, sizeof base, "%s", c->out);
        walk_collect(c->src, base, &list, &n, &cap);
    } else {
        if (n == cap) { cap = 8; list = realloc(list, sizeof(char *) * cap); }
        list[n++] = strdup(c->src);
    }
    pthread_mutex_lock(&J.mu);
    J.total = n; J.done = 0; J.t0 = (double)time(NULL);
    pthread_mutex_unlock(&J.mu);

    for (int i = 0; i < n; i++) {
        pthread_mutex_lock(&J.mu);
        int cancel = J.cancel;
        const char *base = strrchr(list[i], '/');
        snprintf(J.cur_name, sizeof J.cur_name, "%s", base ? base + 1 : list[i]);
        J.page_cur = J.page_total = 0;
        snprintf(J.msg, sizeof J.msg, "正在压缩 %d/%d", i + 1, n);
        pthread_mutex_unlock(&J.mu);
        if (cancel) break;

        /* 输出路径：镜像源目录结构 */
        char out[4096];
        if (n == 1 && stat(c->src, &sb) == 0 && S_ISREG(sb.st_mode)) {
            const char *dot = strrchr(c->src, '/');
            char stem[512];
            snprintf(stem, sizeof stem, "%s", dot ? dot + 1 : c->src);
            char *pd = strrchr(stem, '.');
            if (pd) *pd = 0;
            snprintf(out, sizeof out, "%s/%s.mpk", c->out, stem);
        } else {
            const char *dot = strrchr(list[i], '.');
            int stemlen = dot ? (int)(dot - list[i]) : (int)strlen(list[i]);
            char rel[2048];
            snprintf(rel, sizeof rel, "%s", list[i]);
            rel[stemlen] = 0;
            snprintf(out, sizeof out, "%s.mpk", rel);
            /* 把源目录前缀换成输出目录 */
            size_t sl = strlen(c->src);
            char fixed[4096];
            if (!strncmp(out, c->src, sl)) snprintf(fixed, sizeof fixed, "%s%s", c->out, out + sl);
            else snprintf(fixed, sizeof fixed, "%s/%s.mpk", c->out, base ? base : "out");
            snprintf(out, sizeof out, "%s", fixed);
        }
        mkdirs_parent(out);

        result_t r;
        memset(&r, 0, sizeof r);
        const char *bn = strrchr(list[i], '/');
        snprintf(r.name, sizeof r.name, "%s", bn ? bn + 1 : list[i]);
        struct stat fsb;
        r.in = stat(list[i], &fsb) == 0 ? (long long)fsb.st_size : 0;
        char rep[512] = {0};
        mpk_stats st;
        memset(&st, 0, sizeof st);
        double t0 = (double)clock() / CLOCKS_PER_SEC;
        int rc;
        const char *nm = strrchr(list[i], '/');
        nm = nm ? nm + 1 : list[i];
        int is_video = ext_is(nm, "avi") || ext_is(nm, "mov") || ext_is(nm, "mp4") || ext_is(nm, "m4v");
        if (is_video) {
            /* 默认原画质（原分辨率 + 38dB 守卫）；手动画质档尊重用户设置；「无损」走零误差直通 */
            mpk_preset vpr; mpk_preset_vmaxq(&vpr);
            if (c->mode == 3) { vpr.max_dim = c->dim; vpr.quality = c->quality; vpr.min_psnr = 0; }
            vpr.gray = 0;                     /* 视频绝不自动转灰度 */
            vpr.subsample = c->chroma ? 0 : 1;
            rc = mpk_vpack(list[i], out, &vpr, c->mode == 5, &st, rep, sizeof rep, pack_progress, NULL);
            if (!rc && strstr(rep, "重编码")) {   /* 真重编码过就顺手报画质，直通的不用比 */
                double avg = 0, mn = 0; uint32_t vn = 0; char ve[128] = {0};
                if (!mpk_vcompare(list[i], out, &avg, &mn, &vn, ve, sizeof ve)) {
                    size_t l0 = strlen(rep);
                    snprintf(rep + l0, sizeof rep > l0 ? sizeof rep - l0 : 0, " · 画质 %.2fdB（最低 %.2f）", avg, mn);
                }
            }
        }
        else if (c->mode == 0) rc = mpk_pack_pdf_guaranteed(list[i], out, (int)(c->ratio < 2 ? 10 : c->ratio), c->gray, 1, 1, &st, rep, sizeof rep, pack_progress, NULL);
        else if (c->mode == 1) rc = mpk_pack_pdf_target(list[i], out, (uint64_t)(c->target_mb * 1048576.0), c->gray, 1, 1, &st, rep, sizeof rep, pack_progress, NULL);
        else if (c->mode == 2) rc = mpk_pack_pdf_guaranteed(list[i], out, (int)(100.0 / (c->pct < 1 ? 10 : c->pct)), c->gray, 1, 1, &st, rep, sizeof rep, pack_progress, NULL);
        else if (c->mode == 4) {
            mpk_preset pr; mpk_preset_maxq(&pr);
            pr.gray = c->gray; pr.subsample = c->chroma ? 0 : c->chroma;   /* 0 也是 4:4:4 */
            rc = mpk_pack_pdf(list[i], out, &pr, &st, rep, sizeof rep, pack_progress, NULL);
        }
        else if (c->mode == 5) {
            mpk_preset pr; mpk_preset_lossless(&pr);
            rc = mpk_pack_pdf(list[i], out, &pr, &st, rep, sizeof rep, pack_progress, NULL);
        }
        else {
            mpk_preset pr; mpk_preset_balanced(&pr);
            pr.max_dim = c->dim; pr.quality = c->quality; pr.gray = c->gray;
            pr.subsample = c->chroma ? 0 : 1;
            rc = mpk_pack_pdf(list[i], out, &pr, &st, rep, sizeof rep, pack_progress, NULL);
        }
        r.sec = (double)clock() / CLOCKS_PER_SEC - t0;
        if (rc == 0) {
            r.ok = 1;
            if (rep[0]) snprintf(r.note, sizeof r.note, "%s", rep);
            struct stat osb;
            r.out = stat(out, &osb) == 0 ? (long long)osb.st_size : (long long)st.out_bytes;
        } else if (rc == -10) {
            snprintf(r.note, sizeof r.note, "%s", rep[0] ? rep : "有页面无法直接抽取，需要系统渲染（安卓端会自动补）");
        } else {
            snprintf(r.note, sizeof r.note, "失败（%d）%s", rc, rep);
        }
        job_add_result(&r);
        free(list[i]);
        list[i] = NULL;
    }
    for (int i = 0; i < n; i++) free(list[i]);
    free(list);
    pthread_mutex_lock(&J.mu);
    J.running = 0;
    snprintf(J.msg, sizeof J.msg, "全部完成");
    pthread_mutex_unlock(&J.mu);
    return NULL;
}

static void json_field(const char *body, const char *key, char *out, size_t cap) {
    out[0] = 0;
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\":", key);
    const char *p = strstr(body, pat);
    if (!p) return;
    p += strlen(pat);
    while (*p == ' ') p++;
    if (*p == '"') {
        p++;
        size_t k = 0;
        while (*p && *p != '"' && k + 1 < cap) {
            if (*p == '\\' && p[1]) { p++; if (*p == 'n') out[k++] = '\n'; else out[k++] = *p; p++; }
            else out[k++] = *p++;
        }
        out[k] = 0;
    } else {
        size_t k = 0;
        while (*p && *p != ',' && *p != '}' && k + 1 < cap) out[k++] = *p++;
        out[k] = 0;
    }
}

static int jnum(const char *body, const char *key, int def) {
    char b[64];
    json_field(body, key, b, sizeof b);
    return *b ? atoi(b) : def;
}

static double jdbl(const char *body, const char *key, double def) {
    char b[64];
    json_field(body, key, b, sizeof b);
    return *b ? atof(b) : def;
}

static void api_pack_start(int fd, const char *body) {
    pthread_mutex_lock(&J.mu);
    int busy = J.running;
    pthread_mutex_unlock(&J.mu);
    if (busy) { send_str(fd, 200, "application/json; charset=utf-8", "{\"ok\":false,\"err\":\"上一个任务还在跑\"}"); return; }

    pcfg *c = calloc(1, sizeof(pcfg));
    json_field(body, "src", c->src, sizeof c->src);
    json_field(body, "out", c->out, sizeof c->out);
    c->mode = jnum(body, "mode", 0);
    c->ratio = jdbl(body, "ratio", 10);
    c->target_mb = jdbl(body, "targetMb", 7);
    c->pct = jdbl(body, "pct", 10);
    c->dim = jnum(body, "dim", 1600);
    c->quality = jnum(body, "quality", 74);
    c->gray = jnum(body, "gray", 2);
    c->threads = jnum(body, "threads", 0);
    c->sharp = jnum(body, "sharp", 1);
    c->smask = jnum(body, "smask", 1);
    c->chroma = jnum(body, "chroma444", 0);
    if (!c->src[0] || !c->out[0]) {
        send_str(fd, 200, "application/json; charset=utf-8", "{\"ok\":false,\"err\":\"源目录和输出目录都要选\"}");
        free(c);
        return;
    }
    pthread_mutex_lock(&J.mu);
    J.cancel = 0; J.running = 1; J.nres = 0; J.bytes_in = J.bytes_out = 0;
    J.total = 0; J.done = 0; J.page_cur = J.page_total = 0;
    snprintf(J.msg, sizeof J.msg, "扫描目录…");
    pthread_mutex_unlock(&J.mu);

    pthread_t th;
    pthread_create(&th, NULL, worker, c);
    pthread_detach(th);
    send_str(fd, 200, "application/json; charset=utf-8", "{\"ok\":true}");
}

static void api_progress(int fd) {
    pthread_mutex_lock(&J.mu);
    char *out = malloc(1 << 20);
    size_t k = 0;
    k += (size_t)snprintf(out + k, (1 << 20) - k,
        "{\"running\":%d,\"done\":%d,\"total\":%d,\"pc\":%d,\"pt\":%d,\"msg\":\"%s\",\"cur\":\"%s\",\"bin\":%lld,\"bout\":%lld,\"res\":[",
        J.running, J.done, J.total, J.page_cur, J.page_total, J.msg, J.cur_name, J.bytes_in, J.bytes_out);
    char e1[512], e2[512];
    for (int i = 0; i < J.nres; i++) {
        json_esc(J.res[i].name, e1, sizeof e1);
        json_esc(J.res[i].note, e2, sizeof e2);
        k += (size_t)snprintf(out + k, (1 << 20) - k, "%s{\"n\":\"%s\",\"ok\":%d,\"in\":%lld,\"out\":%lld,\"t\":%.2f,\"note\":\"%s\"}",
                              i ? "," : "", e1, J.res[i].ok, J.res[i].in, J.res[i].out, J.res[i].sec, e2);
    }
    k += (size_t)snprintf(out + k, (1 << 20) - k, "]}");
    pthread_mutex_unlock(&J.mu);
    send_mem(fd, 200, "application/json; charset=utf-8", out, k);
    free(out);
}

/* ---------------- 请求分发 ---------------- */
static void handle(int fd) {
    char buf[1 << 16];
    size_t len = 0;
    while (len + 1 < sizeof buf) {
        ssize_t r = recv(fd, buf + len, sizeof buf - 1 - len, 0);
        if (r <= 0) break;
        len += (size_t)r;
        buf[len] = 0;
        if (strstr(buf, "\r\n\r\n")) break;
    }
    if (!len) return;
    buf[len] = 0;
    char method[8] = {0}, target[4096] = {0};
    if (sscanf(buf, "%7s %4095s", method, target) != 2) { send_str(fd, 400, "text/plain", "bad"); return; }

    char *body = strstr(buf, "\r\n\r\n");
    if (body) body += 4;
    /* Content-Length 只在本机、小请求上信任 */
    int clen = 0;
    char *cl = strstr(buf, "Content-Length:");
    if (!cl) cl = strstr(buf, "content-length:");
    if (cl) clen = atoi(cl + 15);
    if (body && clen > 0) {
        size_t have = len - (size_t)(body - buf);
        while (have < (size_t)clen && len + 1 < sizeof buf) {
            ssize_t r = recv(fd, buf + len, sizeof buf - 1 - len, 0);
            if (r <= 0) break;
            len += (size_t)r;
            buf[len] = 0;
            have = len - (size_t)(body - buf);
        }
    }

    char path[2048];
    snprintf(path, sizeof path, "%s", target);
    char *q = strchr(path, '?');
    char *query = q ? q + 1 : NULL;
    if (q) *q = 0;

    if (!strcmp(path, "/") || !strcmp(path, "/index.html")) { send_str(fd, 200, "text/html; charset=utf-8", UI_HTML); return; }
    if (!strcmp(path, "/favicon.ico")) { send_mem(fd, 200, "image/png", "", 0); return; }
    if (!strcmp(path, "/api/ls")) {
        char pv[2048] = {0};
        if (query) { char *p = strstr(query, "p="); if (p) snprintf(pv, sizeof pv, "%s", p + 2); }
        api_ls(fd, pv);
        return;
    }
    if (!strcmp(path, "/api/mpk")) {
        char fv[2048] = {0};
        if (query) { char *p = strstr(query, "f="); if (p) snprintf(fv, sizeof fv, "%s", p + 2); }
        api_mpk(fd, fv);
        return;
    }
    if (!strcmp(path, "/api/pkg")) {
        char fv[2048] = {0};
        if (query) { char *p = strstr(query, "f="); if (p) snprintf(fv, sizeof fv, "%s", p + 2); }
        api_pkg(fd, fv);
        return;
    }
    if (!strcmp(path, "/page")) {
        char f[2048] = {0}, i[32] = {0};
        if (query) { char tmp[4096]; snprintf(tmp, sizeof tmp, "%s", query);
            char *p = strstr(tmp, "f="); if (p) { char *amp = strchr(p, '&'); if (amp) *amp = 0; snprintf(f, sizeof f, "%s", p + 2); }
            char *p2 = strstr(tmp, "i="); if (p2) { char *amp = strchr(p2, '&'); if (amp) *amp = 0; snprintf(i, sizeof i, "%s", p2 + 2); } }
        send_page(fd, f, i);
        return;
    }
    if (!strcmp(path, "/text")) {
        char f[2048] = {0};
        if (query) { char *p = strstr(query, "f="); if (p) snprintf(f, sizeof f, "%s", p + 2); }
        send_text(fd, f);
        return;
    }
    if (!strcmp(path, "/api/pack") && !strcmp(method, "POST")) { api_pack_start(fd, body ? body : ""); return; }
    if (!strcmp(path, "/api/progress")) { api_progress(fd); return; }
    if (!strcmp(path, "/api/cancel")) {
        pthread_mutex_lock(&J.mu); J.cancel = 1; snprintf(J.msg, sizeof J.msg, "正在停止…"); pthread_mutex_unlock(&J.mu);
        send_str(fd, 200, "application/json; charset=utf-8", "{\"ok\":true}");
        return;
    }
    if (!strcmp(path, "/api/engine")) {
        char b[512];
        snprintf(b, sizeof b, "{\"ok\":true,\"engine\":\"%s\"}", mpk_sha_engine_name());
        send_str(fd, 200, "application/json; charset=utf-8", b);
        return;
    }
    if (!strcmp(path, "/api/stat")) {
        char f[2048] = {0};
        if (query) { char *p = strstr(query, "p="); if (p) { char *amp = strchr(p, '&'); if (amp) *amp = 0; snprintf(f, sizeof f, "%s", p + 2); } }
        url_decode(f, f, sizeof f);
        struct stat sb; char b[512];
        if (stat(f, &sb)) snprintf(b, sizeof b, "{\"ok\":false}");
        else snprintf(b, sizeof b, "{\"ok\":true,\"dir\":%d,\"size\":%lld}", S_ISDIR(sb.st_mode) ? 1 : 0, (long long)sb.st_size);
        send_str(fd, 200, "application/json; charset=utf-8", b);
        return;
    }
    send_str(fd, 404, "text/plain; charset=utf-8", "404");
}

/* 优先用 Chromium 系浏览器的 --app 模式：没有地址栏和标签页，就是一个独立应用窗口 */
static void open_browser(const char *url) {
    char appflag[256];
    snprintf(appflag, sizeof appflag, "--app=%s", url);
    pid_t p = fork();
    if (p == 0) {
        execlp("chromium", "chromium", appflag, "--window-size=1180,860", (char *)NULL);
        execlp("chromium-browser", "chromium-browser", appflag, "--window-size=1180,860", (char *)NULL);
        execlp("google-chrome", "google-chrome", appflag, "--window-size=1180,860", (char *)NULL);
        execlp("microsoft-edge", "microsoft-edge", appflag, "--window-size=1180,860", (char *)NULL);
        execlp("brave-browser", "brave-browser", appflag, "--window-size=1180,860", (char *)NULL);
        execlp("xdg-open", "xdg-open", url, (char *)NULL);
        execlp("open", "open", url, (char *)NULL);
        _exit(127);
    }
}

int main(int argc, char **argv) {
    int port = 0;
    int no_browser = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--port") && i + 1 < argc) port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--no-browser")) no_browser = 1;
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help") || !strcmp(argv[i], "help")) {
            printf("墨匣 MPK 桌面版 5.0（应用窗口模式）\n"
                   "  ./mpk-app [--port 8731] [--no-browser]\n"
                   "启动后自动打开界面：批量压缩 / 查看 .mpk / 查看 Aster 包（.asp/.ase/.aup/.xn）\n");
            return 0;
        }
    }
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) { perror("socket"); return 1; }
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons((uint16_t)port);
    if (bind(s, (struct sockaddr *)&a, sizeof a)) { perror("bind"); return 1; }
    socklen_t al = sizeof a;
    getsockname(s, (struct sockaddr *)&a, &al);
    port = ntohs(a.sin_port);
    listen(s, 32);
    char url[128];
    snprintf(url, sizeof url, "http://127.0.0.1:%d/", port);
    printf("墨匣 MPK 桌面版已就绪：%s\n", url);
    fflush(stdout);
    if (!no_browser && !getenv("MPK_NO_BROWSER")) open_browser(url);
    for (;;) {
        int c = accept(s, NULL, NULL);
        if (c < 0) continue;
        handle(c);
        close(c);
    }
    return 0;
}

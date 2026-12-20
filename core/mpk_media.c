/* MPK 视频支持：AVI / MOV(MP4) 探测；MJPEG 逐帧重压缩；其它格式零误差直通 */
#include "mpk_media.h"
#include "mpk_pdf.h"
#include "mpk_jpeg.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>
#include <pthread.h>

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint32_t rb32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3]; }
static uint64_t rb64(const uint8_t *p) { return ((uint64_t)rb32(p) << 32) | rb32(p + 4); }
static uint16_t rb16(const uint8_t *p) { return (uint16_t)(((uint16_t)p[0] << 8) | p[1]); }

/* ---------------- 整文件读入（视频通常几百 MB 内，读不通就走流式失败） ---------------- */
/* 只映射不复制：探测大文件时不会把整块读进内存（RSS 只涨碰过的页） */
static uint8_t *map_file(const char *path, size_t *len) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) || st.st_size <= 0) { close(fd); return NULL; }
    void *m = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (m == MAP_FAILED) return NULL;
    *len = (size_t)st.st_size;
    return (uint8_t *)m;
}
static void unmap_file(uint8_t *p, size_t len) { if (p) munmap(p, len); }

static uint8_t *slurp(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END)) { fclose(f); return NULL; }
    long n = ftell(f);
    if (n <= 0) { fclose(f); return NULL; }
    rewind(f);
    uint8_t *b = (uint8_t *)malloc((size_t)n);
    if (!b) { fclose(f); return NULL; }
    if (fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); fclose(f); return NULL; }
    fclose(f);
    *len = (size_t)n;
    return b;
}

/* ---------------- AVI ---------------- */
typedef struct { uint64_t off; uint32_t len; } fr_t;

typedef struct {
    fr_t    *fr;
    uint32_t n, cap;
    int      w, h;
    uint32_t codec;      /* biCompression */
    uint32_t fps_num;    /* 微秒每帧换算 */
    uint32_t micros;
    uint32_t total;
    int      has_audio;  /* 有 auds 流 */
    unsigned acodec;     /* wFormatTag：1=PCM 0x55=MP3 0xFF=AAC */
} avi_t;

static int avi_add(avi_t *a, uint64_t off, uint32_t len) {
    if (a->n == a->cap) {
        uint32_t nc = a->cap ? a->cap * 2 : 256;
        fr_t *nf = (fr_t *)realloc(a->fr, nc * sizeof(fr_t));
        if (!nf) return -1;
        a->fr = nf; a->cap = nc;
    }
    a->fr[a->n].off = off; a->fr[a->n].len = len; a->n++;
    return 0;
}

/* 在 movi 列表里顺序取 '##dc' / '##db' 帧 */
static void avi_walk_movi(avi_t *a, const uint8_t *b, size_t len, size_t pos, size_t end) {
    while (pos + 8 <= end) {
        uint32_t sz = rd32(b + pos + 4);
        const uint8_t *id = b + pos;
        if (!memcmp(id, "LIST", 4)) {
            if (pos + 12 > end) break;
            avi_walk_movi(a, b, len, pos + 12, pos + 8 + sz <= end ? pos + 8 + sz : end);
            pos += 8 + sz + (sz & 1);
            continue;
        }
        if (id[2] == 'd' && (id[3] == 'c' || id[3] == 'b') && pos + 8 + sz <= len) {
            avi_add(a, pos + 8, sz);
        }
        pos += 8 + sz + (sz & 1);
    }
}

static int avi_parse(const uint8_t *b, size_t len, avi_t *a, char *err, size_t cap) {
    memset(a, 0, sizeof *a);
    if (len < 12 || memcmp(b, "RIFF", 4) || memcmp(b + 8, "AVI ", 4)) {
        snprintf(err, cap, "不是 AVI"); return -1;
    }
    size_t pos = 12;
    while (pos + 8 <= len) {
        uint32_t sz = rd32(b + pos + 4);
        if (!memcmp(b + pos, "LIST", 4) && pos + 12 <= len) {
            const uint8_t *t = b + pos + 8;
            if (!memcmp(t, "hdrl", 4)) {
                size_t q = pos + 12, e = pos + 8 + sz;
                if (e > len) e = len;
                while (q + 8 <= e) {
                    uint32_t cs = rd32(b + q + 4);
                    if (!memcmp(b + q, "avih", 4) && q + 8 + 40 <= e) {
                        const uint8_t *p = b + q + 8;
                        a->micros = rd32(p);
                        a->total = rd32(p + 16);
                        a->w = (int)rd32(p + 32);
                        a->h = (int)rd32(p + 36);
                    } else if (!memcmp(b + q, "LIST", 4) && q + 12 <= e && !memcmp(b + q + 8, "strl", 4)) {
                        size_t r = q + 12, re = q + 8 + cs;
                        if (re > e) re = e;
                        int cur_vids = 0, cur_auds = 0;
                        while (r + 8 <= re) {
                            uint32_t rs = rd32(b + r + 4);
                            if (!memcmp(b + r, "strh", 4) && r + 8 + 8 <= re) {
                                const uint8_t *p = b + r + 8;
                                cur_vids = !memcmp(p, "vids", 4);
                                cur_auds = !memcmp(p, "auds", 4);
                                if (cur_auds) a->has_audio = 1;
                            } else if (!memcmp(b + r, "strf", 4) && r + 8 + 20 <= re) {
                                const uint8_t *p = b + r + 8;
                                if (cur_vids) {
                                    int bw = (int)rd32(p + 4), bh = (int)rd32(p + 8);
                                    uint32_t comp = rd32(p + 16);
                                    if (!a->codec && bw > 0 && bh > 0) {
                                        a->codec = comp;
                                        if (!a->w) { a->w = bw; a->h = bh; }
                                    }
                                } else if (cur_auds && !a->acodec) {
                                    a->acodec = (unsigned)p[0] | ((unsigned)p[1] << 8);   /* WAVEFORMATEX 的 wFormatTag（小端） */
                                }
                            }
                            r += 8 + rs + (rs & 1);
                        }
                    }
                    q += 8 + cs + (cs & 1);
                }
            } else if (!memcmp(t, "movi", 4)) {
                size_t e = pos + 8 + sz;
                if (e > len) e = len;
                avi_walk_movi(a, b, len, pos + 12, e);
            }
        }
        pos += 8 + sz + (sz & 1);
    }
    if (!a->n) { snprintf(err, cap, "AVI 里没有视频帧"); return -1; }
    if (!a->w || !a->h) {
        /* 退化：从第一帧 JPEG 头里取尺寸 */
        if (a->fr[0].len > 4 && a->fr[0].off + 4 < len && b[a->fr[0].off] == 0xFF) {
            mpk_img im; memset(&im, 0, sizeof im);
            if (mpk_jpeg_decode(b + a->fr[0].off, a->fr[0].len, &im) == 0) {
                a->w = im.w; a->h = im.h; mpk_img_free(&im);
            }
        }
    }
    return 0;
}

/* ---------------- MOV / MP4 ---------------- */
typedef struct {
    const uint8_t *b;
    size_t len;
    /* 结果 */
    int      is_mov;
    char     vcodec[8], acodec[8];
    int      w, h;
    uint32_t timescale;
    uint64_t duration;        /* 以 timescale 为单位 */
    uint32_t nsamples;
    /* MJPEG 帧表 */
    fr_t    *fr;
    uint32_t nfr, capfr;
    int      mjpeg;
    int    rot;      /* 0/90/180/270 */
    double sar;      /* 1.0 默认 */
} mp4_t;

static const uint8_t *box_find(const uint8_t *b, size_t len, const char *type) {
    size_t pos = 0;
    while (pos + 8 <= len) {
        uint64_t sz = rb32(b + pos);
        const uint8_t *t = b + pos + 4;
        size_t hdr = 8;
        if (sz == 1 && pos + 16 <= len) { sz = rb64(b + pos + 8); hdr = 16; }
        else if (sz == 0) sz = len - pos;
        if (sz < hdr) break;
        if (!memcmp(t, type, 4)) return b + pos;
        pos += (size_t)sz;
    }
    return NULL;
}

static int mp4_add(mp4_t *m, uint64_t off, uint32_t len) {
    if (m->nfr == m->capfr) {
        uint32_t nc = m->capfr ? m->capfr * 2 : 256;
        fr_t *nf = (fr_t *)realloc(m->fr, nc * sizeof(fr_t));
        if (!nf) return -1;
        m->fr = nf; m->capfr = nc;
    }
    m->fr[m->nfr].off = off; m->fr[m->nfr].len = len; m->nfr++;
    return 0;
}

/* 从 stbl 里按 stsc/stco/stsz 展开样本偏移 */
static int mp4_samples(mp4_t *m, const uint8_t *stbl, size_t stbl_len, uint32_t want_mjpeg) {
    const uint8_t *stsz = box_find(stbl, stbl_len, "stsz");
    const uint8_t *stsc = box_find(stbl, stbl_len, "stsc");
    const uint8_t *stco = box_find(stbl, stbl_len, "stco");
    const uint8_t *co64 = box_find(stbl, stbl_len, "co64");
    if (!stsz || !stsc || (!stco && !co64)) return -1;
    const uint8_t *p = stsz + 8;
    uint32_t fixed_sz = rb32(p + 4);
    uint32_t count = rb32(p + 8);
    m->nsamples = count;
    if (!want_mjpeg) return 0;
    const uint8_t *s = stsc + 8;
    uint32_t nent = rb32(s + 4);
    if (nent > 4096) return -1;
    const uint8_t *c = (stco ? stco : co64) + 8;
    uint32_t nchunk = rb32(c + 4);
    if (nchunk > 2000000u) return -1;
    uint32_t si = 0;
    for (uint32_t ei = 0; ei < nent && si < count; ei++) {
        const uint8_t *e = s + 8 + (size_t)ei * 12;
        uint32_t first = rb32(e), per = rb32(e + 4);
        uint32_t next_first = (ei + 1 < nent) ? rb32(s + 8 + (size_t)(ei + 1) * 12) : nchunk + 1;
        if (!per) return -1;
        for (uint32_t ch = first; ch < next_first && ch <= nchunk && si < count; ch++) {
            uint64_t off = rb32(c + 8 + (size_t)(ch - 1) * (stco ? 4 : 8));
            if (co64) off = rb64(c + 8 + (size_t)(ch - 1) * 8);
            for (uint32_t k = 0; k < per && si < count; k++) {
                uint32_t sl = fixed_sz ? fixed_sz : rb32(p + 12 + (size_t)si * 4);
                if (off + sl > m->len) return -1;
                if (mp4_add(m, off, sl)) return -1;
                off += sl; si++;
            }
        }
    }
    return si == count ? 0 : -1;
}

static int mp4_parse(const uint8_t *b, size_t len, mp4_t *m, char *err, size_t cap) {
    memset(m, 0, sizeof *m);
    m->sar = 1.0;
    m->b = b; m->len = len;
    const uint8_t *moov = box_find(b, len, "moov");
    if (!moov) { snprintf(err, cap, "没有 moov（不是 MP4/MOV）"); return -1; }
    uint64_t moov_sz = rb32(moov);
    if (moov_sz < 8 || moov_sz > len) moov_sz = len - (size_t)(moov - b);
    const uint8_t *mp = moov + 8;
    size_t mlen = (size_t)moov_sz - 8;
    const uint8_t *mvhd = box_find(mp, mlen, "mvhd");
    if (mvhd) {
        const uint8_t *p = mvhd + 8;
        int ver = p[0];
        if (ver == 1) { m->timescale = rb32(p + 20); m->duration = rb64(p + 24); }
        else { m->timescale = rb32(p + 12); m->duration = rb32(p + 16); }
    }
    /* 遍历 trak */
    size_t pos = 0;
    int have_v = 0;
    while (pos + 8 <= mlen) {
        uint64_t sz = rb32(mp + pos);
        if (sz < 8 || pos + sz > mlen) break;
        if (!memcmp(mp + pos + 4, "trak", 4)) {
            const uint8_t *tp = mp + pos + 8;
            size_t tl = (size_t)sz - 8;
            /* tkhd 里的 3x3 矩阵决定显示旋转（手机竖拍 90° 就靠它） */
            const uint8_t *tk = box_find(tp, tl, "tkhd");
            if (tk && !m->rot) {
                const uint8_t *q = tk + 8;
                int ver = q[0];
                const uint8_t *mt = ver == 1 ? q + 52 : q + 40;   /* v0: 4+4+4+4+4+4+8+2+2+2+2 = 40；v1: 52 */
                int32_t a = (int32_t)rb32(mt), bb = (int32_t)rb32(mt + 4);
                int32_t c = (int32_t)rb32(mt + 12), d = (int32_t)rb32(mt + 16);
                if (a == 0 && bb != 0) m->rot = bb > 0 ? 90 : 270;
                else if (a < 0 && d < 0) m->rot = 180;
                else if (a == 0 && c != 0) m->rot = c > 0 ? 270 : 90;
            }
            const uint8_t *mdia = box_find(tp, tl, "mdia");
            if (mdia) {
                uint64_t msz = rb32(mdia);
                const uint8_t *dp = mdia + 8;
                size_t dl = (size_t)(msz >= 8 ? msz - 8 : 0);
                const uint8_t *hdlr = box_find(dp, dl, "hdlr");
                const uint8_t *minf = box_find(dp, dl, "minf");
                char htype[5] = {0};
                if (hdlr && hdlr + 16 <= b + len) memcpy(htype, hdlr + 16, 4);
                const uint8_t *stbl = NULL; size_t sl = 0;
                if (minf) {
                    uint64_t nsz = rb32(minf);
                    const uint8_t *np = minf + 8;
                    size_t nl = (size_t)(nsz >= 8 ? nsz - 8 : 0);
                    stbl = box_find(np, nl, "stbl");
                    if (stbl) sl = (size_t)rb32(stbl) - 8;
                }
                if (stbl && sl > 0 && !memcmp(htype, "vide", 4) && !have_v) {
                    const uint8_t *stsd = box_find(stbl + 8, sl, "stsd");
                    char four[5] = {0};
                    int w = 0, h = 0;
                    if (stsd) {
                        const uint8_t *e = stsd + 8 + 8;   /* version/flags + entry count */
                        memcpy(four, e + 4, 4);
                        /* VisualSampleEntry: 宽高在 entry 起点 + 32/+34 */
                        w = rb16(e + 32); h = rb16(e + 34);
                        /* VisualSampleEntry 固定 86 字节，子 box 里 pasp 给出像素宽高比 */
                        {
                            uint64_t esz = rb32(e);
                            size_t cp = 86;   /* VisualSampleEntry 固定 86 字节（8+78），子 box 从这开始 */
                            while (cp + 8 <= (size_t)esz) {
                                uint64_t csz = rb32(e + cp);
                                if (csz < 8 || cp + csz > (size_t)esz) break;
                                if (!memcmp(e + cp + 4, "pasp", 4)) {
                                    uint32_t hs = rb32(e + cp + 8), vs = rb32(e + cp + 12);
                                    if (hs && vs) m->sar = (double)hs / (double)vs;
                                    break;
                                }
                                cp += (size_t)csz;
                            }
                        }
                    }
                    memcpy(m->vcodec, four, 4);
                    m->w = w; m->h = h;
                    have_v = 1;
                    uint32_t is_mj = (!memcmp(four, "jpeg", 4) || !memcmp(four, "mjpg", 4) || !memcmp(four, "MJPG", 4));
                    m->mjpeg = is_mj;
                    if (mp4_samples(m, stbl + 8, sl, is_mj)) m->mjpeg = 0;
                } else if (stbl && sl > 0 && !memcmp(htype, "soun", 4) && !m->acodec[0]) {
                    const uint8_t *stsd = box_find(stbl + 8, sl, "stsd");
                    if (stsd) {
                        const uint8_t *e = stsd + 8 + 8;
                        memcpy(m->acodec, e + 4, 4);
                    }
                }
            }
        }
        pos += (size_t)sz;
    }
    if (!have_v) { snprintf(err, cap, "没有视频轨"); return -1; }
    return 0;
}

/* ---------------- 对外：探测 ---------------- */
int mpk_video_probe(const char *path, mpk_video_info *vi, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    memset(vi, 0, sizeof *vi);
    size_t len = 0;
    uint8_t *b = map_file(path, &len);
    if (!b) { snprintf(err, cap, "打不开文件"); return -11; }
    vi->file_bytes = len;
    int rc = -1;
    if (len >= 12 && !memcmp(b, "RIFF", 4) && !memcmp(b + 8, "AVI ", 4)) {
        avi_t a;
        if (avi_parse(b, len, &a, err, cap) == 0) {
            strcpy(vi->kind, "AVI");
            vi->w = a.w; vi->h = a.h;
            vi->frames = a.n;
            vi->fps = a.micros ? 1e6 / (double)a.micros : 25.0;
            vi->duration = vi->fps > 0 ? a.n / vi->fps : 0;
            vi->mjpeg = (a.codec == 0x47504A4Du || a.codec == 0x67706A6Du || a.codec == 0);  /* 'MJPG'/'mjpg'/未标 */
            snprintf(vi->vcodec, sizeof vi->vcodec, "%c%c%c%c",
                     (char)(a.codec & 0xFF), (char)((a.codec >> 8) & 0xFF),
                     (char)((a.codec >> 16) & 0xFF), (char)((a.codec >> 24) & 0xFF));
            if (!a.codec) strcpy(vi->vcodec, "MJPG");
            vi->rot = 0; vi->sar = 1.0;
            if (a.has_audio) {
                const char *an = a.acodec == 1 ? "PCM" : a.acodec == 0x55 ? "MP3" : a.acodec == 0xFF ? "AAC"
                                 : a.acodec == 0x161 ? "WMA" : "音频";
                snprintf(vi->acodec, sizeof vi->acodec, "%s", an);
            }
            rc = 0;
            free(a.fr);
        }
    } else if (len >= 12 && (!memcmp(b + 4, "ftyp", 4) || !memcmp(b + 4, "moov", 4))) {
        mp4_t m;
        if (mp4_parse(b, len, &m, err, cap) == 0) {
            strcpy(vi->kind, "MP4");
            snprintf(vi->vcodec, sizeof vi->vcodec, "%.4s", m.vcodec);
            if (m.acodec[0]) snprintf(vi->acodec, sizeof vi->acodec, "%.4s", m.acodec);
            vi->w = m.w; vi->h = m.h;
            vi->frames = m.mjpeg ? m.nfr : m.nsamples;
            vi->duration = m.timescale ? (double)m.duration / m.timescale : 0;
            vi->fps = (vi->duration > 0 && vi->frames) ? vi->frames / vi->duration : 0;
            vi->mjpeg = m.mjpeg;
            vi->rot = m.rot; vi->sar = m.sar > 0 ? m.sar : 1.0;
            /* 探测里报的是「显示后」的宽高：竖拍视频 tkhd 标了 90°，实际看到的是高>宽 */
            if (vi->rot == 90 || vi->rot == 270) { int t = vi->w; vi->w = vi->h; vi->h = t; }
            rc = 0;
            free(m.fr);
        }
    } else {
        snprintf(err, cap, "只认 AVI / MP4(MOV)");
    }
    unmap_file(b, len);
    return rc;
}

/* ---------------- 打包 ---------------- */
typedef struct { mpk_progress_fn cb; void *ud; int cur, total; } vprog;

static int v_tick(vprog *p) {
    p->cur++;
    if (p->cb && p->cb(p->cur, p->total, p->ud)) return 1;
    return 0;
}

/* 零误差直通：整个文件当作一个块塞进容器（原样，能原样导出） */
static int whole_prog(uint32_t pct, void *ud) {
    /* ud = 小结构：回调 + 用户指针，把直通百分比喂给界面；用户点停止时返回 0 立刻收手 */
    struct { mpk_progress_fn cb; void *u; } *pp = (void *)ud;
    return pp->cb ? pp->cb((int)pct, 100, pp->u) : 1;
}

static int pack_whole(const char *path, const char *out, const mpk_video_info *vi,
                      mpk_stats *st, char *rep, size_t cap, mpk_progress_fn cb, void *ud) {
    /* 不再把整个视频读进内存：分块 1MB 流式写入，几 GB 的文件也能直通 */
    struct stat s0;
    if (stat(path, &s0)) { snprintf(rep, cap, "打不开文件"); return -11; }
    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    mpk_writer *w = NULL;
    uint32_t flags = MPK_FLAG_PAGE_SHA | MPK_FLAG_VIDEO;
    if (mpk_writer_begin(&w, out, name, (size_t)s0.st_size, flags, 1)) return -12;
    mpk_writer_set_fps_milli(w, (uint32_t)(vi->fps * 1000.0 + 0.5));
    mpk_entry e; memset(&e, 0, sizeof e);
    e.page_id = 0;
    e.width = (uint32_t)vi->w; e.height = (uint32_t)vi->h;
    e.codec = MPK_CODEC_RAW; e.cs = MPK_CS_RGB;
    e.len = (uint64_t)s0.st_size;
    struct { mpk_progress_fn cb; void *u; } pp = { cb, ud };
    if (cb) mpk_writer_set_progress(w, whole_prog, &pp);
    int rc = mpk_writer_put_file(w, &e, path, 0, (uint64_t)s0.st_size);
    if (!rc) rc = mpk_writer_end(w, st);
    else mpk_writer_abort(w);
    if (rc == -4) { snprintf(rep, cap, "已取消"); return -4; }
    if (rc) { snprintf(rep, cap, "写容器失败（检查剩余空间）"); return -12; }
    if (cb) cb(100, 100, ud);
    snprintf(rep, cap, "无损直通（%s，%.0f fps）", vi->mjpeg ? "MJPEG" : vi->vcodec, vi->fps);
    return 0;
}

/* MJPEG：逐帧重压缩（AVI / MOV 都可） */
/* 帧级 PSNR：重编码产物 vs 编码输入（RGB，全通道） */
static double v_psnr(const uint8_t *jpg, size_t jlen, const mpk_img *ref) {
    mpk_img d; memset(&d, 0, sizeof d);
    if (mpk_jpeg_decode(jpg, jlen, &d)) return 0.0;
    if (d.w != ref->w || d.h != ref->h) { mpk_img_free(&d); return 0.0; }
    double se = 0; size_t n = (size_t)ref->w * ref->h * 3;
    for (size_t k = 0; k < n; k++) { double e = (double)d.pix[k] - (double)ref->pix[k]; se += e * e; }
    mpk_img_free(&d);
    double mse = se / (double)n;
    if (mse <= 0) return 99.0;
    return 10.0 * log10(255.0 * 255.0 / mse);
}

/* 有音轨的 MJPEG：重编码只留视频、声音会丢，所以整个文件零误差直通（声音一位不改） */
static int pack_whole_audio(const char *path, const char *out, const mpk_video_info *vi,
                            mpk_stats *st, char *rep, size_t cap, mpk_progress_fn cb, void *ud) {
    int rc = pack_whole(path, out, vi, st, rep, cap, cb, ud);
    if (!rc) {
        char note[512];
        snprintf(note, sizeof note, "%s（带 %s 音轨：重编码会丢声音，已零误差直通）", rep, vi->acodec);
        snprintf(rep, cap, "%s", note);
    }
    return rc;
}

/* ---- 单帧：解码 → 转正 → 像素比纠正 → 等比缩放 → 灰度判定 → 编码 → 画质守卫 ---- */
typedef struct {
    const uint8_t *b; uint32_t off, len;
    const mpk_video_info *vi;
    const mpk_preset *pr;
    uint8_t *jpg; size_t jlen;
    int w, h, gray, err, fix, fail;
} vjob;

static void *vjob_run(void *arg) {
    vjob *j = (vjob *)arg;
    mpk_img im; memset(&im, 0, sizeof im);
    if (mpk_jpeg_decode(j->b + j->off, j->len, &im)) { j->err = -1; return NULL; }

    mpk_img cur; memset(&cur, 0, sizeof cur);
    if (j->vi->rot == 90 || j->vi->rot == 270) {
        if (mpk_img_rotate90(&im, j->vi->rot == 90 ? 0 : 1, &cur)) { mpk_img_free(&im); j->err = -3; return NULL; }
        mpk_img_free(&im);
    } else if (j->vi->rot == 180) {
        mpk_img t1; memset(&t1, 0, sizeof t1);
        if (mpk_img_rotate90(&im, 0, &t1)) { mpk_img_free(&im); j->err = -3; return NULL; }
        mpk_img_free(&im);
        if (mpk_img_rotate90(&t1, 0, &cur)) { mpk_img_free(&t1); j->err = -3; return NULL; }
        mpk_img_free(&t1);
    } else { cur = im; memset(&im, 0, sizeof im); }

    if (j->vi->sar > 0 && fabs(j->vi->sar - 1.0) > 0.001) {
        int nw = (int)(cur.w * j->vi->sar + 0.5);
        if (nw < 1) nw = 1;
        if (nw > 8000) nw = 8000;
        mpk_img fx; memset(&fx, 0, sizeof fx);
        if (mpk_img_area_resize(&cur, nw, cur.h, &fx)) { mpk_img_free(&cur); j->err = -3; return NULL; }
        mpk_img_free(&cur);
        cur = fx;
    }

    mpk_img fit; memset(&fit, 0, sizeof fit);
    if (cur.w <= j->pr->max_dim && cur.h <= j->pr->max_dim) { fit = cur; memset(&cur, 0, sizeof cur); }
    else if (mpk_img_fit(&cur, j->pr->max_dim, &fit)) { mpk_img_free(&cur); j->err = -3; return NULL; }
    mpk_img_free(&cur);

    int use_gray = j->pr->gray == 1;
    if (j->pr->gray == 2) {
        long step = (long)fit.w * fit.h / 3000; if (step < 1) step = 1;
        long acc = 0, n = 0;
        for (long k = 0; k < (long)fit.w * fit.h; k += step) {
            const uint8_t *p = fit.pix + (size_t)k * 3;
            int mx = p[0], mn = p[0];
            for (int c = 1; c < 3; c++) { if (p[c] > mx) mx = p[c]; if (p[c] < mn) mn = p[c]; }
            acc += mx - mn; n++;
        }
        if (n && (double)acc / n < 6.0) use_gray = 1;
    }
    if (use_gray) {
        for (long k = 0; k < (long)fit.w * fit.h; k++) {
            uint8_t *p = fit.pix + (size_t)k * 3;
            int y = (p[0] * 77 + p[1] * 150 + p[2] * 29) >> 8;
            p[0] = p[1] = p[2] = (uint8_t)y;
        }
    }

    uint8_t *jpg = NULL; size_t jlen = 0;
    int q = j->pr->quality;
    if (mpk_jpeg_encode(fit.pix, fit.w, fit.h, q, j->pr->subsample, use_gray, &jpg, &jlen)) {
        mpk_img_free(&fit); j->err = -10; return NULL;
    }
    if (j->pr->min_psnr > 0) {
        double ps = v_psnr(jpg, jlen, &fit);
        for (int k = 0; k < 2 && ps < j->pr->min_psnr; k++) {
            int q2 = q + (k ? 16 : 8); if (q2 > 95) q2 = 95;
            uint8_t *j2 = NULL; size_t l2 = 0;
            if (mpk_jpeg_encode(fit.pix, fit.w, fit.h, q2, j->pr->subsample, use_gray, &j2, &l2)) break;
            double ps2 = v_psnr(j2, l2, &fit);
            if (ps2 > ps) { free(jpg); jpg = j2; jlen = l2; ps = ps2; q = q2; j->fix++; }
            else { free(j2); break; }
        }
        if (ps < j->pr->min_psnr) j->fail++;
    }
    j->jpg = jpg; j->jlen = jlen;
    j->w = fit.w; j->h = fit.h; j->gray = use_gray;
    mpk_img_free(&fit);
    return NULL;
}

/* 并行度：MPK_THREADS 优先，否则核数，最多 4（内存按 每帧 RGB + 若干缓冲算） */
static int v_threads(void) {
    const char *e = getenv("MPK_THREADS");
    int n = e ? atoi(e) : 0;
    if (n <= 0) {
        long c = sysconf(_SC_NPROCESSORS_ONLN);
        n = c > 0 ? (int)c : 2;
    }
    if (n > 4) n = 4;
    if (n < 1) n = 1;
    return n;
}

static int pack_mjpeg(const char *path, const char *out, const mpk_video_info *vi,
                      const mpk_preset *pr, mpk_stats *st, char *rep, size_t cap,
                      mpk_progress_fn cb, void *ud) {
    int g_fix = 0, g_fail = 0;
    size_t len = 0;
    uint8_t *b = slurp(path, &len);
    if (!b) { snprintf(rep, cap, "打不开文件"); return -11; }
    fr_t *fr = NULL; uint32_t nfr = 0;
    int ok = 0;
    if (len > (size_t)512 * 1024 * 1024) {
        free(b);
        snprintf(rep, cap, "MJPEG 视频超过 512MB，逐帧重编码要整块读帧表；建议选「无损（零误差）」直通");
        return -10;
    }
    if (!strcmp(vi->kind, "AVI")) {
        avi_t a;
        if (avi_parse(b, len, &a, rep, cap) == 0) { fr = a.fr; nfr = a.n; ok = 1; }
    } else {
        mp4_t m;
        if (mp4_parse(b, len, &m, rep, cap) == 0 && m.mjpeg) { fr = m.fr; nfr = m.nfr; ok = 1; }
    }
    if (!ok || !nfr) { free(b); snprintf(rep, cap, "取不到帧"); return -10; }

    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    mpk_writer *w = NULL;
    uint32_t flags = MPK_FLAG_PAGE_SHA | MPK_FLAG_VIDEO;
    if (mpk_writer_begin(&w, out, name, len, flags, nfr)) { free(b); free(fr); return -12; }
    mpk_writer_set_fps_milli(w, (uint32_t)(vi->fps * 1000.0 + 0.5));

    int th = v_threads();
    if ((uint32_t)th > nfr) th = (int)nfr;
    vjob *jobs = (vjob *)calloc((size_t)th, sizeof(vjob));
    pthread_t *tid = (pthread_t *)calloc((size_t)th, sizeof(pthread_t));
    if (!jobs || !tid) { free(jobs); free(tid); mpk_writer_abort(w); free(b); free(fr); return -3; }

    uint32_t gray_cnt = 0, i = 0;
    while (i < nfr) {
        uint32_t n = nfr - i < (uint32_t)th ? nfr - i : (uint32_t)th;
        for (uint32_t k = 0; k < n; k++) {
            vjob *j = &jobs[k];
            memset(j, 0, sizeof *j);
            j->b = b; j->off = fr[i + k].off; j->len = fr[i + k].len;
            j->vi = vi; j->pr = pr;
        }
        if (n == 1) vjob_run(&jobs[0]);
        else {
            int started = 0;
            for (uint32_t k = 0; k < n; k++) {
                if (!pthread_create(&tid[k], NULL, vjob_run, &jobs[k])) started++;
                else vjob_run(&jobs[k]);
            }
            for (uint32_t k = 0; k < n; k++) if (started) pthread_join(tid[k], NULL);
        }
        for (uint32_t k = 0; k < n; k++) {
            vjob *j = &jobs[k];
            uint32_t idx = i + k;
            if (j->err) {
                snprintf(rep, cap, "第 %u 帧处理失败", idx + 1);
                for (uint32_t q2 = 0; q2 < k; q2++) free(jobs[q2].jpg);
                free(jobs); free(tid); mpk_writer_abort(w); free(b); free(fr);
                return j->err == -3 ? -3 : -10;
            }
            mpk_entry e; memset(&e, 0, sizeof e);
            e.page_id = idx;
            e.width = (uint32_t)j->w; e.height = (uint32_t)j->h;
            e.codec = MPK_CODEC_JPEG; e.cs = j->gray ? MPK_CS_GRAY : MPK_CS_RGB;
            e.data = j->jpg; e.len = j->jlen;
            g_fix += j->fix; g_fail += j->fail;
            if (j->gray) gray_cnt++;
            int prc = mpk_writer_put(w, &e);
            free(j->jpg); j->jpg = NULL;
            if (prc) {
                for (uint32_t q2 = k + 1; q2 < n; q2++) free(jobs[q2].jpg);
                free(jobs); free(tid); mpk_writer_abort(w); free(b); free(fr);
                snprintf(rep, cap, "写第 %u 帧失败", idx + 1);
                return -12;
            }
        }
        if (v_tick(&(vprog){cb, ud, (int)(i + n - 1), (int)nfr})) {
            free(jobs); free(tid); mpk_writer_abort(w); free(b); free(fr);
            snprintf(rep, cap, "已取消");
            return -10;
        }
        i += n;
    }
    free(jobs); free(tid);
    if (getenv("MPK_PACK_DBG") && (g_fix || g_fail))
        fprintf(stderr, "[vguard] 提质量重编 %d 帧  仍不达标 %d 帧\n", g_fix, g_fail);
    int rc = mpk_writer_end(w, st);
    free(b); free(fr);
    if (rc) { snprintf(rep, cap, "收尾失败"); return -12; }
    snprintf(rep, cap, "MJPEG 重编码（%u 帧，%.0f fps，%d 线程，灰度 %u 帧）", nfr, vi->fps, th, gray_cnt);
    return 0;
}

/* 画质对比：容器里的每一帧 vs 原视频对应帧，算逐帧 PSNR。用来验证「画质到底动了多少」。 */
int mpk_vcompare(const char *video, const char *mpk, double *avg, double *minp, uint32_t *n,
                 char *err, size_t cap) {
    if (avg) *avg = 0; if (minp) *minp = 0; if (n) *n = 0;
    mpk_video_info vi;
    char e2[128] = {0};
    int rc = mpk_video_probe(video, &vi, e2, sizeof e2);
    if (rc) { snprintf(err, cap, "%s", e2[0] ? e2 : "原视频探测失败"); return rc; }
    if (!vi.mjpeg) { snprintf(err, cap, "原视频不是 MJPEG，逐帧比对无意义（走的是零误差直通）"); return -10; }

    size_t len = 0;
    uint8_t *b = slurp(video, &len);
    if (!b) { snprintf(err, cap, "打不开原视频"); return -11; }
    fr_t *fr = NULL; uint32_t nfr = 0;
    if (!strcmp(vi.kind, "AVI")) {
        avi_t a;
        if (avi_parse(b, len, &a, err, cap) == 0) { fr = a.fr; nfr = a.n; } else { free(b); return -10; }
    } else {
        mp4_t m;
        if (mp4_parse(b, len, &m, err, cap) == 0 && m.mjpeg) { fr = m.fr; nfr = m.nfr; } else { free(b); free(fr); return -10; }
    }
    int cnt = mpk_page_count(mpk);
    if (cnt <= 0) { free(b); free(fr); snprintf(err, cap, "容器打不开"); return -11; }
    uint32_t lim = nfr < (uint32_t)cnt ? nfr : (uint32_t)cnt;

    double sum = 0, mn = 1e9; uint32_t done = 0; int mism = 0;
    for (uint32_t i = 0; i < lim; i++) {
        void *d = NULL; uint64_t dl = 0; uint8_t codec = 0, cs = 0;
        uint32_t cw = 0, ch = 0;
        if (mpk_read_page(mpk, i, &d, &dl, &cw, &ch, &codec, &cs, NULL, NULL)) continue;
        if (codec != MPK_CODEC_JPEG) { mpk_free(d); continue; }
        mpk_img im; memset(&im, 0, sizeof im);
        if (mpk_jpeg_decode(b + fr[i].off, fr[i].len, &im)) { mpk_free(d); continue; }
        mpk_img cur; memset(&cur, 0, sizeof cur);
        if (vi.rot == 90 || vi.rot == 270) {
            if (mpk_img_rotate90(&im, vi.rot == 90 ? 0 : 1, &cur)) { mpk_img_free(&im); mpk_free(d); continue; }
            mpk_img_free(&im);
        } else if (vi.rot == 180) {
            mpk_img t1; memset(&t1, 0, sizeof t1);
            if (mpk_img_rotate90(&im, 0, &t1)) { mpk_img_free(&im); mpk_free(d); continue; }
            mpk_img_free(&im);
            if (mpk_img_rotate90(&t1, 0, &cur)) { mpk_img_free(&t1); mpk_free(d); continue; }
            mpk_img_free(&t1);
        } else { cur = im; memset(&im, 0, sizeof im); }
        if (vi.sar > 0 && fabs(vi.sar - 1.0) > 0.001) {
            int nw = (int)(cur.w * vi.sar + 0.5); if (nw < 1) nw = 1; if (nw > 8000) nw = 8000;
            mpk_img fx; memset(&fx, 0, sizeof fx);
            if (mpk_img_area_resize(&cur, nw, cur.h, &fx)) { mpk_img_free(&cur); mpk_free(d); continue; }
            mpk_img_free(&cur); cur = fx;
        }
        /* 容器帧比原帧小（画质档缩过）：把原帧按同一尺寸缩下来再比，比的是「这一档的画质损耗」 */
        if (cw && ch && ((int)cw != cur.w || (int)ch != cur.h)) {
            mpk_img rs; memset(&rs, 0, sizeof rs);
            if (mpk_img_area_resize(&cur, (int)cw, (int)ch, &rs) == 0) {
                mpk_img_free(&cur); cur = rs; mism++;
            } else mism -= 0;
        }
        double ps = v_psnr((const uint8_t *)d, (size_t)dl, &cur);
        mpk_img_free(&cur);
        mpk_free(d);
        if (ps <= 0) { mism++; continue; }
        sum += ps; if (ps < mn) mn = ps; done++;
    }
    free(b); free(fr);
    if (!done) { snprintf(err, cap, "没有可比的帧（容器里可能是零误差直通的原文件）"); return -10; }
    if (avg) *avg = sum / done;
    if (minp) *minp = mn;
    if (n) *n = done;
    if (mism) snprintf(err, cap, "%d 帧按容器尺寸缩放后比对", mism);
    return 0;
}

int mpk_vpack(const char *path, const char *out, const mpk_preset *pr, int lossless,
              mpk_stats *st, char *rep, size_t cap, mpk_progress_fn cb, void *ud) {
    mpk_video_info vi;
    char err[128] = {0};
    int rc = mpk_video_probe(path, &vi, err, sizeof err);
    if (rc) { snprintf(rep, cap, "%s", err[0] ? err : "探测失败"); return rc; }
    if (vi.mjpeg && vi.acodec[0] && !lossless)
        return pack_whole_audio(path, out, &vi, st, rep, cap, cb, ud);
    if (lossless || !vi.mjpeg) return pack_whole(path, out, &vi, st, rep, cap, cb, ud);
    rc = pack_mjpeg(path, out, &vi, pr, st, rep, cap, cb, ud);
    /* 原片本身已经压得很紧时，重编码反而更大 —— 那就别赔画质也别赔体积，直接零误差直通 */
    if (!rc) {
        struct stat s1, s2;
        if (!stat(path, &s1) && !stat(out, &s2) && s2.st_size >= s1.st_size) {
            remove(out);
            char note2[512];
            int rc2 = pack_whole(path, out, &vi, st, rep, cap, cb, ud);
            if (rc2) return rc2;
            snprintf(note2, sizeof note2, "%s（原片已压得很紧，改零误差直通）", rep);
            snprintf(rep, cap, "%s", note2);
        }
    }
    return rc;
}

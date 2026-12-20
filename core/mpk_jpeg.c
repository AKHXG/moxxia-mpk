/* MPK JPEG：baseline 解码 / box 缩放 / baseline 编码。全部自实现，不依赖 libjpeg。 */
#include "mpk_jpeg.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdio.h>
#include <pthread.h>

static const int zz[64] = {
    0, 1, 8,16, 9, 2, 3,10,17,24,32,25,18,11, 4, 5,
   12,19,26,33,40,48,41,34,27,20,13, 6, 7,14,21,28,
   35,42,49,56,57,50,43,36,29,22,15,23,30,37,44,51,
   58,59,52,45,38,31,39,46,53,60,61,54,47,55,62,63
};

/* 正交 DCT 基：T[u][x] = c(u)/2 * cos((2x+1)uπ/16) */
static float T[8][8];
static float Tt[8][8];   /* Tt[x][u] = T[u][x]：IDCT 点积时两段内存都连续，编译器能向量化 */
static int T_ready = 0;
static void ensure_init(void);
static void init_T(void) {
    if (T_ready) return;
    for (int u = 0; u < 8; u++)
        for (int x = 0; x < 8; x++) {
            float v = (float)((u == 0 ? 0.3535533905932738 : 0.5) * cos((2 * x + 1) * u * 3.14159265358979323846 / 16.0));
            T[u][x] = v;
            Tt[x][u] = v;
        }
    T_ready = 1;
}

/* ======================= 解码 ======================= */
typedef struct {
    const uint8_t *p, *end;
    uint32_t acc;
    int nbits;
    int err;
    int pad;      /* 流末尾补零字节计数 */
} bitrd;

static void fill16(bitrd *b) {
    while (b->nbits <= 16) {
        if (b->p >= b->end || (b->p[0] == 0xFF && !(b->p + 1 < b->end && b->p[1] == 0x00))) {
            /* 落到标记（EOI/RSTn）或文件尾：先补零，允许收尾阶段用完剩余比特 */
            b->acc = (b->acc << 8);
            b->nbits += 8;
            if (++b->pad > 8) { b->err = 1; return; }
            continue;
        }
        uint8_t c = *b->p++;
        if (c == 0xFF) { b->p++; c = 0xFF; }
        b->acc = (b->acc << 8) | c;
        b->nbits += 8;
    }
}

static int br_get(bitrd *b, int n) {
    if (n == 0) return 0;
    if (b->nbits < n) fill16(b);
    if (b->nbits < n) { b->err = 1; return 0; }
    b->nbits -= n;
    return (int)((b->acc >> b->nbits) & ((1u << n) - 1));
}

typedef struct { uint8_t bits[17]; uint8_t vals[256]; } hspec;
typedef struct {
    hspec    h;
    uint16_t fast[1024];
    int      mincode[17], maxcode[17], valptr[17];
    int      present;
} htab;

static void htab_build(htab *h) {
    memset(h->fast, 0, sizeof(h->fast));
    int code = 0, k = 0;
    for (int l = 1; l <= 16; l++) {
        h->valptr[l] = k;
        h->mincode[l] = code;
        h->maxcode[l] = h->h.bits[l] ? code + h->h.bits[l] - 1 : -1;
        for (int i = 0; i < h->h.bits[l]; i++) {
            int sym = h->h.vals[k + i];
            if (l <= 10) {
                int shift = 10 - l, base = code << shift;
                for (int j = 0; j < (1 << shift); j++) h->fast[base + j] = (uint16_t)((l << 8) | sym);
            }
            code++;
        }
        k += h->h.bits[l];
        code <<= 1;
    }
    h->present = 1;
}

static int hdec(bitrd *b, htab *h) {
    if (b->nbits < 16) fill16(b);
    if (b->nbits >= 10) {
        uint16_t v = h->fast[(b->acc >> (b->nbits - 10)) & 1023];
        if (v) { b->nbits -= (int)(v >> 8); return v & 0xFF; }
    }
    int code = 0;
    for (int l = 1; l <= 16; l++) {
        code = (code << 1) | br_get(b, 1);
        if (b->err) return -1;
        if (h->maxcode[l] >= 0 && code <= h->maxcode[l])
            return h->h.vals[h->valptr[l] + code - h->mincode[l]];
    }
    return -1;
}

static int extend(int v, int s) {
    return (s && v < (1 << (s - 1))) ? v - (1 << s) + 1 : v;
}

typedef struct { int id, hs, vs, tq, dc, ac, cw, ch, pw, ph; uint8_t *plane; } jcomp;

typedef struct {
    int W, H, nc;
    jcomp c[4];
    int hmax, vmax, mcux, mcuy;
    uint16_t q[4][64];         /* 自然序 */
    htab dc[4], ac[4];
    int restart, adobe;
    uint8_t *rgb;
} jdec;

static void idct8x8(const float *in, uint8_t *out, int stride, int clampw, int clamph) {
    /* 两趟都在连续内存上做点积（第一趟顺手转置）：原来是列跨步访问，编译器没法向量化 */
    float tmp[64];   /* tmp[x*8 + y] = 第一趟后 (y,x) 的值 */
    for (int y = 0; y < 8; y++) {
        const float *row = in + y * 8;
        int az = 1;
        for (int i = 1; i < 8; i++) if (row[i] != 0.0f) { az = 0; break; }
        if (az) {
            float v = row[0] * 0.35355339f;
            for (int x = 0; x < 8; x++) tmp[x * 8 + y] = v;
            continue;
        }
        for (int x = 0; x < 8; x++) {
            const float *t = Tt[x];
            tmp[x * 8 + y] = row[0] * t[0] + row[1] * t[1] + row[2] * t[2] + row[3] * t[3] +
                             row[4] * t[4] + row[5] * t[5] + row[6] * t[6] + row[7] * t[7];
        }
    }
    for (int x = 0; x < 8; x++) {
        const float *col = tmp + x * 8;
        int az = 1;
        for (int u = 1; u < 8; u++) if (col[u] != 0.0f) { az = 0; break; }
        if (az) {
            int v = (int)(col[0] * 0.35355339f + 128.5f);
            if (v < 0) v = 0;
            if (v > 255) v = 255;
            if (x < clampw) for (int y = 0; y < clamph; y++) out[y * stride + x] = (uint8_t)v;
            continue;
        }
        for (int y = 0; y < 8; y++) {
            const float *t = Tt[y];
            float acc = col[0] * t[0] + col[1] * t[1] + col[2] * t[2] + col[3] * t[3] +
                        col[4] * t[4] + col[5] * t[5] + col[6] * t[6] + col[7] * t[7];
            int v = (int)(acc + 128.5f);
            if (v < 0) v = 0;
            if (v > 255) v = 255;
            if (y < clamph && x < clampw) out[y * stride + x] = (uint8_t)v;
        }
    }
}

typedef struct { int pred[4]; } dcstate;

static int blk_decode(bitrd *b, jdec *j, jcomp *c, int ci, dcstate *ds, float *blk) {
    memset(blk, 0, 64 * sizeof(float));
    int t = hdec(b, &j->dc[c->dc]);
    if (t < 0) return -1;
    int diff = extend(br_get(b, t), t);
    if (b->err) return -1;
    ds->pred[ci] += diff;
    float q0 = (float)j->q[c->tq][0];
    blk[0] = (float)ds->pred[ci] * q0;
    int k = 1;
    while (k < 64) {
        int rs = hdec(b, &j->ac[c->ac]);
        if (rs < 0) return -1;
        int s = rs & 15, r = rs >> 4;
        if (s == 0) {
            if (r == 15) { k += 16; continue; }
            break;
        }
        k += r;
        if (k > 63) break;
        int v = extend(br_get(b, s), s);
        if (b->err) return -1;
        blk[zz[k]] = (float)v * (float)j->q[c->tq][zz[k]];
        k++;
    }
    return 0;
}

static int read_marker(const uint8_t **pp, const uint8_t *end, int *out) {
    const uint8_t *p = *pp;
    while (p + 1 < end) {
        if (p[0] == 0xFF && p[1] != 0x00 && p[1] != 0xFF) { *out = p[1]; *pp = p + 2; return 0; }
        p++;
    }
    return -1;
}

static void restart_sync(bitrd *b) {
    b->nbits = 0; b->acc = 0; b->err = 0; b->pad = 0;
    while (b->p + 1 < b->end) {
        if (b->p[0] == 0xFF && b->p[1] >= 0xD0 && b->p[1] <= 0xD7) { b->p += 2; return; }
        b->p++;
    }
}

static void sample_bilinear(const uint8_t *plane, int pw, int ph, int stride,
                            const int *ix0, const int *ix1, const float *wx, int *iy0, int *iy1,
                            const float *wy, int W, int y, uint8_t *dstrow) {
    const uint8_t *r0 = plane + iy0[y] * stride;
    const uint8_t *r1 = plane + iy1[y] * stride;
    float wy0 = wy[y], wy1 = 1.0f - wy0;
    (void)ph; (void)pw;
    for (int x = 0; x < W; x++) {
        float a = r0[ix0[x]], bq = r0[ix1[x]], c = r1[ix0[x]], d = r1[ix1[x]];
        float top = a + (bq - a) * wx[x];
        float bot = c + (d - c) * wx[x];
        dstrow[x] = (uint8_t)(top * wy1 + bot * wy0 + 0.5f);
    }
}

/* 1/2 降采样：输出 4x4，等价于"完整 8x8 IDCT 后做 2x2 盒平均"。
   推导：8 点 DCT 在 x 上相邻两点的均值 = cos((2x+1)u*pi/8) * cos(u*pi/16)，
   于是 u 与 8-u 两支折到同一个 4 点基函数上，符号相反。
   这样只需要 16 个低频组合、约 200 次乘加（完整 IDCT 是 1024 次），
   而且和"全尺寸解码再缩小"在数值上完全一致，不会产生重影。 */
static float W8[8];      /* 0.5 * c(u) * cos(u*pi/16) */
static float RB[4][4];   /* cos((2x+1)*k*pi/8) */
static int R4_ready = 0;
static void init_R4(void) {
    if (R4_ready) return;
    const double PI = 3.14159265358979323846;
    for (int u = 0; u < 8; u++) {
        double cu = (u == 0) ? 0.7071067811865476 : 1.0;
        W8[u] = (float)(0.5 * cu * cos(u * PI / 16.0));
    }
    for (int k = 0; k < 4; k++)
        for (int x = 0; x < 4; x++)
            RB[k][x] = (float)cos((2 * x + 1) * k * PI / 8.0);
    R4_ready = 1;
}

static void idct4x4(const float *in, uint8_t *out, int stride, int cw, int ch) {
    float G[4][4], a[4][4];
    for (int k = 0; k < 4; k++) {
        int u0 = k, u1 = k ? 8 - k : -1;
        for (int l = 0; l < 4; l++) {
            int v0 = l, v1 = l ? 8 - l : -1;
            const float *r0 = in + (size_t)v0 * 8;   /* 行频 v0 */
            float s = r0[u0] * W8[u0] * W8[v0];
            if (v1 >= 0) s -= (in + (size_t)v1 * 8)[u0] * W8[u0] * W8[v1];
            if (u1 >= 0) s -= r0[u1] * W8[u1] * W8[v0];
            if (u1 >= 0 && v1 >= 0) s += (in + (size_t)v1 * 8)[u1] * W8[u1] * W8[v1];
            G[k][l] = s;
        }
    }
    for (int k = 0; k < 4; k++)
        for (int y = 0; y < 4; y++) {
            float s = 0.0f;
            for (int l = 0; l < 4; l++) s += G[k][l] * RB[l][y];
            a[k][y] = s;
        }
    for (int y = 0; y < 4 && y < ch; y++) {
        for (int x = 0; x < 4 && x < cw; x++) {
            float s = 0.0f;
            for (int k = 0; k < 4; k++) s += RB[k][x] * a[k][y];
            int v = (int)(s + 128.5f);
            if (v < 0) v = 0;
            if (v > 255) v = 255;
            out[y * stride + x] = (uint8_t)v;
        }
    }
}

/* max_dim>0 时：如果能在 DCT 域直接降到 1/2，就跳过全尺寸解码，并直接输出到目标尺寸 */
static void conv_row(const uint8_t *rb, uint8_t *o, int ow, int nc, int adobe) {
    const uint8_t *p0 = rb, *p1 = rb + ow, *p2 = rb + (size_t)2 * ow;
    if (nc == 1) {
        for (int x = 0; x < ow; x++) o[x * 3] = o[x * 3 + 1] = o[x * 3 + 2] = p0[x];
    } else if (nc == 3) {
        if (adobe == 0) {
            for (int x = 0; x < ow; x++) { o[x * 3] = p0[x]; o[x * 3 + 1] = p1[x]; o[x * 3 + 2] = p2[x]; }
        } else {
            for (int x = 0; x < ow; x++) {
                int Y = p0[x], cb = p1[x] - 128, cr = p2[x] - 128;
                int rr = Y + (int)(1.402f * cr);
                int gg = Y - (int)(0.344136f * cb) - (int)(0.714136f * cr);
                int bb = Y + (int)(1.772f * cb);
                o[x * 3]     = (uint8_t)(rr < 0 ? 0 : rr > 255 ? 255 : rr);
                o[x * 3 + 1] = (uint8_t)(gg < 0 ? 0 : gg > 255 ? 255 : gg);
                o[x * 3 + 2] = (uint8_t)(bb < 0 ? 0 : bb > 255 ? 255 : bb);
            }
        }
    } else {
        const uint8_t *p3 = rb + (size_t)3 * ow;
        for (int x = 0; x < ow; x++) {
            int c0 = p0[x], c1 = p1[x], c2 = p2[x], k = p3[x];
            int C, M, Yl;
            if (adobe == 2) {
                int Y0 = c0, cb = c1 - 128, cr = c2 - 128;
                C = 255 - (Y0 + (int)(1.402f * cr));
                M = 255 - (Y0 - (int)(0.344136f * cb) - (int)(0.714136f * cr));
                Yl = 255 - (Y0 + (int)(1.772f * cb));
                k = 255 - k;
                C = 255 - C; M = 255 - M; Yl = 255 - Yl;
            } else { C = c0; M = c1; Yl = c2; }
            int rr = (255 - C) * (255 - k) / 255;
            int gg = (255 - M) * (255 - k) / 255;
            int bb = (255 - Yl) * (255 - k) / 255;
            o[x * 3]     = (uint8_t)(rr < 0 ? 0 : rr > 255 ? 255 : rr);
            o[x * 3 + 1] = (uint8_t)(gg < 0 ? 0 : gg > 255 ? 255 : gg);
            o[x * 3 + 2] = (uint8_t)(bb < 0 ? 0 : bb > 255 ? 255 : bb);
        }
    }
}

static int decode_impl(const void *data, size_t len, int max_dim, mpk_img *out) {
    ensure_init();
    if (!data || len < 4) return -1;
    const uint8_t *p = (const uint8_t *)data, *end = p + len;
    if (p[0] != 0xFF || p[1] != 0xD8) return -1;

    jdec j;
    memset(&j, 0, sizeof(j));
    j.adobe = -1;
    int soff0 = 0, have_scan = 0, half = 0;
    int rc = -1;

    p += 2;
    while (p + 1 < end) {
        if (p[0] != 0xFF) { p++; continue; }
        int m = p[1]; p += 2;
        if (m == 0xD8 || m == 0x01 || (m >= 0xD0 && m <= 0xD7)) continue;
        if (m == 0xD9) break;
        if (p + 1 >= end) break;
        int seglen = (p[0] << 8) | p[1];
        if (seglen < 2) break;
        const uint8_t *seg = p + 2;
        int segn = seglen - 2;
        if (seg + segn > end) segn = (int)(end - seg);

        if (m == 0xE0 || m == 0xEE) {
            if (m == 0xEE && segn >= 12 && memcmp(seg, "Adobe", 5) == 0) j.adobe = seg[11];
        } else if (m == 0xDB) {
            int q = 0;
            while (q < segn) {
                int pq = seg[q] >> 4, tq = seg[q] & 15; q++;
                if (tq > 3) break;
                for (int i = 0; i < 64; i++) {
                    int v = pq ? ((seg[q] << 8) | seg[q + 1]) : seg[q];
                    q += pq ? 2 : 1;
                    j.q[tq][zz[i]] = (uint16_t)v;
                }
            }
        } else if (m == 0xC0 || m == 0xC1) {
            if (segn < 6) break;
            j.H = (seg[1] << 8) | seg[2];
            j.W = (seg[3] << 8) | seg[4];
            j.nc = seg[5];
            if (j.nc < 1 || j.nc > 4 || segn < 6 + j.nc * 3) break;
            /* 长边至少是目标的两倍，才值得在 DCT 域直接降一半 */
            /* 只有目标尺寸不到原图一半（约 0.4 倍以下）时才走 DCT 域半解码：
               差得越远，预平均带来的额外模糊越可忽略 */
            /* DCT 域半解码（预平均）默认关闭：同样的体积下画质要低 5~7dB（实测），
               只在显式设置 MPK_HALF_R 时才启用，供超低档位做极限提速实验 */
            {
                const char *he = getenv("MPK_HALF_R");
                if (he && max_dim > 0) {
                    double hr = atof(he);
                    if (hr >= 2.0 && hr < 8.0 &&
                        ((double)j.W >= hr * (double)max_dim || (double)j.H >= hr * (double)max_dim)) half = 1;
                }
            }
            soff0 = 1;
            for (int i = 0; i < j.nc; i++) {
                j.c[i].id = seg[6 + i * 3];
                j.c[i].hs = seg[7 + i * 3] >> 4;
                j.c[i].vs = seg[7 + i * 3] & 15;
                j.c[i].tq = seg[8 + i * 3];
                if (j.c[i].hs < 1) j.c[i].hs = 1;
                if (j.c[i].vs < 1) j.c[i].vs = 1;
                if (j.c[i].hs > (unsigned)j.hmax) j.hmax = j.c[i].hs;
                if (j.c[i].vs > (unsigned)j.vmax) j.vmax = j.c[i].vs;
            }
        } else if (m == 0xC2 || m == 0xC6 || m == 0xCA || m == 0xCE) {
            return -2;
        } else if (m == 0xC4) {
            int q = 0;
            while (q + 17 <= segn) {
                int tc = seg[q] >> 4, th = seg[q] & 15; q++;
                if (th > 3) break;
                htab *h = tc ? &j.ac[th] : &j.dc[th];
                int total = 0;
                for (int i = 1; i <= 16; i++) { h->h.bits[i] = seg[q + i - 1]; total += seg[q + i - 1]; }
                q += 16;
                if (total > 256 || q + total > segn) break;
                memcpy(h->h.vals, seg + q, (size_t)total);
                q += total;
                htab_build(h);
            }
        } else if (m == 0xDD) {
            if (segn >= 2) j.restart = (seg[0] << 8) | seg[1];
        } else if (m == 0xDA) {
            if (!soff0 || j.nc == 0) break;
            if (j.W <= 0 || j.H <= 0) break;
            int ns = seg[0];
            if (ns != j.nc) break;
            for (int i = 0; i < ns; i++) {
                int cid = seg[1 + i * 2], t = seg[2 + i * 2];
                for (int k = 0; k < j.nc; k++) if (j.c[k].id == cid) {
                    j.c[k].dc = t >> 4; j.c[k].ac = t & 15;
                }
            }
            int bs = half ? 4 : 8;
            j.mcux = (j.W + 8 * j.hmax - 1) / (8 * j.hmax);
            j.mcuy = (j.H + 8 * j.vmax - 1) / (8 * j.vmax);
            for (int i = 0; i < j.nc; i++) {
                j.c[i].cw = (j.W * j.c[i].hs + j.hmax - 1) / j.hmax;
                j.c[i].ch = (j.H * j.c[i].vs + j.vmax - 1) / j.vmax;
                j.c[i].pw = j.mcux * j.c[i].hs * bs;
                j.c[i].ph = j.mcuy * j.c[i].vs * bs;
                j.c[i].plane = (uint8_t *)calloc((size_t)j.c[i].pw * j.c[i].ph, 1);
                if (!j.c[i].plane) goto done;
            }
            bitrd b;
            memset(&b, 0, sizeof(b));
            b.p = p + seglen;
            b.end = end;
            dcstate ds; memset(&ds, 0, sizeof(ds));
            float blk[64];
            int mcu = 0, eoi = 0;
            for (int my = 0; my < j.mcuy && !eoi; my++) {
                for (int mx = 0; mx < j.mcux && !eoi; mx++) {
                    if (j.restart && mcu && mcu % j.restart == 0) {
                        restart_sync(&b);
                        memset(&ds, 0, sizeof(ds));
                    }
                    for (int ci = 0; ci < j.nc && !eoi; ci++) {
                        jcomp *c = &j.c[ci];
                        for (int vy = 0; vy < c->vs && !eoi; vy++) {
                            for (int hx = 0; hx < c->hs; hx++) {
                                if (blk_decode(&b, &j, c, ci, &ds, blk)) { eoi = 1; break; }
                                int ox = (mx * c->hs + hx) * bs, oy = (my * c->vs + vy) * bs;
                                uint8_t tmp[64];
                                if (half) idct4x4(blk, tmp, bs, 4, 4);
                                else idct8x8(blk, tmp, bs, 8, 8);
                                int cw = bs, chh = bs;
                                if (ox + bs > c->pw) cw = c->pw - ox;
                                if (oy + bs > c->ph) chh = c->ph - oy;
                                for (int yy = 0; yy < chh && yy < bs; yy++)
                                    memcpy(c->plane + (size_t)(oy + yy) * c->pw + ox, tmp + yy * bs, (size_t)(cw > 0 ? cw : 0));
                            }
                        }
                    }
                    mcu++;
                }
            }
            have_scan = 1;
            p = b.p;
            while (p + 1 < end && !(p[0] == 0xFF && p[1] == 0xD9)) p++;
            if (p + 1 < end) p += 2;
            break;
        }
        /* p 指向段长字段，下一段标记 = p + seglen = p + segn + 2。
           少了这个 +2 时，段尾正好是 0xFF 的段（低画质时量化值 255 很常见）会解析错位。 */
        p += segn + 2;
    }

    if (!have_scan) goto done;

    /* 按目标尺寸直接重采样 + 颜色转换：不再生成全尺寸 RGB 再缩一遍。
       缩小走面积平均（线稿/网点不混叠），放大/同尺寸走双线性。 */
    {
        int sc = half ? 2 : 1;
        int ow = j.W, oh = j.H;
        if (max_dim > 0 && (ow > max_dim || oh > max_dim)) {
            double k = (double)max_dim / (double)(ow > oh ? ow : oh);
            ow = (int)(j.W * k + 0.5); if (ow < 1) ow = 1;
            oh = (int)(j.H * k + 0.5); if (oh < 1) oh = 1;
        }
        int nc = j.nc;
        j.rgb = (uint8_t *)malloc((size_t)ow * oh * 3);
        uint8_t *rowbuf = (uint8_t *)malloc((size_t)ow * nc);
        if (!j.rgb || !rowbuf) { free(rowbuf); goto done; }

        if (ow < j.W || oh < j.H) {
            /* —— 面积平均（box）降采样 —— */
            int *xb = (int *)malloc(sizeof(int) * (size_t)ow * nc);
            int *xn = (int *)malloc(sizeof(int) * (size_t)ow * nc);
            int *yb = (int *)malloc(sizeof(int) * (size_t)oh * nc);
            int *yn = (int *)malloc(sizeof(int) * (size_t)oh * nc);
            int maxw = 1;
            for (int ci = 0; ci < nc; ci++) {
                int w0 = (j.c[ci].cw + sc - 1) / sc;
                if (w0 > maxw) maxw = w0;
            }
            int *acc = (int *)malloc(sizeof(int) * (size_t)maxw);
            int ok = xb && xn && yb && yn && acc;
            if (ok) {
                for (int ci = 0; ci < nc; ci++) {
                    jcomp *c = &j.c[ci];
                    int cs_w = (c->cw + sc - 1) / sc, cs_h = (c->ch + sc - 1) / sc;
                    if (cs_w < 1) cs_w = 1;
                    if (cs_h < 1) cs_h = 1;
                    int prev = 0;
                    for (int x = 0; x < ow; x++) {
                        int e = (int)((double)(x + 1) * cs_w / ow + 0.5);
                        if (e <= prev) e = prev + 1;
                        if (e > cs_w) e = cs_w;
                        xb[(size_t)ci * ow + x] = prev; xn[(size_t)ci * ow + x] = e - prev; prev = e;
                    }
                    prev = 0;
                    for (int y = 0; y < oh; y++) {
                        int e = (int)((double)(y + 1) * cs_h / oh + 0.5);
                        if (e <= prev) e = prev + 1;
                        if (e > cs_h) e = cs_h;
                        yb[(size_t)ci * oh + y] = prev; yn[(size_t)ci * oh + y] = e - prev; prev = e;
                    }
                }
                for (int y = 0; y < oh; y++) {
                    for (int ci = 0; ci < nc; ci++) {
                        jcomp *c = &j.c[ci];
                        int cs_w = (c->cw + sc - 1) / sc;
                        if (cs_w < 1) cs_w = 1;
                        int y0 = yb[(size_t)ci * oh + y], ny = yn[(size_t)ci * oh + y];
                        if (ny < 1) ny = 1;
                        memset(acc, 0, sizeof(int) * (size_t)cs_w);
                        for (int yy = y0; yy < y0 + ny; yy++) {
                            const uint8_t *rp = c->plane + (size_t)yy * c->pw;
                            for (int xx = 0; xx < cs_w; xx++) acc[xx] += rp[xx];
                        }
                        uint8_t *dst = rowbuf + (size_t)ci * ow;
                        for (int x = 0; x < ow; x++) {
                            int s0 = xb[(size_t)ci * ow + x], n = xn[(size_t)ci * ow + x], sum = 0;
                            if (n < 1) n = 1;
                            for (int k = 0; k < n && s0 + k < cs_w; k++) sum += acc[s0 + k];
                            dst[x] = (uint8_t)(sum / (n * ny));
                        }
                    }
                    conv_row(rowbuf, j.rgb + (size_t)y * ow * 3, ow, nc, j.adobe);
                }
            }
            free(xb); free(xn); free(yb); free(yn); free(acc);
            if (!ok) { free(rowbuf); free(j.rgb); j.rgb = NULL; goto done; }
        } else {
            /* —— 双线性（同尺寸 / 放大）—— */
            int *ix0 = (int *)malloc(sizeof(int) * (size_t)ow * nc);
            int *ix1 = (int *)malloc(sizeof(int) * (size_t)ow * nc);
            float *wx = (float *)malloc(sizeof(float) * (size_t)ow * nc);
            int *iy0 = (int *)malloc(sizeof(int) * (size_t)oh * nc);
            int *iy1 = (int *)malloc(sizeof(int) * (size_t)oh * nc);
            float *wy = (float *)malloc(sizeof(float) * (size_t)oh * nc);
            int ok = ix0 && ix1 && wx && iy0 && iy1 && wy;
            if (ok) {
                for (int ci = 0; ci < nc; ci++) {
                    jcomp *c = &j.c[ci];
                    int cs_w = (c->cw + sc - 1) / sc;
                    int cs_h = (c->ch + sc - 1) / sc;
                    if (cs_w < 1) cs_w = 1;
                    if (cs_h < 1) cs_h = 1;
                    int *a0 = ix0 + (size_t)ci * ow, *a1 = ix1 + (size_t)ci * ow;
                    float *aw = wx + (size_t)ci * ow;
                    for (int x = 0; x < ow; x++) {
                        float sx = (x + 0.5f) * cs_w / ow - 0.5f;
                        if (sx < 0) sx = 0;
                        int x0 = (int)sx;
                        if (x0 > cs_w - 1) x0 = cs_w - 1;
                        int x1 = x0 + 1 < cs_w ? x0 + 1 : x0;
                        a0[x] = x0; a1[x] = x1; aw[x] = sx - x0;
                    }
                    int *b0 = iy0 + (size_t)ci * oh, *b1 = iy1 + (size_t)ci * oh;
                    float *bw = wy + (size_t)ci * oh;
                    for (int y = 0; y < oh; y++) {
                        float sy = (y + 0.5f) * cs_h / oh - 0.5f;
                        if (sy < 0) sy = 0;
                        int y0 = (int)sy;
                        if (y0 > cs_h - 1) y0 = cs_h - 1;
                        int y1 = y0 + 1 < cs_h ? y0 + 1 : y0;
                        b0[y] = y0; b1[y] = y1; bw[y] = sy - y0;
                    }
                }
                for (int y = 0; y < oh; y++) {
                    for (int ci = 0; ci < nc; ci++) {
                        jcomp *c = &j.c[ci];
                        int *a0 = ix0 + (size_t)ci * ow, *a1 = ix1 + (size_t)ci * ow;
                        float *aw = wx + (size_t)ci * ow;
                        const uint8_t *r0 = c->plane + (size_t)(iy0[(size_t)ci * oh + y]) * c->pw;
                        const uint8_t *r1 = c->plane + (size_t)(iy1[(size_t)ci * oh + y]) * c->pw;
                        float wy0 = wy[(size_t)ci * oh + y], wy1 = 1.0f - wy0;
                        uint8_t *dst = rowbuf + (size_t)ci * ow;
                        for (int x = 0; x < ow; x++) {
                            float t0 = r0[a0[x]] + (r0[a1[x]] - r0[a0[x]]) * aw[x];
                            float t1 = r1[a0[x]] + (r1[a1[x]] - r1[a0[x]]) * aw[x];
                            dst[x] = (uint8_t)(t0 * wy1 + t1 * wy0 + 0.5f);
                        }
                    }
                    conv_row(rowbuf, j.rgb + (size_t)y * ow * 3, ow, nc, j.adobe);
                }
            }
            free(ix0); free(ix1); free(wx); free(iy0); free(iy1); free(wy);
            if (!ok) { free(rowbuf); free(j.rgb); j.rgb = NULL; goto done; }
        }
        free(rowbuf);
        out->w = ow; out->h = oh; out->pix = j.rgb;
        j.rgb = NULL;
        rc = 0;
    }
done:
    for (int i = 0; i < 4; i++) free(j.c[i].plane);
    free(j.rgb);
    return rc;
}

int mpk_jpeg_decode(const void *data, size_t len, mpk_img *out) {
    return decode_impl(data, len, 0, out);
}

int mpk_jpeg_decode_max(const void *data, size_t len, int max_dim, mpk_img *out) {
    if (max_dim <= 0) return decode_impl(data, len, 0, out);
    int r = decode_impl(data, len, max_dim, out);
    if (r == 0 && (out->w > max_dim || out->h > max_dim)) {
        /* 目标尺寸下不来（极小图或异常比例），兜底再缩一次 */
        mpk_img f;
        memset(&f, 0, sizeof f);
        if (mpk_img_fit(out, max_dim, &f) == 0) { mpk_img_free(out); *out = f; }
    }
    return r;
}

/* ======================= 编码 ======================= */
static const uint8_t qlum[64] = {
    16,11,10,16,24,40,51,61, 12,12,14,19,26,58,60,55,
    14,13,16,24,40,57,69,56, 14,17,22,29,51,87,80,62,
    18,22,37,56,68,109,103,77, 24,35,55,64,81,104,113,92,
    49,64,78,87,103,121,120,101, 72,92,95,98,112,100,103,99
};
static const uint8_t qchr[64] = {
    17,18,24,47,99,99,99,99, 18,21,26,66,99,99,99,99,
    24,26,56,99,99,99,99,99, 47,66,99,99,99,99,99,99,
    99,99,99,99,99,99,99,99, 99,99,99,99,99,99,99,99,
    99,99,99,99,99,99,99,99, 99,99,99,99,99,99,99,99
};
static const uint8_t dcl_bits[17] = {0,0,1,5,1,1,1,1,1,1,0,0,0,0,0,0,0};
static const uint8_t dc_c_bits[17] = {0,0,3,1,1,1,1,1,1,1,1,1,0,0,0,0,0};
static const uint8_t dcl_vals[12] = {0,1,2,3,4,5,6,7,8,9,10,11};
static const uint8_t acl_bits[17] = {0,0,2,1,3,3,2,4,3,5,5,4,4,0,0,1,0x7d};
static const uint8_t ac_c_bits[17] = {0,0,2,1,2,4,4,3,4,7,5,4,4,0,1,2,0x77};
static const uint8_t acl_vals[162] = {
    0x01,0x02,0x03,0x00,0x04,0x11,0x05,0x12,0x21,0x31,0x41,0x06,0x13,0x51,0x61,0x07,
    0x22,0x71,0x14,0x32,0x81,0x91,0xa1,0x08,0x23,0x42,0xb1,0xc1,0x15,0x52,0xd1,0xf0,
    0x24,0x33,0x62,0x72,0x82,0x09,0x0a,0x16,0x17,0x18,0x19,0x1a,0x25,0x26,0x27,0x28,
    0x29,0x2a,0x34,0x35,0x36,0x37,0x38,0x39,0x3a,0x43,0x44,0x45,0x46,0x47,0x48,0x49,
    0x4a,0x53,0x54,0x55,0x56,0x57,0x58,0x59,0x5a,0x63,0x64,0x65,0x66,0x67,0x68,0x69,
    0x6a,0x73,0x74,0x75,0x76,0x77,0x78,0x79,0x7a,0x83,0x84,0x85,0x86,0x87,0x88,0x89,
    0x8a,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0xa2,0xa3,0xa4,0xa5,0xa6,0xa7,
    0xa8,0xa9,0xaa,0xb2,0xb3,0xb4,0xb5,0xb6,0xb7,0xb8,0xb9,0xba,0xc2,0xc3,0xc4,0xc5,
    0xc6,0xc7,0xc8,0xc9,0xca,0xd2,0xd3,0xd4,0xd5,0xd6,0xd7,0xd8,0xd9,0xda,0xe1,0xe2,
    0xe3,0xe4,0xe5,0xe6,0xe7,0xe8,0xe9,0xea,0xf1,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,
    0xf9,0xfa
};
static const uint8_t ac_c_vals[162] = {
    0x00,0x01,0x02,0x03,0x11,0x04,0x05,0x21,0x31,0x06,0x12,0x41,0x51,0x07,0x61,0x71,
    0x13,0x22,0x32,0x81,0x08,0x14,0x42,0x91,0xa1,0xb1,0xc1,0x09,0x23,0x33,0x52,0xf0,
    0x15,0x62,0x72,0xd1,0x0a,0x16,0x24,0x34,0xe1,0x25,0xf1,0x17,0x18,0x19,0x1a,0x26,
    0x27,0x28,0x29,0x2a,0x35,0x36,0x37,0x38,0x39,0x3a,0x43,0x44,0x45,0x46,0x47,0x48,
    0x49,0x4a,0x53,0x54,0x55,0x56,0x57,0x58,0x59,0x5a,0x63,0x64,0x65,0x66,0x67,0x68,
    0x69,0x6a,0x73,0x74,0x75,0x76,0x77,0x78,0x79,0x7a,0x82,0x83,0x84,0x85,0x86,0x87,
    0x88,0x89,0x8a,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0xa2,0xa3,0xa4,0xa5,
    0xa6,0xa7,0xa8,0xa9,0xaa,0xb2,0xb3,0xb4,0xb5,0xb6,0xb7,0xb8,0xb9,0xba,0xc2,0xc3,
    0xc4,0xc5,0xc6,0xc7,0xc8,0xc9,0xca,0xd2,0xd3,0xd4,0xd5,0xd6,0xd7,0xd8,0xd9,0xda,
    0xe2,0xe3,0xe4,0xe5,0xe6,0xe7,0xe8,0xe9,0xea,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,
    0xf9,0xfa
};

typedef struct { uint16_t code[256]; uint8_t len[256]; } etab;

static void build_etab(etab *t, const uint8_t *bits, const uint8_t *vals, int n) {
    memset(t, 0, sizeof(*t));
    int code = 0, k = 0;
    for (int l = 1; l <= 16; l++) {
        for (int i = 0; i < bits[l]; i++) {
            uint8_t sym = vals[k + i];
            t->code[sym] = (uint16_t)code;
            t->len[sym] = (uint8_t)l;
            code++;
        }
        k += bits[l];
        code <<= 1;
    }
    (void)n;
}

/* 全局只初始化一次：T 基、R4 表、熵编码表曾在多线程下重复初始化，属数据竞争（4.14 修） */
static etab dcl, dcc, acl, acc;
static pthread_once_t g_jpeg_once = PTHREAD_ONCE_INIT;
static void jpeg_global_init(void) {
    init_T();
    init_R4();
    build_etab(&dcl, dcl_bits, dcl_vals, 12);
    build_etab(&dcc, dc_c_bits, dcl_vals, 12);
    build_etab(&acl, acl_bits, acl_vals, 162);
    build_etab(&acc, ac_c_bits, ac_c_vals, 162);
}
static void ensure_init(void) { pthread_once(&g_jpeg_once, jpeg_global_init); }

typedef struct { uint8_t *buf; size_t len, cap; uint32_t acc; int nbits; int err; } wr;

static int w_reserve(wr *w, size_t need) {
    if (w->len + need <= w->cap) return 0;
    size_t nc = w->cap ? w->cap : 65536;
    while (nc < w->len + need) nc *= 2;
    uint8_t *n = (uint8_t *)realloc(w->buf, nc);
    if (!n) { w->err = 1; return -1; }
    w->buf = n; w->cap = nc;
    return 0;
}

/* 原始字节（段头/段体，不做 0xFF 填充） */
static void w_raw(wr *w, uint8_t b) {
    if (w_reserve(w, 1)) return;
    w->buf[w->len++] = b;
}

/* 熵编码位输出：0xFF 后自动填 0x00 */
static void w_flush(wr *w) {
    while (w->nbits >= 8) {
        uint8_t b = (uint8_t)((w->acc >> (w->nbits - 8)) & 0xFF);
        if (w_reserve(w, 2)) return;
        w->buf[w->len++] = b;
        if (b == 0xFF) w->buf[w->len++] = 0x00;
        w->nbits -= 8;
    }
}

static void w_bits(wr *w, uint32_t code, int n) {
    if (n <= 0) return;
    if (w->nbits + n > 32) w_flush(w);
    w->acc = (w->acc << n) | (code & ((n == 32) ? 0xFFFFFFFFu : ((1u << n) - 1)));
    w->nbits += n;
}

/* 标记：先把熵流补齐到字节边界（补 1），再写 FF xx */
static void w_marker(wr *w, int m) {
    int pad = (8 - (w->nbits & 7)) & 7;
    if (pad) { w->acc = (w->acc << pad) | ((1u << pad) - 1); w->nbits += pad; }
    w_flush(w);
    w->acc = 0; w->nbits = 0;
    w_raw(w, 0xFF);
    w_raw(w, (uint8_t)m);
}

static void w_seg_hdr(wr *w, int m, int len) {
    w_marker(w, m);
    w_raw(w, (uint8_t)(len >> 8));
    w_raw(w, (uint8_t)len);
}

static int qual_scale(const uint8_t *base, int quality, uint8_t *out) {
    if (quality < 1) quality = 1;
    if (quality > 100) quality = 100;
    int s = quality < 50 ? 5000 / quality : 200 - quality * 2;
    /* 频段权重：mpk 的图是漫画扫描/线稿，低频（大块底色）可以粗一点，
       高频（细网点、噪点）多压一点，中频（线）保住 —— 同一体积下更清晰。 */
    static int rank[64];
    static int rank_ready = 0;
    if (!rank_ready) { for (int k = 0; k < 64; k++) rank[zz[k]] = k; rank_ready = 1; }
    static double lo = -1, hi = -1;
    if (lo < 0) {
        const char *e = getenv("MPK_QT");
        lo = 1.0; hi = 1.28;
        if (e) sscanf(e, "%lf,%lf", &lo, &hi);
        if (lo <= 0) lo = 1.0;
        if (hi <= 0) hi = 1.0;
    }
    for (int i = 0; i < 64; i++) {
        double w = lo + (hi - lo) * (rank[i] / 63.0);
        int q = (int)((base[i] * s / 100.0) * w + 0.5);
        if (q < 1) q = 1;
        if (q > 255) q = 255;
        out[i] = (uint8_t)q;
    }
    return 0;
}

static void fdct8x8(const float *in, float *out) {
    float tmp[64];
    for (int y = 0; y < 8; y++) {
        const float *row = in + y * 8;
        for (int u = 0; u < 8; u++) {
            float s = 0.0f;
            for (int x = 0; x < 8; x++) s += row[x] * T[u][x];
            tmp[y * 8 + u] = s;
        }
    }
    for (int u = 0; u < 8; u++) {
        for (int v = 0; v < 8; v++) {
            float s = 0.0f;
            for (int y = 0; y < 8; y++) s += tmp[y * 8 + u] * T[v][y];
            out[v * 8 + u] = s;
        }
    }
}

/* 整块同色（漫画白底、纯色网点）直接出 DC：省掉一次 8x8 浮点 DCT，结果与 DCT 位精确一致 */
static int blk_flat_dct(const float *b, float *out) {
    const float v = b[0];
    for (int i = 1; i < 64; i++) if (b[i] != v) return 0;
    memset(out, 0, 64 * sizeof(float));
    out[0] = v * 8.0f;
    return 1;
}

static int bitlen(int v) {
    int n = 0;
    if (v < 0) v = -v;
    while (v) { n++; v >>= 1; }
    return n;
}

static void enc_block(wr *w, const float *blk, const uint8_t *q, int *pred,
                      const etab *dct, const etab *act) {
    float qf[64];
    int coef[64];
    for (int i = 0; i < 64; i++) {
        float v = blk[i] / (float)q[i];
        int r = (int)(v < 0 ? v - 0.5f : v + 0.5f);
        if (r > 1023) r = 1023;
        if (r < -1023) r = -1023;
        coef[i] = r;
    }
    int diff = coef[0] - *pred;
    *pred = coef[0];
    int t = bitlen(diff);
    w_bits(w, dct->code[t], dct->len[t]);
    if (t) w_bits(w, (uint32_t)(diff < 0 ? diff - 1 : diff), t);

    int run = 0;
    for (int k = 1; k < 64; k++) {
        int v = coef[zz[k]];
        if (v == 0) { run++; continue; }
        while (run > 15) { w_bits(w, act->code[0xF0], act->len[0xF0]); run -= 16; }
        int s = bitlen(v);
        int sym = (run << 4) | s;
        w_bits(w, act->code[sym], act->len[sym]);
        w_bits(w, (uint32_t)(v < 0 ? v - 1 : v), s);
        run = 0;
    }
    if (run > 0) w_bits(w, act->code[0x00], act->len[0x00]);
    (void)qf;
}

int mpk_jpeg_encode(const uint8_t *rgb, int w, int h, int quality, int subsample, int gray,
                    uint8_t **out, size_t *outlen) {
    ensure_init();
    if (!rgb || w <= 0 || h <= 0) return -1;
    uint8_t ql[64], qc[64];
    qual_scale(qlum, quality, ql);
    qual_scale(qchr, quality, qc);

    wr ws;
    memset(&ws, 0, sizeof(ws));
    w_marker(&ws, 0xD8);

    /* APP0 JFIF */
    w_seg_hdr(&ws, 0xE0, 16);
    w_raw(&ws, 'J'); w_raw(&ws, 'F'); w_raw(&ws, 'I'); w_raw(&ws, 'F'); w_raw(&ws, 0);
    w_raw(&ws, 1); w_raw(&ws, 1); w_raw(&ws, 0);
    w_raw(&ws, 0); w_raw(&ws, 1); w_raw(&ws, 0); w_raw(&ws, 1);
    w_raw(&ws, 0); w_raw(&ws, 0);

    /* DQT */
    w_seg_hdr(&ws, 0xDB, 2 + 65 * 2);
    w_raw(&ws, 0x00);
    for (int i = 0; i < 64; i++) w_raw(&ws, ql[zz[i]]);
    w_raw(&ws, 0x01);
    for (int i = 0; i < 64; i++) w_raw(&ws, qc[zz[i]]);

    /* SOF0 */
    w_seg_hdr(&ws, 0xC0, 8 + (gray ? 1 : 3) * 3);
    w_raw(&ws, 8);
    w_raw(&ws, (uint8_t)(h >> 8)); w_raw(&ws, (uint8_t)h);
    w_raw(&ws, (uint8_t)(w >> 8)); w_raw(&ws, (uint8_t)w);
    w_raw(&ws, gray ? 1 : 3);
    if (gray) {
        w_raw(&ws, 1); w_raw(&ws, 0x11); w_raw(&ws, 0);
    } else if (subsample) {
        w_raw(&ws, 1); w_raw(&ws, 0x22); w_raw(&ws, 0);
        w_raw(&ws, 2); w_raw(&ws, 0x11); w_raw(&ws, 1);
        w_raw(&ws, 3); w_raw(&ws, 0x11); w_raw(&ws, 1);
    } else {
        w_raw(&ws, 1); w_raw(&ws, 0x11); w_raw(&ws, 0);
        w_raw(&ws, 2); w_raw(&ws, 0x11); w_raw(&ws, 1);
        w_raw(&ws, 3); w_raw(&ws, 0x11); w_raw(&ws, 1);
    }

    /* DHT */
    int dhtlen = 2;
    dhtlen += 1 + 16 + 12;
    dhtlen += 1 + 16 + 162;
    if (!gray) { dhtlen += 1 + 16 + 12; dhtlen += 1 + 16 + 162; }
    w_seg_hdr(&ws, 0xC4, dhtlen);
    w_raw(&ws, 0x00);
    for (int i = 1; i <= 16; i++) w_raw(&ws, dcl_bits[i]);
    for (int i = 0; i < 12; i++) w_raw(&ws, dcl_vals[i]);
    w_raw(&ws, 0x10);
    for (int i = 1; i <= 16; i++) w_raw(&ws, acl_bits[i]);
    for (int i = 0; i < 162; i++) w_raw(&ws, acl_vals[i]);
    if (!gray) {
        w_raw(&ws, 0x01);
        for (int i = 1; i <= 16; i++) w_raw(&ws, dc_c_bits[i]);
        for (int i = 0; i < 12; i++) w_raw(&ws, dcl_vals[i]);
        w_raw(&ws, 0x11);
        for (int i = 1; i <= 16; i++) w_raw(&ws, ac_c_bits[i]);
        for (int i = 0; i < 162; i++) w_raw(&ws, ac_c_vals[i]);
    }

    /* SOS */
    w_seg_hdr(&ws, 0xDA, 6 + 2 * (gray ? 1 : 3));
    w_raw(&ws, gray ? 1 : 3);
    w_raw(&ws, 1); w_raw(&ws, 0x00);
    if (!gray) { w_raw(&ws, 2); w_raw(&ws, 0x11); w_raw(&ws, 3); w_raw(&ws, 0x11); }
    w_raw(&ws, 0); w_raw(&ws, 63); w_raw(&ws, 0);

    /* 熵编码 */
    int hs = (subsample && !gray) ? 2 : 1;
    int mcux = (w + 8 * hs - 1) / (8 * hs);
    int mcuy = (h + 8 * hs - 1) / (8 * hs);
    int predY = 0, predCb = 0, predCr = 0;
    float blkY[64], blkCb[64], blkCr[64];
    float fY[64], fCb[64], fCr[64];

    for (int my = 0; my < mcuy; my++) {
        for (int mx = 0; mx < mcux; mx++) {
            /* Y */
            for (int by = 0; by < hs; by++) {
                for (int bx = 0; bx < hs; bx++) {
                    for (int y = 0; y < 8; y++) {
                        int sy = my * 8 * hs + by * 8 + y;
                        if (sy >= h) sy = h - 1;
                        for (int x = 0; x < 8; x++) {
                            int sx = mx * 8 * hs + bx * 8 + x;
                            if (sx >= w) sx = w - 1;
                            const uint8_t *px = rgb + ((size_t)sy * w + sx) * 3;
                            float Y = 0.299f * px[0] + 0.587f * px[1] + 0.114f * px[2];
                            fY[y * 8 + x] = Y - 128.0f;
                        }
                    }
                    if (!blk_flat_dct(fY, blkY)) fdct8x8(fY, blkY);
                    enc_block(&ws, blkY, ql, &predY, &dcl, &acl);
                }
            }
            if (gray) continue;
            /* Cb/Cr */
            for (int y = 0; y < 8; y++) {
                for (int x = 0; x < 8; x++) {
                    int sxc = mx * 8 + x, syc = my * 8 + y;
                    float cb = 0, cr = 0;
                    if (hs == 2) {
                        int cnt = 0;
                        for (int dy = 0; dy < 2; dy++)
                            for (int dx = 0; dx < 2; dx++) {
                                int sx = sxc * 2 + dx, sy = syc * 2 + dy;
                                if (sx >= w) sx = w - 1;
                                if (sy >= h) sy = h - 1;
                                const uint8_t *px = rgb + ((size_t)sy * w + sx) * 3;
                                cb += -0.168736f * px[0] - 0.331264f * px[1] + 0.5f * px[2];
                                cr +=  0.5f * px[0] - 0.418688f * px[1] - 0.081312f * px[2];
                                cnt++;
                            }
                        cb /= cnt; cr /= cnt;
                    } else {
                        int sx = sxc, sy = syc;
                        if (sx >= w) sx = w - 1;
                        if (sy >= h) sy = h - 1;
                        const uint8_t *px = rgb + ((size_t)sy * w + sx) * 3;
                        cb = -0.168736f * px[0] - 0.331264f * px[1] + 0.5f * px[2];
                        cr =  0.5f * px[0] - 0.418688f * px[1] - 0.081312f * px[2];
                    }
                    fCb[y * 8 + x] = cb;
                    fCr[y * 8 + x] = cr;
                }
            }
            if (!blk_flat_dct(fCb, blkCb)) fdct8x8(fCb, blkCb);
            if (!blk_flat_dct(fCr, blkCr)) fdct8x8(fCr, blkCr);
            enc_block(&ws, blkCb, qc, &predCb, &dcc, &acc);
            enc_block(&ws, blkCr, qc, &predCr, &dcc, &acc);
        }
    }

    /* 收尾：补齐到字节边界 + EOI */
    w_marker(&ws, 0xD9);
    if (ws.err) { free(ws.buf); return -3; }

    *out = ws.buf;
    *outlen = ws.len;
    return 0;
}

/* ======================= 图像工具 ======================= */
void mpk_img_free(mpk_img *im) {
    if (!im) return;
    free(im->pix);
    im->pix = NULL;
    im->w = im->h = 0;
}

static double g_sharp_override = -1;   /* -1 = 用默认/环境变量 */

void mpk_set_sharp(double v) { g_sharp_override = v < 0 ? 0 : (v > 1.5 ? 1.5 : v); }

double mpk_sharp_default(void) {
    static double g = -1;
    if (g < 0) {
        const char *e = getenv("MPK_SHARP");
        g = e ? atof(e) : 0.35;
        if (g > 1.5) g = 1.5;
        if (g < 0) g = 0;
    }
    return g_sharp_override >= 0 ? g_sharp_override : g;
}

/* 3x3 反锐化（中心 - 四邻均值），amount 0.3~0.5；就地修改 */
void mpk_img_sharpen(mpk_img *im, double amount) {
    if (!im || !im->pix || im->w < 3 || im->h < 3 || amount <= 0.01) return;
    int nw = im->w, nh = im->h;
    uint8_t *tmp = (uint8_t *)malloc((size_t)nw * nh * 3);
    if (!tmp) return;
    memcpy(tmp, im->pix, (size_t)nw * nh * 3);
    /* 定点实现：v = ctr + a*(ctr - 四邻均值)，a 用 1/1000 定点，省掉 3M 次 double 乘 */
    int a = (int)(amount * 1000.0 + 0.5);
    for (int y = 0; y < nh; y++) {
        int ym = y > 0 ? y - 1 : 0, yp = y + 1 < nh ? y + 1 : nh - 1;
        const uint8_t *r0 = tmp + (size_t)y * nw * 3;
        const uint8_t *rm = tmp + (size_t)ym * nw * 3;
        const uint8_t *rp = tmp + (size_t)yp * nw * 3;
        uint8_t *o = im->pix + (size_t)y * nw * 3;
        for (int x = 0; x < nw; x++) {
            int xm = x > 0 ? x - 1 : 0, xp = x + 1 < nw ? x + 1 : nw - 1;
            for (int c = 0; c < 3; c++) {
                int ctr = r0[x * 3 + c];
                int nb4 = rm[x * 3 + c] + rp[x * 3 + c] + r0[xm * 3 + c] + r0[xp * 3 + c];
                int v = (ctr * 4000 + a * (ctr * 4 - nb4)) / 4000;
                o[x * 3 + c] = (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
            }
        }
    }
    free(tmp);
}

/* 面积平均缩放：显式给目标宽高（等比由调用方保证）。nw==w && nh==h 时直接复制 */
int mpk_img_area_resize(const mpk_img *src, int nw, int nh, mpk_img *dst) {
    if (!src || !src->pix || src->w <= 0 || src->h <= 0) return -1;
    int w = src->w, h = src->h;
    if (nw < 1) nw = 1;
    if (nh < 1) nh = 1;
    dst->w = nw; dst->h = nh;
    dst->pix = (uint8_t *)malloc((size_t)nw * nh * 3);
    if (!dst->pix) return -3;
    if (nw == w && nh == h) { memcpy(dst->pix, src->pix, (size_t)w * h * 3); return 0; }

    int *xb = (int *)malloc(sizeof(int) * (size_t)(nw + 1));
    int *yb = (int *)malloc(sizeof(int) * (size_t)(nh + 1));
    int *acc = (int *)calloc((size_t)nw * 3, sizeof(int));
    int *cnt = (int *)calloc((size_t)nw, sizeof(int));
    if (!xb || !yb || !acc || !cnt) { free(xb); free(yb); free(acc); free(cnt); free(dst->pix); dst->pix = NULL; return -3; }
    for (int x = 0; x <= nw; x++) { int v = (int)((double)x * w / nw + 0.5); if (v > w) v = w; xb[x] = v; }
    for (int y = 0; y <= nh; y++) { int v = (int)((double)y * h / nh + 0.5); if (v > h) v = h; yb[y] = v; }

    for (int y = 0; y < nh; y++) {
        int y0 = yb[y], y1 = yb[y + 1];
        if (y1 <= y0) y1 = y0 + 1;
        if (y0 >= h) y0 = h - 1;
        if (y1 > h) y1 = h;
        memset(acc, 0, (size_t)nw * 3 * sizeof(int));
        memset(cnt, 0, (size_t)nw * sizeof(int));
        for (int yy = y0; yy < y1; yy++) {
            const uint8_t *row = src->pix + (size_t)yy * w * 3;
            for (int x = 0; x < nw; x++) {
                int x0 = xb[x], x1 = xb[x + 1];
                if (x1 <= x0) x1 = x0 + 1;
                if (x1 > w) x1 = w;
                int r = 0, g = 0, b = 0;
                const uint8_t *p = row + (size_t)x0 * 3;
                for (int xx = x0; xx < x1; xx++, p += 3) { r += p[0]; g += p[1]; b += p[2]; }
                acc[x * 3] += r; acc[x * 3 + 1] += g; acc[x * 3 + 2] += b;
                cnt[x] += x1 - x0;
            }
        }
        uint8_t *o = dst->pix + (size_t)y * nw * 3;
        for (int x = 0; x < nw; x++) {
            int c = cnt[x] ? cnt[x] : 1;
            o[x * 3]     = (uint8_t)(acc[x * 3] / c);
            o[x * 3 + 1] = (uint8_t)(acc[x * 3 + 1] / c);
            o[x * 3 + 2] = (uint8_t)(acc[x * 3 + 2] / c);
        }
    }
    free(xb); free(yb); free(acc); free(cnt);
    return 0;
}

int mpk_img_fit(const mpk_img *src, int max_dim, mpk_img *dst) {
    if (!src || !src->pix || src->w <= 0 || src->h <= 0) return -1;
    int w = src->w, h = src->h;
    int mx = w > h ? w : h;
    if (max_dim <= 0 || mx <= max_dim) return mpk_img_area_resize(src, w, h, dst);
    double sc = (double)max_dim / mx;
    int nw = (int)(w * sc + 0.5), nh = (int)(h * sc + 0.5);
    return mpk_img_area_resize(src, nw, nh, dst);
}

/* 90 度旋转：ccw=1 逆时针，0 顺时针。宽高互换，像素跟着转，比例不变 */
int mpk_img_rotate90(const mpk_img *src, int ccw, mpk_img *dst) {
    if (!src || !src->pix || src->w <= 0 || src->h <= 0) return -1;
    int w = src->w, h = src->h;
    dst->w = h; dst->h = w;
    dst->pix = (uint8_t *)malloc((size_t)w * h * 3);
    if (!dst->pix) return -3;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            const uint8_t *p = src->pix + ((size_t)y * w + x) * 3;
            /* 顺时针：dst(h-1-y, x)；逆时针：dst(y, w-1-x) */
            int nx = ccw ? y : (h - 1 - y);
            int ny = ccw ? (w - 1 - x) : x;
            uint8_t *o = dst->pix + ((size_t)ny * h + nx) * 3;
            o[0] = p[0]; o[1] = p[1]; o[2] = p[2];
        }
    }
    return 0;
}

int mpk_img_from_gray(const uint8_t *g, int w, int h, int stride, mpk_img *out) {
    if (!g || w <= 0 || h <= 0) return -1;
    out->w = w; out->h = h;
    out->pix = (uint8_t *)malloc((size_t)w * h * 3);
    if (!out->pix) return -3;
    for (int y = 0; y < h; y++) {
        const uint8_t *r = g + (size_t)y * stride;
        uint8_t *o = out->pix + (size_t)y * w * 3;
        for (int x = 0; x < w; x++) { o[x * 3] = o[x * 3 + 1] = o[x * 3 + 2] = r[x]; }
    }
    return 0;
}

int mpk_img_from_bilevel(const uint8_t *bits, int w, int h, int rowbytes, int invert, mpk_img *out) {
    if (!bits || w <= 0 || h <= 0) return -1;
    out->w = w; out->h = h;
    out->pix = (uint8_t *)malloc((size_t)w * h * 3);
    if (!out->pix) return -3;
    for (int y = 0; y < h; y++) {
        const uint8_t *r = bits + (size_t)y * rowbytes;
        uint8_t *o = out->pix + (size_t)y * w * 3;
        for (int x = 0; x < w; x++) {
            int bit = (r[x >> 3] >> (7 - (x & 7))) & 1;
            if (invert) bit = !bit;
            uint8_t v = bit ? 0 : 255;
            o[x * 3] = o[x * 3 + 1] = o[x * 3 + 2] = v;
        }
    }
    return 0;
}

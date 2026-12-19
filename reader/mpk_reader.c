/* MPK 阅读器实现 —— 单文件，无外部依赖 */
#include "mpk_reader.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HDR_SIZE   128
#define FOOT_SIZE  40
#define IDX_HDR    16
#define ENTRY_BASE 40
#define ENTRY_SHA  72

#define H2_DUAL_IDX 0x1u
#define H2_TAIL_HDR 0x2u

struct mpk_r {
    FILE    *f;
    uint64_t file_size;
    uint32_t version, flags, page_count;
    uint64_t index_off, index_len;
    uint64_t payload_off, payload_len;
    uint64_t src_size;
    uint64_t bak_off, bak_len;   /* 0 表示没有可用备份 */
    uint32_t esz;                /* 索引项字节数：40 或 72 */
    int      from_tail;
    int      has_backup;
    char     src_name[256];
    uint8_t  file_sha[32];
    uint32_t foot_idx_crc;       /* Footer 里记录的索引 CRC（可能为 0） */
};

/* ---------------- 小端读写 ---------------- */
static uint16_t g16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t g32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t g64(const uint8_t *p) {
    return (uint64_t)g32(p) | ((uint64_t)g32(p + 4) << 32);
}

/* ---------------- CRC32 (IEEE 802.3) ---------------- */
static uint32_t crc_tab[256];
static int crc_ready;

static void crc_init(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        crc_tab[i] = c;
    }
    crc_ready = 1;
}

uint32_t mpk_r_crc32(uint32_t seed, const void *buf, size_t len) {
    if (!crc_ready) crc_init();
    const uint8_t *p = (const uint8_t *)buf;
    uint32_t c = seed ^ 0xFFFFFFFFu;
    while (len--) c = crc_tab[(c ^ *p++) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

/* ---------------- SHA-256 ---------------- */
typedef struct {
    uint32_t h[8];
    uint64_t bits;
    uint8_t  buf[64];
    size_t   used;
} sha_ctx;

static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
};

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha_block(sha_ctx *c, const uint8_t *p) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
                                       ((uint32_t)p[i * 4 + 2] << 8) | p[i * 4 + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = c->h[0], b = c->h[1], d = c->h[3], e = c->h[4];
    uint32_t f = c->h[5], g = c->h[6], h = c->h[7], cc = c->h[2];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + K256[i] + w[i];
        uint32_t S0 = ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22);
        uint32_t mj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t t2 = S0 + mj;
        h = g; g = f; f = e; e = d + t1; d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
    c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
}

static void sha_init(sha_ctx *c) {
    static const uint32_t iv[8] = {
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19
    };
    memcpy(c->h, iv, sizeof iv);
    c->bits = 0;
    c->used = 0;
}

static void sha_update(sha_ctx *c, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    c->bits += (uint64_t)len * 8;
    while (len) {
        size_t take = 64 - c->used;
        if (take > len) take = len;
        memcpy(c->buf + c->used, p, take);
        c->used += take; p += take; len -= take;
        if (c->used == 64) { sha_block(c, c->buf); c->used = 0; }
    }
}

static void sha_final(sha_ctx *c, uint8_t out[32]) {
    uint64_t bits = c->bits;
    uint8_t pad = 0x80;
    sha_update(c, &pad, 1);
    uint8_t z = 0;
    while (c->used != 56) sha_update(c, &z, 1);
    uint8_t lb[8];
    for (int i = 0; i < 8; i++) lb[i] = (uint8_t)(bits >> (56 - i * 8));
    sha_update(c, lb, 8);
    for (int i = 0; i < 8; i++) {
        out[i * 4] = (uint8_t)(c->h[i] >> 24); out[i * 4 + 1] = (uint8_t)(c->h[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(c->h[i] >> 8); out[i * 4 + 3] = (uint8_t)c->h[i];
    }
}

void mpk_r_sha256(const void *buf, size_t len, uint8_t out[32]) {
    sha_ctx c;
    sha_init(&c);
    sha_update(&c, buf, len);
    sha_final(&c, out);
}

/* ---------------- 头解析 ---------------- */
static int parse_header(mpk_r *r, const uint8_t *b) {
    if (memcmp(b, "MPK1", 4) != 0) return MPK_R_EFMT;
    uint32_t crc = g32(b + 60);
    if (crc && mpk_r_crc32(0, b, 60) != crc) return MPK_R_EFMT;
    uint32_t ver = g16(b + 4);
    if (ver > 1) return MPK_R_EVER;
    r->version     = ver;
    r->flags       = g16(b + 6);
    r->page_count  = g32(b + 8);
    r->index_off   = g64(b + 12);
    r->index_len   = g64(b + 20);
    r->payload_off = g64(b + 28);
    r->payload_len = g64(b + 36);
    r->src_size    = g64(b + 44);
    memcpy(r->file_sha, b + 64, 32);
    r->bak_off     = g64(b + 96);
    r->bak_len     = g64(b + 104);
    return MPK_R_OK;
}

/* 解析索引头 16B：MPKI / u32 ver / u32 n / u32 entrysz */
static int check_index_header(mpk_r *r, uint64_t off, uint64_t len) {
    if (len < IDX_HDR || off + IDX_HDR > r->file_size) return MPK_R_EIDX;
    uint8_t b[IDX_HDR];
    if (fseek(r->f, (long)off, SEEK_SET) || fread(b, 1, sizeof b, r->f) != sizeof b) return MPK_R_EIDX;
    if (memcmp(b, "MPKI", 4) != 0) return MPK_R_EIDX;
    if (g32(b + 4) != 1) return MPK_R_EIDX;
    uint32_t n = g32(b + 8);
    uint32_t esz = g32(b + 12);
    if (esz != ENTRY_BASE && esz != ENTRY_SHA) return MPK_R_EIDX;
    if (n != r->page_count) return MPK_R_EIDX;
    if (len < IDX_HDR + (uint64_t)esz * n) return MPK_R_EIDX;
    r->esz = esz;
    return MPK_R_OK;
}

/* 读 Footer（位置：file_size - 128 - 40） */
static int read_footer(mpk_r *r, uint32_t *idx_crc) {
    if (r->file_size < HDR_SIZE + FOOT_SIZE) return MPK_R_EFMT;
    uint64_t at = r->file_size - HDR_SIZE - FOOT_SIZE;
    uint8_t b[FOOT_SIZE];
    if (fseek(r->f, (long)at, SEEK_SET) || fread(b, 1, sizeof b, r->f) != sizeof b) return MPK_R_EIO;
    if (memcmp(b, "MPKF", 4) != 0) return MPK_R_EFMT;
    uint32_t fcrc = g32(b + 36);
    if (fcrc && mpk_r_crc32(0, b, 36) != fcrc) return MPK_R_EFMT;
    if (idx_crc) *idx_crc = g32(b + 24);
    return MPK_R_OK;
}

int mpk_r_open(const char *path, mpk_r **out) {
    if (!path || !out) return MPK_R_EIO;
    *out = NULL;
    FILE *f = fopen(path, "rb");
    if (!f) return MPK_R_EIO;

    mpk_r *r = (mpk_r *)calloc(1, sizeof *r);
    if (!r) { fclose(f); return MPK_R_ENOMEM; }
    r->f = f;

    if (fseek(f, 0, SEEK_END) != 0) { mpk_r_close(r); return MPK_R_EIO; }
    long sz = ftell(f);
    if (sz < HDR_SIZE) { mpk_r_close(r); return MPK_R_EFMT; }
    r->file_size = (uint64_t)sz;

    /* 主头 → 失败退到文件尾 128B 副本 */
    uint8_t hb[HDR_SIZE];
    int rc = MPK_R_EFMT;
    if (fseek(f, 0, SEEK_SET) == 0 && fread(hb, 1, HDR_SIZE, f) == HDR_SIZE)
        rc = parse_header(r, hb);
    if (rc != MPK_R_OK) {
        if (r->file_size < HDR_SIZE * 2) { mpk_r_close(r); return rc; }
        if (fseek(f, (long)(r->file_size - HDR_SIZE), SEEK_SET) == 0 &&
            fread(hb, 1, HDR_SIZE, f) == HDR_SIZE) {
            rc = parse_header(r, hb);
            if (rc == MPK_R_OK) r->from_tail = 1;
        }
        if (rc != MPK_R_OK) { mpk_r_close(r); return rc; }
    }

    /* 原文件名 */
    uint32_t nl = g32(hb + 52);
    if (nl > 255) nl = 255;
    if (nl) {
        if (fseek(f, HDR_SIZE, SEEK_SET) == 0) {
            if (fread(r->src_name, 1, nl, f) != nl) r->src_name[0] = 0;
            r->src_name[nl] = 0;
        }
    }

    /* 数据区范围 */
    if (r->payload_off + r->payload_len > r->file_size) { mpk_r_close(r); return MPK_R_EFMT; }

    /* 主索引 → 失败退到备份索引 */
    rc = check_index_header(r, r->index_off, r->index_len);
    if (rc == MPK_R_OK) {
        if (r->bak_off && r->bak_len)
            r->has_backup = (check_index_header(r, r->bak_off, r->bak_len) == MPK_R_OK);
        if (r->has_backup) {
            /* check_index_header 会改 esz，恢复主索引的 */
            check_index_header(r, r->index_off, r->index_len);
        }
    } else {
        if (r->bak_off && r->bak_len && check_index_header(r, r->bak_off, r->bak_len) == MPK_R_OK) {
            /* 主索引坏了：把备份当主用 */
            r->index_off = r->bak_off;
            r->index_len = r->bak_len;
            r->has_backup = 0;
            r->bak_off = r->bak_len = 0;
        } else {
            mpk_r_close(r);
            return MPK_R_EIDX;
        }
    }

    uint32_t icrc = 0;
    if (read_footer(r, &icrc) == MPK_R_OK) r->foot_idx_crc = icrc;

    *out = r;
    return MPK_R_OK;
}

void mpk_r_close(mpk_r *r) {
    if (!r) return;
    if (r->f) fclose(r->f);
    free(r);
}

void mpk_r_get_meta(const mpk_r *r, mpk_r_meta *m) {
    if (!r || !m) return;
    memset(m, 0, sizeof *m);
    m->version = r->version;
    m->flags = r->flags;
    m->page_count = r->page_count;
    m->file_size = r->file_size;
    m->src_size = r->src_size;
    m->payload_bytes = r->payload_len;
    m->from_tail = r->from_tail;
    m->has_backup = r->has_backup;
    memcpy(m->src_name, r->src_name, sizeof m->src_name);
    memcpy(m->file_sha256, r->file_sha, 32);
}

uint32_t mpk_r_page_count(const mpk_r *r) { return r ? r->page_count : 0; }

/* 读一条索引项（use_bak=1 时从备份索引读） */
static int read_entry(mpk_r *r, uint32_t idx, int use_bak, mpk_r_page *p) {
    uint64_t base = use_bak ? r->bak_off : r->index_off;
    uint64_t len  = use_bak ? r->bak_len : r->index_len;
    if (!base || len < IDX_HDR + (uint64_t)r->esz * (idx + 1u)) return MPK_R_EIDX;
    uint8_t b[ENTRY_SHA];
    uint64_t at = base + IDX_HDR + (uint64_t)r->esz * idx;
    if (fseek(r->f, (long)at, SEEK_SET) || fread(b, 1, r->esz, r->f) != r->esz) return MPK_R_EIO;
    memset(p, 0, sizeof *p);
    p->page_id  = g32(b);
    p->width    = g32(b + 4);
    p->height   = g32(b + 8);
    p->dpi      = g16(b + 12);
    p->codec    = b[14];
    p->cs       = b[15];
    p->blob_off = g64(b + 16);
    p->blob_len = g64(b + 24);
    p->crc32    = g32(b + 32);
    if (r->esz == ENTRY_SHA) { p->has_sha = 1; memcpy(p->sha256, b + 40, 32); }
    return MPK_R_OK;
}

int mpk_r_page_info(mpk_r *r, uint32_t idx, mpk_r_page *p) {
    if (!r || !p) return MPK_R_EIO;
    if (idx >= r->page_count) return MPK_R_EPAGE;
    int rc = read_entry(r, idx, 0, p);
    if (rc != MPK_R_OK && r->has_backup) rc = read_entry(r, idx, 1, p);
    if (rc != MPK_R_OK) return rc;
    if (p->blob_off + p->blob_len > r->payload_len) return MPK_R_ECRC;
    return MPK_R_OK;
}

int mpk_r_read_page(mpk_r *r, uint32_t idx, void **buf, size_t *len, mpk_r_page *p) {
    if (!r) return MPK_R_EIO;
    if (idx >= r->page_count) return MPK_R_EPAGE;
    mpk_r_page tmp, *pg = p ? p : &tmp;
    int rc = read_entry(r, idx, 0, pg);
    if (rc != MPK_R_OK && r->has_backup) rc = read_entry(r, idx, 1, pg);
    if (rc != MPK_R_OK) return rc;

    if (pg->blob_off + pg->blob_len > r->payload_len) return MPK_R_ECRC;
    if (pg->blob_len > (uint64_t)SIZE_MAX) return MPK_R_ENOMEM;

    uint8_t *mem = (uint8_t *)malloc((size_t)pg->blob_len ? (size_t)pg->blob_len : 1);
    if (!mem) return MPK_R_ENOMEM;
    if (fseek(r->f, (long)(r->payload_off + pg->blob_off), SEEK_SET) ||
        fread(mem, 1, (size_t)pg->blob_len, r->f) != pg->blob_len) {
        free(mem);
        return MPK_R_EIO;
    }

    int result = MPK_R_OK;
    if (pg->crc32 && mpk_r_crc32(0, mem, (size_t)pg->blob_len) != pg->crc32) {
        /* 索引项可能被改坏：用备份索引里的同页重取 */
        result = MPK_R_ECRC;
        if (r->has_backup) {
            mpk_r_page b2;
            if (read_entry(r, idx, 1, &b2) == MPK_R_OK &&
                b2.blob_off + b2.blob_len <= r->payload_len) {
                uint8_t *mem2 = (uint8_t *)malloc((size_t)b2.blob_len ? (size_t)b2.blob_len : 1);
                if (mem2 &&
                    fseek(r->f, (long)(r->payload_off + b2.blob_off), SEEK_SET) == 0 &&
                    fread(mem2, 1, (size_t)b2.blob_len, r->f) == b2.blob_len &&
                    (!b2.crc32 || mpk_r_crc32(0, mem2, (size_t)b2.blob_len) == b2.crc32)) {
                    free(mem);
                    mem = mem2;
                    *pg = b2;
                    result = MPK_R_OK;
                } else {
                    free(mem2);
                }
            }
        }
    }

    if (buf) *buf = mem; else free(mem);
    if (len) *len = (size_t)pg->blob_len;
    return result;
}

/* 把 [s,e) 与当前块 [at,at+got) 的交集清零 */
static void zero_range(uint8_t *buf, uint64_t at, size_t got, uint64_t s, uint64_t e) {
    if (e <= at || s >= at + got) return;
    uint64_t a = s > at ? s : at;
    uint64_t b = e < at + got ? e : at + got;
    memset(buf + (a - at), 0, (size_t)(b - a));
}

/* 计算全文件 SHA：两处头的 file_sha 字段按 0 处理 */
static int file_sha(mpk_r *r, uint8_t out[32]) {
    sha_ctx c;
    sha_init(&c);
    uint8_t *buf = (uint8_t *)malloc(65536);
    if (!buf) return MPK_R_ENOMEM;
    if (fseek(r->f, 0, SEEK_SET) != 0) { free(buf); return MPK_R_EIO; }
    uint64_t at = 0, total = r->file_size;
    uint64_t tail = r->file_size - HDR_SIZE;
    while (at < total) {
        size_t want = (size_t)((total - at) > 65536 ? 65536 : (total - at));
        size_t got = fread(buf, 1, want, r->f);
        if (!got) break;
        /* 两处头的 file_sha 字段（各 32B）按 0 参与计算 */
        zero_range(buf, at, got, 64, 96);
        zero_range(buf, at, got, tail + 64, tail + 96);
        sha_update(&c, buf, got);
        at += got;
    }
    free(buf);
    sha_final(&c, out);
    return MPK_R_OK;
}

int mpk_r_verify(mpk_r *r, int level, char *rep, size_t cap) {
    if (!r) return 1;
    size_t used = 0;
    int bad = 0;
#define SAY(...) do { if (rep && used < cap) { int n_ = snprintf(rep + used, cap - used, __VA_ARGS__); if (n_ > 0) used += (size_t)n_; } } while (0)

    /* 1 级：头 + 尾 */
    if (r->from_tail) SAY("WARN 主头损坏，已用文件尾的头副本\n");
    uint32_t icrc = 0;
    int frc = read_footer(r, &icrc);
    if (frc != MPK_R_OK) { SAY("FAIL Footer 损坏\n"); bad++; }
    else { SAY("OK   Header/Footer（%llu 字节，%u 页）\n", (unsigned long long)r->file_size, r->page_count); }
    if (level < 2) return bad;

    /* 2 级：索引（16B 头 + 条目范围 + Footer 记录的索引 CRC） */
    if (check_index_header(r, r->index_off, r->index_len) != MPK_R_OK) {
        SAY("FAIL 索引头非法\n");
        bad++;
    } else {
        uint64_t need = IDX_HDR + (uint64_t)r->esz * r->page_count;
        int idx_ok = 1;
        if (r->index_off + need > r->file_size) idx_ok = 0;
        if (idx_ok && icrc) {
            uint8_t *m = (uint8_t *)malloc((size_t)r->index_len);
            if (m) {
                if (fseek(r->f, (long)r->index_off, SEEK_SET) == 0 &&
                    fread(m, 1, (size_t)r->index_len, r->f) == r->index_len) {
                    if (mpk_r_crc32(0, m, (size_t)r->index_len) != icrc) idx_ok = 0;
                } else idx_ok = 0;
                free(m);
            }
        }
        if (idx_ok) SAY("OK   索引（%u 项 × %u 字节%s）\n", r->page_count, r->esz,
                        r->has_backup ? "，含备份索引" : "");
        else { SAY("FAIL 索引校验失败（可用备份索引重取）\n"); bad++; }
    }
    if (level < 3) return bad;

    /* 3 级：逐页 CRC */
    int page_bad = 0, first_bad = -1;
    uint8_t *buf = (uint8_t *)malloc(1 << 20);
    int use_alloc = buf != NULL;
    for (uint32_t i = 0; i < r->page_count; i++) {
        mpk_r_page pg;
        if (read_entry(r, i, 0, &pg) != MPK_R_OK) {
            if (r->has_backup && read_entry(r, i, 1, &pg) == MPK_R_OK) { /* 用备份继续 */ }
            else { page_bad++; if (first_bad < 0) first_bad = (int)i; continue; }
        }
        if (pg.blob_off + pg.blob_len > r->payload_len) { page_bad++; if (first_bad < 0) first_bad = (int)i; continue; }
        uint8_t *p = buf;
        if (!use_alloc || pg.blob_len > (1u << 20)) {
            p = (uint8_t *)malloc((size_t)pg.blob_len ? (size_t)pg.blob_len : 1);
            if (!p) { page_bad++; if (first_bad < 0) first_bad = (int)i; continue; }
        }
        int ok = (fseek(r->f, (long)(r->payload_off + pg.blob_off), SEEK_SET) == 0 &&
                  fread(p, 1, (size_t)pg.blob_len, r->f) == pg.blob_len);
        if (ok && pg.crc32 && mpk_r_crc32(0, p, (size_t)pg.blob_len) != pg.crc32) ok = 0;
        if (!use_alloc || p != buf) free(p);
        if (!ok) { page_bad++; if (first_bad < 0) first_bad = (int)i; }
    }
    free(buf);
    if (page_bad) { SAY("FAIL 逐页 CRC：%d 页不符（首个第 %d 页）\n", page_bad, first_bad + 1); bad += page_bad; }
    else SAY("OK   %u 页 CRC32 全部通过\n", r->page_count);
    if (level < 4) return bad;

    /* 4 级：逐页 SHA + 全文件 SHA */
    int sha_bad = 0;
    if (r->flags & MPK_R_F_PAGE_SHA) {
        for (uint32_t i = 0; i < r->page_count; i++) {
            mpk_r_page pg;
            if (read_entry(r, i, 0, &pg) != MPK_R_OK || !pg.has_sha) { continue; }
            uint8_t *p = NULL; size_t n = 0;
            mpk_r_page tmp;
            if (mpk_r_read_page(r, i, (void **)&p, &n, &tmp) != MPK_R_OK && !p) { sha_bad++; continue; }
            uint8_t h[32];
            mpk_r_sha256(p, n, h);
            if (memcmp(h, pg.sha256, 32) != 0) sha_bad++;
            free(p);
        }
        if (sha_bad) { SAY("FAIL 逐页 SHA-256：%d 页不符\n", sha_bad); bad += sha_bad; }
        else SAY("OK   %u 页 SHA-256 全部通过\n", r->page_count);
    }
    uint8_t want[32];
    memset(want, 0, 32);
    int have = 0;
    for (int i = 0; i < 32; i++) if (r->file_sha[i]) { have = 1; break; }
    if (have) {
        uint8_t got[32];
        if (file_sha(r, got) == MPK_R_OK) {
            if (memcmp(got, r->file_sha, 32) != 0) { SAY("FAIL 全文件 SHA-256 不符\n"); bad++; }
            else SAY("OK   全文件 SHA-256 通过\n");
        } else { SAY("FAIL 全文件 SHA-256 计算失败\n"); bad++; }
    }
    return bad;
#undef SAY
}

void mpk_r_free(void *p) { free(p); }

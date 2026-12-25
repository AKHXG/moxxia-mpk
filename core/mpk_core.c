/* MPK 容器核心：打包 / 校验 / 读页。无外部依赖，行宽友好于 NDK 编译。 */
#include "mpk_core.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mpk_jpeg.h"
#include "mpk_inflate.h"

/* 把一页解成 RGB。JPEG 页走 JPEG 解码；DEFLATE 页（无损直通）先 inflate 再展开。
   返回 0 成功；负值失败。 */
int mpk_page_rgb(const char *path, int idx, mpk_img *out);


/* 增量 SHA 接口（mpk_hash.c 导出） */
void mpk_sha256_init(void *ctx);
void mpk_sha256_update(void *ctx, const void *p, size_t n);
void mpk_sha256_final(void *ctx, uint8_t out[32]);
#define SHA_CTX_BYTES 256

#define HDR_SIZE   128
#define FOOT_SIZE  40
#define MPK_H2_DUAL_IDX 1u   /* 有备份索引 */
#define MPK_H2_TAIL_HDR 2u   /* 文件尾部有头副本 */

/* 计算全文件 SHA 时，两处头副本里的 file_sha 字段（64..95）都当 0 处理 */
static void mpk_sha_zero_hdr(uint8_t *buf, uint64_t at, size_t got, uint64_t total)
{
    uint64_t zs[2][2] = { { 64, 96 }, { total - HDR_SIZE + 64, total - HDR_SIZE + 96 } };
    for (int i = 0; i < 2; i++) {
        uint64_t s0 = zs[i][0], s1 = zs[i][1];
        if (at < s1 && at + got > s0) {
            uint64_t a = at > s0 ? at : s0, b = (at + got) < s1 ? (at + got) : s1;
            if (a < b) memset(buf + (a - at), 0, (size_t)(b - a));
        }
    }
}
#define ENTRY_BASE 40
#define ENTRY_SHA  72

typedef struct {
    uint8_t  magic[4];
    uint16_t ver, flags;
    uint32_t page_count;
    uint64_t index_off, index_len;
    uint64_t payload_off, payload_len;
    uint64_t src_size;
    uint32_t src_name_len;
    uint32_t reserved;
    uint32_t header_crc;
    uint8_t  file_sha[32];
    uint8_t  reserved2[32];
} hdr_t;

static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (i * 8)); }
static void put64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (i * 8)); }
static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t get32(const uint8_t *p) { uint32_t v = 0; for (int i = 3; i >= 0; i--) v = (v << 8) | p[i]; return v; }
static uint64_t get64(const uint8_t *p) { uint64_t v = 0; for (int i = 7; i >= 0; i--) v = (v << 8) | p[i]; return v; }

static int write_all(FILE *f, const void *p, size_t n) { return fwrite(p, 1, n, f) == n ? 0 : -1; }

/* ---------------- 流式写入器（页数据逐页写盘，内存与页数无关） ---------------- */
struct mpk_writer {
    FILE    *f;
    uint32_t flags, entry_size;
    uint64_t payload_off, pos;
    uint64_t src_size;
    char    *src_name;
    uint32_t cap, n;
    mpk_entry *ents;        /* data/len 只保留 len，data 置空 */
    uint64_t *offs;         /* 每页数据的绝对偏移 */
    uint8_t (*hashes)[32];
    uint64_t *blen;         /* 每页字节数 */
    uint32_t *uidx;         /* 页 -> 唯一块序号 */
    uint32_t *heads, *next;
    uint32_t hcap;
    uint32_t dedup;
    uint32_t fps_milli;
    mpk_writer_prog_fn prog;
    void *prog_ud;
    int err;
};

static uint32_t w_hash(const uint8_t *h, uint32_t cap) { return get32(h) & (cap - 1); }

int mpk_writer_begin(mpk_writer **out, const char *path, const char *src_name,
                     uint64_t src_size, uint32_t flags, uint32_t page_count) {
    if (!out || !path) return -1;
    mpk_writer *w = (mpk_writer *)calloc(1, sizeof *w);
    if (!w) return -3;
    w->flags = flags;
    w->entry_size = (flags & MPK_FLAG_PAGE_SHA) ? ENTRY_SHA : ENTRY_BASE;
    w->src_size = src_size;
    w->cap = page_count ? page_count : 8;
    w->hcap = 1024;
    while (w->hcap < w->cap * 2) w->hcap <<= 1;
    w->ents = (mpk_entry *)calloc(w->cap, sizeof(mpk_entry));
    w->offs = (uint64_t *)calloc(w->cap, sizeof(uint64_t));
    w->blen = (uint64_t *)calloc(w->cap, sizeof(uint64_t));
    w->uidx = (uint32_t *)calloc(w->cap, sizeof(uint32_t));
    w->hashes = (uint8_t (*)[32])calloc(w->cap, 32);
    w->next = (uint32_t *)calloc(w->cap, sizeof(uint32_t));
    w->heads = (uint32_t *)malloc((size_t)w->hcap * sizeof(uint32_t));
    w->src_name = src_name ? strdup(src_name) : NULL;
    if (!w->ents || !w->offs || !w->blen || !w->uidx || !w->hashes || !w->next || !w->heads) {
        mpk_writer_abort(w);
        return -3;
    }
    for (uint32_t i = 0; i < w->hcap; i++) w->heads[i] = 0xFFFFFFFFu;

    w->f = fopen(path, "w+b");
    if (!w->f) { mpk_writer_abort(w); return -2; }
    uint32_t name_len = w->src_name ? (uint32_t)strlen(w->src_name) : 0;
    if (name_len > 65000) { mpk_writer_abort(w); return -1; }
    w->payload_off = (HDR_SIZE + name_len + 15u) & ~15ull;

    uint8_t hdr[HDR_SIZE];
    memset(hdr, 0, sizeof hdr);
    memcpy(hdr, MPK_MAGIC, 4);
    put16(hdr + 4, MPK_VERSION);
    put16(hdr + 6, (uint16_t)flags);
    put32(hdr + 8, page_count);
    put64(hdr + 44, src_size);
    put32(hdr + 52, name_len);
    if (write_all(w->f, hdr, HDR_SIZE)) { mpk_writer_abort(w); return -2; }
    if (name_len && write_all(w->f, w->src_name, name_len)) { mpk_writer_abort(w); return -2; }
    uint8_t zeros[16] = {0};
    uint64_t pad = w->payload_off - (HDR_SIZE + name_len);
    if (pad && write_all(w->f, zeros, (size_t)pad)) { mpk_writer_abort(w); return -2; }
    w->pos = w->payload_off;
    *out = w;
    return 0;
}

int mpk_writer_put(mpk_writer *w, const mpk_entry *e) {
    if (!w || !e) return -1;
    if (w->err) return w->err;
    if (w->n >= w->cap) {
        uint32_t nc = w->cap * 2;
        mpk_entry *ne = (mpk_entry *)realloc(w->ents, (size_t)nc * sizeof(mpk_entry));
        if (!ne) return w->err = -3;
        w->ents = ne;
        uint64_t *no = (uint64_t *)realloc(w->offs, (size_t)nc * sizeof(uint64_t));
        if (!no) return w->err = -3;
        w->offs = no;
        uint64_t *nb = (uint64_t *)realloc(w->blen, (size_t)nc * sizeof(uint64_t));
        if (!nb) return w->err = -3;
        w->blen = nb;
        uint32_t *nu2 = (uint32_t *)realloc(w->uidx, (size_t)nc * sizeof(uint32_t));
        if (!nu2) return w->err = -3;
        w->uidx = nu2;
        uint8_t (*nh)[32] = (uint8_t (*)[32])realloc(w->hashes, (size_t)nc * 32);
        if (!nh) return w->err = -3;
        w->hashes = nh;
        uint32_t *nn = (uint32_t *)realloc(w->next, (size_t)nc * sizeof(uint32_t));
        if (!nn) return w->err = -3;
        w->next = nn;
        w->cap = nc;
    }
    uint32_t i = w->n++;
    w->ents[i] = *e;
    w->ents[i].data = NULL;
    w->ents[i].len = e->len;
    w->blen[i] = e->len;
    mpk_sha256(e->data, (size_t)e->len, w->hashes[i]);

    if (w->flags & MPK_FLAG_DEDUP) {
        uint32_t h = w_hash(w->hashes[i], w->hcap);
        for (uint32_t b = w->heads[h]; b != 0xFFFFFFFFu; b = w->next[b]) {
            if (w->blen[b] == e->len && memcmp(w->hashes[b], w->hashes[i], 32) == 0) {
                w->uidx[i] = b;
                w->offs[i] = w->offs[b];
                w->dedup++;
                return 0;
            }
        }
        w->next[i] = w->heads[h];
        w->heads[h] = i;
    }
    if (w->pos & 15ull) {
        uint8_t z[16] = {0};
        uint64_t pad = 16 - (w->pos & 15ull);
        if (write_all(w->f, z, (size_t)pad)) return w->err = -2;
        w->pos += pad;
    }
    w->offs[i] = w->pos;
    if (e->len && write_all(w->f, e->data, (size_t)e->len)) return w->err = -2;
    w->pos += e->len;
    return 0;
}

/* 把一个外部文件的 [off, off+len) 原样写进容器：分块 1MB 读，SHA-256 增量算，内存恒定。
   用于视频零误差直通（几 GB 的文件也能压，不至于 malloc 整个文件）。不参与去重。 */
int mpk_writer_put_file(mpk_writer *w, const mpk_entry *e, const char *path, uint64_t off, uint64_t len) {
    if (!w || !e) return -1;
    if (w->err) return w->err;
    if (w->n >= w->cap) {
        uint32_t nc = w->cap ? w->cap * 2 : 8;
        mpk_entry *ne = (mpk_entry *)realloc(w->ents, (size_t)nc * sizeof(mpk_entry));
        if (!ne) return w->err = -3;
        w->ents = ne;
        uint64_t *no = (uint64_t *)realloc(w->offs, (size_t)nc * sizeof(uint64_t));
        if (!no) return w->err = -3;
        w->offs = no;
        uint64_t *nb = (uint64_t *)realloc(w->blen, (size_t)nc * sizeof(uint64_t));
        if (!nb) return w->err = -3;
        w->blen = nb;
        uint32_t *nu2 = (uint32_t *)realloc(w->uidx, (size_t)nc * sizeof(uint32_t));
        if (!nu2) return w->err = -3;
        w->uidx = nu2;
        uint8_t (*nh)[32] = (uint8_t (*)[32])realloc(w->hashes, (size_t)nc * 32);
        if (!nh) return w->err = -3;
        w->hashes = nh;
        uint32_t *nn = (uint32_t *)realloc(w->next, (size_t)nc * sizeof(uint32_t));
        if (!nn) return w->err = -3;
        w->next = nn;
        w->cap = nc;
    }
    FILE *src = fopen(path, "rb");
    if (!src) return w->err = -2;
    if (fseek(src, (long)off, SEEK_SET)) { fclose(src); return w->err = -2; }
    if (w->pos & 15ull) {
        uint8_t z[16] = {0};
        uint64_t pad = 16 - (w->pos & 15ull);
        if (write_all(w->f, z, (size_t)pad)) { fclose(src); return w->err = -2; }
        w->pos += pad;
    }
    uint32_t i = w->n;
    w->offs[i] = w->pos;
    w->ents[i] = *e;
    w->ents[i].data = NULL;
    w->ents[i].len = len;
    w->blen[i] = len;
    w->uidx[i] = i;

    uint8_t shactx[SHA_CTX_BYTES];
    mpk_sha256_init(shactx);
    const size_t CH = 1u << 20;
    uint8_t *buf = (uint8_t *)malloc(CH);
    if (!buf) { fclose(src); return w->err = -3; }
    uint64_t left = len, done = 0;
    uint32_t lastpct = 400;
    while (left) {
        size_t want = left < CH ? (size_t)left : CH;
        if (fread(buf, 1, want, src) != want) { free(buf); fclose(src); return w->err = -2; }
        mpk_sha256_update(shactx, buf, want);
        if (write_all(w->f, buf, want)) { free(buf); fclose(src); return w->err = -2; }
        w->pos += want;
        left -= want;
        done += want;
        if (w->prog && len) {
            uint32_t pct = (uint32_t)(done * 100ull / len);
            if (pct != lastpct) {
                lastpct = pct;
                if (!w->prog(pct, w->prog_ud)) { free(buf); fclose(src); return w->err = -4; }
            }
        }
    }
    free(buf);
    fclose(src);
    mpk_sha256_final(shactx, w->hashes[i]);
    w->n++;
    return 0;
}

void mpk_writer_set_progress(mpk_writer *w, mpk_writer_prog_fn fn, void *ud) {
    if (!w) return;
    w->prog = fn; w->prog_ud = ud;
}

int mpk_writer_end(mpk_writer *w, mpk_stats *st) {
    if (!w) return -1;
    if (w->err) { int e = w->err; mpk_writer_abort(w); return e; }
    uint32_t n = w->n;
    uint64_t payload_len = w->pos - w->payload_off;
    uint64_t index_off = w->pos;
    uint64_t index_len = 16 + (uint64_t)w->entry_size * n;
    uint64_t bak_off = index_off + index_len;
    uint64_t total_len = bak_off + index_len + FOOT_SIZE + HDR_SIZE;
    uint64_t foot_at = total_len - HDR_SIZE - FOOT_SIZE;

    uint8_t *idx = (uint8_t *)malloc((size_t)index_len);
    if (!idx) { mpk_writer_abort(w); return -3; }
    memcpy(idx, "MPKI", 4);
    put32(idx + 4, MPK_VERSION);
    put32(idx + 8, n);
    put32(idx + 12, w->entry_size);
    for (uint32_t i = 0; i < n; i++) {
        uint8_t *p = idx + 16 + (uint64_t)w->entry_size * i;
        put32(p + 0, w->ents[i].page_id);
        put32(p + 4, w->ents[i].width);
        put32(p + 8, w->ents[i].height);
        put16(p + 12, w->ents[i].dpi);
        p[14] = w->ents[i].codec;
        p[15] = w->ents[i].cs;
        put64(p + 16, w->offs[i] - w->payload_off);
        put64(p + 24, w->ents[i].len);
        put32(p + 32, 0);          /* 下面读回算出 */
        put32(p + 36, 0);
        if (w->entry_size == ENTRY_SHA) memcpy(p + 40, w->hashes[i], 32);
    }

    /* 尾部头副本：除 64..96 的 SHA 区外全部确定，先按最终值构造 */
    uint8_t hdr2[HDR_SIZE];
    if (fseek(w->f, 0, SEEK_SET) || fread(hdr2, 1, HDR_SIZE, w->f) != HDR_SIZE) {
        free(idx); mpk_writer_abort(w); return -2;
    }
    put64(hdr2 + 12, index_off);
    put64(hdr2 + 20, index_len);
    put64(hdr2 + 28, w->payload_off);
    put64(hdr2 + 36, payload_len);
    memset(hdr2 + 64, 0, 32);
    put64(hdr2 + 96, bak_off);
    put64(hdr2 + 104, index_len);
    put32(hdr2 + 112, MPK_H2_DUAL_IDX | MPK_H2_TAIL_HDR);
    put32(hdr2 + 56, w->fps_milli);
    put32(hdr2 + 60, mpk_crc32(0, hdr2, 60));

    /* 头与 payload 之间那段（文件名 + 16 字节对齐填充）原样参与哈希 */
    uint32_t gap = (uint32_t)(w->payload_off - HDR_SIZE);
    uint8_t *gape = (uint8_t *)malloc(gap ? gap : 1);
    if (!gape) { free(idx); mpk_writer_abort(w); return -3; }
    if (gap && (fseek(w->f, HDR_SIZE, SEEK_SET) || fread(gape, 1, gap, w->f) != gap)) {
        free(gape); free(idx); mpk_writer_abort(w); return -2;
    }

    /* 一趟读完 payload：页级 CRC32 与全文件 SHA-256 一起算（不再整文件读两遍） */
    void *ctx = malloc(SHA_CTX_BYTES);
    uint8_t *buf = (uint8_t *)malloc(1u << 20);
    if (!ctx || !buf) { free(ctx); free(buf); free(gape); free(idx); mpk_writer_abort(w); return -3; }
    mpk_sha256_init(ctx);
    mpk_sha256_update(ctx, hdr2, HDR_SIZE);
    if (gap) mpk_sha256_update(ctx, gape, gap);
    free(gape);
    /* 按文件顺序扫 payload（含页间 16 字节对齐填充），一趟算完全文件 SHA 与页 CRC */
    uint64_t pend = w->payload_off + payload_len;
    uint64_t cur = w->payload_off;
    const size_t CH = 1u << 20;
    for (uint32_t i = 0; i < n; i++) {
        uint8_t *p = idx + 16 + (uint64_t)w->entry_size * i;
        uint64_t off = w->offs[i], len = w->ents[i].len;
        if (len == 0) { put32(p + 32, mpk_crc32(0, "", 0)); continue; }
        uint32_t crc = 0;
        if (off >= cur) {
            uint64_t pad = off - cur;
            if (pad) {
                if (fseek(w->f, (long)cur, SEEK_SET)) { free(buf); free(ctx); free(idx); mpk_writer_abort(w); return -2; }
                while (pad) {
                    size_t want = pad < CH ? (size_t)pad : CH;
                    if (fread(buf, 1, want, w->f) != want) { free(buf); free(ctx); free(idx); mpk_writer_abort(w); return -2; }
                    mpk_sha256_update(ctx, buf, want);
                    pad -= want;
                }
            }
            if (fseek(w->f, (long)off, SEEK_SET)) { free(buf); free(ctx); free(idx); mpk_writer_abort(w); return -2; }
            uint64_t left = len;
            while (left) {
                size_t want = left < CH ? (size_t)left : CH;
                if (fread(buf, 1, want, w->f) != want) { free(buf); free(ctx); free(idx); mpk_writer_abort(w); return -2; }
                crc = mpk_crc32(crc, buf, want);
                mpk_sha256_update(ctx, buf, want);
                left -= want;
            }
            cur = off + len;
        } else {
            /* 去重页：这块字节在文件里已经扫过一次，只单独算它的 CRC，不再喂哈希 */
            if (fseek(w->f, (long)off, SEEK_SET)) { free(buf); free(ctx); free(idx); mpk_writer_abort(w); return -2; }
            uint64_t left = len;
            while (left) {
                size_t want = left < CH ? (size_t)left : CH;
                if (fread(buf, 1, want, w->f) != want) { free(buf); free(ctx); free(idx); mpk_writer_abort(w); return -2; }
                crc = mpk_crc32(crc, buf, want);
                left -= want;
            }
        }
        put32(p + 32, crc);
    }
    if (cur < pend) {          /* 末尾可能还有对齐填充 */
        uint64_t left = pend - cur;
        if (fseek(w->f, (long)cur, SEEK_SET)) { free(buf); free(ctx); free(idx); mpk_writer_abort(w); return -2; }
        while (left) {
            size_t want = left < CH ? (size_t)left : CH;
            if (fread(buf, 1, want, w->f) != want) { free(buf); free(ctx); free(idx); mpk_writer_abort(w); return -2; }
            mpk_sha256_update(ctx, buf, want);
            left -= want;
        }
    }
    free(buf);

    /* 索引两份内容完全相同，都要进哈希 */
    mpk_sha256_update(ctx, idx, (size_t)index_len);
    mpk_sha256_update(ctx, idx, (size_t)index_len);

    uint8_t foot[FOOT_SIZE];
    memset(foot, 0, sizeof foot);
    memcpy(foot, MPK_TRAIL_MAGIC, 4);
    put64(foot + 4, index_off);
    put64(foot + 12, index_len);
    put32(foot + 20, n);
    put32(foot + 24, mpk_crc32(0, idx, (size_t)index_len));
    put64(foot + 28, total_len);
    put32(foot + 36, mpk_crc32(0, foot, 36));
    mpk_sha256_update(ctx, foot, FOOT_SIZE);
    mpk_sha256_update(ctx, hdr2, HDR_SIZE);     /* 尾部头副本（SHA 区仍是零） */

    uint8_t sha[32];
    mpk_sha256_final(ctx, sha);
    free(ctx);
    memcpy(hdr2 + 64, sha, 32);

    /* 一次性落盘：主索引 + 备份索引 + 尾部 + 头两份 */
    if (fseek(w->f, (long)index_off, SEEK_SET) ||
        write_all(w->f, idx, (size_t)index_len) ||
        write_all(w->f, idx, (size_t)index_len)) {
        free(idx); mpk_writer_abort(w); return -2;
    }
    free(idx);
    if (fseek(w->f, (long)foot_at, SEEK_SET) || write_all(w->f, foot, FOOT_SIZE)) { mpk_writer_abort(w); return -2; }
    if (fseek(w->f, (long)(total_len - HDR_SIZE), SEEK_SET) || write_all(w->f, hdr2, HDR_SIZE)) { mpk_writer_abort(w); return -2; }
    if (fseek(w->f, 0, SEEK_SET) || write_all(w->f, hdr2, HDR_SIZE)) { mpk_writer_abort(w); return -2; }

    fclose(w->f);
    w->f = NULL;

    if (st) {
        st->pages = n;
        st->out_bytes = total_len;
        st->dedup_saved = w->dedup;
        st->payload_bytes = payload_len;
    }
    mpk_writer_abort(w);
    return 0;
}

void mpk_writer_abort(mpk_writer *w) {
    if (!w) return;
    if (w->f) fclose(w->f);
    free(w->ents); free(w->offs); free(w->blen); free(w->uidx);
    free(w->hashes); free(w->next); free(w->heads); free(w->src_name);
    free(w);
}

int mpk_pack(const char *out_path, const mpk_entry *e, uint32_t n,
             const char *src_name, uint64_t src_size,
             uint32_t flags, mpk_stats *st) {
    if (!out_path || (!e && n)) return -1;
    mpk_writer *w = NULL;
    int rc = mpk_writer_begin(&w, out_path, src_name, src_size, flags, n);
    if (rc) return rc;
    for (uint32_t i = 0; i < n; i++) {
        rc = mpk_writer_put(w, &e[i]);
        if (rc) { mpk_writer_abort(w); return rc; }
    }
    return mpk_writer_end(w, st);
}

/* ---------------- 读取 ---------------- */
typedef struct {
    uint8_t  magic[4];
    uint16_t ver, flags;
    uint32_t page_count;
    uint64_t index_off, index_len;
    uint64_t payload_off, payload_len;
    uint64_t src_size;
    uint32_t src_name_len;
    uint32_t header_crc;
    uint8_t  file_sha[32];
    uint64_t bak_off, bak_len;
    uint32_t h2;
    int      from_tail;
} hdrinfo;

/* 解析 128 字节头；返回 0 成功 */
static int parse_hdr(const uint8_t *buf, hdrinfo *h) {
    if (memcmp(buf, MPK_MAGIC, 4) != 0) return -2;
    h->ver = get16(buf + 4);
    h->flags = get16(buf + 6);
    h->page_count = get32(buf + 8);
    h->index_off = get64(buf + 12);
    h->index_len = get64(buf + 20);
    h->payload_off = get64(buf + 28);
    h->payload_len = get64(buf + 36);
    h->src_size = get64(buf + 44);
    h->src_name_len = get32(buf + 52);
    h->header_crc = get32(buf + 60);
    memcpy(h->file_sha, buf + 64, 32);
    h->bak_off = get64(buf + 96);
    h->bak_len = get64(buf + 104);
    h->h2 = get32(buf + 112);
    h->from_tail = 0;
    uint32_t c = mpk_crc32(0, buf, 60);
    if (h->header_crc && c != h->header_crc) return -3;
    if (h->ver != MPK_VERSION) return -4;
    return 0;
}

/* 先读文件开头的头；坏了就退到文件末尾的头副本。恢复能力靠这里。 */
static int read_hdr(FILE *f, hdrinfo *h) {
    uint8_t buf[HDR_SIZE];
    int rc = -1;
    if (fseek(f, 0, SEEK_SET) == 0 && fread(buf, 1, HDR_SIZE, f) == HDR_SIZE)
        rc = parse_hdr(buf, h);
    if (rc == 0) return 0;
    if (fseek(f, 0, SEEK_END)) return rc;
    long sz = ftell(f);
    if (sz < HDR_SIZE * 2) return rc;
    if (fseek(f, sz - HDR_SIZE, SEEK_SET) || fread(buf, 1, HDR_SIZE, f) != HDR_SIZE) return rc;
    int rc2 = parse_hdr(buf, h);
    if (rc2 == 0) { h->from_tail = 1; return 0; }
    return rc;
}

int mpk_page_count(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    hdrinfo h;
    int rc = read_hdr(f, &h);
    fclose(f);
    return rc ? rc : (int)h.page_count;
}

int mpk_meta_get(const char *path, mpk_meta *m) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    hdrinfo h;
    int rc = read_hdr(f, &h);
    if (rc) { fclose(f); return rc; }
    if (fseek(f, 0, SEEK_END)) { fclose(f); return -2; }
    long sz = ftell(f);
    memset(m, 0, sizeof *m);
    m->version = h.ver;
    m->flags = h.flags;
    m->page_count = h.page_count;
    m->file_size = (uint64_t)sz;
    m->src_size = h.src_size;
    uint32_t nl = h.src_name_len < 255 ? h.src_name_len : 255;
    if (nl) {
        if (fseek(f, HDR_SIZE, SEEK_SET) == 0 && fread(m->src_name, 1, nl, f) == nl) m->src_name[nl] = 0;
    }
    fclose(f);
    return 0;
}

/* 读一条索引项：主索引读失败就走备份索引 */
static int read_entry(FILE *f, hdrinfo *hi, uint32_t idx, uint8_t *ent, uint32_t esz, int force_bak) {
    uint64_t at = hi->index_off + 16 + (uint64_t)esz * idx;
    if (!force_bak && fseek(f, (long)at, SEEK_SET) == 0 && fread(ent, 1, esz, f) == esz) {
        /* 索引项本身可能被改坏但长度合法：看页号是否落在合理范围 */
        uint32_t pid = get32(ent);
        if (pid < hi->page_count || hi->page_count == 0) return 0;
    }
    if (hi->bak_off && hi->bak_len >= 16 + (uint64_t)esz * (idx + 1)) {
        at = hi->bak_off + 16 + (uint64_t)esz * idx;
        if (fseek(f, (long)at, SEEK_SET) == 0 && fread(ent, 1, esz, f) == esz) return 0;
    }
    if (!force_bak) {   /* 没有备份就退回主索引 */
        at = hi->index_off + 16 + (uint64_t)esz * idx;
        if (fseek(f, (long)at, SEEK_SET) == 0 && fread(ent, 1, esz, f) == esz) return 0;
    }
    return -2;
}

int mpk_index_entry(const char *path, uint32_t idx, mpk_entry *e) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    hdrinfo hi;
    int rc = read_hdr(f, &hi);
    if (rc) { fclose(f); return rc; }
    if (idx >= hi.page_count) { fclose(f); return -5; }
    uint32_t esz = (hi.flags & MPK_FLAG_PAGE_SHA) ? ENTRY_SHA : ENTRY_BASE;
    uint8_t ent[ENTRY_SHA];
    if (read_entry(f, &hi, idx, ent, esz, 0)) { fclose(f); return -2; }
    fclose(f);
    memset(e, 0, sizeof *e);
    e->page_id = get32(ent);
    e->width = get32(ent + 4);
    e->height = get32(ent + 8);
    e->dpi = get16(ent + 12);
    e->codec = ent[14];
    e->cs = ent[15];
    e->len = get64(ent + 24);
    e->data = NULL;
    return 0;
}

int mpk_read_page(const char *path, uint32_t idx, void **out, uint64_t *len,
                  uint32_t *w, uint32_t *h, uint8_t *codec, uint8_t *cs,
                  uint16_t *dpi, uint32_t *page_id) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    hdrinfo hi;
    int rc = read_hdr(f, &hi);
    if (rc) { fclose(f); return rc; }
    if (idx >= hi.page_count) { fclose(f); return -5; }
    uint32_t esz = (hi.flags & MPK_FLAG_PAGE_SHA) ? ENTRY_SHA : ENTRY_BASE;
    uint8_t ent[ENTRY_SHA];
    if (read_entry(f, &hi, idx, ent, esz, 0)) { fclose(f); return -2; }
    uint32_t pid = get32(ent);
    uint32_t ww = get32(ent + 4), hh = get32(ent + 8);
    uint16_t dp = get16(ent + 12);
    uint8_t cd = ent[14], csp = ent[15];
    uint64_t boff = get64(ent + 16), blen = get64(ent + 24);
    if (boff + blen > hi.payload_len) { fclose(f); return -6; }
    void *buf = malloc((size_t)blen ? (size_t)blen : 1);
    if (!buf) { fclose(f); return -3; }
    if (fseek(f, (long)(hi.payload_off + boff), SEEK_SET) || fread(buf, 1, (size_t)blen, f) != blen) {
        free(buf); fclose(f); return -2;
    }
    /* 页 CRC 不符说明索引项被改坏：换成备份索引里的那一份重取 */
    {
        uint32_t crc = get32(ent + 32);
        if (crc && mpk_crc32(0, buf, (size_t)blen) != crc && hi.bak_off) {
            uint8_t ent2[ENTRY_SHA];
            if (read_entry(f, &hi, idx, ent2, esz, 1) == 0) {
                uint64_t bo2 = get64(ent2 + 16), bl2 = get64(ent2 + 24);
                if (bo2 + bl2 <= hi.payload_len &&
                    fseek(f, (long)(hi.payload_off + bo2), SEEK_SET) == 0 &&
                    fread(buf, 1, (size_t)bl2, f) == bl2) {
                    pid = get32(ent2); ww = get32(ent2 + 4); hh = get32(ent2 + 8);
                    dp = get16(ent2 + 12); cd = ent2[14]; csp = ent2[15]; blen = bl2;
                }
            }
        }
    }
    fclose(f);
    if (out) *out = buf;
    if (len) *len = blen;
    if (w) *w = ww;
    if (h) *h = hh;
    if (codec) *codec = cd;
    if (cs) *cs = csp;
    if (dpi) *dpi = dp;
    if (page_id) *page_id = pid;
    return 0;
}

void mpk_writer_set_fps_milli(mpk_writer *w, uint32_t milli) { if (w) w->fps_milli = milli; }

uint32_t mpk_video_fps_milli(const char *path) {
    FILE *f = path ? fopen(path, "rb") : NULL;
    if (!f) return 0;
    uint8_t b[HDR_SIZE];
    uint32_t v = 0;
    if (fread(b, 1, HDR_SIZE, f) == HDR_SIZE && !memcmp(b, MPK_MAGIC, 4)) v = get32(b + 56);
    fclose(f);
    return v;
}

int mpk_is_video(const char *path) {
    FILE *f = path ? fopen(path, "rb") : NULL;
    if (!f) return 0;
    uint8_t b[HDR_SIZE];
    int v = 0;
    if (fread(b, 1, HDR_SIZE, f) == HDR_SIZE && !memcmp(b, MPK_MAGIC, 4)) {
        uint16_t fl = get16(b + 6);
        v = (fl & MPK_FLAG_VIDEO) ? 1 : 0;
    }
    fclose(f);
    return v;
}

void mpk_free(void *p) { free(p); }

/* ---------------- 校验 ---------------- */
int mpk_verify(const char *path, int level, char *rep, size_t cap) {
    size_t used = 0;
    int bad = 0;
#define SAY(...) do { if (rep && used < cap) { int n_ = snprintf(rep + used, cap - used, __VA_ARGS__); if (n_ > 0) used += (size_t)n_; } } while (0)

    FILE *f = fopen(path, "rb");
    if (!f) { SAY("FATAL 无法打开: %s\n", path); return -1; }
    if (fseek(f, 0, SEEK_END)) { fclose(f); return -1; }
    long fsz = ftell(f);
    if (fsz < HDR_SIZE + FOOT_SIZE) { fclose(f); SAY("FATAL 文件过短\n"); return -1; }

    hdrinfo hi;
    int rc = read_hdr(f, &hi);
    if (rc) { fclose(f); SAY("FAIL 头部: rc=%d\n", rc); return 1; }
    if (hi.from_tail) SAY("WARN 主头部损坏，已改用文件尾部头副本（数据仍可完整读出）\n");
    SAY("OK   头部 magic/version/crc32 (v%u, %u 页)\n", hi.ver, hi.page_count);

    long foot_at = fsz - HDR_SIZE - FOOT_SIZE;   /* 尾部头副本之前 */
    uint8_t foot[FOOT_SIZE];
    if (foot_at < HDR_SIZE || fseek(f, foot_at, SEEK_SET) || fread(foot, 1, FOOT_SIZE, f) != FOOT_SIZE) { fclose(f); return 1; }
    if (memcmp(foot, MPK_TRAIL_MAGIC, 4) != 0) { SAY("FAIL 尾部魔数\n"); fclose(f); return ++bad + 1; }
    uint64_t idx_off = get64(foot + 4), idx_len = get64(foot + 12);
    uint32_t pc = get32(foot + 20), icrc = get32(foot + 24);
    uint64_t total = get64(foot + 28);
    uint32_t fcrc = get32(foot + 36);
    if (fcrc && mpk_crc32(0, foot, 36) != fcrc) { SAY("FAIL 尾部 CRC\n"); bad++; }
    else SAY("OK   尾部索引指针/CRC\n");
    if (total != (uint64_t)fsz) { SAY("WARN 记录长度 %llu != 实际 %ld（可能被截断）\n", (unsigned long long)total, fsz); bad++; }
    if (idx_off + idx_len > (uint64_t)fsz || hi.index_off != idx_off || hi.index_len != idx_len) {
        SAY("FAIL 索引区越界或与头部不一致\n"); fclose(f); return bad + 1;
    }
    if (hi.page_count != pc) { SAY("FAIL 页数不一致\n"); bad++; }

    if (level >= 2) {
        uint8_t *idx = (uint8_t *)malloc((size_t)idx_len);
        if (!idx) { fclose(f); return -3; }
        if (fseek(f, (long)idx_off, SEEK_SET) || fread(idx, 1, (size_t)idx_len, f) != idx_len) {
            free(idx); fclose(f); SAY("FAIL 索引读取\n"); return bad + 1;
        }
        if (memcmp(idx, "MPKI", 4) != 0 || (icrc && mpk_crc32(0, idx, (size_t)idx_len) != icrc)) {
            /* 主索引坏了，换备份索引 */
            if (hi.bak_off && hi.bak_len == idx_len &&
                fseek(f, (long)hi.bak_off, SEEK_SET) == 0 &&
                fread(idx, 1, (size_t)idx_len, f) == idx_len &&
                memcmp(idx, "MPKI", 4) == 0 &&
                (!icrc || mpk_crc32(0, idx, (size_t)idx_len) == icrc)) {
                SAY("WARN 主索引损坏，已改用备份索引（内容无损）\n");
            } else {
                SAY("FAIL 索引魔数或 CRC32（主备均不可用）\n"); free(idx); fclose(f); return bad + 1;
            }
        } else SAY("OK   索引表 CRC32（主备双份）\n");
        uint32_t esz = get32(idx + 12);
        if (esz != ENTRY_BASE && esz != ENTRY_SHA) { SAY("FAIL 索引项长度非法\n"); free(idx); fclose(f); return bad + 1; }
        if (16 + (uint64_t)esz * pc != idx_len) { SAY("FAIL 索引长度与页数不符\n"); bad++; }

        if (level >= 3) {
            uint64_t checked = 0, bytes = 0;
            uint8_t *blob = NULL;
            {
                /* 分块校验：几 GB 的页也不再整块 malloc（手机校验大视频不会 OOM） */
                const size_t CH = 1u << 20;
                uint8_t *buf = (uint8_t *)malloc(CH);
                if (!buf) { free(idx); fclose(f); return -3; }
                for (uint32_t i = 0; i < pc; i++) {
                    uint8_t *p = idx + 16 + (uint64_t)esz * i;
                    uint64_t boff = get64(p + 16), blen = get64(p + 24);
                    uint32_t crc = get32(p + 32);
                    if (boff + blen > hi.payload_len) { SAY("FAIL 第 %u 页越界\n", i); bad++; continue; }
                    if (fseek(f, (long)(hi.payload_off + boff), SEEK_SET)) { SAY("FAIL 第 %u 页读取\n", i); bad++; continue; }
                    uint32_t c = 0;
                    void *ctxp = NULL;
                    if (level >= 4 && esz == ENTRY_SHA) { ctxp = malloc(SHA_CTX_BYTES); if (ctxp) mpk_sha256_init(ctxp); }
                    uint64_t left = blen;
                    int ioerr = 0;
                    while (left) {
                        size_t want = left < CH ? (size_t)left : CH;
                        if (fread(buf, 1, want, f) != want) { ioerr = 1; break; }
                        c = mpk_crc32(c, buf, want);
                        if (ctxp) mpk_sha256_update(ctxp, buf, want);
                        left -= want;
                    }
                    if (ioerr) { if (ctxp) free(ctxp); SAY("FAIL 第 %u 页读取\n", i); bad++; continue; }
                    if (c != crc) { SAY("FAIL 第 %u 页 CRC32\n", i); bad++; }
                    else checked++;
                    bytes += blen;
                    if (ctxp) {
                        uint8_t sh[32];
                        mpk_sha256_final(ctxp, sh);
                        free(ctxp);
                        if (memcmp(sh, p + 40, 32) != 0) { SAY("FAIL 第 %u 页 SHA-256\n", i); bad++; }
                    }
                }
                free(buf);
            }
            SAY("%s 逐页 CRC32 校验：%llu/%u 页，%llu 字节\n", bad ? "FAIL" : "OK  ",
                (unsigned long long)checked, pc, (unsigned long long)bytes);
        }
        free(idx);
    }

    if (level >= 4) {
        uint8_t sha[32];
        void *ctx = malloc(SHA_CTX_BYTES);
        if (ctx) {
            mpk_sha256_init(ctx);
            uint8_t buf[65536];
            if (fseek(f, 0, SEEK_SET) == 0) {
                uint64_t left = total, at = 0;
                while (left) {
                    size_t want = left > sizeof(buf) ? sizeof(buf) : (size_t)left;
                    size_t got = fread(buf, 1, want, f);
                    if (!got) break;
                    mpk_sha_zero_hdr(buf, at, got, total);
                    mpk_sha256_update(ctx, buf, got);
                    at += got; left -= got;
                }
            }
            mpk_sha256_final(ctx, sha);
            free(ctx);
            if (memcmp(sha, hi.file_sha, 32) != 0) { SAY("FAIL 全文件 SHA-256 不符\n"); bad++; }
            else {
                SAY("OK   全文件 SHA-256: ");
                for (int i = 0; i < 32; i++) SAY("%02x", sha[i]);
                SAY("\n");
            }
        }
    }
    fclose(f);
    SAY(bad ? "结果：%d 项失败\n" : "结果：全部通过\n", bad);
    return bad;
}

/* 流式导出单页到文件：几 GB 的直通视频导出时内存恒定 */
int mpk_extract_page_file(const char *path, uint32_t idx, const char *out, uint64_t *len_out) {
    FILE *f = fopen(path, "rb");
    if (!f) return -11;
    hdrinfo hi;
    if (read_hdr(f, &hi)) { fclose(f); return -1; }
    if (idx >= hi.page_count) { fclose(f); return -5; }
    uint32_t esz = (hi.flags & MPK_FLAG_PAGE_SHA) ? ENTRY_SHA : ENTRY_BASE;
    uint8_t ent[ENTRY_SHA];
    if (read_entry(f, &hi, idx, ent, esz, 0)) { fclose(f); return -2; }
    uint64_t boff = get64(ent + 16), blen = get64(ent + 24);
    uint32_t crc = get32(ent + 32);
    if (boff + blen > hi.payload_len) { fclose(f); return -6; }
    const size_t CH = 1u << 20;
    uint8_t *buf = (uint8_t *)malloc(CH);
    FILE *o = NULL;
    int pass, rc = 0;
    for (pass = 0; pass < 2; pass++) {
        if (!buf) { rc = -3; break; }
        o = fopen(out, "wb");
        if (!o) { rc = -12; break; }
        if (fseek(f, (long)(hi.payload_off + boff), SEEK_SET)) { rc = -2; break; }
        uint32_t c = 0; uint64_t left = blen; rc = 0;
        while (left) {
            size_t want = left < CH ? (size_t)left : CH;
            if (fread(buf, 1, want, f) != want) { rc = -2; break; }
            if (fwrite(buf, 1, want, o) != want) { rc = -12; break; }
            c = mpk_crc32(c, buf, want);
            left -= want;
        }
        fclose(o); o = NULL;
        if (rc) break;
        if (crc && c != crc) {
            /* 索引项被改坏：改用备份索引重试一次 */
            if (pass == 0 && hi.bak_off) {
                uint8_t ent2[ENTRY_SHA];
                if (read_entry(f, &hi, idx, ent2, esz, 1) == 0) {
                    uint64_t bo2 = get64(ent2 + 16), bl2 = get64(ent2 + 24);
                    if (bo2 + bl2 <= hi.payload_len) { boff = bo2; blen = bl2; crc = get32(ent2 + 32); continue; }
                }
            }
            rc = -7;
        }
        break;
    }
    if (o) fclose(o);
    free(buf);
    fclose(f);
    if (!rc && len_out) *len_out = blen;
    return rc;
}

int mpk_page_rgb(const char *path, int idx, mpk_img *out) {
    if (!out) return -1;
    memset(out, 0, sizeof *out);
    void *data = NULL; uint64_t len = 0; uint32_t w = 0, h = 0; uint8_t codec = 0, cs = 0;
    uint16_t dpi = 0; uint32_t pid = 0;
    if (mpk_read_page(path, idx, &data, &len, &w, &h, &codec, &cs, &dpi, &pid)) return -1;
    if (codec == MPK_CODEC_JPEG) {
        int rc = mpk_jpeg_decode(data, len, out);
        mpk_free(data);
        return rc;
    }
    if (codec == MPK_CODEC_DEFLATE) {
        int nc = (cs == MPK_CS_RGB) ? 3 : 1;
        uint8_t *raw = NULL; size_t rlen = 0;
        int rc = mpk_inflate(data, (size_t)len, &raw, &rlen, 1);
        mpk_free(data);
        if (rc) return -1;
        if (rlen < (size_t)w * h * nc) { free(raw); return -1; }
        out->w = (int)w; out->h = (int)h;
        out->pix = (uint8_t *)malloc((size_t)w * h * 3);
        if (!out->pix) { free(raw); return -3; }
        if (nc == 3) memcpy(out->pix, raw, (size_t)w * h * 3);
        else for (size_t i = 0, n = (size_t)w * h; i < n; i++) {
            uint8_t v = raw[i];
            out->pix[i * 3] = out->pix[i * 3 + 1] = out->pix[i * 3 + 2] = v;
        }
        free(raw);
        return 0;
    }
    mpk_free(data);
    return -2;
}

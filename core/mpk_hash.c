/* MPK 哈希：CRC32(IEEE) + SHA-256，纯 C，无依赖 */
#include "mpk_core.h"
#include <string.h>
#include <stdlib.h>
#if defined(__aarch64__)
#include <sys/auxv.h>
#endif

/* ---------- CRC32 ---------- */
/* slice-by-8：8 张 256 项表，一次吃 8 字节，比逐字节查表快 3~4 倍 */
static uint32_t crc_tab[8][256];
static int crc_ready = 0;

static void crc_init(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        crc_tab[0][i] = c;
    }
    for (int t = 1; t < 8; t++)
        for (int i = 0; i < 256; i++)
            crc_tab[t][i] = (crc_tab[t - 1][i] >> 8) ^ crc_tab[0][crc_tab[t - 1][i] & 0xFF];
    crc_ready = 1;
}

uint32_t mpk_crc32(uint32_t seed, const void *buf, size_t len) {
    if (!crc_ready) crc_init();
    const uint8_t *p = (const uint8_t *)buf;
    uint32_t c = seed ^ 0xFFFFFFFFu;
    while (len >= 8) {
        uint32_t lo;
        __builtin_memcpy(&lo, p, 4);
        c ^= lo;
        c = crc_tab[7][c & 0xFF] ^ crc_tab[6][(c >> 8) & 0xFF] ^
            crc_tab[5][(c >> 16) & 0xFF] ^ crc_tab[4][(c >> 24) & 0xFF] ^
            crc_tab[3][p[4]] ^ crc_tab[2][p[5]] ^ crc_tab[1][p[6]] ^ crc_tab[0][p[7]];
        p += 8; len -= 8;
    }
    while (len--) c = crc_tab[0][(c ^ *p++) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

/* ---------- SHA-256 ---------- */
typedef struct {
    uint32_t h[8];
    uint64_t bits;
    uint8_t  buf[64];
    size_t   blen;
} sha_ctx;

static const uint32_t K[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
};

#define ROR(x,n) (((x) >> (n)) | ((x) << (32 - (n))))

#define $s0(x) (ROR((x),7) ^ ROR((x),18) ^ ((x) >> 3))
#define $s1(x) (ROR((x),17) ^ ROR((x),19) ^ ((x) >> 10))
#define STEPS0(x) (ROR((x),6) ^ ROR((x),11) ^ ROR((x),25))
#define STEPS1(x) (ROR((x),2) ^ ROR((x),13) ^ ROR((x),22))
/* 一轮，无状态拷贝：更新 D 与 H */
#define STEP(i, A,B,C,D,E,F,G,H) do { \
        uint32_t wv_ = WV(i); \
        uint32_t t1_ = (H) + STEPS0(E) + (((E) & (F)) ^ (~(E) & (G))) + K[i] + wv_; \
        uint32_t t2_ = STEPS1(A) + (((A) & (B)) ^ ((A) & (C)) ^ ((B) & (C))); \
        (D) += t1_; (H) = t1_ + t2_; \
    } while (0)
#define WV(i) (((i) < 16) ? w[i] : (w[(i) & 15] += $s0(w[(((i) + 1) & 15)]) + w[(((i) + 9) & 15)] + $s1(w[(((i) + 14) & 15)])))

static void sha_block(sha_ctx *c, const uint8_t *p) {
    uint32_t w[16];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)p[i*4] << 24) | ((uint32_t)p[i*4+1] << 16) | ((uint32_t)p[i*4+2] << 8) | p[i*4+3];
    uint32_t a=c->h[0], b=c->h[1], cc=c->h[2], d=c->h[3];
    uint32_t e=c->h[4], f=c->h[5], g=c->h[6], h=c->h[7];
    STEP(0, a,b,cc,d,e,f,g,h);
    STEP(1, h,a,b,cc,d,e,f,g);
    STEP(2, g,h,a,b,cc,d,e,f);
    STEP(3, f,g,h,a,b,cc,d,e);
    STEP(4, e,f,g,h,a,b,cc,d);
    STEP(5, d,e,f,g,h,a,b,cc);
    STEP(6, cc,d,e,f,g,h,a,b);
    STEP(7, b,cc,d,e,f,g,h,a);
    STEP(8, a,b,cc,d,e,f,g,h);
    STEP(9, h,a,b,cc,d,e,f,g);
    STEP(10, g,h,a,b,cc,d,e,f);
    STEP(11, f,g,h,a,b,cc,d,e);
    STEP(12, e,f,g,h,a,b,cc,d);
    STEP(13, d,e,f,g,h,a,b,cc);
    STEP(14, cc,d,e,f,g,h,a,b);
    STEP(15, b,cc,d,e,f,g,h,a);
    STEP(16, a,b,cc,d,e,f,g,h);
    STEP(17, h,a,b,cc,d,e,f,g);
    STEP(18, g,h,a,b,cc,d,e,f);
    STEP(19, f,g,h,a,b,cc,d,e);
    STEP(20, e,f,g,h,a,b,cc,d);
    STEP(21, d,e,f,g,h,a,b,cc);
    STEP(22, cc,d,e,f,g,h,a,b);
    STEP(23, b,cc,d,e,f,g,h,a);
    STEP(24, a,b,cc,d,e,f,g,h);
    STEP(25, h,a,b,cc,d,e,f,g);
    STEP(26, g,h,a,b,cc,d,e,f);
    STEP(27, f,g,h,a,b,cc,d,e);
    STEP(28, e,f,g,h,a,b,cc,d);
    STEP(29, d,e,f,g,h,a,b,cc);
    STEP(30, cc,d,e,f,g,h,a,b);
    STEP(31, b,cc,d,e,f,g,h,a);
    STEP(32, a,b,cc,d,e,f,g,h);
    STEP(33, h,a,b,cc,d,e,f,g);
    STEP(34, g,h,a,b,cc,d,e,f);
    STEP(35, f,g,h,a,b,cc,d,e);
    STEP(36, e,f,g,h,a,b,cc,d);
    STEP(37, d,e,f,g,h,a,b,cc);
    STEP(38, cc,d,e,f,g,h,a,b);
    STEP(39, b,cc,d,e,f,g,h,a);
    STEP(40, a,b,cc,d,e,f,g,h);
    STEP(41, h,a,b,cc,d,e,f,g);
    STEP(42, g,h,a,b,cc,d,e,f);
    STEP(43, f,g,h,a,b,cc,d,e);
    STEP(44, e,f,g,h,a,b,cc,d);
    STEP(45, d,e,f,g,h,a,b,cc);
    STEP(46, cc,d,e,f,g,h,a,b);
    STEP(47, b,cc,d,e,f,g,h,a);
    STEP(48, a,b,cc,d,e,f,g,h);
    STEP(49, h,a,b,cc,d,e,f,g);
    STEP(50, g,h,a,b,cc,d,e,f);
    STEP(51, f,g,h,a,b,cc,d,e);
    STEP(52, e,f,g,h,a,b,cc,d);
    STEP(53, d,e,f,g,h,a,b,cc);
    STEP(54, cc,d,e,f,g,h,a,b);
    STEP(55, b,cc,d,e,f,g,h,a);
    STEP(56, a,b,cc,d,e,f,g,h);
    STEP(57, h,a,b,cc,d,e,f,g);
    STEP(58, g,h,a,b,cc,d,e,f);
    STEP(59, f,g,h,a,b,cc,d,e);
    STEP(60, e,f,g,h,a,b,cc,d);
    STEP(61, d,e,f,g,h,a,b,cc);
    STEP(62, cc,d,e,f,g,h,a,b);
    STEP(63, b,cc,d,e,f,g,h,a);
    c->h[0]+=a; c->h[1]+=b; c->h[2]+=cc; c->h[3]+=d;
    c->h[4]+=e; c->h[5]+=f; c->h[6]+=g; c->h[7]+=h;
}

static void sha_init(sha_ctx *c);

/* ---------- SHA-256 硬件加速（x86 SHA-NI / ARMv8 SHA2） ----------
   都是标准算法的等价实现，结果与纯 C 逐位一致；开机自检一次，不一致就整段退回纯 C。
   x86：SSE4.1 + SHA 扩展（Haswell 之后），纯 C 163MB/s → 1GB/s 级 */
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>

__attribute__((target("sha,sse4.1")))
static void sha256_x86_blocks(uint32_t h[8], const uint8_t *p, size_t nb) {
    const __m128i MASK = _mm_set_epi64x(0x0c0d0e0f08090a0bULL, 0x0405060700010203ULL);
    /* 状态布局按 Intel 参考：ABEF / CDGH，每对 dword 内部是反的 */
    __m128i TMP = _mm_loadu_si128((const __m128i *)&h[0]);
    __m128i S1  = _mm_loadu_si128((const __m128i *)&h[4]);
    TMP = _mm_shuffle_epi32(TMP, 0xB1);
    S1  = _mm_shuffle_epi32(S1, 0x1B);
    __m128i ABEF = _mm_alignr_epi8(TMP, S1, 8);
    __m128i CDGH = _mm_blend_epi16(S1, TMP, 0xF0);

    for (size_t b = 0; b < nb; b++, p += 64) {
        __m128i m[4];
        for (int i = 0; i < 4; i++)
            m[i] = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(p + 16 * i)), MASK);
        const __m128i AB = ABEF, CD = CDGH;
        __m128i MSG;
#define RND(g) do { \
            MSG = _mm_add_epi32(m[(g) & 3], _mm_loadu_si128((const __m128i *)(const void *)&K[(g) * 4])); \
            CDGH = _mm_sha256rnds2_epu32(CDGH, ABEF, MSG); \
            MSG = _mm_shuffle_epi32(MSG, 0x0E); \
            ABEF = _mm_sha256rnds2_epu32(ABEF, CDGH, MSG); \
        } while (0)
#define MSGX(g) do { \
            __m128i t = _mm_sha256msg1_epu32(m[((g) - 4) & 3], m[((g) - 3) & 3]); \
            t = _mm_add_epi32(t, _mm_alignr_epi8(m[((g) - 1) & 3], m[((g) - 2) & 3], 4)); \
            m[(g) & 3] = _mm_sha256msg2_epu32(t, m[((g) - 1) & 3]); \
        } while (0)
        RND(0); RND(1); RND(2); RND(3);
        MSGX(4);  RND(4);  MSGX(5);  RND(5);  MSGX(6);  RND(6);  MSGX(7);  RND(7);
        MSGX(8);  RND(8);  MSGX(9);  RND(9);  MSGX(10); RND(10); MSGX(11); RND(11);
        MSGX(12); RND(12); MSGX(13); RND(13); MSGX(14); RND(14); MSGX(15); RND(15);
#undef RND
#undef MSGX
        ABEF = _mm_add_epi32(ABEF, AB);
        CDGH = _mm_add_epi32(CDGH, CD);
    }
    TMP = _mm_shuffle_epi32(ABEF, 0x1B);
    CDGH = _mm_shuffle_epi32(CDGH, 0xB1);
    ABEF = _mm_blend_epi16(TMP, CDGH, 0xF0);
    CDGH = _mm_alignr_epi8(CDGH, TMP, 8);
    _mm_storeu_si128((__m128i *)&h[0], ABEF);
    _mm_storeu_si128((__m128i *)&h[4], CDGH);
}
#define HAVE_SHA_X86 1
#elif defined(__aarch64__) && (defined(__GNUC__) || defined(__clang__))
#include <arm_neon.h>

__attribute__((target("sha2")))
static void sha256_arm_blocks(uint32_t h[8], const uint8_t *p, size_t nb) {
    /* ARM 版状态是自然布局：Qd={A,B,C,D}，Qn={E,F,G,H}；sha256h 更新 A-D，sha256h2 更新 E-H */
    uint32x4_t abcd = vld1q_u32(&h[0]);
    uint32x4_t efgh = vld1q_u32(&h[4]);
    for (size_t b = 0; b < nb; b++, p += 64) {
        uint32x4_t m[4];
        for (int i = 0; i < 4; i++)
            m[i] = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + 16 * i)));
        const uint32x4_t a0 = abcd, e0 = efgh;
        for (int g = 0; g < 16; g++) {
            uint32x4_t w;
            if (g < 4) w = m[g];
            else {
                uint32x4_t t = vsha256su0q_u32(m[(g - 4) & 3], m[(g - 3) & 3]);
                w = vsha256su1q_u32(t, m[(g - 2) & 3], m[(g - 1) & 3]);
                m[g & 3] = w;
            }
            uint32x4_t wk = vaddq_u32(w, vld1q_u32(&K[g * 4]));
            abcd = vsha256hq_u32(abcd, efgh, wk);
            efgh = vsha256h2q_u32(efgh, abcd, wk);
        }
        abcd = vaddq_u32(abcd, a0);
        efgh = vaddq_u32(efgh, e0);
    }
    vst1q_u32(&h[0], abcd);
    vst1q_u32(&h[4], efgh);
}
#define HAVE_SHA_ARM 1
#endif

/* 第一次用时自检：拿一个固定块跑硬件版，和纯 C 比状态，不一样就永不用硬件 */
static int sha_hw = -1;
static int sha_hw_ok(void) {
    if (sha_hw >= 0) return sha_hw;
    sha_hw = 0;
    if (getenv("MPK_NOSHA")) return sha_hw;   /* 排查用：强制走纯 C */
    uint8_t blk[64];
    for (int i = 0; i < 64; i++) blk[i] = (uint8_t)(i * 7 + 3);
    sha_ctx a, b;
    sha_init(&a); sha_init(&b);
    for (int i = 0; i < 8; i++) { a.h[i] = b.h[i]; }
#ifdef HAVE_SHA_X86
    if (__builtin_cpu_supports("sha")) {
        sha256_x86_blocks(a.h, blk, 1);
        sha_block(&b, blk);
        if (!memcmp(a.h, b.h, 32)) sha_hw = 1;
    }
#elif defined(HAVE_SHA_ARM)
    {
        unsigned long hc = getauxval(AT_HWCAP);
        if (hc & (1ul << 6)) {          /* HWCAP_SHA2 */
            sha256_arm_blocks(a.h, blk, 1);
            sha_block(&b, blk);
            if (!memcmp(a.h, b.h, 32)) sha_hw = 1;
        }
    }
#endif
    return sha_hw;
}

/* 给 CLI / App 显示用：当前实际生效的哈希引擎 */
const char *mpk_sha_engine_name(void) {
    if (getenv("MPK_NOSHA")) return "C portable (MPK_NOSHA)";
#ifdef HAVE_SHA_X86
    if (__builtin_cpu_supports("sha"))
        return sha_hw_ok() == 1 ? "x86 SHA-NI (hardware)" : "C portable (SHA-NI self-test failed)";
    return "C portable (no SHA-NI on this CPU)";
#elif defined(HAVE_SHA_ARM)
    if (getauxval(AT_HWCAP) & (1ul << 6))
        return sha_hw_ok() == 1 ? "ARMv8 SHA2 (hardware)" : "C portable (SHA2 self-test failed)";
    return "C portable (no SHA2 on this CPU)";
#else
    return sha_hw_ok() == 1 ? "hardware" : "C portable";
#endif
}

/* 批量压缩整块（nb 个 64 字节块，要求 p 已 64 字节对齐无关，硬件版用 loadu） */
static void sha_blocks(sha_ctx *c, const uint8_t *p, size_t nb) {
#ifdef HAVE_SHA_X86
    if (sha_hw_ok() == 1) { sha256_x86_blocks(c->h, p, nb); return; }
#elif defined(HAVE_SHA_ARM)
    if (sha_hw_ok() == 1) { sha256_arm_blocks(c->h, p, nb); return; }
#endif
    for (size_t i = 0; i < nb; i++) sha_block(c, p + i * 64);
}

static void sha_init(sha_ctx *c) {
    static const uint32_t iv[8] = {0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
                                   0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    memcpy(c->h, iv, sizeof(iv));
    c->bits = 0; c->blen = 0;
}

static void sha_update(sha_ctx *c, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    c->bits += (uint64_t)len * 8;
    if (c->blen) {
        size_t n = 64 - c->blen;
        if (n > len) n = len;
        memcpy(c->buf + c->blen, p, n);
        c->blen += n; p += n; len -= n;
        if (c->blen < 64) return;
        sha_block(c, c->buf);
        c->blen = 0;
    }
    if (len >= 64) {
        size_t nb = len / 64;
        sha_blocks(c, p, nb);
        p += nb * 64; len -= nb * 64;
    }
    if (len) { memcpy(c->buf, p, len); c->blen = len; }
}

static void sha_final(sha_ctx *c, uint8_t out[32]) {
    uint64_t bits = c->bits;
    uint8_t pad = 0x80;
    sha_update(c, &pad, 1);
    uint8_t z = 0;
    while (c->blen != 56) sha_update(c, &z, 1);
    uint8_t lb[8];
    for (int i = 0; i < 8; i++) lb[i] = (uint8_t)(bits >> (56 - i*8));
    sha_update(c, lb, 8);
    for (int i = 0; i < 8; i++) {
        out[i*4]   = (uint8_t)(c->h[i] >> 24);
        out[i*4+1] = (uint8_t)(c->h[i] >> 16);
        out[i*4+2] = (uint8_t)(c->h[i] >> 8);
        out[i*4+3] = (uint8_t)(c->h[i]);
    }
}

void mpk_sha256(const void *buf, size_t len, uint8_t out[32]) {
    sha_ctx c; sha_init(&c); sha_update(&c, buf, len); sha_final(&c, out);
}

/* 增量版，容器写入/校验时避免把整个文件读进内存 */
void mpk_sha256_init(void *ctx);
void mpk_sha256_update(void *ctx, const void *p, size_t n);
void mpk_sha256_final(void *ctx, uint8_t out[32]);

void mpk_sha256_init(void *ctx)  { sha_init((sha_ctx *)ctx); }
void mpk_sha256_update(void *ctx, const void *p, size_t n) { sha_update((sha_ctx *)ctx, p, n); }
void mpk_sha256_final(void *ctx, uint8_t out[32]) { sha_final((sha_ctx *)ctx, out); }

/* MPK inflate 实现：puff 风格，规范兼容，无外部依赖 */
#include "mpk_inflate.h"
#include <stdlib.h>
#include <string.h>

#define MAXBITS 15
#define MAXLCODES 286
#define MAXDCODES 30
#define FIXLCODES 288

typedef struct {
    const uint8_t *in;
    size_t inlen, incnt;
    uint32_t bitbuf;
    int bitcnt;
    uint8_t *out;
    size_t outlen, outcap;
    int err;
} state;

static int bits(state *s, int need) {
    uint32_t val = s->bitbuf;
    while (s->bitcnt < need) {
        if (s->incnt >= s->inlen) { s->err = 1; return 0; }
        val |= (uint32_t)s->in[s->incnt++] << s->bitcnt;
        s->bitcnt += 8;
    }
    s->bitbuf = val >> need;
    s->bitcnt -= need;
    return (int)(val & ((1u << need) - 1));
}

typedef struct {
    short *count;
    short *symbol;
} huffman;

static int out_put(state *s, uint8_t b) {
    if (s->outlen >= s->outcap) {
        size_t nc = s->outcap ? s->outcap * 2 : (1u << 16);
        uint8_t *n = (uint8_t *)realloc(s->out, nc);
        if (!n) { s->err = 2; return -1; }
        s->out = n; s->outcap = nc;
    }
    s->out[s->outlen++] = b;
    return 0;
}

static int decode(state *s, const huffman *h) {
    int code = 0, first = 0, index = 0, len;
    for (len = 1; len <= MAXBITS; len++) {
        code |= bits(s, 1);
        if (s->err) return -1;
        int count = h->count[len];
        if (code - count < first) return h->symbol[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    s->err = 3;
    return -1;
}

static int construct(huffman *h, const short *length, int n) {
    short offs[MAXBITS + 1];
    for (int len = 0; len <= MAXBITS; len++) h->count[len] = 0;
    for (int sym = 0; sym < n; sym++) h->count[length[sym]]++;
    if (h->count[0] == n) return 0;
    int left = 1;
    for (int len = 1; len <= MAXBITS; len++) {
        left <<= 1;
        left -= h->count[len];
        if (left < 0) return left;
    }
    offs[1] = 0;
    for (int len = 1; len < MAXBITS; len++) offs[len + 1] = offs[len] + h->count[len];
    for (int sym = 0; sym < n; sym++)
        if (length[sym] != 0) h->symbol[offs[length[sym]]++] = (short)sym;
    return left;
}

static int codes(state *s, const huffman *lencode, const huffman *distcode) {
    static const short lbase[29] = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
    static const short lext[29]  = {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
    static const short dbase[30] = {1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577};
    static const short dext[30]  = {0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};
    int symbol;
    do {
        symbol = decode(s, lencode);
        if (symbol < 0) return -1;
        if (symbol < 256) {
            if (out_put(s, (uint8_t)symbol)) return -1;
        } else if (symbol == 256) {
            return 0;
        } else {
            symbol -= 257;
            if (symbol >= 29) { s->err = 4; return -1; }
            int len = lbase[symbol] + bits(s, lext[symbol]);
            if (s->err) return -1;
            symbol = decode(s, distcode);
            if (symbol < 0 || symbol >= 30) { s->err = 5; return -1; }
            size_t dist = (size_t)dbase[symbol] + (size_t)bits(s, dext[symbol]);
            if (s->err) return -1;
            if (dist > s->outlen) { s->err = 6; return -1; }
            size_t from = s->outlen - dist;
            for (int i = 0; i < len; i++) {
                uint8_t b = s->out[from + i];
                if (out_put(s, b)) return -1;
            }
        }
    } while (1);
}

static int stored(state *s) {
    s->bitbuf = 0; s->bitcnt = 0;
    if (s->incnt + 4 > s->inlen) return -1;
    unsigned len = s->in[s->incnt] | (s->in[s->incnt + 1] << 8);
    unsigned nlen = s->in[s->incnt + 2] | (s->in[s->incnt + 3] << 8);
    s->incnt += 4;
    if (len != (~nlen & 0xffff)) { s->err = 7; return -1; }
    if (s->incnt + len > s->inlen) { s->err = 8; return -1; }
    for (unsigned i = 0; i < len; i++) if (out_put(s, s->in[s->incnt + i])) return -1;
    s->incnt += len;
    return 0;
}

static int fixed(state *s) {
    static short lencnt[MAXBITS + 1], lensym[FIXLCODES];
    static short distcnt[MAXBITS + 1], distsym[MAXDCODES];
    static huffman lencode = {lencnt, lensym}, distcode = {distcnt, distsym};
    static int built = 0;
    if (!built) {
        short lengths[FIXLCODES];
        int sym = 0;
        for (; sym < 144; sym++) lengths[sym] = 8;
        for (; sym < 256; sym++) lengths[sym] = 9;
        for (; sym < 280; sym++) lengths[sym] = 7;
        for (; sym < FIXLCODES; sym++) lengths[sym] = 8;
        construct(&lencode, lengths, FIXLCODES);
        for (sym = 0; sym < MAXDCODES; sym++) lengths[sym] = 5;
        construct(&distcode, lengths, MAXDCODES);
        built = 1;
    }
    return codes(s, &lencode, &distcode);
}

static int dynamic(state *s) {
    short lengths[MAXLCODES + MAXDCODES];
    static short lencnt[MAXBITS + 1], lensym[MAXLCODES];
    static short distcnt[MAXBITS + 1], distsym[MAXDCODES];
    static huffman lencode = {lencnt, lensym}, distcode = {distcnt, distsym};
    static const short order[19] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};

    int nlen = bits(s, 5); if (s->err) return -1;
    int ndist = bits(s, 5); if (s->err) return -1;
    int ncode = bits(s, 4); if (s->err) return -1;
    nlen += 257; ndist += 1; ncode += 4;
    if (nlen > MAXLCODES || ndist > MAXDCODES) { s->err = 9; return -1; }

    int index;
    for (index = 0; index < ncode; index++) lengths[order[index]] = (short)bits(s, 3);
    if (s->err) return -1;
    for (; index < 19; index++) lengths[order[index]] = 0;
    if (construct(&lencode, lengths, 19) != 0) { s->err = 10; return -1; }

    index = 0;
    while (index < nlen + ndist) {
        int symbol = decode(s, &lencode);
        if (symbol < 0) return -1;
        if (symbol < 16) {
            lengths[index++] = (short)symbol;
        } else {
            short len = 0;
            if (symbol == 16) {
                if (index == 0) { s->err = 11; return -1; }
                len = lengths[index - 1];
                symbol = 3 + bits(s, 2);
            } else if (symbol == 17) symbol = 3 + bits(s, 3);
            else symbol = 11 + bits(s, 7);
            if (s->err) return -1;
            if (index + symbol > nlen + ndist) { s->err = 12; return -1; }
            while (symbol--) lengths[index++] = len;
        }
    }
    if (lengths[256] == 0) { s->err = 13; return -1; }
    int err = construct(&lencode, lengths, nlen);
    if (err && (err < 0 || nlen != lencode.count[0] + lencode.count[1])) { s->err = 14; return -1; }
    err = construct(&distcode, lengths + nlen, ndist);
    if (err && (err < 0 || ndist != distcode.count[0] + distcode.count[1])) { s->err = 15; return -1; }
    return codes(s, &lencode, &distcode);
}

int mpk_inflate(const void *src, size_t slen, uint8_t **out, size_t *outlen, int auto_zlib) {
    state s;
    memset(&s, 0, sizeof(s));
    s.in = (const uint8_t *)src;
    s.inlen = slen;
    int last, type, rc = 0;

    if (auto_zlib && slen >= 2) {
        unsigned cmf = s.in[0], flg = s.in[1];
        if ((cmf & 0x0f) == 8 && ((cmf << 8) | flg) % 31 == 0) {
            if (flg & 0x20) return -1; /* preset dict 不支持 */
            s.incnt = 2;
        }
    }

    do {
        last = bits(&s, 1);
        type = bits(&s, 2);
        if (s.err) { rc = -1; break; }
        if (type == 0) rc = stored(&s);
        else if (type == 1) rc = fixed(&s);
        else if (type == 2) rc = dynamic(&s);
        else { s.err = 16; rc = -1; }
        if (s.err) rc = -1;
    } while (!last && rc == 0);

    if (rc == 0) {
        *out = s.out;
        *outlen = s.outlen;
        return 0;
    }
    free(s.out);
    return -1;
}

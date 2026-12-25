/* MPK PDF 解析实现：对象扫描修复 + ObjStm + 页树 + 整页图像抽取。
   不解析 xref（对损坏/线性化文件更稳），只在需要时按对象号回查。 */
#include "mpk_pdf.h"
#include "mpk_inflate.h"
#include <stdio.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

typedef enum { T_NULL, T_BOOL, T_INT, T_REAL, T_NAME, T_STR, T_ARR, T_DICT, T_REF, T_STREAM } ptype;

typedef struct pobj pobj;
struct pobj {
    ptype t;
    int64_t i;
    double  r;
    char   *s;      /* name / string 数据 */
    size_t  slen;
    pobj  **arr;    /* 数组元素或字典值 */
    char  **keys;   /* 字典键（不含 '/'） */
    size_t *klens;
    int     n;
    int     num, gen;
    pobj   *dict;   /* stream 的字典 */
    const uint8_t *data;
    size_t  dlen;
};

typedef struct {
    int     num, gen;
    int64_t off;         /* 顶层对象偏移，-1 表示在对象流内 */
    pobj   *obj;         /* 已解析缓存 */
    int     parsed;
    int     is_objstm;   /* 在对象流里：父对象号与序号 */
    int     parent, idx;
    int     used;
} onode;

struct mpk_pdf {
    uint8_t *buf;
    size_t   len;
    void   **ak;          /* 分配追踪，close 时统一释放 */
    int      an, acap;
    onode   *tab;
    int      tcap, tn;
    /* 页列表 */
    int     *page_obj;     /* 页对象号 */
    int      npages;
    int      page_cap;     /* 页数组容量，按需倍增 */
    int     *seen;         /* 遍历页树时已进过的 Pages 节点对象号，防环形/菱形结构把页数吹爆 */
    int      nseen, scen;
    int      scanned;
    int      mapped;       /* buf 来自 mmap */
    int      an_base;      /* 打开阶段结束时的分配数，之后为每页临时区 */
    int     *base_objs;    /* 打开阶段已解析的常驻对象号，reset 时不清它们的缓存 */
    int      nbase;
    int      max_dim;      /* >0 时让 JPEG 解码在 DCT 域直接降到 1/2 */
    int     *tmp_tab;      /* reset 时要作废解析缓存的临时对象（避免每次遍历全表） */
    int      ntmp, tmpcap;
};

/* ---------------- 词法 ---------------- */
typedef struct { const uint8_t *p, *end; } cur;

static int is_delim(uint8_t c) {
    return c == 0 || c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' ||
           c == '(' || c == ')' || c == '<' || c == '>' || c == '[' || c == ']' ||
           c == '{' || c == '}' || c == '/' || c == '%';
}

static void skip_ws(cur *c) {
    while (c->p < c->end) {
        uint8_t ch = *c->p;
        if (ch == '%') { while (c->p < c->end && *c->p != '\n' && *c->p != '\r') c->p++; }
        else if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\f' || ch == 0) c->p++;
        else break;
    }
}

static void *ta_alloc(struct mpk_pdf *d, size_t n) {
    void *p = calloc(1, n ? n : 1);
    if (!p) return NULL;
    if (d->an == d->acap) {
        int nc = d->acap ? d->acap * 2 : 256;
        void **nn = (void **)realloc(d->ak, sizeof(void *) * (size_t)nc);
        if (!nn) { free(p); return NULL; }
        d->ak = nn; d->acap = nc;
    }
    d->ak[d->an++] = p;
    return p;
}

static void *ta_realloc(struct mpk_pdf *d, void *p, size_t n) {
    for (int i = 0; i < d->an; i++) {
        if (d->ak[i] == p) {
            void *np = realloc(p, n ? n : 1);
            if (!np) return NULL;
            d->ak[i] = np;
            return np;
        }
    }
    return NULL;
}

static pobj *new_obj(struct mpk_pdf *d) {
    return (pobj *)ta_alloc(d, sizeof(pobj));
}

static pobj *parse_obj(struct mpk_pdf *d, cur *c, int depth);

static char *dup_mem(struct mpk_pdf *d, const uint8_t *p, size_t n) {
    char *s = (char *)ta_alloc(d, n + 1);
    if (!s) return NULL;
    memcpy(s, p, n);
    s[n] = 0;
    return s;
}

/* 十六进制 <...> 与 #xx 名称转义 */
static int hexval(int ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

static pobj *parse_dict(struct mpk_pdf *d, cur *c, int depth) {
    pobj *o = new_obj(d);
    o->t = T_DICT;
    int cap = 0;
    for (;;) {
        skip_ws(c);
        if (c->p >= c->end) break;
        if (*c->p == '>' && c->p + 1 < c->end && c->p[1] == '>') { c->p += 2; break; }
        if (*c->p != '/') { c->p++; continue; }
        c->p++;
        const uint8_t *ks = c->p;
        while (c->p < c->end && !is_delim(*c->p)) c->p++;
        size_t klen = (size_t)(c->p - ks);
        skip_ws(c);
        pobj *v = parse_obj(d, c, depth + 1);
        if (!v) break;
        if (o->n + 1 > cap) {
            cap = cap ? cap * 2 : 16;
            pobj **na = (pobj **)ta_alloc(d, sizeof(pobj *) * (size_t)cap);
            char **nk = (char **)ta_alloc(d, sizeof(char *) * (size_t)cap);
            size_t *nl = (size_t *)ta_alloc(d, sizeof(size_t) * (size_t)cap);
            if (na && nk && nl) {
                if (o->n) {
                    memcpy(na, o->arr, sizeof(pobj *) * (size_t)o->n);
                    memcpy(nk, o->keys, sizeof(char *) * (size_t)o->n);
                    memcpy(nl, o->klens, sizeof(size_t) * (size_t)o->n);
                }
                o->arr = na; o->keys = nk; o->klens = nl;
            }
        }
        o->keys[o->n] = dup_mem(d, ks, klen);
        o->klens[o->n] = klen;
        o->arr[o->n] = v;
        o->n++;
    }
    return o;
}

static pobj *parse_obj(struct mpk_pdf *d, cur *c, int depth) {
    if (depth > 40) return NULL;
    skip_ws(c);
    if (c->p >= c->end) return NULL;
    uint8_t ch = *c->p;

    if (ch == '/') {
        c->p++;
        const uint8_t *s = c->p;
        while (c->p < c->end && !is_delim(*c->p)) c->p++;
        size_t raw = (size_t)(c->p - s);
        char *name = (char *)ta_alloc(d, raw + 1);
        size_t k = 0;
        for (size_t j = 0; j < raw; j++) {
            if (s[j] == '#' && j + 2 < raw) {
                int h1 = hexval(s[j + 1]), h2 = hexval(s[j + 2]);
                if (h1 >= 0 && h2 >= 0) { name[k++] = (char)(h1 * 16 + h2); j += 2; continue; }
            }
            name[k++] = (char)s[j];
        }
        name[k] = 0;
        pobj *o = new_obj(d);
        o->t = T_NAME; o->s = name; o->slen = k;
        return o;
    }
    if (ch == '[') {
        c->p++;
        pobj *o = new_obj(d);
        o->t = T_ARR;
        int cap = 0;
        for (;;) {
            skip_ws(c);
            if (c->p >= c->end) break;
            if (*c->p == ']') { c->p++; break; }
            pobj *v = parse_obj(d, c, depth + 1);
            if (!v) break;
            if (o->n + 1 > cap) {
                cap = cap ? cap * 2 : 16;
                pobj **na = (pobj **)ta_alloc(d, sizeof(pobj *) * (size_t)cap);
                if (na) { if (o->n) memcpy(na, o->arr, sizeof(pobj *) * (size_t)o->n); o->arr = na; }
            }
            o->arr[o->n++] = v;
        }
        return o;
    }
    if (ch == '<') {
        if (c->p + 1 < c->end && c->p[1] == '<') { c->p += 2; return parse_dict(d, c, depth); }
        c->p++;
        uint8_t *out = (uint8_t *)ta_alloc(d, (size_t)(c->end - c->p) / 2 + 2);
        size_t n = 0;
        int hi = -1;
        while (c->p < c->end && *c->p != '>') {
            int v = hexval(*c->p);
            if (v >= 0) {
                if (hi < 0) hi = v;
                else { out[n++] = (uint8_t)(hi * 16 + v); hi = -1; }
            }
            c->p++;
        }
        if (c->p < c->end) c->p++;
        if (hi >= 0) out[n++] = (uint8_t)(hi * 16);
        pobj *o = new_obj(d);
        o->t = T_STR; o->s = (char *)out; o->slen = n;
        return o;
    }
    if (ch == '(') {
        c->p++;
        int nest = 1;
        size_t cap = 64, n = 0;
        uint8_t *out = (uint8_t *)ta_alloc(d, cap);
        while (c->p < c->end) {
            uint8_t b = *c->p++;
            if (b == '\\') {
                if (c->p >= c->end) break;
                uint8_t e = *c->p++;
                uint8_t v = e;
                if (e == 'n') v = '\n';
                else if (e == 'r') v = '\r';
                else if (e == 't') v = '\t';
                else if (e == 'b') v = '\b';
                else if (e == 'f') v = '\f';
                else if (e >= '0' && e <= '7') {
                    int val = e - '0';
                    for (int k = 0; k < 2 && c->p < c->end && *c->p >= '0' && *c->p <= '7'; k++)
                        val = val * 8 + (*c->p++ - '0');
                    v = (uint8_t)val;
                }
                if (n + 1 >= cap) { cap *= 2; uint8_t *no = (uint8_t *)ta_alloc(d, cap); if (!no) break; memcpy(no, out, n); out = no; }
                out[n++] = v;
                continue;
            }
            if (b == '(') nest++;
            if (b == ')') { if (--nest == 0) break; }
            if (n + 1 >= cap) { cap *= 2; uint8_t *no = (uint8_t *)ta_alloc(d, cap); if (!no) break; memcpy(no, out, n); out = no; }
            out[n++] = b;
        }
        pobj *o = new_obj(d);
        o->t = T_STR; o->s = (char *)out; o->slen = n;
        return o;
    }
    /* 数字 / 引用 */
    if (ch == '+' || ch == '-' || ch == '.' || (ch >= '0' && ch <= '9')) {
        const uint8_t *start = c->p;
        int isreal = 0;
        while (c->p < c->end && !is_delim(*c->p)) {
            if (*c->p == '.' || *c->p == 'e' || *c->p == 'E') isreal = 1;
            c->p++;
        }
        size_t n = (size_t)(c->p - start);
        char tmp[64];
        if (n >= sizeof(tmp)) n = sizeof(tmp) - 1;
        memcpy(tmp, start, n);
        tmp[n] = 0;
        if (!isreal) {
            /* 可能是 "num gen R" */
            cur save = *c;
            skip_ws(c);
            if (c->p < c->end && isdigit(*c->p)) {
                const uint8_t *g0 = c->p;
                while (c->p < c->end && !is_delim(*c->p)) c->p++;
                size_t gn = (size_t)(c->p - g0);
                skip_ws(c);
                if (c->p < c->end && *c->p == 'R' && c->p + 1 <= c->end) {
                    c->p++;
                    char gt[32];
                    if (gn >= sizeof(gt)) gn = sizeof(gt) - 1;
                    memcpy(gt, g0, gn); gt[gn] = 0;
                    pobj *o = new_obj(d);
                    o->t = T_REF;
                    o->num = atoi(tmp);
                    o->gen = atoi(gt);
                    return o;
                }
                *c = save;
            } else {
                *c = save;
            }
            pobj *o = new_obj(d);
            o->t = T_INT;
            o->i = (int64_t)atoll(tmp);
            o->r = (double)o->i;
            return o;
        }
        pobj *o = new_obj(d);
        o->t = T_REAL;
        o->r = atof(tmp);
        return o;
    }
    if (ch == 't' && c->end - c->p >= 4 && !memcmp(c->p, "true", 4)) {
        c->p += 4;
        pobj *o = new_obj(d); o->t = T_BOOL; o->i = 1; return o;
    }
    if (ch == 'f' && c->end - c->p >= 5 && !memcmp(c->p, "false", 5)) {
        c->p += 5;
        pobj *o = new_obj(d); o->t = T_BOOL; o->i = 0; return o;
    }
    if (ch == 'n' && c->end - c->p >= 4 && !memcmp(c->p, "null", 4)) {
        c->p += 4;
        pobj *o = new_obj(d); o->t = T_NULL; return o;
    }
    /* 未知 token：跳过 */
    while (c->p < c->end && !is_delim(*c->p)) c->p++;
    pobj *o = new_obj(d);
    o->t = T_NULL;
    return o;
}

/* ---------------- 对象表 ---------------- */
static void tab_init(struct mpk_pdf *d) {
    if (d->tab) return;
    d->tcap = 16384;
    d->tn = 0;
    d->tab = (onode *)calloc((size_t)d->tcap, sizeof(onode));
}

static uint32_t hash_num(int num, int gen) { return (uint32_t)(num * 2654435761u ^ gen * 97u); }

static onode *tab_find(struct mpk_pdf *d, int num, int gen) {
    if (!d->tab) return NULL;
    uint32_t h = hash_num(num, gen) & (uint32_t)(d->tcap - 1);
    for (uint32_t i = 0; i < (uint32_t)d->tcap; i++) {
        onode *o = &d->tab[(h + i) & (uint32_t)(d->tcap - 1)];
        if (!o->used) return NULL;
        if (o->num == num && o->gen == gen) return o;
    }
    return NULL;
}

static onode *tab_put(struct mpk_pdf *d, int num, int gen) {
    tab_init(d);
    onode *ex = tab_find(d, num, gen);
    if (ex) return ex;
    uint32_t h = hash_num(num, gen) & (uint32_t)(d->tcap - 1);
    for (uint32_t i = 0; i < (uint32_t)d->tcap; i++) {
        onode *o = &d->tab[(h + i) & (uint32_t)(d->tcap - 1)];
        if (!o->used) {
            o->used = 1; o->num = num; o->gen = gen; o->off = -1;
            d->tn++;
            if (d->tn * 4 > d->tcap * 3) { /* 扩容：重建 */
                onode *old = d->tab; int oc = d->tcap;
                d->tcap *= 2;
                d->tab = (onode *)calloc((size_t)d->tcap, sizeof(onode));
                d->tn = 0;
                for (int k = 0; k < oc; k++) if (old[k].used) {
                    uint32_t hh = hash_num(old[k].num, old[k].gen) & (uint32_t)(d->tcap - 1);
                    uint32_t j = 0;
                    while (d->tab[(hh + j) & (uint32_t)(d->tcap - 1)].used) j++;
                    d->tab[(hh + j) & (uint32_t)(d->tcap - 1)] = old[k];
                    d->tn++;
                }
                free(old);
                return tab_find(d, num, gen);
            }
            return o;
        }
    }
    return NULL;
}

/* 扫描 "N G obj"，登记顶层对象 */
static void scan_objects(struct mpk_pdf *d) {
    const uint8_t *b = d->buf, *e = b + d->len;
    for (const uint8_t *p = b; p + 3 < e; p++) {
        if (p[0] != 'o' || p[1] != 'b' || p[2] != 'j') continue;
        if (p + 3 < e && !is_delim(p[3])) continue;
        /* 往回读 "num gen" */
        const uint8_t *q = p;
        while (q > b && (q[-1] == ' ' || q[-1] == '\t' || q[-1] == '\r' || q[-1] == '\n')) q--;
        const uint8_t *g1 = q;
        while (q > b && isdigit(q[-1])) q--;
        if (q == g1) continue;
        int gen = atoi((const char *)q);
        while (q > b && (q[-1] == ' ' || q[-1] == '\t' || q[-1] == '\r' || q[-1] == '\n')) q--;
        const uint8_t *n1 = q;
        while (q > b && isdigit(q[-1])) q--;
        if (q == n1) continue;
        int num = atoi((const char *)q);
        if (num <= 0) continue;
        if (q > b && !is_delim(q[-1]) && q[-1] != '>' && q[-1] != ')') continue;
        onode *o = tab_put(d, num, gen);
        if (o) o->off = (int64_t)(q - b);
    }
}

static pobj *parse_at(struct mpk_pdf *d, int64_t off, int *ok);

/* 解析对象流（/Type /ObjStm） */
static void expand_objstm(struct mpk_pdf *d, onode *st);

static pobj *resolve(struct mpk_pdf *d, pobj *o);

static pobj *get_obj(struct mpk_pdf *d, int num, int gen) {
    onode *n = tab_find(d, num, gen);
    if (!n) {
        /* 试着从对象流里找 */
        if (d->tab) {
            for (int i = 0; i < d->tcap; i++) {
                onode *s = &d->tab[i];
                if (s->used && s->is_objstm == 0 && !s->parsed) {
                    pobj *so = NULL;
                    int ok = 0;
                    so = parse_at(d, s->off, &ok);
                    if (ok && so && so->t == T_STREAM) {
                        pobj *ty = NULL;
                        for (int k = 0; k < so->dict->n; k++)
                            if (!strcmp(so->dict->keys[k], "Type")) ty = so->dict->arr[k];
                        if (ty && ty->t == T_NAME && !strcmp(ty->s, "ObjStm")) expand_objstm(d, s);
                    }
                }
            }
        }
        n = tab_find(d, num, gen);
        if (!n) return NULL;
    }
    if (n->parsed) return n->obj;
    if (n->is_objstm && n->parent >= 0) {
        onode *pn = tab_find(d, n->parent, 0);
        if (pn && !pn->parsed) {
            int ok = 0;
            pn->obj = parse_at(d, pn->off, &ok);
            pn->parsed = 1;
        }
        if (pn && pn->obj) expand_objstm(d, pn);
        if (n->parsed) return n->obj;
        return NULL;
    }
    if (n->off < 0) return NULL;
    int ok = 0;
    n->obj = parse_at(d, n->off, &ok);
    n->parsed = 1;
    if (!ok) return NULL;
    /* 记进本页临时表，reset 时只清这些，不扫全表 */
    if (n - d->tab >= 0) {
        if (d->ntmp == d->tmpcap) {
            int nc = d->tmpcap ? d->tmpcap * 2 : 256;
            int *nb = (int *)realloc(d->tmp_tab, sizeof(int) * (size_t)nc);
            if (nb) { d->tmp_tab = nb; d->tmpcap = nc; }
        }
        if (d->ntmp < d->tmpcap) d->tmp_tab[d->ntmp++] = (int)(n - d->tab);
    }
    return n->obj;
}

static pobj *resolve(struct mpk_pdf *d, pobj *o) {
    int guard = 0;
    while (o && o->t == T_REF && guard++ < 32) o = get_obj(d, o->num, o->gen);
    return o;
}

/* 字符串或名称匹配 */
static int name_is(pobj *o, const char *s) {
    return o && o->t == T_NAME && o->s && !strcmp(o->s, s);
}

static pobj *dict_get(struct mpk_pdf *d, pobj *dict, const char *key) {
    if (!dict) return NULL;
    if (dict->t == T_STREAM) dict = dict->dict;
    if (!dict || dict->t != T_DICT) return NULL;
    for (int i = 0; i < dict->n; i++)
        if (dict->klens[i] == strlen(key) && !memcmp(dict->keys[i], key, dict->klens[i]))
            return dict->arr[i];
    return NULL;
}

/* 解析 "num gen obj <object>" */
static pobj *parse_at(struct mpk_pdf *d, int64_t off, int *ok) {
    *ok = 0;
    if (off < 0 || (size_t)off >= d->len) return NULL;
    cur c = { d->buf + off, d->buf + d->len };
    /* 跳过 num gen obj，并记录对象号 */
    int onum = 0, ogen = 0;
    for (int k = 0; k < 2; k++) {
        skip_ws(&c);
        const uint8_t *t0 = c.p;
        while (c.p < c.end && !is_delim(*c.p)) c.p++;
        if (k == 0) onum = atoi((const char *)t0);
        else ogen = atoi((const char *)t0);
    }
    skip_ws(&c);
    if (c.end - c.p < 3 || memcmp(c.p, "obj", 3)) return NULL;
    c.p += 3;
    pobj *o = parse_obj(d, &c, 0);
    if (!o) return NULL;
    o->num = onum;
    o->gen = ogen;
    /* 检查 stream */
    cur save = c;
    skip_ws(&c);
    if (c.end - c.p >= 6 && !memcmp(c.p, "stream", 6)) {
        c.p += 6;
        if (c.p < c.end && *c.p == '\r') c.p++;
        if (c.p < c.end && *c.p == '\n') c.p++;
        const uint8_t *data = c.p;
        size_t avail = (size_t)(c.end - data);
        size_t slen = 0;
        pobj *leno = NULL;
        if (o->t == T_DICT) leno = resolve(d, dict_get(d, o, "Length"));
        if (leno && (leno->t == T_INT || leno->t == T_REAL) && leno->i >= 0 && (size_t)leno->i <= avail) {
            slen = (size_t)leno->i;
            /* 校验 endstream */
            const uint8_t *chk = data + slen;
            while (chk < c.end && (*chk == '\r' || *chk == '\n' || *chk == ' ')) chk++;
            if (!(c.end - chk >= 9 && !memcmp(chk, "endstream", 9))) slen = 0;
        }
        if (!slen) {
            /* 搜索 endstream */
            const uint8_t *q = data;
            const uint8_t *found = NULL;
            while (q + 9 <= c.end) {
                if (!memcmp(q, "endstream", 9)) { found = q; break; }
                q++;
            }
            if (!found) return o;
            const uint8_t *de = found;
            while (de > data && (de[-1] == '\r' || de[-1] == '\n')) de--;
            slen = (size_t)(de - data);
        }
        pobj *st = new_obj(d);
        st->t = T_STREAM;
        st->dict = (o->t == T_DICT) ? o : NULL;
        st->data = data;
        st->dlen = slen;
        st->num = o->num;
        st->gen = o->gen;
        *ok = 1;
        return st;
    }
    (void)save;
    *ok = 1;
    return o;
}

/* 解压流（FlateDecode / 无过滤） */
static int stream_decode(struct mpk_pdf *d, pobj *st, uint8_t **out, size_t *outlen, char *err, size_t errcap) {
    if (!st || st->t != T_STREAM) return -1;
    pobj *f = resolve(d, dict_get(d, st->dict, "Filter"));
    int flate = 0;
    if (!f) flate = 0;
    else if (name_is(f, "FlateDecode")) flate = 1;
    else if (f->t == T_ARR) {
        flate = (f->n >= 1 && name_is(resolve(d, f->arr[0]), "FlateDecode"));
    }
    if (flate) {
        if (mpk_inflate(st->data, st->dlen, out, outlen, 1) == 0) return 0;
        if (err) snprintf(err, errcap, "FlateDecode 解压失败");
        return -2;
    }
    *out = (uint8_t *)malloc(st->dlen ? st->dlen : 1);
    if (!*out) return -3;
    memcpy(*out, st->data, st->dlen);
    *outlen = st->dlen;
    return 0;
}

static void expand_objstm(struct mpk_pdf *d, onode *stn) {
    pobj *st = stn->obj;
    if (!st || st->t != T_STREAM) return;
    uint8_t *data = NULL;
    size_t len = 0;
    char err[64];
    if (stream_decode(d, st, &data, &len, err, sizeof err)) return;
    pobj *n = resolve(d, dict_get(d, st->dict, "N"));
    pobj *first = resolve(d, dict_get(d, st->dict, "First"));
    if (!n || !first || first->t != T_INT) { free(data); return; }
    int cnt = (int)n->i;
    if (cnt <= 0 || cnt > 100000) { free(data); return; }
    int *nums = (int *)malloc(sizeof(int) * (size_t)cnt);
    int *offs = (int *)malloc(sizeof(int) * (size_t)cnt);
    if (!nums || !offs) { free(nums); free(offs); free(data); return; }
    cur c = { data, data + len };
    for (int i = 0; i < cnt; i++) {
        skip_ws(&c);
        const uint8_t *s0 = c.p;
        while (c.p < c.end && !is_delim(*c.p)) c.p++;
        nums[i] = atoi((const char *)s0);
        skip_ws(&c);
        s0 = c.p;
        while (c.p < c.end && !is_delim(*c.p)) c.p++;
        offs[i] = atoi((const char *)s0);
    }
    for (int i = 0; i < cnt; i++) {
        onode *e = tab_find(d, nums[i], 0);
        if (!e) e = tab_put(d, nums[i], 0);
        if (!e) continue;
        if (e->off >= 0) continue;  /* 顶层对象优先 */
        e->is_objstm = 1;
        e->parent = stn->num;
        /* 保存解析结果 */
        size_t off = (size_t)first->i + (size_t)offs[i];
        if (off >= len) continue;
        cur cc = { data + off, data + len };
        pobj *o = parse_obj(d, &cc, 0);
        if (o) { e->obj = o; e->parsed = 1; }
    }
    free(nums); free(offs);
    /* data 被对象引用（字符串等），不释放：随进程结束。为省内存可复制，这里直接保留 */
}

/* ---------------- 页树 ---------------- */
static int find_catalog(struct mpk_pdf *d) {
    /* 1) 找 trailer 里的 /Root */
    for (size_t i = 0; i + 5 < d->len; i++) {
        if (d->buf[i] == '/' && !memcmp(d->buf + i + 1, "Root", 4)) {
            cur c = { d->buf + i + 5, d->buf + d->len };
            pobj *o = parse_obj(d, &c, 0);
            if (o && o->t == T_REF) {
                if (get_obj(d, o->num, o->gen)) return o->num;
            }
        }
    }
    /* 2) 扫描 /Type /Catalog */
    for (int i = 0; i < d->tcap; i++) {
        onode *n = &d->tab[i];
        if (!n->used || n->off < 0 || n->is_objstm) continue;
        pobj *o = get_obj(d, n->num, n->gen);
        if (!o) continue;
        pobj *t = resolve(d, dict_get(d, o, "Type"));
        if (name_is(t, "Catalog")) return n->num;
    }
    return -1;
}

typedef struct { int page_num; } walkctx;

/* 追加一页，容量不足时倍增（30 万页也不会截断/越界） */
static int page_push(struct mpk_pdf *d, int num) {
    if (d->npages >= d->page_cap) {
        int nc = d->page_cap ? d->page_cap * 2 : 256;
        int *nb = (int *)realloc(d->page_obj, sizeof(int) * (size_t)nc);
        if (!nb) return -1;
        d->page_obj = nb;
        d->page_cap = nc;
    }
    d->page_obj[d->npages++] = num;
    return 0;
}

/* 丢掉从下标 a0/t0 之后产生的临时对象与解析缓存（页树遍历时逐页回收，内存与页数无关） */
static void release_since(struct mpk_pdf *d, int a0, int t0) {
    for (int i = a0; i < d->an; i++) free(d->ak[i]);
    if (d->an > a0) d->an = a0;
    for (int k = t0; k < d->ntmp; k++) {
        int ix = d->tmp_tab[k];
        if (ix >= 0 && ix < d->tcap) { d->tab[ix].parsed = 0; d->tab[ix].obj = NULL; }
    }
    if (d->ntmp > t0) d->ntmp = t0;
}

#define MPK_MAX_PAGES 2000000   /* 硬上限：超过就当文件有问题，不再往下烧内存 */

static int seen_has(struct mpk_pdf *d, int num) {
    for (int i = 0; i < d->nseen; i++) if (d->seen[i] == num) return 1;
    return 0;
}

static void seen_add(struct mpk_pdf *d, int num) {
    if (d->nseen >= d->scen) {
        int nc = d->scen ? d->scen * 2 : 64;
        int *nb = (int *)realloc(d->seen, sizeof(int) * (size_t)nc);
        if (!nb) return;
        d->seen = nb;
        d->scen = nc;
    }
    d->seen[d->nseen++] = num;
}

static void walk_pages(struct mpk_pdf *d, pobj *node, int depth,
                       pobj *inh_res, pobj *inh_box) {
    if (depth > 24 || d->npages >= MPK_MAX_PAGES) return;
    int a0 = d->an, t0 = d->ntmp;
    pobj *n = resolve(d, node);
    if (!n) { release_since(d, a0, t0); return; }
    pobj *type = resolve(d, dict_get(d, n, "Type"));
    pobj *kids = resolve(d, dict_get(d, n, "Kids"));
    pobj *res = resolve(d, dict_get(d, n, "Resources"));
    pobj *box = resolve(d, dict_get(d, n, "MediaBox"));
    if (res) inh_res = res;
    if (box) inh_box = box;
    if (name_is(type, "Pages") || (kids && kids->t == T_ARR)) {
        if (!kids || kids->t != T_ARR) { release_since(d, a0, t0); return; }
        /* 同一个 Pages 节点只走一次：坏文件里 Kids 指回父节点时会指数级膨胀
           （36MB 的 21 页漫画曾被数成 505 万页，压缩一直"失败"） */
        if (node->t == T_REF) {
            if (seen_has(d, node->num)) { release_since(d, a0, t0); return; }
            seen_add(d, node->num);
        }
        for (int i = 0; i < kids->n; i++) {
            pobj *k = kids->arr[i];
            if (k->t == T_REF) walk_pages(d, k, depth + 1, inh_res, inh_box);
        }
        return;   /* 中间节点保留，量很小 */
    }
    /* 叶子页：记下页号后立刻回收这一页的解析产物 */
    if (name_is(type, "Page") || dict_get(d, n, "Contents")) page_push(d, n->num);
    release_since(d, a0, t0);
}

/* ---------------- 内容流分析 ---------------- */
typedef struct {
    char name[64];
    int  is_image;
    double a, b, c, d, e, f;   /* CTM */
} drawn_t;

typedef struct {
    drawn_t *items;
    int n, cap;
    int text_ops;
    int other_paints;
} page_scan;

static void push_drawn(page_scan *ps, const char *name, int isimg, const double m[6]) {
    if (ps->n >= ps->cap) {
        ps->cap = ps->cap ? ps->cap * 2 : 8;
        ps->items = (drawn_t *)realloc(ps->items, sizeof(drawn_t) * (size_t)ps->cap);
    }
    drawn_t *t = &ps->items[ps->n++];
    snprintf(t->name, sizeof t->name, "%s", name);
    t->is_image = isimg;
    t->a = m[0]; t->b = m[1]; t->c = m[2]; t->d = m[3]; t->e = m[4]; t->f = m[5];
}

static void mul_mat(double r[6], const double m[6]) {
    double a = r[0] * m[0] + r[1] * m[2];
    double b = r[0] * m[1] + r[1] * m[3];
    double c = r[2] * m[0] + r[3] * m[2];
    double d = r[2] * m[1] + r[3] * m[3];
    double e = r[4] * m[0] + r[5] * m[2] + m[4];
    double f = r[4] * m[1] + r[5] * m[3] + m[5];
    r[0] = a; r[1] = b; r[2] = c; r[3] = d; r[4] = e; r[5] = f;
}

static int xobject_is_image(struct mpk_pdf *d, pobj *res, const char *name);

static void scan_content(struct mpk_pdf *d, pobj *res, const uint8_t *s, size_t n, page_scan *ps) {
    cur c = { s, s + n };
    double ctm[6] = {1, 0, 0, 1, 0, 0};
    double stack[32][6];
    int sp = 0;
    double nums[16];
    int nn = 0;
    char op[16];
    char nm[64];

    while (c.p < c.end) {
        skip_ws(&c);
        if (c.p >= c.end) break;
        uint8_t ch = *c.p;
        if (ch == '/') {
            c.p++;
            const uint8_t *st = c.p;
            while (c.p < c.end && !is_delim(*c.p)) c.p++;
            size_t l = (size_t)(c.p - st);
            if (l >= sizeof nm) l = sizeof nm - 1;
            memcpy(nm, st, l); nm[l] = 0;
            continue;
        }
        if (ch == '(') {
            int nest = 1;
            c.p++;
            while (c.p < c.end && nest) {
                if (*c.p == '\\') { c.p += 2; continue; }
                if (*c.p == '(') nest++;
                else if (*c.p == ')') nest--;
                c.p++;
            }
            continue;
        }
        if (ch == '<') {
            if (c.p + 1 < c.end && c.p[1] == '<') { /* 内联字典：跳过到 >> */
                c.p += 2;
                while (c.p + 1 < c.end && !(c.p[0] == '>' && c.p[1] == '>')) c.p++;
                c.p += 2;
            } else {
                c.p++;
                while (c.p < c.end && *c.p != '>') c.p++;
                if (c.p < c.end) c.p++;
            }
            continue;
        }
        if (ch == '[' || ch == ']') { c.p++; nn = 0; continue; }
        if (ch == '+' || ch == '-' || ch == '.' || isdigit(ch)) {
            const uint8_t *st = c.p;
            while (c.p < c.end && !is_delim(*c.p)) c.p++;
            char tmp[32];
            size_t l = (size_t)(c.p - st);
            if (l >= sizeof tmp) l = sizeof tmp - 1;
            memcpy(tmp, st, l); tmp[l] = 0;
            if (nn < 16) nums[nn++] = atof(tmp);
            continue;
        }
        /* 操作符 */
        {
            const uint8_t *st = c.p;
            while (c.p < c.end && !is_delim(*c.p)) c.p++;
            size_t l = (size_t)(c.p - st);
            if (l == 0 || l >= sizeof op) { continue; }
            memcpy(op, st, l); op[l] = 0;
        }
        if (!strcmp(op, "cm") && nn >= 6) {
            double m[6] = { nums[nn - 6], nums[nn - 5], nums[nn - 4], nums[nn - 3], nums[nn - 2], nums[nn - 1] };
            mul_mat(ctm, m);
        } else if (!strcmp(op, "q")) {
            if (sp < 32) memcpy(stack[sp++], ctm, sizeof ctm);
        } else if (!strcmp(op, "Q")) {
            if (sp > 0) memcpy(ctm, stack[--sp], sizeof ctm);
        } else if (!strcmp(op, "Do")) {
            if (nm[0]) push_drawn(ps, nm, xobject_is_image(d, res, nm), ctm);
            nm[0] = 0;
        } else if (!strcmp(op, "Tj") || !strcmp(op, "TJ") || !strcmp(op, "'") || !strcmp(op, "\"")) {
            ps->text_ops++;
        } else if (!strcmp(op, "f") || !strcmp(op, "F") || !strcmp(op, "f*") ||
                   !strcmp(op, "S") || !strcmp(op, "s") || !strcmp(op, "B") || !strcmp(op, "B*") ||
                   !strcmp(op, "b") || !strcmp(op, "b*") || !strcmp(op, "sh") || !strcmp(op, "BI")) {
            ps->other_paints++;
        }
        nn = 0;
    }
}

static pobj *xobject_dict(struct mpk_pdf *d, pobj *res, const char *name) {
    pobj *xo = resolve(d, dict_get(d, res, "XObject"));
    if (!xo || xo->t != T_DICT) return NULL;
    for (int i = 0; i < xo->n; i++)
        if (xo->klens[i] == strlen(name) && !memcmp(xo->keys[i], name, xo->klens[i]))
            return resolve(d, xo->arr[i]);
    return NULL;
}

static int xobject_is_image(struct mpk_pdf *d, pobj *res, const char *name) {
    pobj *x = xobject_dict(d, res, name);
    if (!x) return 0;
    pobj *sub = resolve(d, dict_get(d, x, "Subtype"));
    return name_is(sub, "Image");
}

/* ---------------- 对外接口 ---------------- */
static int dbg_rss(void) {
    FILE *f = fopen("/proc/self/status", "r");
    if (!f) return 0;
    char l[256]; int kb = 0;
    while (fgets(l, sizeof l, f)) if (!strncmp(l, "VmRSS:", 6)) { kb = atoi(l + 6); break; }
    fclose(f);
    return kb / 1024;
}
static int g_smask = 1;   /* 1 = 透明页直通合成到白底 */

/* 打开失败时留一份可读的原因（阶段 + errno），给上层拼提示用 */
static int  g_fail_stage = 0;     /* 1=open 2=fstat/size 3=read 4=头不是 PDF */
static int  g_fail_errno = 0;
const char *mpk_pdf_last_error(void) {
    static char b[160];
    const char *st = g_fail_stage == 1 ? "open()" : g_fail_stage == 2 ? "fstat/空文件" :
                     g_fail_stage == 3 ? "读取不满" : g_fail_stage == 4 ? "文件头不是 %PDF" : "未知";
    if (g_fail_errno)
        snprintf(b, sizeof b, "%s errno=%d (%s)", st, g_fail_errno, strerror(g_fail_errno));
    else
        snprintf(b, sizeof b, "%s", st);
    return b;
}

int mpk_pdf_open(mpk_pdf **out, const char *path) {
    {   /* 环境变量开关：MPK_SMASK=0 关闭透明页直通（交给外部渲染器） */
        static int env_done = 0;
        if (!env_done) { env_done = 1; const char *e = getenv("MPK_SMASK"); if (e) g_smask = atoi(e) ? 1 : 0; }
    }
    /* 用 mmap 而不是整读文件：几百 MB 的漫画 PDF 不会占满内存 */
    g_fail_stage = 0; g_fail_errno = 0;
    int fd = open(path, O_RDONLY);
    if (fd < 0) { g_fail_stage = 1; g_fail_errno = errno; return -1; }
    struct stat sb;
    if (fstat(fd, &sb) || sb.st_size <= 0) {
        g_fail_stage = 2; g_fail_errno = errno; close(fd); return -1;
    }
    size_t n = (size_t)sb.st_size;
    uint8_t *buf = (uint8_t *)mmap(NULL, n, PROT_READ, MAP_PRIVATE, fd, 0);
    int mapped = (buf != MAP_FAILED);
    if (!mapped) {
        buf = (uint8_t *)malloc(n);
        if (!buf) { close(fd); return -3; }
        size_t got = 0;
        while (got < n) {
            ssize_t r = read(fd, buf + got, n - got);
            if (r <= 0) break;
            got += (size_t)r;
        }
        if (got != n) { g_fail_stage = 3; g_fail_errno = errno; free(buf); close(fd); return -1; }
    }
    close(fd);

    struct mpk_pdf *d = (struct mpk_pdf *)calloc(1, sizeof(struct mpk_pdf));
    if (!d) { if (mapped) munmap(buf, n); else free(buf); return -3; }
    d->buf = buf; d->len = n;
    d->mapped = mapped;
    tab_init(d);
    if (getenv("MPK_PDF_DBG")) fprintf(stderr, "[pdf] after init rss=%dMB\n", dbg_rss());
    scan_objects(d);
    if (getenv("MPK_PDF_DBG")) fprintf(stderr, "[pdf] after scan rss=%dMB tcap=%d tn=%d an=%d acap=%d sizeof_onode=%d\n", dbg_rss(), d->tcap, d->tn, d->an, d->acap, (int)sizeof(onode));

    int cat = find_catalog(d);
    if (getenv("MPK_PDF_DBG")) fprintf(stderr, "[pdf] objs=%d cat=%d\n", d->tn, cat);
    if (cat < 0) { mpk_pdf_close(d); return -4; }
    onode *cn = tab_find(d, cat, 0);
    pobj *cobj = cn ? get_obj(d, cat, cn->gen) : NULL;
    if (!cobj) { mpk_pdf_close(d); return -4; }
    if (getenv("MPK_PDF_DBG")) fprintf(stderr, "[pdf] cobj type=%d keys=%d\n", cobj?cobj->t:-1, cobj?cobj->n:-1);
    pobj *root = dict_get(d, cobj, "Pages");
    if (getenv("MPK_PDF_DBG")) fprintf(stderr, "[pdf] root=%p type=%d\n", (void*)root, root?root->t:-1);
    if (!root) { mpk_pdf_close(d); return -5; }

    /* 常驻部分 = 此刻已解析的 catalog / Pages 根；页树遍历期间的解析缓存随后作废。
       否则 30 万页会把每个页字典都留在内存里，峰值能到 GB 级。 */
    d->base_objs = (int *)malloc(sizeof(int) * (size_t)(d->tcap + 1));
    if (d->base_objs) {
        d->nbase = 0;
        for (int i = 0; i < d->tcap; i++) if (d->tab[i].used && d->tab[i].parsed) d->base_objs[d->nbase++] = i;
    }
    d->an_base = d->an;
    d->ntmp = 0;

    d->page_obj = NULL;
    d->npages = 0;
    d->page_cap = 0;
    d->seen = NULL;
    d->nseen = d->scen = 0;
    if (getenv("MPK_PDF_DBG")) fprintf(stderr, "[pdf] before walk rss=%dMB\n", dbg_rss());
    walk_pages(d, root, 0, NULL, NULL);
    if (getenv("MPK_PDF_DBG")) fprintf(stderr, "[pdf] after walk rss=%dMB pages=%d an=%d\n", dbg_rss(), d->npages, d->an);
    if (d->npages <= 0) { mpk_pdf_close(d); return -5; }
    mpk_pdf_reset(d);
    if (getenv("MPK_PDF_DBG")) fprintf(stderr, "[pdf] after reset rss=%dMB an=%d\n", dbg_rss(), d->an);     /* 丢掉遍历页树时产生的临时对象与缓存 */
    *out = d;
    return 0;
}

/* 释放打开之后产生的一切临时对象（页字典/内容流/图像流），页树本身保留 */
void mpk_pdf_reset(mpk_pdf *d) {
    if (!d || d->an_base < 0) return;
    for (int i = d->an_base; i < d->an; i++) free(d->ak[i]);
    d->an = d->an_base;
    /* 只作废"本页期间"解析过的对象缓存（记录在 tmp_tab 里）。
       这样 reset 的代价与文件对象总数无关，30 万页的书也不会越跑越慢。 */
    for (int k = 0; k < d->ntmp; k++) {
        int i = d->tmp_tab[k];
        if (i >= 0 && i < d->tcap) { d->tab[i].parsed = 0; d->tab[i].obj = NULL; }
    }
    d->ntmp = 0;
}

void mpk_pdf_set_maxdim(mpk_pdf *d, int max_dim) { if (d) d->max_dim = max_dim; }

int mpk_pdf_page_count(mpk_pdf *d) { return d ? d->npages : 0; }
uint64_t mpk_pdf_size(mpk_pdf *d) { return d ? d->len : 0; }

static pobj *page_dict(struct mpk_pdf *d, int idx, pobj **res_out, pobj **box_out) {
    if (!d || idx < 0 || idx >= d->npages) return NULL;
    onode *on = tab_find(d, d->page_obj[idx], 0);
    if (!on) return NULL;
    pobj *n = get_obj(d, d->page_obj[idx], on->gen);
    if (!n) return NULL;
    pobj *res = resolve(d, dict_get(d, n, "Resources"));
    pobj *box = resolve(d, dict_get(d, n, "MediaBox"));
    if (res_out) *res_out = res;
    if (box_out) *box_out = box;
    return n;
}

int mpk_pdf_page(mpk_pdf *d, int idx, mpk_page *pi) {
    memset(pi, 0, sizeof(*pi));
    pi->index = idx;
    pobj *res = NULL, *box = NULL;
    pobj *n = page_dict(d, idx, &res, &box);
    if (!n) { snprintf(pi->why, sizeof pi->why, "页对象缺失"); return -1; }

    double x0 = 0, y0 = 0, x1 = 612, y1 = 792;
    if (box && box->t == T_ARR && box->n >= 4) {
        x0 = resolve(d, box->arr[0])->r; y0 = resolve(d, box->arr[1])->r;
        x1 = resolve(d, box->arr[2])->r; y1 = resolve(d, box->arr[3])->r;
    }
    pi->w_pt = x1 - x0; pi->h_pt = y1 - y0;
    if (pi->w_pt <= 0) pi->w_pt = 612;
    if (pi->h_pt <= 0) pi->h_pt = 792;

    /* 内容流 */
    pobj *contents = resolve(d, dict_get(d, n, "Contents"));
    uint8_t *cbuf = NULL;
    size_t clen = 0;
    if (!contents) { snprintf(pi->why, sizeof pi->why, "无内容流"); return 0; }
    int cbuf_malloc = 0;
    if (contents->t == T_STREAM) {
        if (stream_decode(d, contents, &cbuf, &clen, pi->why, sizeof pi->why) == 0) cbuf_malloc = 1;
    } else if (contents->t == T_ARR) {
        size_t total = 0;
        for (int i = 0; i < contents->n; i++) {
            pobj *s = resolve(d, contents->arr[i]);
            uint8_t *b = NULL; size_t l = 0;
            if (s && s->t == T_STREAM && stream_decode(d, s, &b, &l, pi->why, sizeof pi->why) == 0) {
                uint8_t *nb = (uint8_t *)ta_alloc(d, total + l + 2);
                if (!nb) { free(b); break; }
                if (total) memcpy(nb, cbuf, total);
                memcpy(nb + total, b, l);
                cbuf = nb;
                total += l;
                cbuf[total++] = '\n';
                free(b);
            }
        }
        clen = total;
    }
    if (!cbuf) { if (!pi->why[0]) snprintf(pi->why, sizeof pi->why, "内容流读取失败"); return 0; }

    page_scan ps;
    memset(&ps, 0, sizeof ps);
    scan_content(d, res, cbuf, clen, &ps);

    /* 找出覆盖面积最大的图像 */
    double parea = pi->w_pt * pi->h_pt;
    int best = -1;
    double best_cov = 0;
    for (int i = 0; i < ps.n; i++) {
        if (!ps.items[i].is_image) continue;
        double det = ps.items[i].a * ps.items[i].d - ps.items[i].b * ps.items[i].c;
        if (det < 0) det = -det;
        double cov = parea > 0 ? det / parea : 0;
        if (cov > best_cov) { best_cov = cov; best = i; }
    }
    if (best < 0) {
        snprintf(pi->why, sizeof pi->why, "页面无位图（矢量/文字）");
    } else if (ps.text_ops > 0) {
        snprintf(pi->why, sizeof pi->why, "页面叠了文字层(%d)", ps.text_ops);
    } else if (best_cov < 0.80) {
        snprintf(pi->why, sizeof pi->why, "整页图覆盖率不足 %.0f%%", best_cov * 100);
    } else {
        pobj *x = xobject_dict(d, res, ps.items[best].name);
        pobj *w = resolve(d, dict_get(d, x, "Width"));
        pobj *h = resolve(d, dict_get(d, x, "Height"));
        if (w && h) {
            pi->img_w = (int)w->i;
            pi->img_h = (int)h->i;
            pi->full_image = 1;
            pobj *flt = resolve(d, dict_get(d, x, "Filter"));
            if (name_is(flt, "DCTDecode")) pi->codec_hint = 0;
            else if (name_is(flt, "FlateDecode")) pi->codec_hint = 1;
            else if (name_is(flt, "CCITTFaxDecode")) pi->codec_hint = 2;
            else pi->codec_hint = 3;
        } else {
            snprintf(pi->why, sizeof pi->why, "图像字典缺少尺寸");
        }
    }
    free(ps.items);
    if (cbuf_malloc) free(cbuf);
    return 0;
}

/* 透明蒙版(SMask)处理开关：1 = 按蒙版合成到白底（默认），0 = 当作不能直通、交给渲染器 */
void mpk_pdf_set_smask(int on) { g_smask = on ? 1 : 0; }
int  mpk_pdf_get_smask(void) { return g_smask; }

static int decode_image_d(struct mpk_pdf *d, pobj *x, mpk_img *img, char *err, size_t errcap, int depth);


/* 按透明蒙版（灰度图）把图像合成到白底：out = img*a + 255*(1-a) */
static int apply_smask(struct mpk_pdf *d, pobj *mask, mpk_img *img,
                       char *err, size_t errcap, int depth) {
    mpk_img m;
    memset(&m, 0, sizeof m);
    if (decode_image_d(d, mask, &m, err, errcap, depth + 1) != 0) {
        if (err && errcap) snprintf(err, errcap, "蒙版解码失败");
        return -2;
    }
    if (m.w <= 0 || m.h <= 0 || !m.pix) { mpk_img_free(&m); return -2; }
    for (int y = 0; y < img->h; y++) {
        int my = (int)((long)y * m.h / img->h); if (my >= m.h) my = m.h - 1;
        const uint8_t *mrow = m.pix + (size_t)my * m.w * 3;
        uint8_t *o = img->pix + (size_t)y * img->w * 3;
        for (int x = 0; x < img->w; x++) {
            int mx = (int)((long)x * m.w / img->w); if (mx >= m.w) mx = m.w - 1;
            int a = mrow[mx * 3];
            if (a >= 255) continue;
            int inv = 255 - a;
            for (int c = 0; c < 3; c++)
                o[x * 3 + c] = (uint8_t)((o[x * 3 + c] * a + 255 * inv + 127) / 255);
        }
    }
    mpk_img_free(&m);
    return 0;
}

/* 把图像 XObject 解码为 RGB */
static int decode_image(struct mpk_pdf *d, pobj *x, mpk_img *img, char *err, size_t errcap) {
    return decode_image_d(d, x, img, err, errcap, 0);
}

static int decode_image_d(struct mpk_pdf *d, pobj *x, mpk_img *img, char *err, size_t errcap, int depth) {
    if (!x || x->t != T_STREAM) return -1;
    pobj *w = resolve(d, dict_get(d, x, "Width"));
    pobj *h = resolve(d, dict_get(d, x, "Height"));
    if (!w || !h) { snprintf(err, errcap, "图像无宽高"); return -1; }
    int W = (int)w->i, H = (int)h->i;
    if (W <= 0 || H <= 0 || W > 40000 || H > 40000) { snprintf(err, errcap, "图像尺寸异常"); return -1; }

    pobj *smask = depth < 2 ? resolve(d, dict_get(d, x, "SMask")) : NULL;
    if (smask && !g_smask) { snprintf(err, errcap, "带透明蒙版(SMask)"); return -2; }

    pobj *fl = resolve(d, dict_get(d, x, "Filter"));
    if (fl && fl->t == T_ARR && fl->n > 0) fl = resolve(d, fl->arr[0]);

    if (name_is(fl, "DCTDecode")) {
        int rc = mpk_jpeg_decode_max(x->data, x->dlen, d->max_dim, img);
        if (rc == -2) { snprintf(err, errcap, "渐进式 JPEG"); return -2; }
        if (rc) { snprintf(err, errcap, "JPEG 解码失败"); return -1; }
        if (smask) return apply_smask(d, smask, img, err, errcap, depth);
        return 0;
    }
    if (name_is(fl, "JPXDecode")) { snprintf(err, errcap, "JPEG2000"); return -2; }
    if (name_is(fl, "JBIG2Decode")) { snprintf(err, errcap, "JBIG2"); return -2; }
    if (name_is(fl, "CCITTFaxDecode")) { snprintf(err, errcap, "CCITT G4"); return -2; }

    if (name_is(fl, "FlateDecode") || !fl) {
        uint8_t *data = NULL;
        size_t len = 0;
        if (stream_decode(d, x, &data, &len, err, errcap)) return -1;

        pobj *cs = resolve(d, dict_get(d, x, "ColorSpace"));
        int ncomp = 1;
        if (name_is(cs, "DeviceRGB")) ncomp = 3;
        else if (name_is(cs, "DeviceCMYK")) ncomp = 4;
        else if (cs && cs->t == T_ARR) {
            pobj *t0 = resolve(d, cs->arr[0]);
            if (name_is(t0, "ICCBased") && cs->n >= 2) {
                pobj *is = resolve(d, cs->arr[1]);
                pobj *nn = resolve(d, dict_get(d, is, "N"));
                if (nn) ncomp = (int)nn->i;
            } else if (name_is(t0, "Indexed") && cs->n >= 4) {
                snprintf(err, errcap, "索引色图像");
                free(data);
                return -2;
            } else if (name_is(t0, "DeviceRGB")) ncomp = 3;
        }
        pobj *bpc = resolve(d, dict_get(d, x, "BitsPerComponent"));
        int bits = bpc ? (int)bpc->i : 8;
        if (!bpc && dict_get(d, x, "ImageMask")) bits = 1;

        long need = (long)W * H * ncomp * bits / 8;
        if ((long)len < need) { snprintf(err, errcap, "图像数据不足(%ld<%ld)", (long)len, need); free(data); return -1; }

        if (bits == 8) {
            img->w = W; img->h = H;
            img->pix = (uint8_t *)malloc((size_t)W * H * 3);
            if (!img->pix) { free(data); return -3; }
            const uint8_t *p = data;
            uint8_t *o = img->pix;
            for (long i = 0; i < (long)W * H; i++) {
                if (ncomp >= 3) { o[0] = p[0]; o[1] = p[1]; o[2] = p[2]; p += ncomp; }
                else { o[0] = o[1] = o[2] = p[0]; p += 1; }
                o += 3;
            }
        } else if (bits == 1) {
            img->w = W; img->h = H;
            img->pix = (uint8_t *)malloc((size_t)W * H * 3);
            if (!img->pix) { free(data); return -3; }
            int rowb = (W + 7) / 8;
            int invert = 0;
            pobj *dp = resolve(d, dict_get(d, x, "Decode"));
            if (dp && dp->t == T_ARR && dp->n >= 2) {
                pobj *d0 = resolve(d, dp->arr[0]);
                if (d0 && d0->r > 0.5) invert = 1;
            }
            for (int y = 0; y < H; y++) {
                const uint8_t *r = data + (long)y * rowb;
                uint8_t *o = img->pix + (size_t)y * W * 3;
                for (int xx = 0; xx < W; xx++) {
                    int bit = (r[xx >> 3] >> (7 - (xx & 7))) & 1;
                    if (invert) bit = !bit;
                    uint8_t v = bit ? 0 : 255;
                    o[xx * 3] = o[xx * 3 + 1] = o[xx * 3 + 2] = v;
                }
            }
        } else {
            snprintf(err, errcap, "位深 %d 不支持", bits);
            free(data);
            return -2;
        }
        free(data);
        return 0;
    }
    snprintf(err, errcap, "未知过滤器");
    return -2;
}

/* 找出本页面积最大的那张图（整页图），返回它的 XObject；找不到返回 NULL */
static pobj *page_image_obj(mpk_pdf *d, int idx, char *err, size_t errcap) {
    pobj *res = NULL, *box = NULL;
    pobj *n = page_dict(d, idx, &res, &box);
    if (!n) return NULL;
    pobj *contents = resolve(d, dict_get(d, n, "Contents"));
    uint8_t *cbuf = NULL; size_t clen = 0;
    int cbuf_malloc = 0;
    if (!contents) return NULL;
    if (contents->t == T_STREAM) {
        if (stream_decode(d, contents, &cbuf, &clen, err, errcap)) return NULL;
        cbuf_malloc = 1;
    } else if (contents->t == T_ARR) {
        size_t total = 0;
        for (int i = 0; i < contents->n; i++) {
            pobj *s = resolve(d, contents->arr[i]);
            uint8_t *b = NULL; size_t l = 0;
            if (s && s->t == T_STREAM && stream_decode(d, s, &b, &l, err, errcap) == 0) {
                uint8_t *nb = (uint8_t *)ta_alloc(d, total + l + 2);
                if (!nb) { free(b); break; }
                if (total) memcpy(nb, cbuf, total);
                memcpy(nb + total, b, l); cbuf = nb; total += l; cbuf[total++] = '\n'; free(b);
            }
        }
        clen = total;
    }
    if (!cbuf) return NULL;
    page_scan ps; memset(&ps, 0, sizeof ps);
    scan_content(d, res, cbuf, clen, &ps);
    int best = -1; double bc = 0;
    for (int i = 0; i < ps.n; i++) {
        if (!ps.items[i].is_image) continue;
        double det = ps.items[i].a * ps.items[i].d - ps.items[i].b * ps.items[i].c;
        if (det < 0) det = -det;
        if (det > bc) { bc = det; best = i; }
    }
    if (best < 0) {
        free(ps.items);
        if (cbuf_malloc) free(cbuf);
        snprintf(err, errcap, "页面无位图");
        return NULL;
    }
    pobj *x = xobject_dict(d, res, ps.items[best].name);
    free(ps.items);
    if (cbuf_malloc) free(cbuf);
    if (!x) { snprintf(err, errcap, "找不到图像对象"); return NULL; }
    return x;
}

int mpk_pdf_page_image(mpk_pdf *d, int idx, mpk_img *img, char *err, size_t errcap) {
    if (err && errcap) err[0] = 0;
    pobj *x = page_image_obj(d, idx, err, errcap);
    if (!x) return -1;
    return decode_image(d, x, img, err, errcap);
}

/* 蒙版是不是"全不透明"：是的话，合成到白底等于原图，直通依然零误差。
   很多扫描/导出工具会写一张 255 的 SMask，白扔体积，正好顺手判定。 */
static int smask_opaque(mpk_pdf *d, pobj *mask, int W, int H) {
    if (!mask || mask->t != T_STREAM) return 0;
    pobj *w = resolve(d, dict_get(d, mask, "Width"));
    pobj *h = resolve(d, dict_get(d, mask, "Height"));
    pobj *bpc = resolve(d, dict_get(d, mask, "BitsPerComponent"));
    if (!w || !h) return 0;
    if ((int)w->i != W || (int)h->i != H) return 0;
    if (bpc && (int)bpc->i != 8) return 0;
    uint8_t *b = NULL; size_t l = 0; char e[64] = {0};
    if (stream_decode(d, mask, &b, &l, e, sizeof e)) return 0;
    size_t n = (size_t)W * H;
    int ok = (l >= n);
    if (ok) for (size_t i = 0; i < n; i++) if (b[i] != 255) { ok = 0; break; }
    free(b);
    return ok;
}

/* 无损直通：把页面原图的码流原样交出去（一位都不改）。
   支持两种源：
     kind 0 = DCTDecode 的 JPEG 字节；
     kind 1 = FlateDecode 的 zlib 流（8bit、无 predictor、RGB 或 Gray、无蒙版），
              解出来就是原像素，所以也是零误差。
   其它情况（渐进式/CMYK 蒙版/predictor/索引色…）返回 -2，交给重编码。 */
int mpk_pdf_page_stream2(mpk_pdf *d, int idx, const uint8_t **buf, size_t *len,
                         int *pw, int *ph, int *kind, int *ncomp, char *err, size_t errcap) {
    if (err && errcap) err[0] = 0;
    if (kind) *kind = 0;
    pobj *x = page_image_obj(d, idx, err, errcap);
    if (!x) return -1;
    pobj *fl = resolve(d, dict_get(d, x, "Filter"));
    if (fl && fl->t == T_ARR) {
        if (fl->n != 1) { snprintf(err, errcap, "多层过滤器"); return -2; }
        fl = resolve(d, fl->arr[0]);
    }
    if (resolve(d, dict_get(d, x, "Mask"))) { snprintf(err, errcap, "带色键蒙版"); return -2; }
    pobj *sm = resolve(d, dict_get(d, x, "SMask"));
    if (sm) {
        pobj *ww = resolve(d, dict_get(d, x, "Width"));
        pobj *hh = resolve(d, dict_get(d, x, "Height"));
        if (!ww || !hh || !smask_opaque(d, sm, (int)ww->i, (int)hh->i)) {
            snprintf(err, errcap, "带真透明蒙版"); return -2;
        }
    }
    pobj *im = resolve(d, dict_get(d, x, "ImageMask"));
    if (im && ((im->t == T_INT && im->i) || (im->t == T_BOOL && im->i))) {
        snprintf(err, errcap, "是蒙版图"); return -2;
    }
    if (resolve(d, dict_get(d, x, "Decode"))) { snprintf(err, errcap, "带 /Decode 反相"); return -2; }
    pobj *w = resolve(d, dict_get(d, x, "Width"));
    pobj *h = resolve(d, dict_get(d, x, "Height"));
    if (!w || !h) { snprintf(err, errcap, "图像无宽高"); return -2; }

    if (name_is(fl, "DCTDecode")) {
        mpk_img chk; memset(&chk, 0, sizeof chk);
        if (mpk_jpeg_decode_max(x->data, x->dlen, 0, &chk)) {
            snprintf(err, errcap, "原图 JPEG 我们解不了"); return -2;
        }
        int cw = chk.w, chh = chk.h;
        mpk_img_free(&chk);
        if (cw <= 0 || chh <= 0) { snprintf(err, errcap, "原图尺寸异常"); return -2; }
        *buf = x->data; *len = x->dlen;
        if (pw) *pw = cw;
        if (ph) *ph = chh;
        if (kind) *kind = 0;
        if (ncomp) *ncomp = 3;
        return 0;
    }

    if (name_is(fl, "FlateDecode") || !fl) {
        /* 有 predictor 的流不能直接搬（要反预测），这里只接朴素流 */
        pobj *dp = resolve(d, dict_get(d, x, "DecodeParms"));
        if (dp && dp->t == T_DICT) {
            pobj *pred = resolve(d, dict_get(d, dp, "Predictor"));
            if (pred && pred->i > 1) { snprintf(err, errcap, "带 predictor"); return -2; }
        }
        pobj *bpc = resolve(d, dict_get(d, x, "BitsPerComponent"));
        int bits = bpc ? (int)bpc->i : 8;
        if (bits != 8) { snprintf(err, errcap, "位深 %d", bits); return -2; }
        pobj *cs = resolve(d, dict_get(d, x, "ColorSpace"));
        int nc = 0;
        if (!cs || name_is(cs, "DeviceGray") || name_is(cs, "G")) nc = 1;
        else if (name_is(cs, "DeviceRGB") || name_is(cs, "RGB")) nc = 3;
        else if (cs->t == T_ARR && cs->n >= 2) {
            pobj *t0 = resolve(d, cs->arr[0]);
            if (name_is(t0, "ICCBased")) {
                pobj *is = resolve(d, cs->arr[1]);
                pobj *nn = resolve(d, dict_get(d, is, "N"));
                if (nn && (nn->i == 1 || nn->i == 3)) nc = (int)nn->i;
            } else if (name_is(t0, "CalRGB")) nc = 3;
            else if (name_is(t0, "CalGray")) nc = 1;
        }
        if (!nc) { snprintf(err, errcap, "色彩空间非 RGB/灰度"); return -2; }
        int W = (int)w->i, H = (int)h->i;
        if (W <= 0 || H <= 0 || W > 40000 || H > 40000) { snprintf(err, errcap, "图像尺寸异常"); return -2; }
        *buf = x->data; *len = x->dlen;
        if (pw) *pw = W;
        if (ph) *ph = H;
        if (kind) *kind = 1;
        if (ncomp) *ncomp = nc;
        return 0;
    }
    snprintf(err, errcap, "不是 JPEG/Flate 原图");
    return -2;
}

int mpk_pdf_page_stream(mpk_pdf *d, int idx, const uint8_t **buf, size_t *len,
                        int *pw, int *ph, char *err, size_t errcap) {
    return mpk_pdf_page_stream2(d, idx, buf, len, pw, ph, NULL, NULL, err, errcap);
}

void mpk_pdf_close(mpk_pdf *d) {
    if (d && d->base_objs) { free(d->base_objs); d->base_objs = NULL; d->nbase = 0; }
    if (d && d->tmp_tab) { free(d->tmp_tab); d->tmp_tab = NULL; d->ntmp = d->tmpcap = 0; }
    if (!d) return;
    for (int i = 0; i < d->an; i++) free(d->ak[i]);
    free(d->ak);
    free(d->page_obj);
    free(d->seen);
    free(d->tab);
    if (d->buf) {
        if (d->mapped) munmap((void *)d->buf, d->len);
        else free((void *)d->buf);
    }
    free(d);
}

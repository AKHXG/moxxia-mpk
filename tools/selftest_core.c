#include "mpk_core.h"
#include "mpk_inflate.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void) {
    enum { N = 7 };
    static unsigned char buf[N][50000];
    mpk_entry e[N];
    uint64_t lens[N];
    for (int i = 0; i < N; i++) {
        lens[i] = 1000 + (uint64_t)i * 6000;
        for (uint64_t k = 0; k < lens[i]; k++) buf[i][k] = (unsigned char)((i * 37 + k * 7) % 251);
        e[i].page_id = (uint32_t)i; e[i].width = 1200 + i; e[i].height = 1800; e[i].dpi = 300;
        e[i].codec = 0; e[i].cs = 1; e[i].data = buf[i]; e[i].len = lens[i];
    }
    e[5].data = buf[2]; e[5].len = lens[2];

    mpk_stats st;
    int rc = mpk_pack("/tmp/t.mpk", e, N, "测试.pdf", 123456, MPK_FLAG_PAGE_SHA | MPK_FLAG_DEDUP, &st);
    printf("pack rc=%d pages=%u out=%llu payload=%llu dedup=%u\n", rc,
           st.pages, (unsigned long long)st.out_bytes, (unsigned long long)st.payload_bytes, st.dedup_saved);
    char rep[8192];
    int bad = mpk_verify("/tmp/t.mpk", 4, rep, sizeof rep);
    printf("verify bad=%d\n%s", bad, rep);
    for (int i = 0; i < N; i++) {
        void *p = NULL; uint64_t l = 0; uint32_t w = 0, h = 0, pid = 0; uint8_t c = 0, cs = 0; uint16_t d = 0;
        rc = mpk_read_page("/tmp/t.mpk", (uint32_t)i, &p, &l, &w, &h, &c, &cs, &d, &pid);
        int ok = rc == 0 && l == e[i].len && memcmp(p, e[i].data, (size_t)l) == 0 &&
                 w == (uint32_t)(1200 + i) && pid == (uint32_t)i;
        printf("page %d rc=%d len=%llu ok=%d\n", i, rc, (unsigned long long)l, ok);
        mpk_free(p);
    }
    printf("page_count=%d\n", mpk_page_count("/tmp/t.mpk"));

    FILE *f = fopen("/tmp/t.z", "rb");
    if (f) {
        fseek(f, 0, SEEK_END); long zl = ftell(f); fseek(f, 0, SEEK_SET);
        unsigned char *zb = (unsigned char *)malloc((size_t)zl);
        if (fread(zb, 1, (size_t)zl, f) != (size_t)zl) return 2;
        fclose(f);
        unsigned char *out = NULL; size_t ol = 0;
        rc = mpk_inflate(zb, (size_t)zl, &out, &ol, 1);
        printf("inflate rc=%d len=%zu\n", rc, ol);
        FILE *g = fopen("/tmp/t.raw", "rb");
        fseek(g, 0, SEEK_END); long rl = ftell(g); fseek(g, 0, SEEK_SET);
        unsigned char *rb = (unsigned char *)malloc((size_t)rl);
        if (fread(rb, 1, (size_t)rl, g) != (size_t)rl) return 2;
        fclose(g);
        printf("inflate match=%d\n", ol == (size_t)rl && memcmp(out, rb, ol) == 0);
    }
    return 0;
}

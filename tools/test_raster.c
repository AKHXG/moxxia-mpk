/* 测试栅格化兜底路径：把 RGB 原始帧写成 dir/pNNNNN.rgb 再打包 */
#include "mpk_pack.h"
#include "mpk_core.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "用法: test_raster <in.rgb W H> <count> <outdir> <out.mpk>\n"); return 1; }
    int W = atoi(argv[2]), H = atoi(argv[3]), n = atoi(argv[4]);
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror("open"); return 1; }
    uint8_t *pix = malloc((size_t)W * H * 3);
    if (fread(pix, 1, (size_t)W * H * 3, f) != (size_t)W * H * 3) return 1;
    fclose(f);
    const char *dir = argv[5];
    for (int i = 0; i < n; i++) {
        char p[1024];
        snprintf(p, sizeof p, "%s/p%05d.rgb", dir, i);
        FILE *g = fopen(p, "wb");
        uint32_t hdr[2] = { (uint32_t)W, (uint32_t)H };
        fwrite(hdr, 4, 2, g);
        fwrite(pix, 1, (size_t)W * H * 3, g);
        fclose(g);
    }
    free(pix);
    mpk_preset pr; mpk_preset_balanced(&pr);
    mpk_stats st; memset(&st, 0, sizeof st);
    char rep[256] = {0};
    int rc = mpk_pack_rgbdir(dir, n, argv[6], "raster.pdf", 0, &pr, &st, rep, sizeof rep, NULL, NULL);
    printf("pack_rgbdir rc=%d %s pages=%u dedup=%u\n", rc, rep, st.pages, st.dedup_saved);
    if (rc) return 1;
    char vrep[4096];
    int v = mpk_verify(argv[6], 4, vrep, sizeof vrep);
    printf("verify rc=%d\n%s\n", v, vrep);
    return v;
}

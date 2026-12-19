/* 把 PDF 每页整页位图导出成 dir/pNNNNN.rgb（8 字节 LE w,h 头 + RGB），
   用于在没有系统渲染器的环境里测试 App 的栅格化兜底路径 */
#include "mpk_pdf.h"
#include "mpk_pack.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "用法: pdf2rgb <in.pdf> <outdir> [maxpages]\n"); return 1; }
    mpk_pdf *d = NULL;
    int rc = mpk_pdf_open(&d, argv[1]);
    if (rc) { fprintf(stderr, "open rc=%d\n", rc); return 1; }
    int n = mpk_pdf_page_count(d);
    int limit = argc > 3 ? atoi(argv[3]) : n;
    if (limit > n) limit = n;
    for (int i = 0; i < limit; i++) {
        mpk_img im; memset(&im, 0, sizeof im);
        char err[128] = {0};
        if (mpk_pdf_page_image(d, i, &im, err, sizeof err)) {
            fprintf(stderr, "page %d: %s\n", i + 1, err);
            mpk_pdf_reset(d);
            return 1;
        }
        char p[1024];
        snprintf(p, sizeof p, "%s/p%05d.rgb", argv[2], i);
        FILE *f = fopen(p, "wb");
        if (!f) { perror(p); return 1; }
        uint32_t hdr[2] = { (uint32_t)im.w, (uint32_t)im.h };
        fwrite(hdr, 4, 2, f);
        fwrite(im.pix, 1, (size_t)im.w * im.h * 3, f);
        fclose(f);
        mpk_img_free(&im);
        mpk_pdf_reset(d);
    }
    printf("%d 页已导出到 %s\n", limit, argv[2]);
    mpk_pdf_close(d);
    return 0;
}

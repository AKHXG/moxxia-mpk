/* 画质评估：把原 PDF 的页面位图缩到 MPK 页面的尺寸，逐像素算 PSNR（只依赖内核） */
#include "mpk_core.h"
#include "mpk_pack.h"
#include "mpk_pdf.h"
#include "mpk_jpeg.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "用法: psnr <in.pdf> <in.mpk> [页号从0开始，缺省=全部]\n");
        return 1;
    }
    mpk_pdf *d = NULL;
    if (mpk_pdf_open(&d, argv[1])) { fprintf(stderr, "打开 PDF 失败\n"); return 1; }
    int n = mpk_pdf_page_count(d);
    int only = argc > 3 ? atoi(argv[3]) : -1;
    double sum = 0; int cnt = 0;
    for (int i = 0; i < n; i++) {
        if (only >= 0 && i != only) continue;
        mpk_img im; memset(&im, 0, sizeof im);
        char err[128] = {0};
        if (mpk_pdf_page_image(d, i, &im, err, sizeof err)) { mpk_pdf_reset(d); continue; }
        void *buf = NULL; uint64_t len = 0; uint32_t w = 0, h = 0; uint8_t codec = 0, cs = 0;
        uint16_t dpi = 0; uint32_t pid = 0;
        if (mpk_read_page(argv[2], (uint32_t)i, &buf, &len, &w, &h, &codec, &cs, &dpi, &pid) || !buf) {
            mpk_img_free(&im); mpk_pdf_reset(d); continue;
        }
        mpk_img dec; memset(&dec, 0, sizeof dec);
        int rc = mpk_jpeg_decode(buf, (size_t)len, &dec);
        mpk_free(buf);
        if (rc) { mpk_img_free(&im); mpk_pdf_reset(d); continue; }
        mpk_img ref; memset(&ref, 0, sizeof ref);
        if (mpk_img_fit(&im, (int)(dec.w > dec.h ? dec.w : dec.h), &ref)) {
            mpk_img_free(&im); mpk_img_free(&dec); mpk_pdf_reset(d); continue;
        }
        mpk_img_free(&im);
        if (ref.w != (int)dec.w || ref.h != (int)dec.h) {
            /* 尺寸对不上就跳过，避免误算 */
            mpk_img_free(&ref); mpk_img_free(&dec); mpk_pdf_reset(d); continue;
        }
        double se = 0;
        size_t tot = (size_t)ref.w * ref.h * 3;
        for (size_t k = 0; k < tot; k++) {
            double df = (double)ref.pix[k] - (double)dec.pix[k];
            se += df * df;
        }
        double mse = se / (double)tot;
        double psnr = mse <= 1e-9 ? 99.0 : 10.0 * log10(255.0 * 255.0 / mse);
        printf("第 %d 页  %ux%u  PSNR %.2f dB\n", i + 1, (unsigned)dec.w, (unsigned)dec.h, psnr);
        sum += psnr; cnt++;
        mpk_img_free(&ref); mpk_img_free(&dec);
        mpk_pdf_reset(d);
    }
    if (cnt) printf("平均 %.2f dB（%d 页）\n", sum / cnt, cnt);
    mpk_pdf_close(d);
    return 0;
}

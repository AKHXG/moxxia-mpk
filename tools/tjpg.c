#include "mpk_jpeg.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: tjpg enc in.raw W H q sub out.jpg | dec in.jpg out.raw\n"); return 1; }
    if (!strcmp(argv[1], "enc")) {
        int w = atoi(argv[3]), h = atoi(argv[4]), q = atoi(argv[5]), sub = atoi(argv[6]), gray = (argc > 8 && atoi(argv[8]));
        FILE *f = fopen(argv[2], "rb");
        if (!f) { perror("open"); return 1; }
        uint8_t *rgb = (uint8_t *)malloc((size_t)w * h * 3);
        if (fread(rgb, 1, (size_t)w * h * 3, f) != (size_t)w * h * 3) return 1;
        fclose(f);
        double t0 = now();
        uint8_t *out = NULL; size_t len = 0;
        int rc = mpk_jpeg_encode(rgb, w, h, q, sub, gray, &out, &len);
        double t1 = now();
        printf("enc rc=%d bytes=%zu %.1f ms  %.1f KB/page-equivalent\n", rc, len, (t1 - t0) * 1000,
               len / 1024.0);
        if (rc == 0) { FILE *g = fopen(argv[7], "wb"); fwrite(out, 1, len, g); fclose(g); free(out); }
        free(rgb);
        return rc == 0 ? 0 : 1;
    }
    if (!strcmp(argv[1], "dec")) {
        FILE *f = fopen(argv[2], "rb");
        fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
        uint8_t *buf = (uint8_t *)malloc((size_t)n);
        if (fread(buf, 1, (size_t)n, f) != (size_t)n) return 1;
        fclose(f);
        mpk_img im;
        memset(&im, 0, sizeof(im));
        double t0 = now();
        int rc = mpk_jpeg_decode(buf, (size_t)n, &im);
        double t1 = now();
        printf("dec rc=%d %dx%d %.1f ms\n", rc, im.w, im.h, (t1 - t0) * 1000);
        if (rc == 0) { FILE *g = fopen(argv[3], "wb"); fwrite(im.pix, 1, (size_t)im.w * im.h * 3, g); fclose(g); }
        mpk_img_free(&im);
        free(buf);
        return rc == 0 ? 0 : 1;
    }
    if (!strcmp(argv[1], "fit")) {
        int w = atoi(argv[3]), h = atoi(argv[4]), md = atoi(argv[5]);
        FILE *f = fopen(argv[2], "rb");
        uint8_t *rgb = (uint8_t *)malloc((size_t)w * h * 3);
        if (fread(rgb, 1, (size_t)w * h * 3, f) != (size_t)w * h * 3) return 1;
        fclose(f);
        mpk_img src = {w, h, rgb}, dst;
        memset(&dst, 0, sizeof(dst));
        double t0 = now();
        int rc = mpk_img_fit(&src, md, &dst);
        double t1 = now();
        printf("fit rc=%d %dx%d -> %dx%d %.1f ms\n", rc, w, h, dst.w, dst.h, (t1 - t0) * 1000);
        if (rc == 0) { FILE *g = fopen(argv[6], "wb"); fwrite(dst.pix, 1, (size_t)dst.w * dst.h * 3, g); fclose(g); }
        mpk_img_free(&dst);
        free(rgb);
        return rc == 0 ? 0 : 1;
    }
    return 1;
}

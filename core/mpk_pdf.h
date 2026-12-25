/* MPK PDF：纯 C 的最小 PDF 读取器，目标是把"图像型页面"（漫画/扫描）整页抽取出来 */
#ifndef MPK_PDF_H
#define MPK_PDF_H
#include <stdint.h>
#include <stddef.h>
#include "mpk_jpeg.h"
#ifdef __cplusplus
extern "C" {
#endif

typedef struct mpk_pdf mpk_pdf;

typedef struct {
    int      index;
    double   w_pt, h_pt;     /* 页面尺寸（点） */
    int      img_w, img_h;   /* 页面图像像素尺寸，0 表示没有可用整页图 */
    int      full_image;     /* 1 = 单张整页图，可直接抽 */
    int      codec_hint;     /* 0=JPEG 1=Flate 2=CCITT 3=其它 */
    char     why[64];        /* full_image=0 的原因 */
} mpk_page;

/* 打开（整体读入内存）。返回 0 成功。 */
int  mpk_pdf_open(mpk_pdf **out, const char *path);
/* 打开失败的具体原因（阶段 + errno），仅在 mpk_pdf_open 返回非 0 后有效 */
const char *mpk_pdf_last_error(void);
/* 告诉解码器"页面最长边只需要 max_dim"，JPEG 会在 DCT 域直接降一半，省时省内存 */
void mpk_pdf_set_maxdim(mpk_pdf *d, int max_dim);

int  mpk_pdf_page_count(mpk_pdf *d);
int  mpk_pdf_page(mpk_pdf *d, int idx, mpk_page *pi);
/* 抽取第 idx 页的整页图像，解码为 RGB。max_dim>0 时在解码前不缩放（缩放交给调用方）。 */
int  mpk_pdf_page_image(mpk_pdf *d, int idx, mpk_img *img, char *err, size_t errcap);
uint64_t mpk_pdf_size(mpk_pdf *d);
/* 无损直通：交出第 idx 页原图的 JPEG 原始字节（不解码、不改一位）。
   返回 0 成功；-2 = 这页不支持直通（不是单张 JPEG / 带蒙版 / 渐进式等），调用方应改走重编码。
   指针只在下一次 mpk_pdf_reset/page* 调用前有效，调用方要立刻拷走。 */
int  mpk_pdf_page_stream(mpk_pdf *d, int idx, const uint8_t **buf, size_t *len,
                         int *pw, int *ph, char *err, size_t errcap);
/* 同上，但额外告诉调用方原始码流类型：0 = JPEG，1 = zlib 压的 8bit 行优先像素（*ncomp=1/3）。
   两种都是"原样搬运、零误差"。 */
int  mpk_pdf_page_stream2(mpk_pdf *d, int idx, const uint8_t **buf, size_t *len,
                          int *pw, int *ph, int *kind, int *ncomp, char *err, size_t errcap);
void mpk_pdf_close(mpk_pdf *d);
/* 释放上一个页调用产生的临时解析对象，长时间逐页处理时必须调用 */
void mpk_pdf_reset(mpk_pdf *d);

/* 透明蒙版(SMask)：1 = 合成到白底直接抽取（默认），0 = 视为不可直通、交给外部渲染器 */
void mpk_pdf_set_smask(int on);
int  mpk_pdf_get_smask(void);

#ifdef __cplusplus
}
#endif
#endif

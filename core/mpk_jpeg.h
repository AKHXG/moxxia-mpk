/* MPK 图像层：纯 C baseline JPEG 解码 / 缩放 / 编码，无任何第三方依赖 */
#ifndef MPK_JPEG_H
#define MPK_JPEG_H
#include <stdint.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int      w, h;
    uint8_t *pix;   /* RGB24，行紧密排列 */
} mpk_img;

/* 解码。仅支持 baseline/扩展顺序（SOF0/SOF1）；渐进式返回 -2 由上层回退。
   返回 0 成功，负值失败。 */
int  mpk_jpeg_decode(const void *data, size_t len, mpk_img *out);

/* 带目标尺寸的解码：长边不少于目标两倍时，直接在 DCT 域降到 1/2 并输出到目标尺寸，
   省掉全尺寸 IDCT + 色彩转换 + 再缩放（约快 2~3 倍，画质更好）。 */
int  mpk_jpeg_decode_max(const void *data, size_t len, int max_dim, mpk_img *out);

/* 编码：rgb 输入 RGB24，quality 1..100，subsample=1 走 4:2:0（体积小），0 走 4:4:4。
   *out 由调用方 free()。 */
int  mpk_jpeg_encode(const uint8_t *rgb, int w, int h, int quality, int subsample, int gray,
                     uint8_t **out, size_t *outlen);

/* 缩小后细节增强（3x3 反锐化）；amount 0.3~0.5，0 关闭，MPK_SHARP 可覆盖默认 */
void mpk_img_sharpen(mpk_img *im, double amount);
double mpk_sharp_default(void);
void   mpk_set_sharp(double v);   /* 运行时覆盖锐化强度，0 = 关闭 */

/* 等比缩小到最长边 <= max_dim（box 均值，抗摩尔纹）；若已足够小则直接拷贝。
   返回 0 成功。 */
int  mpk_img_fit(const mpk_img *src, int max_dim, mpk_img *dst);

/* 显式目标宽高的面积平均缩放（等比由调用方保证）；同尺寸时直接复制 */
int  mpk_img_area_resize(const mpk_img *src, int nw, int nh, mpk_img *dst);

/* 90 度旋转，ccw=1 逆时针；宽高互换，用来纠正手机竖拍视频的旋转标记 */
int  mpk_img_rotate90(const mpk_img *src, int ccw, mpk_img *dst);

/* 从灰度/二值缓冲构造 mpk_img（pix 为 RGB24 输出，调用方负责释放） */
int  mpk_img_from_gray(const uint8_t *g, int w, int h, int stride, mpk_img *out);

void mpk_img_free(mpk_img *im);

/* 灰度 1bpp（每行 ceil(w/8) 字节，MSB 优先）转 RGB，用于 CCITT 解码结果 */
int  mpk_img_from_bilevel(const uint8_t *bits, int w, int h, int rowbytes, int invert, mpk_img *out);

#ifdef __cplusplus
}
#endif
#endif

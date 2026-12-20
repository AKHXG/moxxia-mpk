/* MPK 视频：AVI/MOV 探测 + MJPEG 逐帧重压缩 + 任意视频零误差直通
   目标：不引入任何第三方库，也不假装能重编 H.264。
     · MJPEG（每帧就是 JPEG，AVI 里最常见）→ 用自研 JPEG 管线真压缩，帧率/时长不变；
     · 其它（H.264/HEVC/AV1…）→ 原始码流一位不改地装进 .mpk（VIDEO 标记），零误差，可原样导出。 */
#ifndef MPK_MEDIA_H
#define MPK_MEDIA_H

#include <stdint.h>
#include <stddef.h>
#include "mpk_core.h"
#include "mpk_pack.h"

typedef struct {
    char     kind[8];        /* "AVI" / "MP4"/"MOV" */
    char     vcodec[8];      /* "MJPG" / "avc1" / "hvc1" ... */
    char     acodec[8];      /* 有音轨时的编码；空 = 无音轨 */
    int      w, h;
    uint32_t frames;
    double   fps;
    double   duration;       /* 秒 */
    int      mjpeg;          /* 1 = 每帧 JPEG，可自研重压缩 */
    int      rot;            /* 显示旋转（0/90/180/270），来自 MP4 tkhd 矩阵：手机竖拍常见 */
    double   sar;            /* 像素宽高比（pasp），1.0 = 方形像素；≠1 说明显示时会被拉伸 */
    uint64_t file_bytes;
    char     note[96];
} mpk_video_info;

/* 只读探测；返回 0 成功，负值失败（err 里写原因） */
int mpk_video_probe(const char *path, mpk_video_info *vi, char *err, size_t cap);

/* 打包视频：
   lossless=0 且是 MJPEG → 逐帧解码/缩放/重编码（真压缩，10 倍档等预设都可用）；
   lossless=1 或不是 MJPEG → 整个文件原样入库（零误差），页数=1。
   cb 的 cur/total 按帧走。返回 0 成功；-10 不可处理；-11 打开失败；-12 写失败。 */
int mpk_vpack(const char *path, const char *out, const mpk_preset *pr, int lossless,
              mpk_stats *st, char *rep, size_t cap, mpk_progress_fn cb, void *ud);

/* 画质对比：容器帧 vs 原视频帧的逐帧 PSNR（只对 MJPEG 有意义）。返回 0 成功。 */
int mpk_vcompare(const char *video, const char *mpk, double *avg, double *minp, uint32_t *n,
                 char *err, size_t cap);

#endif

/* MPK (MòXiá Pack) container core — 纯 C，无图像编解码依赖，可直接用 NDK 编译 */
#ifndef MPK_CORE_H
#define MPK_CORE_H

#include <stdint.h>
#include "mpk_jpeg.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MPK_MAGIC       "MPK1"
#define MPK_TRAIL_MAGIC "MPKF"
#define MPK_VERSION     1

/* flags */
#define MPK_FLAG_PAGE_SHA   0x0001u  /* 索引后附 32 字节/页 SHA-256，用于逐页强校验 */
#define MPK_FLAG_DEDUP      0x0002u  /* 发生过去重（同内容页共用数据块） */

/* codec */
#define MPK_FLAG_VIDEO     0x0100u  /* 容器里装的是视频（页=帧，或整文件直通） */

#define MPK_CODEC_JPEG 0
#define MPK_CODEC_WEBP 1
#define MPK_CODEC_PNG  2
#define MPK_CODEC_RAW  3
#define MPK_CODEC_DEFLATE 4   /* zlib 压缩的 8bit 行优先像素；索引里的 cs 字段 = 通道数(1/3) */
#define MPK_CODEC_ZLIB_FILE 5 /* zlib 压缩的普通文件条目（文本等）；width 存原始字节数，非像素页 */
/* colorspace */
#define MPK_CS_GRAY 0
#define MPK_CS_RGB  1
#define MPK_CS_BW   2

/* 把一页解成 RGB（JPEG 页或无损直通的 DEFLATE 页都行）。返回 0 成功。 */
int mpk_page_rgb(const char *path, int idx, mpk_img *out);

typedef struct {
    uint32_t    page_id;   /* 0-based 原始页序，保证打开后页序与 PDF 一致 */
    uint32_t    width;
    uint32_t    height;
    uint16_t    dpi;
    uint8_t     codec;
    uint8_t     cs;
    const void *data;      /* 页面图像字节（JPEG/WebP/PNG ...） */
    uint64_t    len;
} mpk_entry;

typedef struct {
    uint32_t pages;
    uint64_t out_bytes;    /* 容器总字节 */
    uint32_t dedup_saved;  /* 被去重复用的页数 */
    uint64_t payload_bytes;
} mpk_stats;

/* 打包。out 为输出路径，e 为页数组，按 page_id 升序传入。
   返回 0 成功，负值失败（-1 参数，-2 IO，-3 无内存）。 */
int mpk_pack(const char *out, const mpk_entry *e, uint32_t n,
             const char *src_name, uint64_t src_size,
             uint32_t flags, mpk_stats *st);

/* 流式写入（逐页落盘，内存与页数无关） */
typedef struct mpk_writer mpk_writer;
int  mpk_writer_begin(mpk_writer **w, const char *path, const char *src_name,
                      uint64_t src_size, uint32_t flags, uint32_t page_count);
int  mpk_writer_put(mpk_writer *w, const mpk_entry *e);
/* 把外部文件的 [off, off+len) 原样写进容器（分块读，内存恒定；用于大文件直通） */
int  mpk_writer_put_file(mpk_writer *w, const mpk_entry *e, const char *path, uint64_t off, uint64_t len);
/* 直通写大文件时的进度回调（百分比 0~100，每变化 1% 调一次） */
typedef int  (*mpk_writer_prog_fn)(uint32_t pct, void *ud);   /* 返回 0 表示用户取消 */
void mpk_writer_set_progress(mpk_writer *w, mpk_writer_prog_fn fn, void *ud);
int  mpk_writer_end(mpk_writer *w, mpk_stats *st);
/* 视频容器：帧率写进头部的 reserved 字段（×1000），读取时原样取回 */
void mpk_writer_set_fps_milli(mpk_writer *w, uint32_t milli);
uint32_t mpk_video_fps_milli(const char *path);
int  mpk_is_video(const char *path);
void mpk_writer_abort(mpk_writer *w);

/* 校验。level: 1=头部/尾部 2=+索引 3=+每页CRC32 4=+每页SHA256 + 全文件SHA256
   rep 写入人类可读报告。返回 0 全通过，>0 表示失败项数量，<0 致命错误。 */
int mpk_verify(const char *path, int level, char *rep, size_t cap);

typedef struct {
    uint32_t version, flags;
    uint32_t page_count;
    uint64_t file_size, src_size;
    char     src_name[256];
} mpk_meta;

int  mpk_meta_get(const char *path, mpk_meta *m);
/* 只读元数据（不读数据块），data/len 为 NULL/0 */
int  mpk_index_entry(const char *path, uint32_t idx, mpk_entry *e);
int  mpk_page_count(const char *path);
const char *mpk_sha_engine_name(void);
int  mpk_extract_page_file(const char *path, uint32_t idx, const char *out, uint64_t *len_out);
int  mpk_read_page(const char *path, uint32_t idx, void **out, uint64_t *len,
                   uint32_t *w, uint32_t *h, uint8_t *codec, uint8_t *cs,
                   uint16_t *dpi, uint32_t *page_id);
void mpk_free(void *p);

/* 工具函数（供 JNI/上层复用） */
uint32_t mpk_crc32(uint32_t seed, const void *buf, size_t len);
void     mpk_sha256(const void *buf, size_t len, uint8_t out[32]);

#ifdef __cplusplus
}
#endif
#endif

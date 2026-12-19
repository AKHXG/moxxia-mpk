/*
 * MPK 阅读器（只读）· 纯 C99 · 零第三方依赖
 * ------------------------------------------------------------
 * 只做「打开 .mpk → 读元数据 → 按页取 JPEG 字节 → 校验」，
 * 不含任何压缩/打包代码，也不含图像解码（JPEG 交给系统解码器）。
 *
 * 特点：
 *   - 索引按需 seek 读取，不把整个索引塞进内存（30 万页也能开）；
 *   - 开头 128B 头损坏时自动改用文件尾的头副本；
 *   - 主索引损坏时自动整体改用备份索引；
 *   - 某页 CRC 不符时用备份索引重取该页；
 *   - 每页数据块是 baseline JPEG，可直接 BitmapFactory / ImageIO 解码。
 */
#ifndef MPK_READER_H
#define MPK_READER_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 返回值 */
#define MPK_R_OK        0
#define MPK_R_EIO     (-1)   /* 打不开 / 读失败 */
#define MPK_R_EFMT    (-2)   /* 不是 MPK，或头 + 尾副本都坏 */
#define MPK_R_EVER    (-3)   /* 版本不支持（> 1） */
#define MPK_R_EIDX    (-4)   /* 索引损坏，且没有可用备份 */
#define MPK_R_EPAGE   (-5)   /* 页号越界 */
#define MPK_R_ENOMEM  (-6)   /* 内存不足 */
#define MPK_R_ECRC    (-7)   /* 该页数据 CRC 不符（数据仍会返回，自行决定要不要画） */

/* 容器 flags */
#define MPK_R_F_PAGE_SHA 0x0001u
#define MPK_R_F_DEDUP    0x0002u

/* 页内 codec */
#define MPK_R_CODEC_JPEG 0
#define MPK_R_CODEC_WEBP 1
#define MPK_R_CODEC_PNG  2
#define MPK_R_CODEC_RAW  3

typedef struct mpk_r mpk_r;

typedef struct {
    uint32_t version;        /* 容器版本，当前 1 */
    uint32_t flags;          /* bit0 逐页 SHA，bit1 有去重 */
    uint32_t page_count;
    uint64_t file_size;      /* .mpk 文件字节数 */
    uint64_t src_size;       /* 原始 PDF 字节数（0 表示未知） */
    uint64_t payload_bytes;  /* 页面数据区字节数 */
    int      from_tail;      /* 1 = 主头损坏，已用文件尾的头副本 */
    int      has_backup;     /* 1 = 有可用备份索引 */
    char     src_name[256];  /* 原文件名，UTF-8 */
    uint8_t  file_sha256[32];/* 全文件 SHA（可能全 0） */
} mpk_r_meta;

typedef struct {
    uint32_t page_id;   /* 原始页序（0 起） */
    uint32_t width;
    uint32_t height;
    uint16_t dpi;       /* 0 = 未知 */
    uint8_t  codec;     /* MPK_R_CODEC_* */
    uint8_t  cs;        /* 0 灰度 / 1 RGB / 2 黑白 */
    uint64_t blob_off;  /* 相对数据区起点 */
    uint64_t blob_len;
    uint32_t crc32;
    int      has_sha;
    uint8_t  sha256[32];
} mpk_r_page;

/* 打开：成功返回 MPK_R_OK，*out 需用 mpk_r_close 关闭 */
int  mpk_r_open(const char *path, mpk_r **out);
void mpk_r_close(mpk_r *r);

void     mpk_r_get_meta(const mpk_r *r, mpk_r_meta *m);
uint32_t mpk_r_page_count(const mpk_r *r);

/* 只读索引项（不读数据块）：拿尺寸 / codec / 字节数 */
int  mpk_r_page_info(mpk_r *r, uint32_t idx, mpk_r_page *p);

/* 读一页数据块（malloc，调用方用 mpk_r_free 释放）。
 * 成功返回 MPK_R_OK；返回 MPK_R_ECRC 时数据仍有效，只是 CRC 不符。 */
int  mpk_r_read_page(mpk_r *r, uint32_t idx, void **buf, size_t *len, mpk_r_page *p);

/* 校验：1=头/尾 2=+索引 3=+逐页 CRC 4=+逐页 SHA 与全文件 SHA
 * rep 写入人类可读报告（可为 NULL）。返回失败项数量，0 表示全通过。 */
int  mpk_r_verify(mpk_r *r, int level, char *rep, size_t cap);

void     mpk_r_free(void *p);
uint32_t mpk_r_crc32(uint32_t seed, const void *buf, size_t len);
void     mpk_r_sha256(const void *buf, size_t len, uint8_t out[32]);

#ifdef __cplusplus
}
#endif
#endif /* MPK_READER_H */

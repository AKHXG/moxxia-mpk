/* Aster-OS 包格式读取：ASPA(.asp) / ASEPKG1(.ase) / AUP1(.aup) / 未知
 * 规范来源：github.com/Maxx-EX/aster-pkg/spec —— 只读解析，不改写、不重打包。
 * 纯 C，零依赖（CRC32 用内核里已有的 mpk_crc32）。 */
#ifndef MPK_ASTER_H
#define MPK_ASTER_H
#include <stdint.h>
#include <stddef.h>

typedef struct {
    char   kind[16];      /* "ASPA" / "ASEPKG1" / "AUP1" / "XING" / "未知" */
    char   name[64];      /* 包名（ase）或标题（asp），xn 为文件名 */
    char   version[32];   /* 版本串 / u16 版本 */
    char   category[32];  /* ase 分类码 */
    char   desc[160];     /* ase 描述 */
    char   ex3[32];       /* aup 的 EX3 指纹（24 hex） */
    uint32_t hdr_len;     /* 头长度 */
    uint64_t body_len;    /* 包体字节数 */
    uint64_t file_len;    /* 文件总长 */
    uint32_t crc_field;   /* 头里记录的 CRC32 */
    uint32_t crc_actual;  /* 实算 CRC32（body_len<=256MB 时算） */
    int      crc_ok;      /* -1 未算 / 0 不符 / 1 通过 */
    int      layout_ok;   /* 偏移与长度自洽 */
    char     note[192];   /* 校验结论 */
} aster_pkg;

/* 返回 0 = 认出来了（字段已填），-1 = 不是这些格式或读不了 */
int aster_probe(const char *path, aster_pkg *p);

#endif

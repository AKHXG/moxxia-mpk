/* MPK 纯 C inflate（DEFLATE 解压 / zlib 封装），无 zlib 依赖 */
#ifndef MPK_INFLATE_H
#define MPK_INFLATE_H
#include <stdint.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
/* 返回 0 成功；out 由调用方 free()。auto_zlib=1 时自动跳过 2 字节 zlib 头并校验 adler32。 */
int mpk_inflate(const void *src, size_t slen, uint8_t **out, size_t *outlen, int auto_zlib);
#ifdef __cplusplus
}
#endif
#endif

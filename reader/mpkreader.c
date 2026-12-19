/* mpkreader —— 命令行测试/参考用法
 *   gcc -O2 -o mpkreader mpk_reader.c mpkreader.c
 *   ./mpkreader book.mpk              # 元数据 + 3 级校验
 *   ./mpkreader book.mpk --deep       # 4 级校验（逐页 SHA + 全文件 SHA）
 *   ./mpkreader book.mpk --dump 0 out.jpg   # 导出第 1 页原始 JPEG
 */
#include "mpk_reader.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "用法: %s <file.mpk> [--deep] [--dump <页号> <out.jpg>]\n", argv[0]);
        return 2;
    }
    mpk_r *r = NULL;
    int rc = mpk_r_open(argv[1], &r);
    if (rc != MPK_R_OK) {
        printf("打开失败: %d\n", rc);
        return 1;
    }
    mpk_r_meta m;
    mpk_r_get_meta(r, &m);
    printf("版本      %u   flags 0x%04x%s%s\n", m.version, m.flags,
           (m.flags & MPK_R_F_PAGE_SHA) ? " [PAGE_SHA]" : "",
           (m.flags & MPK_R_F_DEDUP) ? " [DEDUP]" : "");
    printf("页数      %u\n", m.page_count);
    printf("文件大小  %.2f MB (%llu B)\n", m.file_size / 1048576.0, (unsigned long long)m.file_size);
    printf("原始大小  %.2f MB\n", m.src_size / 1048576.0);
    printf("原始文件  %s\n", m.src_name[0] ? m.src_name : "(未记录)");
    printf("数据区    %.2f MB\n", m.payload_bytes / 1048576.0);
    if (m.from_tail) printf("注意      主头损坏，已用尾部头副本\n");
    if (m.has_backup) printf("备份索引  有\n");

    mpk_r_page p;
    if (mpk_r_page_info(r, 0, &p) == MPK_R_OK)
        printf("第 1 页   %ux%u  codec=%u  %llu B\n", p.width, p.height, p.codec,
               (unsigned long long)p.blob_len);

    int deep = 0, dump = -1;
    const char *dumpOut = NULL;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--deep")) deep = 1;
        else if (!strcmp(argv[i], "--dump") && i + 2 < argc) { dump = atoi(argv[++i]); dumpOut = argv[++i]; }
    }

    char rep[8192];
    rep[0] = 0;
    int bad = mpk_r_verify(r, deep ? 4 : 3, rep, sizeof rep);
    printf("---- 校验（%d 级）----\n%s", deep ? 4 : 3, rep);
    printf("结果：%s\n", bad ? "有问题" : "全部通过");

    if (dump >= 0 && dumpOut) {
        void *buf = NULL; size_t len = 0; mpk_r_page pg;
        int rc2 = mpk_r_read_page(r, (uint32_t)dump, &buf, &len, &pg);
        if (buf) {
            FILE *f = fopen(dumpOut, "wb");
            if (f) { fwrite(buf, 1, len, f); fclose(f); }
            printf("导出第 %d 页 → %s（%zu B，%ux%u，读返回 %d）\n", dump + 1, dumpOut, len, pg.width, pg.height, rc2);
            mpk_r_free(buf);
        } else {
            printf("导出失败: %d\n", rc2);
        }
    }
    mpk_r_close(r);
    return bad ? 1 : 0;
}

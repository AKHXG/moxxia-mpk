/* MPK 打包流程：PDF 页 → 解码 → 缩放 → 重编码 → 容器 */
#ifndef MPK_PACK_H
#define MPK_PACK_H
#include "mpk_core.h"
#include <stddef.h>

typedef struct {
    int max_dim;      /* 页面最长边像素上限 */
    int quality;      /* JPEG 质量 1..100 */
    int subsample;    /* 1=4:2:0 0=4:4:4 */
    int gray;         /* 0=彩色 1=强制灰度 2=自动判断 */
    int dedup;        /* 1=相同页只存一份 */
    int sha;          /* 1=逐页 SHA-256 */
    int lossless;     /* 1=无损直通（原图 JPEG 一位不改；不解码、不缩放、不重编码） */
    double min_psnr;  /* >0 时开画质守卫：单页重编码 PSNR 低于此值就自动提质量，仍不够则直通原图 */
    int passthrough_fallback; /* 1=重编码页在守卫下仍不达标时，允许改用原图直通兜底 */
} mpk_preset;

void mpk_preset_maxq(mpk_preset *p);
void mpk_preset_vmaxq(mpk_preset *p);      /* 视频原画：原分辨率 / q88 / 4:2:0 / 守卫 38dB（只提质量，不直通；实测 40.4dB、体积 88%） */
void mpk_preset_lossless(mpk_preset *p);  /* 无损：原图码流直通，零误差 */
void mpk_preset_balanced(mpk_preset *p);   /* 均衡：1600px / q74 */
void mpk_preset_high(mpk_preset *p);       /* 高清：2000px / q82 */
void mpk_preset_extreme(mpk_preset *p);    /* 极限：1280px / q64 */
void mpk_preset_ultra(mpk_preset *p);      /* 超极限：1080px / q56 */
void mpk_preset_economy(mpk_preset *p);    /* 经济：960px / q48 */
void mpk_preset_extreme2(mpk_preset *p);   /* 极致：880px / q40 */
void mpk_preset_bone(mpk_preset *p);       /* 骨感：760px / q34 */

/* 进度回调：cur/total，返回非 0 可中止 */
typedef int (*mpk_progress_fn)(int cur, int total, void *ud);

/* 打包单个 PDF。返回 0 成功；-10 存在不可直接打包的页面（rep 里写原因）；
   -11 打开失败；-12 容器写入失败；-3 内存不足 */
int mpk_pack_pdf(const char *pdf_path, const char *out_path, const mpk_preset *pr,
                 mpk_stats *st, char *rep, size_t cap, mpk_progress_fn cb, void *ud);

/* 从栅格目录打包：dir/p%05d.rgb，文件头 8 字节 = w,h (LE u32) 后接 RGB 数据。
   供 App 端用系统渲染器栅格化后调用（矢量/文字/CCITT/JBIG2 等页面的兜底路径）。 */
/* 保证压缩比（至少压到 原文件/ratio 以下）；ratio>=2 */

/* 并发线程数（0=自动，按核数但不超过 4）；对后续所有打包调用生效 */
void mpk_set_threads(int n);
int  mpk_get_threads(void);

/* 色度子采样：1 = 4:2:0（默认，体积小），0 = 4:4:4（彩色细节更利落） */
void mpk_set_subsample(int v);
int  mpk_get_subsample(void);

/* 抽样预估整本体积（字节）；<0 为错误码（-11 打不开 / -10 需栅格化） */
double mpk_estimate_pdf(const char *pdf_path, const mpk_preset *pr, int *pages_out, double *dup_out);

int mpk_pack_pdf_guaranteed(const char *pdf_path, const char *out_path, int ratio, int gray_mode,
                            int dedup, int sha, mpk_stats *st, char *rep, size_t cap,
                            mpk_progress_fn cb, void *ud);

int mpk_pack_rgbdir(const char *dir, int count, const char *out_path, const char *src_name,
                    uint64_t src_size, const mpk_preset *pr, mpk_stats *st,
                    char *rep, size_t cap, mpk_progress_fn cb, void *ud);

/* 按目标体积自动选档：先用抽样页测出各档单页体积，选最大画质仍能装进 target_bytes 的一档，
   再整本打包（只多花十几秒抽样，不会全本反复重压）。rep 里回填实际选中的档位。 */
int mpk_pack_pdf_target(const char *pdf_path, const char *out_path, uint64_t target_bytes,
                        int gray_mode, int dedup, int sha, mpk_stats *st,
                        char *rep, size_t cap, mpk_progress_fn cb, void *ud);

/* 栅格目录版的目标体积模式：抽样 8 页定档，最多重打两次，页图已在本地所以重打很快 */
int mpk_pack_rgbdir_target(const char *dir, int count, const char *out_path, const char *src_name,
                           uint64_t src_size, uint64_t target_bytes, int gray_mode, int dedup, int sha,
                           mpk_stats *st, char *rep, size_t cap, mpk_progress_fn cb, void *ud);

/* 单页打包（供 App 端逐页栅格化后调用） */
int mpk_pack_from_jpegs(const char *out_path, const char *src_name, uint64_t src_size,
                        char **blobs, size_t *lens, int *ws, int *hs, int n,
                        const mpk_preset *pr, mpk_stats *st);

#endif

/* 开发用：设置 MPK_PACK_DBG=1 时打印分阶段耗时 */
void mpk_pack_dump_stage_times(void);

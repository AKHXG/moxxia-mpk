#include "aster.h"
#include "mpk_core.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t rd16(const uint8_t *p) { return (uint16_t)((uint16_t)p[0] | (uint16_t)p[1] << 8); }

static void cp(char *dst, size_t cap, const char *src, size_t n) {
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = 0;
}

/* 算包体 CRC32；包体过大就跳过（避免为了看一眼就把 1GB 读进内存） */
static void calc_crc(const char *path, aster_pkg *p) {
    p->crc_ok = -1;
    if (p->body_len == 0 || p->body_len > 256ull * 1024 * 1024) return;
    FILE *f = fopen(path, "rb");
    if (!f) return;
    if (fseek(f, (long)p->hdr_len, SEEK_SET)) { fclose(f); return; }
    uint8_t *buf = (uint8_t *)malloc(1u << 20);
    if (!buf) { fclose(f); return; }
    uint32_t crc = 0;
    uint64_t left = p->body_len;
    while (left > 0) {
        size_t want = left > (1u << 20) ? (1u << 20) : (size_t)left;
        size_t got = fread(buf, 1, want, f);
        if (!got) break;
        crc = mpk_crc32(crc, buf, got);
        left -= got;
    }
    free(buf);
    fclose(f);
    if (left == 0) { p->crc_actual = crc; p->crc_ok = (crc == p->crc_field); }
}

int aster_probe(const char *path, aster_pkg *p) {
    memset(p, 0, sizeof *p);
    cp(p->kind, sizeof p->kind, "未知", strlen("未知"));
    p->crc_ok = -1;
    struct stat sb;
    if (stat(path, &sb) || !S_ISREG(sb.st_mode)) return -1;
    p->file_len = (uint64_t)sb.st_size;

    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    uint8_t h[96];
    size_t n = fread(h, 1, sizeof h, f);
    fclose(f);
    if (n < 4) return -1;
    char ext[16] = "";
    const char *dot = strrchr(path, '.');
    if (dot && strlen(dot) < sizeof ext) { strncpy(ext, dot, sizeof ext - 1); for (char *q = ext; *q; q++) if (*q >= 'A' && *q <= 'Z') *q += 32; }

    if (n >= 32 && !memcmp(h, "ASPA", 4)) {
        uint32_t ver = rd32(h + 4), off = rd32(h + 8), len = rd32(h + 12);
        cp(p->kind, sizeof p->kind, "ASPA", 4);
        cp(p->name, sizeof p->name, (const char *)h + 16, 16);
        snprintf(p->version, sizeof p->version, "v%u", ver);
        p->hdr_len = off ? off : 32;
        p->body_len = len;
        p->layout_ok = (off == 32 && (uint64_t)len + 32 == p->file_len && n >= 32);
        /* 包体应当是 AArch64 ELF */
        int elf = 0;
        FILE *g = fopen(path, "rb");
        if (g) { uint8_t e[20]; if (fseek(g, 32, SEEK_SET) == 0 && fread(e, 1, 20, g) == 20) {
            if (!memcmp(e, "\x7f" "ELF", 4) && e[4] == 2 && rd16(e + 18) == 0xB7) elf = 1; }
            fclose(g); }
        snprintf(p->note, sizeof p->note, p->layout_ok
                 ? (elf ? "头/长度自洽，包体是 AArch64 ELF64 可执行 —— `launch` 可直接跑"
                        : "头/长度自洽，但包体不是 AArch64 ELF64（aster 可能拒绝加载）")
                 : "偏移或长度与文件实际大小不符，按规范视为损坏");
        return 0;
    }

    if (n >= 96 && !memcmp(h, "ASEPKG1", 7)) {
        cp(p->kind, sizeof p->kind, "ASEPKG1", 7);
        cp(p->name, sizeof p->name, (const char *)h + 0x08, 16);
        cp(p->version, sizeof p->version, (const char *)h + 0x18, 12);
        cp(p->category, sizeof p->category, (const char *)h + 0x2C, 8);
        cp(p->desc, sizeof p->desc, (const char *)h + 0x34, 44);
        p->hdr_len = 96;
        p->body_len = rd32(h + 0x24);
        p->crc_field = rd32(h + 0x28);
        p->layout_ok = (96ull + p->body_len == p->file_len);
        calc_crc(path, p);
        if (p->crc_ok == 1) snprintf(p->note, sizeof p->note, "包体 CRC32 %08X 通过", p->crc_actual);
        else if (p->crc_ok == 0) snprintf(p->note, sizeof p->note, "包体 CRC32 不符：头里 %08X，实算 %08X", p->crc_field, p->crc_actual);
        else snprintf(p->note, sizeof p->note, "包体过大或读不了，CRC 未校验");
        if (!p->layout_ok) strncat(p->note, "（头声明的包体长度与文件大小不符）", sizeof p->note - strlen(p->note) - 1);
        return 0;
    }

    if (n >= 28 && !memcmp(h, "AUP1", 4)) {
        cp(p->kind, sizeof p->kind, "AUP1", 4);
        uint16_t ver = rd16(h + 4), build = rd16(h + 6);
        p->hdr_len = 28;
        p->body_len = rd32(h + 8);
        p->crc_field = rd32(h + 12);
        snprintf(p->version, sizeof p->version, "%u.%u", ver >> 8, ver & 0xFF);
        snprintf(p->name, sizeof p->name, "build %u", build);
        for (int i = 0; i < 12; i++) sprintf(p->ex3 + i * 2, "%02X", h[0x10 + i]);
        p->layout_ok = (28ull + p->body_len == p->file_len);
        calc_crc(path, p);
        if (p->crc_ok == 1) snprintf(p->note, sizeof p->note, "主体 CRC32 %08X 通过，EX3 与目标机一致即可安装", p->crc_actual);
        else if (p->crc_ok == 0) snprintf(p->note, sizeof p->note, "主体 CRC32 不符：头里 %08X，实算 %08X", p->crc_field, p->crc_actual);
        else snprintf(p->note, sizeof p->note, "主体过大，CRC 未校验");
        return 0;
    }

    if (!strcmp(ext, ".xn")) {
        cp(p->kind, sizeof p->kind, "XING", 4);
        const char *base = strrchr(path, '/');
        cp(p->name, sizeof p->name, base ? base + 1 : path, strlen(base ? base + 1 : path));
        p->hdr_len = 0;
        p->body_len = p->file_len;
        p->layout_ok = 1;
        snprintf(p->note, sizeof p->note, "星语源码（UTF-8 文本），xingc 编译成 .asp");
        return 0;
    }
    return -1;
}

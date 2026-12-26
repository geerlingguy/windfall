/*
 * SPDX-License-Identifier: MIT
 * ASTC, ETC2 and EAC textures for apps. AMD's cards can't read them, so the renderer keeps them as plain texels and unpacks
 * the blocks as they arrive, ETC2 and EAC with Mesa's decoder. Not here: reading the blocks back. Included by malum_appd.c.
 */
#include "malum_app_astc.h"
#include "util/format/u_formats.h"
/* util/texcompress_etc.h in new versions of Mesa, main/texcompress_etc.h in older ones (renderer/etc2.c) */
void _mesa_unpack_etc2_format(uint8_t *dst_row, unsigned dst_stride, const uint8_t *src_row, unsigned src_stride,
                              unsigned src_width, unsigned src_height, enum pipe_format format, bool bgra);

#define BLOCKS_BAND (1u << 20)   /* texels decoded at a time */
#define BLOCKS_THREADS 4u        /* 30 to 200 million texels a second each */
#define BLOCKS_FEW (1u << 16)    /* so many texels need only one */

/* The format that stands in for one of blocks, or 0 for any other format */
static uint32_t blocks_plain(uint32_t format) {
    struct ma_block b;
    if (format < 170 || !ma_compressed(format, &b)) return 0;
    switch (format) {
    case 170: return 20; /* R16Unorm */
    case 172: return 22; /* R16Snorm */
    case 174: return 60; /* RG16Unorm */
    case 176: return 62; /* RG16Snorm */
    case 179: case 181: case 183: return 71; /* RGBA8Unorm_sRGB */
    }
    return format >= 222 ? 115 /* RGBA16Float */ : format >= 186 && format < 204 ? 71 : 70;
}
static enum pipe_format blocks_pipe(uint32_t format) {
    static const enum pipe_format etc[14] = {
        [0] = PIPE_FORMAT_ETC2_R11_UNORM, [2] = PIPE_FORMAT_ETC2_R11_SNORM, [4] = PIPE_FORMAT_ETC2_RG11_UNORM,
        [6] = PIPE_FORMAT_ETC2_RG11_SNORM, [8] = PIPE_FORMAT_ETC2_RGBA8, [9] = PIPE_FORMAT_ETC2_SRGBA8,
        [10] = PIPE_FORMAT_ETC2_RGB8, [11] = PIPE_FORMAT_ETC2_SRGB8, [12] = PIPE_FORMAT_ETC2_RGB8A1,
        [13] = PIPE_FORMAT_ETC2_SRGB8A1};
    return format < 186 ? etc[format - 170] : PIPE_FORMAT_NONE; /* none: ASTC */
}
struct blocks_part {
    uint8_t *to;
    const uint8_t *from;
    uint64_t row;
    uint32_t w, h, texel, format;
};
static void *blocks_part(void *v) {
    const struct blocks_part *p = v;
    if (blocks_pipe(p->format)) {
        _mesa_unpack_etc2_format(p->to, p->w * p->texel, p->from, (unsigned)p->row, p->w, p->h, blocks_pipe(p->format), false);
        return NULL;
    }
    const int profile = p->format >= 222 ? ASTC_HDR : p->format < 204 ? ASTC_SRGB : ASTC_LDR;
    struct ma_block b;
    ma_compressed(p->format, &b);
    for (uint32_t y = 0; y < p->h; y += b.h)
        for (uint32_t x = 0; x < p->w; x += b.w) {
            uint16_t texels[12 * 12 * 4];
            const uint32_t w = p->w - x < b.w ? p->w - x : b.w, h = p->h - y < b.h ? p->h - y : b.h;
            astc_block(p->from + y / b.h * p->row + x / b.w * 16, b.w, b.h, profile, texels);
            for (uint32_t i = 0; i < h; i++) {
                const uint16_t *in = texels + 4 * i * b.w;
                uint8_t *out = p->to + ((size_t)(y + i) * p->w + x) * p->texel;
                if (profile == ASTC_HDR) memcpy(out, in, w * 8);
                else if (profile == ASTC_SRGB) for (uint32_t c = 0; c < 4 * w; c++) out[c] = (uint8_t)in[c];
                else for (uint32_t c = 0; c < 4 * w; c++) out[c] = (uint8_t)((in[c] * 255u + 32767) / 65535);
            }
        }
    return NULL;
}
/* w x h texels from blocks of bh rows, shared between threads */
static void blocks_decode(uint8_t *to, const uint8_t *from, uint64_t row, uint32_t w, uint32_t h, uint32_t bh, uint32_t texel,
                          uint32_t format) {
    const uint32_t down = (h + bh - 1) / bh, parts = w * h <= BLOCKS_FEW ? 1 : down < BLOCKS_THREADS ? down : BLOCKS_THREADS;
    struct blocks_part p[BLOCKS_THREADS];
    pthread_t t[BLOCKS_THREADS];
    int runs[BLOCKS_THREADS] = {0};
    for (uint32_t i = 0; i < parts; i++) {
        const uint32_t y = down * i / parts, next = down * (i + 1) / parts;
        p[i] = (struct blocks_part){to + (size_t)w * texel * y * bh, from + y * row, row, w,
                                    (i + 1 == parts ? h : next * bh) - y * bh, texel, format};
        runs[i] = i + 1 < parts && !pthread_create(&t[i], NULL, blocks_part, &p[i]);
        if (!runs[i]) blocks_part(&p[i]);
    }
    for (uint32_t i = 0; i < parts; i++)
        if (runs[i]) pthread_join(t[i], NULL);
}
/* blocks into a texture: rows of blocks are `row` bytes apart, images `image`, and `room` bytes are there */
static int blocks_write(struct obj *t, uint32_t level, uint32_t slice, const uint32_t origin[3], const uint32_t size[3],
                        const uint8_t *src, uint64_t row, uint64_t image, uint64_t room) {
    struct ma_block b;
    ma_compressed(t->blocks, &b);
    const uint32_t texel = t->shape.pixel_format < 60 ? 2 : t->shape.pixel_format == 115 ? 8 : 4;
    if (level >= t->shape.mip_levels) return bad("no such level");
    const uint32_t w = t->shape.width >> level ? t->shape.width >> level : 1;
    const uint32_t h = t->shape.height >> level ? t->shape.height >> level : 1;
    if (origin[0] % b.w || origin[1] % b.h || origin[0] >= w || origin[1] >= h) return bad("blocks outside the texture");
    /* a level's last blocks reach past its edge, and apps may count them whole */
    const uint32_t sw = size[0] < w - origin[0] ? size[0] : w - origin[0], sh = size[1] < h - origin[1] ? size[1] : h - origin[1];
    const uint32_t across = (sw + b.w - 1) / b.w, down = (sh + b.h - 1) / b.h;
    if (!across || !down || !size[2]) return 0;
    if (down == 1) row = (uint64_t)across * b.bytes;
    if (size[2] == 1) image = 0;
    if (row < (uint64_t)across * b.bytes || row > room || image > room ||
        (size[2] - 1) * image + (down - 1) * row + (uint64_t)across * b.bytes > room)
        return bad("cut-off blocks");
    uint32_t band = BLOCKS_BAND / (sw * b.h); /* in rows of blocks */
    band = band ? band < down ? band : down : 1;
    uint8_t *texels = malloc((size_t)sw * texel * band * b.h);
    if (!texels) return bad("out of memory");
    int rc = 0;
    for (uint32_t z = 0; z < size[2] && !rc; z++)
        for (uint32_t y = 0; y < down && !rc; y += band) {
            const uint32_t top = y * b.h, rows = sh - top < band * b.h ? sh - top : band * b.h;
            const unsigned at[3] = {origin[0], origin[1] + top, origin[2] + z}, n[3] = {sw, rows, 1};
            blocks_decode(texels, src + z * image + y * row, row, sw, rows, b.h, texel, t->blocks);
            rc = rwa_texture_write(t->tex, level, slice, at, n, texels, sw * texel, why, sizeof why);
        }
    free(texels);
    return rc;
}

/*
 * SPDX-License-Identifier: MIT
 * ASTC textures for apps. AMD's cards can't read them, so the renderer keeps them as RGBA8 and Mesa's decoder unpacks the
 * blocks as they arrive. Not here: the HDR formats, and reading the blocks back. Included by malum_appd.c.
 */
#include "util/texcompress_astc.h"

#define ASTC_BAND (1u << 20)   /* texels decoded at a time */
#define ASTC_THREADS 4u        /* 30 to 50 million texels a second each: a fifth of a second for 2048x2048 with one */
#define ASTC_FEW (1u << 16)    /* so many texels need only one */

/* The format that stands in for an ASTC one: RGBA8Unorm_sRGB, RGBA8Unorm, or 0 for any other format */
static uint32_t astc_plain(uint32_t format) {
    struct ma_block b;
    if (format < 186 || format > 218 || !ma_compressed(format, &b)) return 0;
    return format < 204 ? 71 : 70;
}
static enum pipe_format astc_pipe(uint32_t format) {
    static const enum pipe_format of[15] = {
        PIPE_FORMAT_ASTC_4x4, PIPE_FORMAT_ASTC_5x4, PIPE_FORMAT_ASTC_5x5, PIPE_FORMAT_ASTC_6x5, PIPE_FORMAT_ASTC_6x6,
        PIPE_FORMAT_NONE, PIPE_FORMAT_ASTC_8x5, PIPE_FORMAT_ASTC_8x6, PIPE_FORMAT_ASTC_8x8, PIPE_FORMAT_ASTC_10x5,
        PIPE_FORMAT_ASTC_10x6, PIPE_FORMAT_ASTC_10x8, PIPE_FORMAT_ASTC_10x10, PIPE_FORMAT_ASTC_12x10, PIPE_FORMAT_ASTC_12x12};
    const enum pipe_format f = of[(format - 186) % 18];
    return format < 204 ? util_format_srgb(f) : f;
}
struct astc_part {
    uint8_t *to;
    const uint8_t *from;
    uint64_t row;
    uint32_t w, h;
    enum pipe_format format;
};
static void *astc_part(void *v) {
    const struct astc_part *p = v;
    _mesa_unpack_astc_2d_ldr(p->to, p->w * 4, p->from, (unsigned)p->row, p->w, p->h, p->format);
    return NULL;
}
/* w x h texels from blocks of bh rows, shared between threads */
static void astc_decode(uint8_t *to, const uint8_t *from, uint64_t row, uint32_t w, uint32_t h, uint32_t bh, uint32_t format) {
    const uint32_t down = (h + bh - 1) / bh, parts = w * h <= ASTC_FEW ? 1 : down < ASTC_THREADS ? down : ASTC_THREADS;
    struct astc_part p[ASTC_THREADS];
    pthread_t t[ASTC_THREADS];
    int runs[ASTC_THREADS] = {0};
    for (uint32_t i = 0; i < parts; i++) {
        const uint32_t y = down * i / parts, next = down * (i + 1) / parts;
        p[i] = (struct astc_part){to + (size_t)w * 4 * y * bh, from + y * row, row, w, (i + 1 == parts ? h : next * bh) - y * bh,
                                  astc_pipe(format)};
        runs[i] = i + 1 < parts && !pthread_create(&t[i], NULL, astc_part, &p[i]);
        if (!runs[i]) astc_part(&p[i]);
    }
    for (uint32_t i = 0; i < parts; i++)
        if (runs[i]) pthread_join(t[i], NULL);
}
/* blocks into a texture: rows of blocks are `row` bytes apart, images `image`, and `room` bytes are there */
static int astc_write(struct obj *t, uint32_t level, uint32_t slice, const uint32_t origin[3], const uint32_t size[3],
                      const uint8_t *src, uint64_t row, uint64_t image, uint64_t room) {
    struct ma_block b;
    ma_compressed(t->astc, &b);
    if (level >= t->shape.mip_levels) return bad("no such level");
    const uint32_t w = t->shape.width >> level ? t->shape.width >> level : 1;
    const uint32_t h = t->shape.height >> level ? t->shape.height >> level : 1;
    if (origin[0] % b.w || origin[1] % b.h || origin[0] >= w || origin[1] >= h) return bad("blocks outside the texture");
    /* a level's last blocks reach past its edge, and apps may count them whole */
    const uint32_t sw = size[0] < w - origin[0] ? size[0] : w - origin[0], sh = size[1] < h - origin[1] ? size[1] : h - origin[1];
    const uint32_t across = (sw + b.w - 1) / b.w, down = (sh + b.h - 1) / b.h;
    if (!across || !down || !size[2]) return 0;
    if (down == 1) row = across * 16ull;
    if (size[2] == 1) image = 0;
    if (row < across * 16ull || row > room || image > room ||
        (size[2] - 1) * image + (down - 1) * row + across * 16ull > room)
        return bad("cut-off blocks");
    uint32_t band = ASTC_BAND / (sw * b.h); /* in rows of blocks */
    band = band ? band < down ? band : down : 1;
    uint8_t *texels = malloc((size_t)sw * 4 * band * b.h);
    if (!texels) return bad("out of memory");
    int rc = 0;
    for (uint32_t z = 0; z < size[2] && !rc; z++)
        for (uint32_t y = 0; y < down && !rc; y += band) {
            const uint32_t top = y * b.h, rows = sh - top < band * b.h ? sh - top : band * b.h;
            const unsigned at[3] = {origin[0], origin[1] + top, origin[2] + z}, n[3] = {sw, rows, 1};
            astc_decode(texels, src + z * image + y * row, row, sw, rows, b.h, t->astc);
            rc = rwa_texture_write(t->tex, level, slice, at, n, texels, sw * 4, why, sizeof why);
        }
    free(texels);
    return rc;
}

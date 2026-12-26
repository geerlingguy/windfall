/*
 * SPDX-License-Identifier: MIT
 * Formats whose texels are codes that no graphics card's formats match: Metal's extended-range colors (550-555), video's
 * two planes, one of luma and one of chroma, 10 bits in 16 (576-579), RGB10A2's sRGB twin (586), bfloat, ARGB8 and pairs of
 * texels that share their chroma (240, 241). The renderer keeps such a texture as plain texels, decodes the codes that the app wrote, and encodes what was drawn. The numbers were fitted to what an M3 Max reads and stores. Included by malum_appd.c.
 */
#include "../malum_xr.h"
#include <string.h>

/* A two-plane video format: 420 has a chroma pair for 2x2 texels, 422 for 2x1, 444 for each */
struct codes_video {
    uint32_t xs, ys; /* log2 of the texels to a pair */
    int ten;         /* 10-bit codes, the high bits of 16, not 8-bit ones */
    int srgb;
    int raw;         /* shaders see the codes: red Cr, green luma, blue Cb */
};
static int codes_video(uint32_t format, struct codes_video *v) {
    static const uint8_t kind[8] = {1, 0, 2, 3, 0, 1, 2, 3}; /* of 500 to 507 */
    const int raw = format >= 540 && format <= 545, srgb = format >= 520 && format <= 527;
    const uint32_t n = raw ? (format - 540) % 3 + 1 : srgb ? format - 520 : format - 500;
    if (!raw && (n > 7 || !kind[n])) return 0;
    const uint32_t k = raw ? n : kind[n];
    *v = (struct codes_video){k < 3, k < 2, raw ? format >= 543 : n >= 5, srgb, raw};
    return 1;
}
/* A format whose codes are coarser than the floats that stand in for them: its colors, 0 for any other */
static uint32_t codes_coarse(uint32_t format) {
    switch (format) {
    case 26: case 576: case 577: return 1; /* R16Bfloat, R10Unorm_X6 and its sRGB twin */
    case 66: case 578: case 579: return 2; /* RG16Bfloat, RG10Unorm_X12 */
    case 116: case 586: return 3;          /* RGBA16Bfloat, RGB10A2Unorm_sRGB */
    }
    return malum_xr(format) ? 3 : 0;
}
static int codes_brain(uint32_t format) { return format == 26 || format == 66 || format == 116; }
/* GBGR422 and BGRG422: two bytes a texel, its green and one of its pair's blue (the even texel's) and red. The stand-in's
 * alpha, which shaders don't see, keeps that second byte, so copies move all that a texel has. */
static int codes_paired(uint32_t format) { return format == 240 || format == 241; }
static int codes_opaque(uint32_t format) { return malum_xr_opaque(format) || codes_coarse(format) % 3 || codes_paired(format); }
/* The format that stands in for one of codes, or 0 for any other */
static uint32_t codes_plain(uint32_t format) {
    struct codes_video v;
    if (codes_coarse(format)) return 125; /* RGBA32Float */
    if (format == 84 || format == 85) return format - 14; /* RGBA8Unorm and its sRGB twin, with alpha moved */
    if (codes_paired(format)) return 70;
    if (!codes_video(format, &v)) return 0;
    return v.raw ? v.ten ? 90 /* RGB10A2Unorm */ : 70 /* RGBA8Unorm */ : v.srgb ? 125 /* RGBA32Float */ : 115;
}
static uint32_t codes_plain_bytes(uint32_t format) {
    const uint32_t p = codes_plain(format);
    return p == 125 ? 16 : p == 115 ? 8 : 4;
}
/* bytes of a texel in the first plane, and of a pair in the second, 0 without one */
static uint32_t codes_bytes(uint32_t format, int plane) {
    struct codes_video v;
    if (malum_xr(format)) return !plane ? malum_xr_bpp(format) : format < 552;
    if (plane) return codes_video(format, &v) ? (v.ten ? 2 : 1) << plane : 0;
    if (format == 26 || format == 576 || format == 577 || codes_paired(format)) return 2;
    if (codes_coarse(format) || format == 84 || format == 85) return format == 116 ? 8 : 4;
    return codes_video(format, &v) ? (v.ten ? 2 : 1) << plane : 0;
}
static uint32_t codes_across(uint32_t format, uint32_t w) {
    struct codes_video v;
    return codes_video(format, &v) ? (w + (1 << v.xs) - 1) >> v.xs : w;
}
static uint32_t codes_down(uint32_t format, uint32_t h) {
    struct codes_video v;
    return codes_video(format, &v) ? (h + (1 << v.ys) - 1) >> v.ys : h;
}

/* What a format of codes rounds to: linear codes in even steps, extended-range sRGB ones of values that are first rounded to
 * 1/8192; there a code turns over .003 before its middle, but for six values. The other sRGB ones follow the plain curve,
 * a code or so from Apple's: 1/8192 is coarser than their darkest codes. */
static const struct rwa_rounding *codes_rounding(uint32_t format) {
    static struct rwa_rounding all[14];
    static const uint16_t odd[6][2] = {{23, 18}, {1945, 267}, {2850, 318}, {5788, 437}, {10160, 560}, {12496, 613}};
    const int xr = malum_xr(format);
    const uint32_t kind = xr                 ? format - 550
                          : format == 586    ? 10
                          : codes_brain(format) ? 10 + codes_coarse(format)
                                             : format - 570;
    struct rwa_rounding *r = &all[kind];
    if (r->steps != 0) return r;
    r->kind = kind;
    r->brain = codes_brain(format);
    r->colors = codes_coarse(format);
    r->srgb = !r->brain && (format & 1 || format == 586);
    r->alpha = format == 116 ? 1 : format == 586 ? 3 : !xr ? 0 : format < 552 ? 255 : format < 554 ? 510 : 0;
    r->zero = xr ? 384 : 0;
    for (int i = 0; i < 1024; i++) {
        const double v = xr ? (i - 384) / 510.0 : i / 1023.0, a = fabs(v), l = a <= 0.04045 ? a / 12.92 : pow((a + 0.055) / 1.055, 2.4);
        r->value[i] = (float)(!r->srgb ? v : xr ? copysign(rint(l * 8192) / 8192, v) : l);
    }
    for (int i = 0; i < 512; i++) r->alpha_value[i] = r->alpha ? (float)((double)i / r->alpha) : 1;
    for (int i = 0; xr && i < RWA_ROUND_SQUARES; i++) {
        const double l = i / 8192.0, e = l <= 0.0031308 ? l * 12.92 : 1.055 * pow(l, 1 / 2.4) - 0.055;
        r->codes[i] = (uint32_t)(e * 510 + 0.503);
    }
    for (int i = 0; xr && i < 6; i++) r->codes[odd[i][0]] = odd[i][1];
    r->steps = xr ? 510 : 1023;
    return r;
}
static float codes_through_half(float v) { return isnan(v) ? 0 : (float)(_Float16)v; }
static uint32_t codes_color(const struct rwa_rounding *r, float v) {
    v = codes_through_half(v);
    int c;
    if (r->srgb && r->zero == 0) {
        v = v < 1 ? fmaxf(v, 0) : 1;
        c = (int)rintf((v <= 0.0031308f ? v * 12.92f : 1.055f * powf(v, 1 / 2.4f) - 0.055f) * r->steps);
    } else if (r->srgb) {
        const float l = fabsf(v) * 8192, most = RWA_ROUND_SQUARES - 1;
        const int n = (int)r->codes[(int)rintf(l < most ? l : most)];
        c = v < 0 ? (int)r->zero - n : (int)r->zero + n;
    } else c = v < -1 ? 0 : v > 2 ? 1023 : (int)rint((double)v * r->steps + r->zero);
    return (uint32_t)(c < 0 ? 0 : c > 1023 ? 1023 : c);
}
static uint32_t codes_alpha(const struct rwa_rounding *r, float v) {
    v = codes_through_half(v);
    return (uint32_t)rint((double)(v < 0 ? 0 : v > 1 ? 1 : v) * r->alpha);
}

/* to the nearest bfloat, ties to even */
static uint16_t codes_to_brain(float v) {
    uint32_t bits;
    memcpy(&bits, &v, 4);
    return isnan(v) ? 0x7fc0 : (uint16_t)((bits + 0x7fff + (bits >> 16 & 1)) >> 16);
}

/* codes in memory; matrix: 0 BT.601, 1 BT.709, 2 BT.2020; full: luma from 0 */
struct codes {
    uint32_t format, matrix, full;
    uint8_t *p[2];
    uint64_t row[2];
};
static int codes_at(const uint8_t *row, uint32_t i, int ten) { return ten ? ((const uint16_t *)(const void *)row)[i] >> 6 : row[i]; }
static void codes_put(uint8_t *row, uint32_t i, int ten, int c) {
    if (ten) ((uint16_t *)(void *)row)[i] = (uint16_t)(c << 6);
    else row[i] = (uint8_t)c;
}

/* the reds and blues of whole rows of RGBA8 whose alphas are the pairs' bytes: three parts the pair's own and one part its
 * neighbor's on the texel's side */
static void codes_pairs(uint8_t *row, uint32_t w) {
    for (uint32_t x = 0; x < w; x++)
        for (uint32_t n = 0; n < 2; n++) { /* blue, red */
            const uint32_t own = (x & ~1u) + n, side = x & 1 ? own + 2 : own >= 2 ? own - 2 : own;
            const uint32_t a = row[4 * (own < w ? own : w - 1) + 3], b = row[4 * (side < w ? side : own < w ? own : w - 1) + 3];
            row[4 * x + (n ? 0 : 2)] = (uint8_t)((3 * a + b + 2) >> 2);
        }
}
/* w texels of row y of h, as Apple's integers have it: chroma weighed 9, 3, 3, 1, then a sum in 1/4096 to steps of 1/2048 */
static void codes_decode_row(const struct codes *c, const struct codes_video *v, uint32_t w, uint32_t h, uint32_t y, void *to) {
    static const int cr_cb[2][3][4] = {
        {{13123, -3218, -6686, 16591}, {14743, -1753, -4383, 17373}, {13806, -1540, -5349, 17614}},
        {{11483, -2816, -5850, 14518}, {12900, -1534, -3835, 15202}, {12080, -1348, -4680, 15412}}};
    static const int cross[2][3][2] = {{{-9, 9}, {-1, 1}, {0, -1}}, {{-8, 8}, {-1, 1}, {0, -1}}}; /* red's of Cb, blue's of Cr */
    static float linear[8193];
    const uint32_t matrix = c->matrix < 3 ? c->matrix : 0, full = !!c->full;
    const int *k = cr_cb[full][matrix], *x2 = cross[full][matrix];
    const int top = v->ten ? 1023 : 255;
    const uint32_t cw = codes_across(c->format, w), ch = codes_down(c->format, h), cy = y >> v->ys;
    const uint32_t far = !v->ys ? cy : y & 1 ? (cy + 1 < ch ? cy + 1 : cy) : cy ? cy - 1 : 0;
    const uint8_t *luma = c->p[0] + y * c->row[0], *near_row = c->p[1] + cy * c->row[1], *far_row = c->p[1] + far * c->row[1];
    if (v->srgb && !linear[8192])
        for (int i = 0; i <= 8192; i++) {
            const float e = (float)i / 8192;
            linear[i] = roundf((e <= 0.04045f ? e / 12.92f : powf((e + 0.055f) / 1.055f, 2.4f)) * 8192) / 8192;
        }
    for (uint32_t x = 0; x < w; x++) {
        int pair[2];
        const uint32_t i = x >> v->xs, j = !v->xs ? i : x & 1 ? (i + 1 < cw ? i + 1 : i) : i ? i - 1 : 0;
        for (uint32_t n = 0; n < 2; n++)
            pair[n] = (9 * codes_at(near_row, 2 * i + n, v->ten) + 3 * codes_at(near_row, 2 * j + n, v->ten) +
                       3 * codes_at(far_row, 2 * i + n, v->ten) + codes_at(far_row, 2 * j + n, v->ten) + 8) >> 4;
        const int l = codes_at(luma, x, v->ten);
        if (v->raw) {
            if (v->ten) ((uint32_t *)to)[x] = (uint32_t)pair[1] | (uint32_t)l << 10 | (uint32_t)pair[0] << 20 | 3u << 30;
            else ((uint32_t *)to)[x] = (uint32_t)pair[1] | (uint32_t)l << 8 | (uint32_t)pair[0] << 16 | 255u << 24;
            continue;
        }
        const int s = v->ten ? 1 : 4, a = full ? (l * 32768 + top / 2) / top * 256 : 9576 * (l * s - 64), cb = pair[0] * s - 512, cr = pair[1] * s - 512;
        const int sum[3] = {a + x2[0] * cb + k[0] * cr, a + k[1] * cb + k[2] * cr, a + k[3] * cb + x2[1] * cr};
        for (int n = 0; n < 4; n++) {
            const int one = v->srgb ? 8192 : 2048, shift = v->srgb ? 10 : 12;
            const int q = n == 3 ? one : (sum[n] + (1 << shift >> 1)) >> shift, z = q < 0 ? 0 : q > one ? one : q;
            if (v->srgb) ((float *)to)[4 * x + n] = linear[z];
            else ((_Float16 *)to)[4 * x + n] = (_Float16)((float)z / 2048);
        }
    }
}
/* w x h texels, tightly packed: a whole image of video, any rectangle of the other formats */
static void codes_decode(const struct codes *c, uint32_t w, uint32_t h, void *to) {
    struct codes_video v;
    const size_t row = (size_t)w * codes_plain_bytes(c->format);
    if (codes_video(c->format, &v)) {
        for (uint32_t y = 0; y < h; y++) codes_decode_row(c, &v, w, h, y, (uint8_t *)to + y * row);
        return;
    }
    if (codes_paired(c->format)) {
        for (uint32_t y = 0; y < h; y++) {
            const uint8_t *in = c->p[0] + y * c->row[0];
            uint8_t *o = (uint8_t *)to + y * row;
            for (uint32_t x = 0; x < w; x++) o[4 * x + 1] = in[2 * x + (c->format & 1)], o[4 * x + 3] = in[2 * x + !(c->format & 1)];
            codes_pairs(o, w);
        }
        return;
    }
    if (!codes_coarse(c->format)) { /* ARGB8 */
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++) {
                const uint32_t q = ((const uint32_t *)(const void *)(c->p[0] + y * c->row[0]))[x];
                ((uint32_t *)to)[(size_t)y * w + x] = q >> 8 | q << 24;
            }
        return;
    }
    const struct rwa_rounding *r = codes_rounding(c->format);
    const uint32_t colors = codes_coarse(c->format), brain = r->brain;
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *in = c->p[0] + y * c->row[0];
        float *o = (float *)to + 4 * (size_t)y * w;
        for (uint32_t x = 0; x < w; x++, o += 4) {
            if (c->format == 586) {
                const uint32_t q = ((const uint32_t *)(const void *)in)[x];
                for (int n = 0; n < 3; n++) o[n] = r->value[q >> 10 * n & 1023];
                o[3] = r->alpha_value[q >> 30];
                continue;
            }
            if (!malum_xr(c->format)) {
                const uint32_t each = brain && colors == 3 ? 4 : colors;
                const uint16_t *p = (const uint16_t *)(const void *)in + each * x;
                for (uint32_t n = 0; n < 4; n++) {
                    const uint32_t bits = n < each && brain ? (uint32_t)p[n] << 16 : 0;
                    o[n] = n == 3 ? 1 : 0;
                    if (n < each && brain) memcpy(&o[n], &bits, 4);
                    else if (n < each) o[n] = r->value[p[n] >> 6];
                }
                continue;
            }
            if (malum_xr_bpp(c->format) == 8) {
                const uint16_t *p = (const uint16_t *)(const void *)in + 4 * x;
                for (int n = 0; n < 3; n++) o[n] = r->value[p[2 - n] >> 6];
                o[3] = (float)(((p[3] >> 6) - 384) / 510.0);
                continue;
            }
            for (int n = 0; n < 3; n++) o[n] = r->value[((const uint32_t *)(const void *)in)[x] >> (20 - 10 * n) & 1023];
            o[3] = c->p[1] ? r->alpha_value[c->p[1][y * c->row[1] + x]] : 1;
        }
    }
}

static float codes_unit(float x) { return !(x > 0) ? 0 : x < 1 ? x : 1; }
/* A block's texels to its codes: luma of each, and the mean of each one's chroma, cut to 1/64 of an 8-bit code */
static void codes_encode_block(const struct codes *c, const struct codes_video *v, uint32_t w, uint32_t h, uint32_t bx, uint32_t by,
                               const uint8_t *from) {
    /* what 1/2048 of red, green and blue adds to luma, Cb and Cr, in 1/262144 of an 8-bit code; full luma: of 256/255 of one */
    static const int part[2][3][3][3] = {
        {{{8381, 16455, 3196}, {-4845, -9491, 14336}, {14336, -12014, -2322}},
         {{5960, 20049, 2023}, {-3286, -11050, 14336}, {14336, -13023, -1313}},
         {{7364, 19006, 1662}, {-4003, -10334, 14336}, {14336, -13183, -1153}}},
        {{{9797, 19235, 3736}, {-5537, -10846, 16383}, {16384, -13730, -2654}},
         {{6967, 23436, 2365}, {-3756, -12629, 16384}, {16384, -14884, -1501}},
         {{8608, 22217, 1943}, {-4574, -11810, 16384}, {16384, -15067, -1318}}}};
    const int(*k)[3] = part[!!c->full][c->matrix < 3 ? c->matrix : 0];
    const uint32_t texel = codes_plain_bytes(c->format), top = v->ten ? 1023 : 255;
    int sum[2] = {0}, count = 0;
    for (uint32_t y = by << v->ys; y < h && y < (by + 1) << v->ys; y++)
        for (uint32_t x = bx << v->xs; x < w && x < (bx + 1) << v->xs; x++, count++) {
            const uint8_t *p = from + ((size_t)y * w + x) * texel;
            uint8_t *luma = c->p[0] + y * c->row[0];
            if (v->raw) {
                const uint32_t q = *(const uint32_t *)(const void *)p, bits = v->ten ? 10 : 8;
                codes_put(luma, x, v->ten, (int)(q >> bits & top));
                sum[0] += (int)(q >> 2 * bits & top), sum[1] += (int)(q & top);
                continue;
            }
            double l = 0, pair[2] = {0};
            for (int n = 0; n < 3; n++) {
                float q = codes_unit(v->srgb ? ((const float *)(const void *)p)[n] : malum_half_to_f(((const uint16_t *)(const void *)p)[n]));
                if (v->srgb) q = roundf((q <= 0.0031308f ? q * 12.92f : 1.055f * powf(q, 1 / 2.4f) - 0.055f) * 8192) / 8192;
                for (int i = 0; i < 2; i++) pair[i] += k[i + 1][n] * (double)q / 2;
                l += k[0][n] * (double)q / 128;
            }
            l = c->full ? l * (v->ten ? 1023 : 255) / 256 : v->ten ? l * 4 + 64 : l + 16;
            codes_put(luma, x, v->ten, (int)(l + 0.5));
            for (int i = 0; i < 2; i++) sum[i] += (int)floor(pair[i]) + 128 * 64;
        }
    if (!count) return;
    uint8_t *chroma = c->p[1] + by * c->row[1];
    for (int n = 0; n < 2; n++) {
        const int unit = count * (v->raw ? 1 : v->ten ? 16 : 64), code = (sum[n] + unit / 2) / unit;
        codes_put(chroma, 2 * bx + (uint32_t)n, v->ten, code > (int)top ? (int)top : code);
    }
}
/* Texels back to codes; with `was`, only those that differ from it */
static void codes_encode(const struct codes *c, uint32_t w, uint32_t h, const void *from, const void *was) {
    struct codes_video v;
    const uint32_t texel = codes_plain_bytes(c->format);
    const size_t row = (size_t)w * texel;
    const uint8_t *now = from, *old = was;
    if (codes_video(c->format, &v)) {
        const uint32_t across = codes_across(c->format, w), down = codes_down(c->format, h);
        for (uint32_t by = 0; by < down; by++)
            for (uint32_t bx = 0; bx < across; bx++) {
                int same = !!old;
                const uint32_t x = bx << v.xs, n = w - x < 1u << v.xs ? w - x : 1u << v.xs;
                for (uint32_t y = by << v.ys; same && y < h && y < (by + 1) << v.ys; y++)
                    same = !memcmp(now + y * row + x * texel, old + y * row + x * texel, n * texel);
                if (!same) codes_encode_block(c, &v, w, h, bx, by, now);
            }
        return;
    }
    const uint32_t colors = codes_coarse(c->format);
    const struct rwa_rounding *r = colors ? codes_rounding(c->format) : NULL;
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            const float *p = (const void *)(now + y * row + x * texel);
            uint8_t *out = c->p[0] + y * c->row[0];
            if (old && !memcmp(p, old + y * row + x * texel, texel)) continue;
            if (codes_paired(c->format)) {
                out[2 * x + (c->format & 1)] = now[y * row + 4 * x + 1];
                out[2 * x + !(c->format & 1)] = now[y * row + 4 * x + 3];
                continue;
            }
            if (!colors) { /* ARGB8 */
                const uint32_t q = *(const uint32_t *)(const void *)p;
                ((uint32_t *)(void *)out)[x] = q << 8 | q >> 24;
                continue;
            }
            if (!malum_xr(c->format) && c->format != 586) {
                const uint32_t each = r->brain && colors == 3 ? 4 : colors;
                for (uint32_t n = 0; n < each; n++)
                    ((uint16_t *)(void *)out)[each * x + n] = (uint16_t)(r->brain ? codes_to_brain(p[n]) : codes_color(r, p[n]) << 6);
                continue;
            }
            const uint32_t red = codes_color(r, p[0]), green = codes_color(r, p[1]), blue = codes_color(r, p[2]);
            if (c->format == 586) {
                ((uint32_t *)(void *)out)[x] = red | green << 10 | blue << 20 | codes_alpha(r, p[3]) << 30;
                continue;
            }
            if (malum_xr_bpp(c->format) == 8) {
                const uint32_t all[4] = {blue, green, red, 384 + codes_alpha(r, p[3])};
                for (int n = 0; n < 4; n++) ((uint16_t *)(void *)out)[4 * x + n] = (uint16_t)(all[n] << 6);
            } else {
                ((uint32_t *)(void *)out)[x] = 3u << 30 | red << 20 | green << 10 | blue; /* Apple's fill the two left with ones */
                if (c->p[1]) c->p[1][y * c->row[1] + x] = (uint8_t)codes_alpha(r, p[3]);
            }
        }
}

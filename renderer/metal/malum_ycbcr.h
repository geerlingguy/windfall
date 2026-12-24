/* SPDX-License-Identifier: MIT */
/* Two-plane video pixels, as Apple's texture unit samples them: 10-bit 4:2:0 (MTLPixelFormat 505, the wallpaper's) to
 * RGB10A2, 8-bit (500 4:2:0, 502 4:2:2, 503 4:4:4) to BGRA8. */
#pragma once
#include <stddef.h>
#include <stdint.h>

static inline uint32_t malum_unorm10(float v) {
    return v <= 0 ? 0 : v >= 1 ? 1023 : (uint32_t)(v * 1023 + 0.5f);
}

/* y, c: the two planes, each sample in the high 10 bits of 16; kr, kb: the matrix's luma weights (BT.601: .299, .114) */
static inline void malum_ycbcr10_to_rgb10a2(uint32_t *out, size_t w, size_t h, const uint8_t *y, size_t ypitch,
                                            const uint8_t *c, size_t cpitch, int full_range, float kr, float kb) {
    float kg = 1 - kr - kb, y0 = full_range ? 0 : 64, ys = full_range ? 1023 : 876, cs = full_range ? 1023 : 896;
    float rv = 2 * (1 - kr), bu = 2 * (1 - kb), gu = kb * bu / kg, gv = kr * rv / kg;
    for (size_t j = 0; j < h; j++) {
        const uint16_t *yl = (const uint16_t *)(y + j * ypitch), *cl = (const uint16_t *)(c + j / 2 * cpitch);
        for (size_t i = 0; i < w; i++) {
            float l = ((yl[i] >> 6) - y0) / ys;
            float u = ((cl[i & ~(size_t)1] >> 6) - 512.0f) / cs, v = ((cl[i | 1] >> 6) - 512.0f) / cs;
            *out++ = malum_unorm10(l + rv * v) | malum_unorm10(l - gu * u - gv * v) << 10 |
                     malum_unorm10(l + bu * u) << 20 | 3u << 30;
        }
    }
}

static inline uint32_t malum_unorm8(float v) {
    return v <= 0 ? 0 : v >= 1 ? 255 : (uint32_t)(v * 255 + 0.5f);
}

/* 8-bit samples; one chroma pair for 1 << xs by 1 << ys pixels */
static inline void malum_ycbcr8_to_bgra8(uint32_t *out, size_t w, size_t h, const uint8_t *y, size_t ypitch,
                                         const uint8_t *c, size_t cpitch, unsigned xs, unsigned ys, int full_range,
                                         float kr, float kb) {
    float kg = 1 - kr - kb, y0 = full_range ? 0 : 16, yn = full_range ? 255 : 219, cn = full_range ? 255 : 224;
    float rv = 2 * (1 - kr), bu = 2 * (1 - kb), gu = kb * bu / kg, gv = kr * rv / kg;
    for (size_t j = 0; j < h; j++) {
        const uint8_t *yl = y + j * ypitch, *cl = c + (j >> ys) * cpitch;
        for (size_t i = 0; i < w; i++) {
            float l = (yl[i] - y0) / yn;
            float u = (cl[(i >> xs) * 2] - 128.0f) / cn, v = (cl[(i >> xs) * 2 + 1] - 128.0f) / cn;
            *out++ = malum_unorm8(l + bu * u) | malum_unorm8(l - gu * u - gv * v) << 8 |
                     malum_unorm8(l + rv * v) << 16 | 255u << 24;
        }
    }
}

/* What a two-plane MTLPixelFormat is sampled as here: BGRA8, its sRGB twin or RGB10A2; 0 for every other format. The
 * numbers are those of WebKit's MetalSPI.h. */
static inline unsigned malum_ycbcr_format(unsigned long mtl) {
    switch (mtl) {
    case 500: case 502: case 503: return 80;
    case 520: case 522: case 523: return 81;
    case 505: return 90;
    }
    return 0;
}

/* whether both planes hold all the samples of w by h pixels */
static inline int malum_ycbcr_fits(unsigned long mtl, size_t w, size_t h, size_t ypitch, size_t yrows, size_t cpitch,
                                   size_t crows) {
    const size_t bytes = mtl == 505 ? 2 : 1, half = mtl != 503 && mtl != 523, low = mtl == 500 || mtl == 520 || mtl == 505;
    return w && h && w * bytes <= ypitch && h <= yrows && (half ? (w + 1) / 2 : w) * 2 * bytes <= cpitch &&
           (low ? (h + 1) / 2 : h) <= crows;
}

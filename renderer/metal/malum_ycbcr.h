/* SPDX-License-Identifier: MIT */
/* 10-bit 4:2:0 video pixels (MTLPixelFormat 505, the wallpaper's) to RGB10A2, as Apple's texture unit samples them. */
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

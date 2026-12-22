/* SPDX-License-Identifier: MIT */
/* Metal's extended-range 10-bit formats (550-555) as half floats. Gallium has none of them, so the renderer keeps such a
 * texture as RGBA16Float and converts where the CPU's bytes go in or out.
 *
 * A 10-bit code c is the value (c - 384) / 510: 384 is 0, 894 is 1, and the rest is what lies outside of 0-1.
 * 550/551 RGB10A8_2P_XR10  B, G, R from bit 0 up in 32 bits; alpha is in a second plane, which is not here
 * 552/553 BGRA10_XR        B, G, R, A in 16 bits each, the code in the upper 10
 * 554/555 BGR10_XR         B, G, R from bit 0 up in 32 bits, no alpha: it reads as 1
 * The second of each pair is sRGB: its codes are encoded, and shaders read and write linear values. */
#ifndef MALUM_XR_H
#define MALUM_XR_H
#include <math.h>
#include <stddef.h>
#include <stdint.h>

static inline int malum_xr(unsigned fmt) { return fmt >= 550 && fmt <= 555; }
static inline int malum_xr_opaque(unsigned fmt) { return fmt == 554 || fmt == 555; }
static inline unsigned malum_xr_bpp(unsigned fmt) { return fmt == 552 || fmt == 553 ? 8 : 4; }

static inline uint16_t malum_f_to_half(float f) {
    union {
        _Float16 h;
        uint16_t u;
    } v = {.h = (_Float16)f};
    return v.u;
}
static inline float malum_half_to_f(uint16_t u) {
    union {
        uint16_t u;
        _Float16 h;
    } v = {.u = u};
    return v.h;
}

/* [0] for the plain formats, [1] for the sRGB ones; made at the first use, by the one thread that converts */
static uint16_t malum_xr_half[2][1024], malum_xr_code[2][65536];
static void malum_xr_tables(void) {
    if (malum_xr_half[0][894]) return;
    for (int c = 0; c < 1024; c++) {
        const float v = (float)(c - 384) / 510.0f, a = fabsf(v);
        const float l = a <= 0.04045f ? a / 12.92f : powf((a + 0.055f) / 1.055f, 2.4f);
        malum_xr_half[0][c] = malum_f_to_half(v);
        malum_xr_half[1][c] = malum_f_to_half(copysignf(l, v));
    }
    for (unsigned u = 0; u < 65536; u++) {
        float v = malum_half_to_f((uint16_t)u);
        if (isnan(v)) v = 0;
        const float a = fabsf(v), e = a <= 0.0031308f ? a * 12.92f : 1.055f * powf(a, 1 / 2.4f) - 0.055f;
        const float c[2] = {v * 510.0f + 384.0f, copysignf(e, v) * 510.0f + 384.0f};
        for (int k = 0; k < 2; k++)
            malum_xr_code[k][u] = c[k] <= 0 ? 0 : c[k] >= 1023 ? 1023 : (uint16_t)(c[k] + 0.5f);
    }
}

/* w x h texels of format fmt to RGBA16Float */
static void malum_xr_to_half(uint16_t *out, size_t out_pitch, const void *in, size_t in_pitch, unsigned fmt, unsigned w,
                             unsigned h) {
    malum_xr_tables();
    const uint16_t *t = malum_xr_half[fmt & 1], one = 0x3c00;
    for (unsigned y = 0; y < h; y++) {
        uint16_t *o = (uint16_t *)((uint8_t *)out + y * out_pitch);
        const void *row = (const uint8_t *)in + y * in_pitch;
        if (malum_xr_bpp(fmt) == 8) {
            const uint16_t *p = row;
            for (unsigned x = 0; x < w; x++, p += 4, o += 4)
                o[0] = t[p[2] >> 6], o[1] = t[p[1] >> 6], o[2] = t[p[0] >> 6], o[3] = malum_xr_half[0][p[3] >> 6];
        } else {
            const uint32_t *p = row;
            for (unsigned x = 0; x < w; x++, o += 4) {
                const uint32_t v = p[x];
                if (!v && !malum_xr_opaque(fmt)) { /* never drawn: transparent, as the plug-in reads it */
                    o[0] = o[1] = o[2] = o[3] = 0;
                    continue;
                }
                o[0] = t[v >> 20 & 1023], o[1] = t[v >> 10 & 1023], o[2] = t[v & 1023], o[3] = one;
            }
        }
    }
}

/* and back */
static void malum_xr_from_half(void *out, size_t out_pitch, const uint16_t *in, size_t in_pitch, unsigned fmt, unsigned w,
                               unsigned h) {
    malum_xr_tables();
    const uint16_t *t = malum_xr_code[fmt & 1];
    for (unsigned y = 0; y < h; y++) {
        const uint16_t *p = (const uint16_t *)((const uint8_t *)in + y * in_pitch);
        void *row = (uint8_t *)out + y * out_pitch;
        if (malum_xr_bpp(fmt) == 8) {
            uint16_t *o = row;
            for (unsigned x = 0; x < w; x++, p += 4, o += 4)
                o[0] = (uint16_t)(t[p[2]] << 6), o[1] = (uint16_t)(t[p[1]] << 6), o[2] = (uint16_t)(t[p[0]] << 6),
                o[3] = (uint16_t)(malum_xr_code[0][p[3]] << 6);
        } else {
            uint32_t *o = row;
            for (unsigned x = 0; x < w; x++, p += 4)
                o[x] = !p[3] && !malum_xr_opaque(fmt)
                           ? 0
                           : (uint32_t)t[p[0]] << 20 | (uint32_t)t[p[1]] << 10 | t[p[2]];
        }
    }
}
#endif

/* SPDX-License-Identifier: MIT
 * malum_xr.h: every 10-bit code there and back, and known values.
 * cc -Irenderer/metal renderer/test/test_xr.c -lm && ./a.out */
#include "malum_xr.h"
#include <stdio.h>
#include <string.h>

static int bad;
#define CHECK(c) do { if (!(c)) printf("line %d: %s\n", __LINE__, #c), bad = 1; } while (0)

int main(void) {
    uint16_t half[1024 * 4], wide[1024 * 4], wback[1024 * 4];
    uint32_t in[1024], back[1024];

    /* every code survives the trip through half floats, in every format */
    for (unsigned fmt = 550; fmt <= 555; fmt++) {
        for (unsigned c = 0; c < 1024; c++) {
            in[c] = c << 20 | (1023 - c) << 10 | c;
            for (int k = 0; k < 4; k++) wide[c * 4 + k] = (uint16_t)((k & 1 ? c : 1023 - c) << 6);
        }
        if (malum_xr_bpp(fmt) == 8) {
            malum_xr_to_half(half, sizeof half, wide, sizeof wide, fmt, 1024, 1);
            malum_xr_from_half(wback, sizeof wback, half, sizeof half, fmt, 1024, 1);
            CHECK(!memcmp(wide, wback, sizeof wide));
        } else {
            malum_xr_to_half(half, sizeof half, in, sizeof in, fmt, 1024, 1);
            malum_xr_from_half(back, sizeof back, half, sizeof half, fmt, 1024, 1);
            CHECK(!memcmp(in, back, sizeof in));
        }
    }

    /* red 1, green 0, blue -384/510; no alpha is 1 */
    uint32_t px = 894u << 20 | 384u << 10 | 0u;
    malum_xr_to_half(half, 8, &px, 4, 554, 1, 1);
    CHECK(half[0] == 0x3c00 && (half[1] & 0x7fff) == 0 && half[3] == 0x3c00);
    CHECK(fabsf(malum_half_to_f(half[2]) + 0.752941f) < 0.001f);
    /* sRGB code for 0.5 is linear 0.214 */
    px = (384u + 255u) << 20;
    malum_xr_to_half(half, 8, &px, 4, 555, 1, 1);
    CHECK(fabsf(malum_half_to_f(half[0]) - 0.21404f) < 0.001f);
    /* BGRA order in the wide format */
    uint16_t w1[4] = {384 << 6, 384 << 6, 894 << 6, 639 << 6};
    malum_xr_to_half(half, 8, w1, 8, 552, 1, 1);
    CHECK(half[0] == 0x3c00 && (half[2] & 0x7fff) == 0 && fabsf(malum_half_to_f(half[3]) - 0.5f) < 0.001f);
    /* infinity and NaN stay inside the range; pitches are honored */
    uint16_t odd[4] = {0x7c00, 0xfc00, 0x7e00, 0x3c00};
    malum_xr_from_half(&px, 4, odd, 8, 554, 1, 1);
    CHECK(px == (1023u << 20 | 0u << 10 | 384u));
    uint32_t rows[6] = {894, 0, 0, 384, 0, 0};
    malum_xr_to_half(half, 16, rows, 12, 554, 1, 2);
    CHECK(half[2] == 0x3c00 && (half[10] & 0x7fff) == 0);

    puts(bad ? "FAIL" : "extended-range formats: ok");
    return bad;
}

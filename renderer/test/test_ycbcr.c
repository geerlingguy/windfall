/* SPDX-License-Identifier: MIT
 * malum_ycbcr.h's 8-bit conversion on BT.601 color bars. cc -Irenderer/metal renderer/test/test_ycbcr.c && ./a.out */
#include "malum_ycbcr.h"
#include <stdio.h>

int main(void) {
    static const struct {
        uint8_t y, cb, cr;
        uint32_t bgra;
    } t[] = {{235, 128, 128, 0xffffffff}, {16, 128, 128, 0xff000000}, {81, 90, 240, 0xffff0000},
             {41, 240, 110, 0xff0000ff}, {145, 54, 34, 0xff00ff00}};
    int bad = 0;
    for (unsigned k = 0; k < sizeof t / sizeof *t; k++) {
        uint8_t y[16], c[8];
        uint32_t out[16];
        for (int i = 0; i < 16; i++) y[i] = t[k].y;
        for (int i = 0; i < 8; i++) c[i] = i & 1 ? t[k].cr : t[k].cb;
        malum_ycbcr8_to_bgra8(out, 4, 4, y, 4, c, 4, 1, 1, 0, .299f, .114f);
        for (int i = 0; i < 16; i++)
            for (int b = 0; b < 32; b += 8) {
                const int d = (int)(out[i] >> b & 255) - (int)(t[k].bgra >> b & 255);
                bad += d < -2 || d > 2;
            }
    }
    puts(bad ? "ycbcr: FAIL" : "ycbcr: ok");
    return bad != 0;
}

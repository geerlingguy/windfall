/* SPDX-License-Identifier: MIT
 * malum_app_codes.h: extended-range codes there and back, their rounding, and gray and colors through video's two planes.
 * cc -Irenderer/metal renderer/test/test_codes.c -lm && ./a.out */
#include <stdint.h>
#define RWA_ROUND_SQUARES 13760
struct rwa_rounding { /* as in air_metal.h */
    uint32_t srgb, alpha, kind, brain;
    float steps, zero;
    uint32_t colors, pad;
    float value[1024], alpha_value[512];
    uint32_t codes[RWA_ROUND_SQUARES];
};
#include "rwa/malum_app_codes.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int bad;
#define CHECK(c) do { if (!(c)) printf("line %d: %s\n", __LINE__, #c), bad = 1; } while (0)

static void extended(uint32_t format) {
    static uint8_t in[1024 * 8], out[1024 * 8], alpha[1024], back[1024];
    static float plain[1024 * 4];
    const int wide = malum_xr_bpp(format) == 8, two = format < 552;
    for (uint32_t i = 0; i < 1024; i++) {
        alpha[i] = (uint8_t)i;
        for (int n = 0; wide && n < 4; n++) ((uint16_t *)(void *)in)[4 * i + n] = (uint16_t)((n == 3 ? 384 + i % 511 : n & 1 ? 1023 - i : i) << 6);
        if (!wide) ((uint32_t *)(void *)in)[i] = 3u << 30 | i << 20 | (1023 - i) << 10 | i;
    }
    const struct codes a = {format, 0, 0, {in, two ? alpha : NULL}, {sizeof in, sizeof alpha}};
    const struct codes b = {format, 0, 0, {out, two ? back : NULL}, {sizeof out, sizeof back}};
    codes_decode(&a, 1024, 1, plain);
    codes_encode(&b, 1024, 1, plain, NULL);
    CHECK(!memcmp(in, out, 1024 * (wide ? 8 : 4)));
    CHECK(!two || !memcmp(alpha, back, sizeof back));
}
/* every pattern of 16 bits there and back, two at a time */
static void words(uint32_t format, uint32_t bytes, uint32_t kept) {
    static uint16_t in[65536], out[65536];
    static float plain[65536 * 4];
    const uint32_t n = sizeof in / bytes;
    for (uint32_t i = 0; i < 65536; i++) {
        in[i] = (uint16_t)(i & kept);
        if (codes_brain(format) && (i & 0x7fff) > 0x7f80) in[i] = 0x7fc0; /* one kind of what is no number */
    }
    const struct codes a = {format, 0, 0, {(void *)in, NULL}, {sizeof in, 0}}, b = {format, 0, 0, {(void *)out, NULL}, {sizeof out, 0}};
    CHECK(codes_bytes(format, 0) == bytes && !codes_bytes(format, 1));
    codes_decode(&a, n, 1, plain);
    codes_encode(&b, n, 1, plain, NULL);
    CHECK(!memcmp(in, out, sizeof in));
}
/* the largest difference between colors and what comes back from their codes */
static float video(uint32_t format, uint32_t matrix, uint32_t full, uint32_t ten) {
    enum { W = 8, H = 4 };
    uint16_t luma[W * H], chroma[W * H * 2];
    _Float16 from[W * H * 4], to[W * H * 4];
    float most = 0;
    for (int c = 0; c < 9; c++) {
        const float all[9][3] = {{0, 0, 0}, {1, 1, 1}, {.5f, .5f, .5f}, {1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {.25f, .5f, .75f}, {1, 1, 0}, {.9f, .1f, .4f}};
        for (int i = 0; i < W * H * 4; i++) from[i] = i % 4 == 3 ? 1 : (_Float16)all[c][i % 4];
        const struct codes k = {format, matrix, full, {(void *)luma, (void *)chroma}, {W * (1 + ten), W * 2 * (1 + ten)}};
        codes_encode(&k, W, H, from, NULL);
        codes_decode(&k, W, H, to);
        for (int i = 0; i < W * H * 4; i++) most = fmaxf(most, fabsf((float)(to[i] - from[i])));
    }
    return most;
}

int main(void) {
    for (uint32_t f = 550; f <= 555; f++) extended(f);
    const struct rwa_rounding *plain = codes_rounding(554), *srgb = codes_rounding(553);
    CHECK(codes_color(plain, 0) == 384 && codes_color(plain, 1) == 894 && codes_color(plain, NAN) == 384);
    CHECK(codes_color(plain, .75f) == 766); /* 766.5: to even */
    CHECK(codes_color(plain, 9) == 1023 && codes_color(plain, -9) == 0 && codes_color(srgb, INFINITY) == 1023);
    CHECK(codes_color(srgb, 1) == 894 && codes_color(srgb, -1) == 0 && codes_color(srgb, .2140411f) == 639);
    CHECK(codes_alpha(srgb, 2) == 510 && codes_alpha(srgb, -1) == 0);

    words(84, 4, 0xffff), words(85, 4, 0xffff);
    words(26, 2, 0xffff), words(66, 4, 0xffff), words(116, 8, 0xffff);
    words(576, 2, 0xffc0), words(577, 2, 0xffc0), words(578, 4, 0xffc0), words(579, 4, 0xffc0), words(586, 4, 0xffff);
    words(240, 2, 0xffff), words(241, 2, 0xffff);
    const uint8_t pairs[8] = {10, 100, 20, 200, 30, 40, 50, 60}; /* green, blue, green, red */
    uint8_t shown[16];
    codes_decode(&(struct codes){240, 0, 0, {(void *)(uintptr_t)pairs, NULL}, {8, 0}}, 4, 1, shown);
    CHECK(shown[0] == 200 && shown[1] == 10 && shown[2] == 100 && shown[4] == 165 && shown[6] == 85);
    CHECK(shown[8] == 95 && shown[10] == 55 && shown[12] == 60 && shown[13] == 50 && shown[14] == 40);
    const uint32_t argb = 0x33221180;
    uint32_t rgba = 0;
    codes_decode(&(struct codes){84, 0, 0, {(void *)(uintptr_t)&argb, NULL}, {4, 0}}, 1, 1, &rgba);
    CHECK(rgba == 0x80332211);
    CHECK(codes_to_brain(1.00390625f) == 0x3f80 && codes_to_brain(1.01171875f) == 0x3f82); /* ties to even */

    for (uint32_t matrix = 0; matrix < 3; matrix++)
        for (uint32_t full = 0; full < 2; full++) {
            CHECK(video(500, matrix, full, 0) < 0.012f);
            CHECK(video(503, matrix, full, 0) < 0.012f);
            CHECK(video(505, matrix, full, 1) < 0.004f);
        }
    struct codes_video v;
    CHECK(codes_video(502, &v) && v.xs == 1 && v.ys == 0 && !v.ten);
    CHECK(codes_video(545, &v) && v.raw && v.ten && !v.xs);
    CHECK(!codes_video(501, &v) && !codes_video(70, &v));
    puts(bad ? "codes: FAILED" : "codes: ok");
    return bad;
}

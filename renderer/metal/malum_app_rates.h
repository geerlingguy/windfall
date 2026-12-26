/*
 * SPDX-License-Identifier: MIT
 * Rasterization rate maps: how large a region of the screen each 32 texels of a render target cover, and the parameter data
 * that shaders read (air.map_*_coordinates). metal2vulkan's authors measured both on Apple's GPUs and wrote down what they
 * found, and this follows their description.
 *
 * An axis is cut into tiles of 32 texels ("physical") that cover as many pixels of the screen as the quality there allows. The
 * data is six tables of 513 entries of two words, an entry for every 32 texels or pixels: to screen for the horizontal axis of
 * layer 0 and 1, to physical for both, and the vertical axis of all layers both ways.
 */
#ifndef MALUM_APP_RATES_H
#define MALUM_APP_RATES_H
#include <stdint.h>
#include <string.h>
#include "malum_app_proto.h"
#define RATE_TILE 32u
#define RATE_ENTRIES 513u
#define RATE_WORDS (6 * 2 * RATE_ENTRIES)
#define RATE_LAYERS 2u
#define RATE_SCREEN 16384u /* the most pixels of an axis */
enum { RATE_ACROSS_TO_SCREEN = 0, RATE_ACROSS_TO_PHYSICAL = 4 * RATE_ENTRIES, RATE_DOWN_TO_SCREEN = 8 * RATE_ENTRIES,
       RATE_DOWN_TO_PHYSICAL = 10 * RATE_ENTRIES };

struct rate_samples { const float *quality; uint32_t count; };
struct rate_axis { uint32_t count, texels; struct ma_run tile[RATE_ENTRIES]; };

static float rate_quality(struct rate_samples s, uint32_t i) {
    const float q = s.quality[i] + 1.0f / 256;
    return !(q < 1) ? 1 : q < 0.01f ? 0.01f : q;
}
/* the best quality any layer asks for at a pixel */
static float rate_at(const struct rate_samples *s, uint32_t layers, uint32_t pixels, uint32_t x) {
    float best = 0.01f;
    for (uint32_t l = 0; l < layers; l++) {
        float q;
        if (s[l].count < 2 || x >= pixels) q = s[l].count ? rate_quality(s[l], s[l].count - 1) : 1;
        else {
            const float u = (float)x * (float)(s[l].count - 1) / (float)pixels;
            const uint32_t k = (uint32_t)u < s[l].count - 2 ? (uint32_t)u : s[l].count - 2;
            const float a = rate_quality(s[l], k), b = rate_quality(s[l], k + 1);
            q = a + (b - a) * (u - (float)k);
        }
        if (q > best) best = q;
    }
    return best;
}
static float rate_max(float a, float b) { return a > b ? a : b; }
static void rate_axis(struct rate_axis *a, const struct rate_samples *s, uint32_t layers, uint32_t pixels) {
    memset(a, 0, sizeof *a);
    uint32_t at = 0;
    do {
        float best = rate_at(s, layers, pixels, at);
        uint32_t most = 0;
        for (;;) { /* as many pixels as the best quality from here to its end allows */
            const float q = rate_max(best, rate_at(s, layers, pixels, at + most + 1));
            if (most + 1 > (uint32_t)((float)RATE_TILE / q)) break;
            best = q, most++;
        }
        const uint32_t left = pixels - at;
        struct ma_run *t = &a->tile[a->count++];
        *t = (struct ma_run){at, a->texels, left < most ? left : most, RATE_TILE};
        if (left < most) { /* the last tile: whole sixteenths of a pixel a texel, and no coarser than a whole tile */
            const uint32_t top = left < RATE_TILE ? left : RATE_TILE;
            t->texels = top;
            for (uint32_t p = top; p-- > 1;)
                if (left * 16 % p == 0 && left * RATE_TILE <= most * p) {
                    t->texels = p;
                    break;
                }
        }
        a->texels += t->texels;
        at += t->pixels;
    } while (at < pixels && a->count < RATE_ENTRIES);
}
static uint32_t rate_word(float f) {
    uint32_t w;
    memcpy(&w, &f, 4);
    return w;
}
static void rate_tables(const struct rate_axis *a, uint32_t pixels, uint32_t *to_screen, uint32_t *to_physical) {
    uint32_t k = 0;
    const uint32_t screens = (a->texels + 31) / 32 + 1, physicals = (pixels + 31) / 32 + 2;
    for (uint32_t way = 0; way < 2; way++)
        for (uint32_t j = k = 0; j < (way ? physicals : screens) && j < RATE_ENTRIES; j++) {
            if (!way) k = j < a->count ? j : a->count - 1;
            else
                while (k + 1 < a->count && a->tile[k + 1].screen <= 32 * j) k++;
            const struct ma_run *t = &a->tile[k];
            const int64_t s = t->pixels, p = t->texels, o = 512 * ((int64_t)t->physical * s - (int64_t)t->screen * p) + s;
            const float scale = (float)(s ? (p * 33554432 + s) / (2 * s) : 1) / 16777216; /* both to the nearest step */
            const int32_t offset = s ? (int32_t)((o - (o < 0 ? 2 * s - 1 : 0)) / (2 * s)) : 0;
            if (!way) {
                to_screen[2 * j] = rate_word(1 / scale);
                to_screen[2 * j + 1] = rate_word((float)offset / 256);
            } else {
                const uint32_t next = k + 1 < a->count ? a->tile[k + 1].screen - 32 * j : 32;
                to_physical[2 * j] = rate_word(scale);
                to_physical[2 * j + 1] = (uint32_t)offset << 8 | (next < 32 ? 2 * next : 0xff);
            }
        }
}
struct rate_map {
    uint32_t layers, pixels[2]; /* of the screen */
    struct rate_axis across[RATE_LAYERS], down;
    uint32_t words[RATE_WORDS];
};
/* sample[l]: what layer l asks for across and down */
static void rate_map_make(struct rate_map *m, const struct rate_samples (*sample)[2], uint32_t layers, uint32_t width, uint32_t height) {
    struct rate_samples down[RATE_LAYERS];
    memset(m, 0, sizeof *m);
    m->layers = layers, m->pixels[0] = width, m->pixels[1] = height;
    for (uint32_t l = 0; l < layers; l++) {
        const uint32_t at = l * 2 * RATE_ENTRIES;
        down[l] = sample[l][1];
        rate_axis(&m->across[l], &sample[l][0], 1, width);
        rate_tables(&m->across[l], width, m->words + RATE_ACROSS_TO_SCREEN + at, m->words + RATE_ACROSS_TO_PHYSICAL + at);
    }
    rate_axis(&m->down, down, layers, height);
    rate_tables(&m->down, height, m->words + RATE_DOWN_TO_SCREEN, m->words + RATE_DOWN_TO_PHYSICAL);
}
/* the CPU's answers, of an axis's tables with entries for `extent` */
static float rate_to_physical(const uint32_t *t, uint32_t extent, float x) {
    const uint32_t last = (extent + 31) / 32 + 1 < 512 ? (extent + 31) / 32 + 1 : 512;
    uint32_t j = x > 0 ? x / 32 < (float)last ? (uint32_t)(x / 32) : last : 0;
    const uint32_t place = t[2 * j + 1] & 0xff;
    if (place != 0xff && 2 * (x - 32 * (float)j) >= (float)(place & 0x7f)) j++;
    float scale;
    memcpy(&scale, &t[2 * j], 4);
    return __builtin_fmaf(x, scale, (float)((int32_t)t[2 * j + 1] >> 8) / 256);
}
static float rate_to_screen(const uint32_t *t, uint32_t extent, float x) {
    const uint32_t last = (extent + 31) / 32 < 512 ? (extent + 31) / 32 : 512;
    const uint32_t k = x > 0 ? x / 32 < (float)last ? (uint32_t)(x / 32) : last : 0;
    float line[2];
    memcpy(line, &t[2 * k], 8);
    return (x - line[1]) * line[0];
}
/* tiles in a row that are as coarse as each other are one run to draw; returns how many there are */
static uint32_t rate_runs(const struct rate_axis *a, struct ma_run *run) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < a->count; i++) {
        const struct ma_run *t = &a->tile[i];
        if (n && t->pixels * run[n - 1].texels == t->texels * run[n - 1].pixels) run[n - 1].pixels += t->pixels, run[n - 1].texels += t->texels;
        else run[n++] = *t;
    }
    return n;
}
#endif

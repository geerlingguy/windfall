/* SPDX-License-Identifier: MIT */
/* Whether a texture's memory changed since it was sent. 16 lanes of 32 bits, which compilers make vectors of. */
#pragma once
#include <stddef.h>
#include <stdint.h>

static uint64_t malum_texel_hash(const void *p, size_t n) {
    uint32_t h[16], w[16];
    for (int i = 0; i < 16; i++) h[i] = 0x9e3779b9u * (uint32_t)(i + 1);
    const uint8_t *b = (const uint8_t *)p;
    for (size_t at = 0; at < n; at += 64) {
        size_t left = n - at;
        if (left >= 64) {
            __builtin_memcpy(w, b + at, 64); /* the plug-in is built with -fno-builtin: memcpy would be a call */
        } else {
            __builtin_memset(w, 0, sizeof w);
            __builtin_memcpy(w, b + at, left);
        }
        for (int i = 0; i < 16; i++) {
            h[i] = (h[i] ^ w[i]) * 0x85ebca6bu;
            h[i] ^= h[i] >> 15; /* without it, two changes of a top bit in one lane cancel out */
        }
    }
    uint64_t r = n;
    for (int i = 0; i < 16; i++) {
        r = (r ^ h[i]) * 0xff51afd7ed558ccdull;
        r ^= r >> 32;
    }
    return r;
}

/* On how many cores to hash n bytes. One does 1 MiB in about 0.3 ms; waking 128 for a 512 KiB texture took 1.7 ms, not 0.15. */
static inline size_t malum_texel_jobs(size_t n) {
    const size_t jobs = n >> 19;
    return n <= (1u << 20) ? 1 : jobs < 16 ? jobs : 16;
}

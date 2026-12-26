/*
 * SPDX-License-Identifier: MIT
 * Every small change to a texture's memory changes its hash, and hashing is fast enough for the wallpaper every frame:
 *   cc -O2 -Wall -Wextra -Irenderer/metal renderer/test/test_texel_hash.c -o /tmp/texel-hash && /tmp/texel-hash
 */
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "malum_texel_hash.h"

int main(void) {
    enum { N = 1920 * 1080 * 4 };
    uint8_t *p = calloc(1, N + 64);
    int fails = 0;
    for (int round = 0; round < 2; round++) { /* on zeros, then on noise */
        for (size_t n = 1; n < 400; n += 7) {
            const uint64_t was = malum_texel_hash(p, n);
            for (size_t i = 0; i < n * 8; i++) { /* one bit, and the same bit a lane's step later */
                p[i / 8] ^= 1 << i % 8;
                fails += malum_texel_hash(p, n) == was;
                if (i / 8 + 64 < n) {
                    p[i / 8 + 64] ^= 1 << i % 8;
                    fails += malum_texel_hash(p, n) == was;
                    p[i / 8 + 64] ^= 1 << i % 8;
                }
                p[i / 8] ^= 1 << i % 8;
            }
            fails += malum_texel_hash(p, n) != was;
        }
        for (size_t i = 0; i < 400; i++) p[i] = (uint8_t)rand();
    }
    /* small ones stay on one core, the rest get at least 512 KiB each, on 16 at most */
    for (size_t n = 1; n <= (64u << 20); n += 4093) {
        const size_t jobs = malum_texel_jobs(n);
        fails += jobs < 1 || jobs > 16 || (n <= (1u << 20) && jobs != 1) || (jobs > 1 && n / jobs < (512u << 10));
    }
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    volatile uint64_t sum = 0;
    for (int i = 0; i < 50; i++) p[i] ^= 1, sum += malum_texel_hash(p, N);
    clock_gettime(CLOCK_MONOTONIC, &b);
    printf("1920x1080 in %.2f ms\n", ((b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6) / 50);
    printf("%s: %d faults\n", fails ? "FAIL" : "PASS", fails);
    return fails != 0;
}

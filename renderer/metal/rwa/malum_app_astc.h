/*
 * SPDX-License-Identifier: MIT
 * ASTC blocks (2D) to the numbers that Metal reads from them: 16 bits a channel for the LDR formats, 8 for sRGB, half
 * floats for HDR. Mesa's decoder stops at 8 bits and knows no HDR. Written from the Khronos Data Format Specification,
 * chapter 23. Included by malum_app_blocks.h.
 */
enum { ASTC_LDR, ASTC_SRGB, ASTC_HDR };

/* the ranges of integer sequence encoding, 0 to 20: trits, quints and bits of a value */
static const uint8_t astc_range[21][3] = {{0, 0, 1}, {1, 0, 0}, {0, 0, 2}, {0, 1, 0}, {1, 0, 1}, {0, 0, 3}, {0, 1, 1},
                                          {1, 0, 2}, {0, 0, 4}, {0, 1, 2}, {1, 0, 3}, {0, 0, 5}, {0, 1, 3}, {1, 0, 4},
                                          {0, 0, 6}, {0, 1, 4}, {1, 0, 5}, {0, 0, 7}, {0, 1, 5}, {1, 0, 6}, {0, 0, 8}};
struct astc_bits { uint64_t lo, hi; };
static uint32_t astc_get(const struct astc_bits *b, uint32_t at, uint32_t n) { /* past the block's end: zeros */
    if (!n || at > 127) return 0;
    const uint64_t v = at > 63 ? b->hi >> (at - 64) : at ? b->lo >> at | b->hi << (64 - at) : b->lo;
    return (uint32_t)(v & ((1ull << n) - 1));
}
static uint64_t astc_mirror(uint64_t v) {
    v = (v >> 1 & 0x5555555555555555ull) | (v & 0x5555555555555555ull) << 1;
    v = (v >> 2 & 0x3333333333333333ull) | (v & 0x3333333333333333ull) << 2;
    v = (v >> 4 & 0x0f0f0f0f0f0f0f0full) | (v & 0x0f0f0f0f0f0f0f0full) << 4;
    return __builtin_bswap64(v);
}
static uint32_t astc_sequence_bits(uint32_t range, uint32_t n) {
    const uint8_t *r = astc_range[range];
    return n * r[2] + (r[0] ? (8 * n + 4) / 5 : r[1] ? (7 * n + 2) / 3 : 0);
}
/* n values: the bits of each, with its trit or quint above them */
static void astc_sequence(const struct astc_bits *b, uint32_t at, uint32_t range, uint32_t n, uint8_t *out) {
    static const uint8_t trit_bits[5] = {2, 2, 1, 2, 1}, quint_bits[3] = {3, 2, 2};
    const uint8_t *r = astc_range[range];
    const uint32_t bits = r[2], group = r[0] ? 5 : r[1] ? 3 : 1, end = at + astc_sequence_bits(range, n);
    for (uint32_t i = 0; i < n; i += group) {
        uint32_t low[5] = {0}, high[5] = {0}, packed = 0, shift = 0;
        for (uint32_t k = 0; k < group; k++) {
            low[k] = at < end ? astc_get(b, at, bits) : 0;
            at += bits;
            const uint32_t more = group == 5 ? trit_bits[k] : group == 3 ? quint_bits[k] : 0;
            uint32_t part = 0;
            for (uint32_t j = 0; j < more; j++, at++) part |= at < end ? astc_get(b, at, 1) << j : 0; /* a short last group */
            packed |= part << shift;
            shift += more;
        }
        const uint32_t p = packed;
        if (group == 5) {
            uint32_t c = p & 31;
            if ((p >> 2 & 7) == 7) c = (p >> 5 & 7) << 2 | (p & 3), high[4] = high[3] = 2;
            else if ((p >> 5 & 3) == 3) high[4] = 2, high[3] = p >> 7 & 1;
            else high[4] = p >> 7 & 1, high[3] = p >> 5 & 3;
            if ((c & 3) == 3) high[2] = 2, high[1] = c >> 4 & 1, high[0] = (c >> 3 & 1) << 1 | (c >> 2 & 1 & ~(c >> 3));
            else if ((c >> 2 & 3) == 3) high[2] = 2, high[1] = 2, high[0] = c & 3;
            else high[2] = c >> 4 & 1, high[1] = c >> 2 & 3, high[0] = (c >> 1 & 1) << 1 | (c & 1 & ~(c >> 1));
        } else if (group == 3) {
            if ((p >> 1 & 3) == 3 && !(p >> 5 & 3)) {
                high[2] = (p & 1) << 2 | (p >> 4 & 1 & ~p) << 1 | (p >> 3 & 1 & ~p);
                high[1] = high[0] = 4;
            } else {
                uint32_t c = p & 31;
                if ((p >> 1 & 3) == 3) high[2] = 4, c = (p >> 3 & 3) << 3 | (~(p >> 5) & 3) << 1 | (p & 1);
                else high[2] = p >> 5 & 3;
                if ((c & 7) == 5) high[1] = 4, high[0] = c >> 3 & 3;
                else high[1] = c >> 3 & 3, high[0] = c & 7;
            }
        }
        for (uint32_t k = 0; k < group && i + k < n; k++) out[i + k] = (uint8_t)(high[k] << bits | low[k]);
    }
}
/* the lowest `bits` of v, repeated downwards to fill `to` bits */
static uint32_t astc_repeat(uint32_t v, uint32_t bits, uint32_t to) {
    uint32_t r = 0;
    for (int s = (int)to - (int)bits; s > -(int)bits; s -= (int)bits) r |= s >= 0 ? v << s : v >> -s;
    return r;
}
static uint32_t astc_color(uint32_t v, uint32_t range) { /* 0 to 255 */
    const uint8_t *r = astc_range[range];
    const uint32_t n = r[2], m = v & ((1u << n) - 1), d = v >> n, x = m >> 1; /* x: the bits above the lowest */
    if (!r[0] && !r[1]) return astc_repeat(v, n, 8);
    static const uint8_t trit_c[7] = {0, 204, 93, 44, 22, 11, 5}, quint_c[6] = {0, 113, 54, 26, 13, 6};
    uint32_t b = 0;
    if (r[0]) switch (n) {
        case 2: b = x << 8 | x << 4 | x << 2 | x << 1; break;
        case 3: b = x << 7 | x << 2 | x; break;
        case 4: b = x << 6 | x; break;
        case 5: b = x << 5 | x >> 2; break;
        case 6: b = x << 4 | x >> 4; break;
    } else switch (n) {
        case 2: b = x << 8 | x << 3 | x << 2; break;
        case 3: b = x << 7 | x << 1 | x >> 1; break;
        case 4: b = x << 6 | x >> 1; break;
        case 5: b = x << 5 | x >> 3; break;
    }
    const uint32_t a = m & 1 ? 0x1ff : 0, t = (d * (r[0] ? trit_c[n] : quint_c[n]) + b) ^ a;
    return (a & 0x80) | t >> 2;
}
static uint32_t astc_weight(uint32_t v, uint32_t range) { /* 0 to 64 */
    static const uint8_t three[3] = {0, 32, 63}, five[5] = {0, 16, 32, 47, 63};
    const uint8_t *r = astc_range[range];
    const uint32_t n = r[2], m = v & ((1u << n) - 1), d = v >> n, x = m >> 1;
    uint32_t w;
    if (!r[0] && !r[1]) w = astc_repeat(v, n, 6);
    else if (!n) w = r[0] ? three[d] : five[d];
    else {
        const uint32_t c = r[0] ? n == 1 ? 50 : n == 2 ? 23 : 11 : n == 1 ? 28 : 13;
        const uint32_t b = n == 1 ? 0 : r[0] ? n == 2 ? x << 6 | x << 2 | x : x << 5 | x : x << 6 | x << 1;
        const uint32_t a = m & 1 ? 0x7f : 0, t = (d * c + b) ^ a;
        w = (a & 0x20) | t >> 2;
    }
    return w > 32 ? w + 1 : w;
}
static int astc_clamp(int v, int most) { return v < 0 ? 0 : v > most ? most : v; }
static void astc_swap(int *a, int *b) { const int t = *a; *a = *b, *b = t; }
/* one endpoint value's top bit goes to the other, which is then a signed 6-bit difference */
static void astc_transfer(int *a, int *b) {
    *b = *b >> 1 | (*a & 0x80);
    *a = *a >> 1 & 0x3f;
    if (*a & 0x20) *a -= 0x40;
}
static void astc_contract(int e[4]) { e[0] = (e[0] + e[2]) >> 1, e[1] = (e[1] + e[2]) >> 1; }
/* The pair of colors that the values v stand for: 8 bits a channel, or 12 for the channels of the mask it returns */
static uint32_t astc_endpoints(uint32_t mode, const uint8_t *u, int e[2][4]) {
    int v[8];
    for (uint32_t i = 0; i < 2 * (mode / 4 + 1); i++) v[i] = u[i];
    const uint32_t alpha = mode == 12 || mode == 13;
    uint32_t hdr = 0;
    e[0][3] = e[1][3] = 255;
    switch (mode) {
    case 0: case 4:
        for (int c = 0; c < 3; c++) e[0][c] = v[0], e[1][c] = v[1];
        if (mode == 4) e[0][3] = v[2], e[1][3] = v[3];
        break;
    case 1: {
        const int l0 = v[0] >> 2 | (v[1] & 0xc0), l1 = astc_clamp(l0 + (v[1] & 0x3f), 255);
        for (int c = 0; c < 3; c++) e[0][c] = l0, e[1][c] = l1;
        break;
    }
    case 5:
        astc_transfer(&v[1], &v[0]);
        astc_transfer(&v[3], &v[2]);
        for (int c = 0; c < 3; c++) e[0][c] = v[0], e[1][c] = astc_clamp(v[0] + v[1], 255);
        e[0][3] = v[2], e[1][3] = astc_clamp(v[2] + v[3], 255);
        break;
    case 6: case 10:
        for (int c = 0; c < 3; c++) e[0][c] = v[c] * v[3] >> 8, e[1][c] = v[c];
        if (mode == 10) e[0][3] = v[4], e[1][3] = v[5];
        break;
    case 8: case 12: {
        const int swap = v[1] + v[3] + v[5] < v[0] + v[2] + v[4];
        for (int c = 0; c < 3; c++) e[swap][c] = v[2 * c], e[!swap][c] = v[2 * c + 1];
        if (alpha) e[swap][3] = v[6], e[!swap][3] = v[7];
        if (swap) astc_contract(e[0]), astc_contract(e[1]);
        break;
    }
    case 9: case 13: {
        for (int c = 0; c < 3 + (int)alpha; c++) astc_transfer(&v[2 * c + 1], &v[2 * c]);
        const int swap = v[1] + v[3] + v[5] < 0;
        for (int c = 0; c < 3 + (int)alpha; c++) e[swap][c] = v[2 * c], e[!swap][c] = v[2 * c] + v[2 * c + 1];
        if (swap) astc_contract(e[0]), astc_contract(e[1]);
        for (int c = 0; c < 4; c++) e[0][c] = astc_clamp(e[0][c], 255), e[1][c] = astc_clamp(e[1][c], 255);
        break;
    }
    case 2: case 3: {
        int y0, y1;
        if (mode == 2 && v[1] >= v[0]) y0 = v[0] << 4, y1 = v[1] << 4;
        else if (mode == 2) y0 = (v[1] << 4) + 8, y1 = (v[0] << 4) - 8;
        else if (v[0] & 0x80) y0 = (v[1] & 0xe0) << 4 | (v[0] & 0x7f) << 2, y1 = y0 + ((v[1] & 0x1f) << 2);
        else y0 = (v[1] & 0xf0) << 4 | (v[0] & 0x7f) << 1, y1 = y0 + ((v[1] & 0x0f) << 1);
        for (int c = 0; c < 3; c++) e[0][c] = y0, e[1][c] = astc_clamp(y1, 0xfff);
        hdr = 15;
        break;
    }
    case 7: {
        const int m = v[0] >> 6 | (v[1] & 0x80) >> 5 | (v[2] & 0x80) >> 4;
        const int major = (m & 12) != 12 ? m >> 2 : m != 15 ? m & 3 : 0, k = (m & 12) != 12 ? m & 3 : m != 15 ? 4 : 5, is = 1 << k;
        int r = v[0] & 0x3f, g = v[1] & 0x1f, b = v[2] & 0x1f, s = v[3] & 0x1f;
        const int x0 = v[1] >> 6 & 1, x1 = v[1] >> 5 & 1, x2 = v[2] >> 6 & 1, x3 = v[2] >> 5 & 1, x4 = v[3] >> 7 & 1,
                  x5 = v[3] >> 6 & 1, x6 = v[3] >> 5 & 1;
        if (is & 0x30) g |= x0 << 6, b |= x2 << 6;
        if (is & 0x3a) g |= x1 << 5, b |= x3 << 5;
        if (is & 0x3d) s |= x6 << 5;
        if (is & 0x2d) s |= x5 << 6;
        if (is & 0x04) s |= x4 << 7;
        if (is & 0x3b) r |= x4 << 6;
        if (is & 0x04) r |= x3 << 6;
        if (is & 0x10) r |= x5 << 7;
        if (is & 0x0f) r |= x2 << 7;
        if (is & 0x05) r |= x1 << 8 | x0 << 9;
        if (is & 0x0a) r |= x0 << 8;
        if (is & 0x02) r |= x6 << 9 | x5 << 10;
        if (is & 0x01) r |= x3 << 10;
        const int up = k ? k : 1;
        r <<= up, g <<= up, b <<= up, s <<= up;
        if (k != 5) g = r - g, b = r - b;
        if (major) astc_swap(&r, major == 1 ? &g : &b);
        const int top[3] = {r, g, b};
        for (int c = 0; c < 3; c++) e[1][c] = astc_clamp(top[c], 0xfff), e[0][c] = astc_clamp(top[c] - s, 0xfff);
        hdr = 15;
        break;
    }
    default: { /* 11, 14 and 15 */
        const int major = v[4] >> 7 | (v[5] & 0x80) >> 6;
        hdr = mode == 14 ? 7 : 15;
        if (major == 3) {
            for (int i = 0; i < 2; i++) e[i][0] = v[i] << 4, e[i][1] = v[2 + i] << 4, e[i][2] = (v[4 + i] & 0x7f) << 5;
        } else {
            static const uint8_t bits[8] = {7, 6, 7, 6, 5, 6, 5, 6};
            const int k = v[1] >> 7 | (v[2] & 0x80) >> 6 | (v[3] & 0x80) >> 5, is = 1 << k, up = (k >> 1) ^ 3;
            int a = v[0] | (v[1] & 0x40) << 2, b0 = v[2] & 0x3f, b1 = v[3] & 0x3f, c = v[1] & 0x3f;
            const int sign = 1 << (bits[k] - 1);
            const int d0 = ((v[4] & (2 * sign - 1)) ^ sign) - sign, d1 = ((v[5] & (2 * sign - 1)) ^ sign) - sign;
            const int x0 = v[2] >> 6 & 1, x1 = v[3] >> 6 & 1, x2 = v[4] >> 6 & 1, x3 = v[5] >> 6 & 1, x4 = v[4] >> 5 & 1,
                      x5 = v[5] >> 5 & 1;
            if (is & 0xa4) a |= x0 << 9;
            if (is & 0x08) a |= x2 << 9;
            if (is & 0x50) a |= x4 << 9 | x5 << 10;
            if (is & 0xa0) a |= x1 << 10;
            if (is & 0xc0) a |= x2 << 11;
            if (is & 0x04) c |= x1 << 6;
            if (is & 0xe8) c |= x3 << 6;
            if (is & 0x20) c |= x2 << 7;
            if (is & 0x5b) b0 |= x0 << 6, b1 |= x1 << 6;
            if (is & 0x12) b0 |= x2 << 7, b1 |= x3 << 7;
            const int high[3] = {a, a - b0, a - b1}, low[3] = {a - c, a - b0 - c - d0, a - b1 - c - d1};
            for (int i = 0; i < 3; i++) {
                e[1][i] = astc_clamp(high[i] * (1 << up), 0xfff);
                e[0][i] = astc_clamp(low[i] * (1 << up), 0xfff);
            }
            if (major) astc_swap(&e[0][0], &e[0][major]), astc_swap(&e[1][0], &e[1][major]);
        }
        if (mode == 14) e[0][3] = v[6], e[1][3] = v[7];
        if (mode == 15) {
            const int k = v[6] >> 7 | (v[7] & 0x80) >> 6;
            int a = v[6] & 0x7f, b = v[7] & 0x7f;
            if (k == 3) a <<= 5, b <<= 5;
            else {
                a |= b << (k + 1) & 0x780;
                b = ((b & 0x3f >> k) ^ 0x20 >> k) - (0x20 >> k);
                a <<= 4 - k;
                b = astc_clamp(b * (1 << (4 - k)) + a, 0xfff);
            }
            e[0][3] = a, e[1][3] = b;
        }
    }
    }
    if (hdr == 15 && mode != 15) e[0][3] = e[1][3] = 0x780; /* 1.0 */
    return hdr;
}
/* which of n partitions a texel belongs to */
static uint32_t astc_partition(uint32_t seed, uint32_t x, uint32_t y, uint32_t n, int small) {
    if (n == 1) return 0;
    if (small) x <<= 1, y <<= 1;
    seed += (n - 1) * 1024;
    uint32_t r = seed;
    r ^= r >> 15, r -= r << 17, r += r << 7, r += r << 4, r ^= r >> 5, r += r << 16, r ^= r >> 7, r ^= r >> 3, r ^= r << 6, r ^= r >> 17;
    const uint32_t odd = seed & 2 ? 4 : 5, third = n == 3 ? 6 : 5, s1 = seed & 1 ? odd : third, s2 = seed & 1 ? third : odd;
    uint32_t k[8], p[4];
    for (int i = 0; i < 8; i++) {
        const uint32_t v = r >> 4 * i & 15;
        k[i] = v * v >> (i & 1 ? s2 : s1);
    }
    for (int i = 0; i < 4; i++) p[i] = (int)n > i ? (k[2 * i] * x + k[2 * i + 1] * y + (r >> (14 - 4 * i))) & 63 : 0;
    return p[0] >= p[1] && p[0] >= p[2] && p[0] >= p[3] ? 0 : p[1] >= p[2] && p[1] >= p[3] ? 1 : p[2] >= p[3] ? 2 : 3;
}
static uint16_t astc_half(uint32_t v) { /* v / 65536 as a half float, rounded towards zero; 65535 is 1 */
    if (v == 65535) return 0x3c00;
    if (v < 4) return (uint16_t)(v << 8);
    const int top = 31 - __builtin_clz(v); /* 2 to 15: the exponent is top - 16 */
    return (uint16_t)((top - 1) << 10 | ((top > 10 ? v >> (top - 10) : v << (10 - top)) & 0x3ff));
}
static uint16_t astc_lns(uint32_t v) { /* the logarithmic numbers between HDR endpoints */
    const uint32_t m = v & 0x7ff, t = m < 512 ? 3 * m : m < 1536 ? 4 * m - 512 : 5 * m - 2048, h = (v >> 11) << 10 | t >> 3;
    return (uint16_t)(h > 0x7bff ? 0x7bff : h);
}
static void astc_fill(uint16_t *out, uint32_t n, const uint16_t c[4]) {
    for (uint32_t i = 0; i < n; i++) memcpy(out + 4 * i, c, 8);
}
/* one block of bw x bh texels to four 16-bit channels each; for sRGB they hold 8-bit numbers */
static void astc_block(const uint8_t *in, uint32_t bw, uint32_t bh, int profile, uint16_t *out) {
    static const uint16_t wrong[3][4] = {{0xffff, 0, 0xffff, 0xffff}, {0xff, 0, 0xff, 0xff}, {0x7e00, 0x7e00, 0x7e00, 0x7e00}};
    struct astc_bits b;
    memcpy(&b, in, 16);
    astc_fill(out, bw * bh, wrong[profile]);
    const uint32_t m = astc_get(&b, 0, 11);
    if ((m & 0x1ff) == 0x1fc) { /* a single color */
        const uint32_t s0 = astc_get(&b, 12, 13), s1 = astc_get(&b, 25, 13), t0 = astc_get(&b, 38, 13), t1 = astc_get(&b, 51, 13);
        const int all = (s0 & s1 & t0 & t1) == 0x1fff, hdr = m >> 9 & 1;
        if (astc_get(&b, 10, 2) != 3 || (!all && (s0 >= s1 || t0 >= t1)) || (hdr && profile != ASTC_HDR)) return;
        uint16_t c[4];
        for (int i = 0; i < 4; i++) {
            const uint16_t v = (uint16_t)astc_get(&b, 64 + 16 * (uint32_t)i, 16);
            c[i] = profile == ASTC_SRGB ? v >> 8 : profile == ASTC_HDR && !hdr ? astc_half(v) : v;
        }
        astc_fill(out, bw * bh, c);
        return;
    }
    uint32_t w, h, r, dual = m >> 10 & 1, high = m >> 9 & 1;
    const uint32_t p5 = m >> 5 & 3, p7 = m >> 7 & 3;
    if (m & 3) {
        r = (m >> 4 & 1) | (m & 3) << 1;
        switch (m >> 2 & 3) {
        case 0: w = p7 + 4, h = p5 + 2; break;
        case 1: w = p7 + 8, h = p5 + 2; break;
        case 2: w = p5 + 2, h = p7 + 8; break;
        default: w = p7 & 2 ? (p7 & 1) + 2 : p5 + 2, h = p7 & 2 ? p5 + 2 : (p7 & 1) + 6;
        }
    } else {
        r = (m >> 4 & 1) | (m >> 2 & 3) << 1;
        switch (p7) {
        case 0: w = 12, h = p5 + 2; break;
        case 1: w = p5 + 2, h = 12; break;
        case 2: w = p5 + 6, h = (m >> 9 & 3) + 6, dual = high = 0; break;
        default: if (p5 > 1) return;
            w = p5 ? 10 : 6, h = p5 ? 6 : 10;
        }
    }
    if (r < 2) return;
    const uint32_t range = r - 2 + 6 * high, weights = w * h * (dual + 1), parts = astc_get(&b, 11, 2) + 1;
    if (w > bw || h > bh || weights > 64 || (dual && parts == 4)) return;
    const uint32_t weight_bits = astc_sequence_bits(range, weights);
    if (weight_bits < 24 || weight_bits > 96) return;

    /* the endpoints: how each partition's are encoded, and their values in what the weights leave */
    uint32_t mode[4], from = 17, below = 128 - weight_bits, values = 0, seed = 0;
    if (parts == 1) mode[0] = astc_get(&b, 13, 4);
    else {
        const uint32_t e = astc_get(&b, 23, 6);
        seed = astc_get(&b, 13, 10);
        from = 29;
        if (e & 3) {
            const uint32_t more = 3 * parts - 4, x = e >> 2 | astc_get(&b, below -= more, more) << 4;
            for (uint32_t i = 0; i < parts; i++) mode[i] = ((e & 3) - 1 + (x >> i & 1)) << 2 | (x >> (parts + 2 * i) & 3);
        } else for (uint32_t i = 0; i < parts; i++) mode[i] = e >> 2;
    }
    const uint32_t plane = dual ? astc_get(&b, below -= 2, 2) : 4;
    for (uint32_t i = 0; i < parts; i++) values += 2 * (mode[i] / 4 + 1);
    if (values > 18 || below < from) return;
    uint32_t colors = 20;
    while (colors > 3 && astc_sequence_bits(colors, values) > below - from) colors--;
    if (colors < 4) return;
    uint8_t raw[64];
    astc_sequence(&b, from, colors, values, raw);
    for (uint32_t i = 0; i < values; i++) raw[i] = (uint8_t)astc_color(raw[i], colors);
    int e[4][2][4];
    uint32_t hdr[4];
    for (uint32_t i = 0, at = 0; i < parts; at += 2 * (mode[i] / 4 + 1), i++) {
        hdr[i] = astc_endpoints(mode[i], raw + at, e[i]);
        if (hdr[i] && profile != ASTC_HDR) continue; /* only this part of the block is wrong */
        for (int s = 0; s < 2; s++)
            for (int c = 0; c < 4; c++) {
                int *v = &e[i][s][c];
                *v = hdr[i] >> c & 1 ? *v << 4 : *v << 8 | (profile == ASTC_SRGB ? 0x80 : *v);
            }
    }

    /* the weights: read from the block's other end, and stretched over the texels */
    const struct astc_bits back = {astc_mirror(b.hi), astc_mirror(b.lo)};
    uint8_t grid[2][12 * 13 + 2] = {{0}};
    astc_sequence(&back, 0, range, weights, raw);
    for (uint32_t i = 0; i < weights; i++) grid[dual ? i & 1 : 0][dual ? i >> 1 : i] = (uint8_t)astc_weight(raw[i], range);
    const uint32_t dx = (1024 + bw / 2) / (bw - 1), dy = (1024 + bh / 2) / (bh - 1);
    for (uint32_t y = 0; y < bh; y++)
        for (uint32_t x = 0; x < bw; x++, out += 4) {
            const uint32_t gx = (dx * x * (w - 1) + 32) >> 6, gy = (dy * y * (h - 1) + 32) >> 6, fx = gx & 15, fy = gy & 15;
            const uint32_t at = (gx >> 4) + (gy >> 4) * w, w11 = (fx * fy + 8) >> 4;
            uint32_t t[2];
            for (uint32_t k = 0; k <= dual; k++)
                t[k] = (grid[k][at] * (16 - fx - fy + w11) + grid[k][at + 1] * (fx - w11) + grid[k][at + w] * (fy - w11) +
                        grid[k][at + w + 1] * w11 + 8) >> 4;
            const uint32_t p = astc_partition(seed, x, y, parts, bw * bh < 31);
            if (hdr[p] && profile != ASTC_HDR) continue;
            for (uint32_t c = 0; c < 4; c++) {
                const uint32_t f = t[c == plane], v = ((uint32_t)e[p][0][c] * (64 - f) + (uint32_t)e[p][1][c] * f + 32) >> 6;
                out[c] = (uint16_t)(profile == ASTC_LDR ? v : profile == ASTC_SRGB ? v >> 8 : hdr[p] >> c & 1 ? astc_lns(v) : astc_half(v));
            }
        }
}

// SPDX-License-Identifier: MIT
#pragma once
// A moving picture for tests of the cards' video encoders, and how close what comes out of a decoder is to it
#include <cmath>
#include <cstdint>
#include <vector>

namespace windfall::video {

// Smooth colors, a texture that moves and a box that moves the other way
inline std::vector<uint8_t> pattern(uint32_t width, uint32_t height, uint32_t n) {
    std::vector<uint8_t> p(size_t(width) * height * 3 / 2);
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x) {
            const uint32_t u = x + n * 3, v = y + n;
            uint32_t luma = 40 + x * 120 / width + ((u / 8 ^ v / 8) & 7) * 6;
            if (x - (width - 200 - n * 5) < 96 && y - height / 3 < 96) luma = (x ^ y) & 8 ? 200 : 60;
            p[size_t(y) * width + x] = uint8_t(luma);
        }
    for (uint32_t y = 0; y < height / 2; ++y)
        for (uint32_t x = 0; x < width; x += 2) {
            uint8_t *c = &p[size_t(height + y) * width + x];
            c[0] = uint8_t(80 + y * 90 / height + n), c[1] = uint8_t(170 - x * 80 / width);
        }
    return p;
}
inline double psnr(const std::vector<uint8_t> &a, const std::vector<uint8_t> &b) {
    if (a.size() != b.size()) return 0;
    uint64_t sum = 0;
    for (size_t i = 0; i < a.size(); ++i) sum += uint64_t((a[i] - b[i]) * (a[i] - b[i]));
    return sum ? 10 * std::log10(255.0 * 255 * double(a.size()) / double(sum)) : 99;
}

} // namespace windfall::video

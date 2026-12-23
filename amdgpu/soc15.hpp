// SPDX-License-Identifier: MIT
#pragma once
// What the Navi bring-up files (gfx10.cpp, gfx11.cpp) share: waiting, VRAM access and amdgpu's firmware files.
#include "gfx8.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <functional>
#include <string>
#include <vector>

namespace pectin::amdgpu {

inline void sleep_us(long us) {
    const timespec ts{us / 1000000, us % 1000000 * 1000};
    nanosleep(&ts, nullptr);
}
inline void barrier() {
#ifdef __aarch64__
    __asm__ volatile("dsb sy" ::: "memory");
#else
    __sync_synchronize();
#endif
}
inline bool wait_for(const std::function<bool()> &done, int ms) {
    timespec t0, t;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        if (done()) return true;
        clock_gettime(CLOCK_MONOTONIC, &t);
        if ((t.tv_sec - t0.tv_sec) * 1000 + (t.tv_nsec - t0.tv_nsec) / 1000000 > ms) return done();
        sleep_us(50);
    }
}

// Registers and VRAM. Offsets are from the start of VRAM.
struct Card {
    const Bus &bus;
    uint64_t memBytes = 0; // all of VRAM, not only what the BAR shows
    uint64_t fbMc = 0;     // MC address of VRAM offset 0
    uint64_t fbPa = 0;     // its physical address, which page tables and the PSP's TMR use

    explicit Card(const Bus &b) : bus(b) {}
    uint32_t rd(uint32_t reg) const { return bus.rd(bus.cookie, reg); }
    void wr(uint32_t reg, uint32_t v) const { bus.wr(bus.cookie, reg, v); }
    uint32_t vr(uint64_t off) const {
        if (off + 4 <= bus.vramSize) return reinterpret_cast<volatile uint32_t *>(bus.vram)[off / 4];
        wr(0, uint32_t(off) | 1u << 31); // MM_INDEX, MM_INDEX_HI, MM_DATA (amdgpu_device_mm_access)
        wr(6, uint32_t(off >> 31));
        return rd(1);
    }
    // Dword stores only: the BAR may be mapped as device memory.
    void vw(uint64_t off, uint32_t v) const { reinterpret_cast<volatile uint32_t *>(bus.vram)[off / 4] = v; }
    void fill(uint64_t off, uint64_t bytes, uint32_t v) const {
        for (uint64_t i = 0; i < bytes; i += 4) vw(off + i, v);
    }
    void copy(uint64_t off, const void *src, size_t bytes) const {
        const auto *p = static_cast<const uint8_t *>(src);
        for (size_t i = 0; i < bytes; i += 4) {
            uint32_t v = 0;
            memcpy(&v, p + i, std::min<size_t>(4, bytes - i));
            vw(off + i, v);
        }
    }
    uint64_t mc(uint64_t off) const { return fbMc + off; }
    uint64_t pa(uint64_t off) const { return fbPa + off; }
};
inline bool wait_reg(const Card &g, uint32_t reg, uint32_t mask, uint32_t want, int ms) {
    return wait_for([&] { return (g.rd(reg) & mask) == want; }, ms);
}

// Little-endian fields; reads past the end give 0.
struct Bytes {
    const std::vector<uint8_t> &b;
    uint8_t u8(size_t at) const { return at < b.size() ? b[at] : 0; }
    uint16_t u16(size_t at) const { return uint16_t(u8(at) | u8(at + 1) << 8); }
    uint32_t u32(size_t at) const { return u16(at) | uint32_t(u16(at + 2)) << 16; }
};

// Firmware files (amdgpu_ucode.h). Every field is a little-endian dword at a fixed offset.
struct Image {
    std::string name;
    uint32_t type = 0; // GFX_FW_TYPE_*, or the bootloader's command
    std::vector<uint8_t> data;
};
inline bool load_file(const std::string &path, std::vector<uint8_t> &out) {
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) {
        printf("cannot open %s\n", path.c_str());
        return false;
    }
    uint8_t buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) out.insert(out.end(), buf, buf + n);
    fclose(f);
    const Bytes b{out};
    if (out.size() < 256 || b.u32(0) != out.size()) { // common_firmware_header.size_bytes
        printf("%s is not a whole amdgpu firmware file\n", path.c_str());
        return false;
    }
    return true;
}
inline bool cut(const std::vector<uint8_t> &file, const std::string &name, uint32_t type, uint32_t off, uint32_t bytes,
                Image &out) {
    if (!bytes || off > file.size() || bytes > file.size() - off) {
        printf("%s: bad image (offset %u, %u bytes)\n", name.c_str(), off, bytes);
        return false;
    }
    out.name = name;
    out.type = type;
    out.data.assign(file.begin() + off, file.begin() + off + bytes);
    return true;
}

} // namespace pectin::amdgpu

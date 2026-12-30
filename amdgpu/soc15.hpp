// SPDX-License-Identifier: MIT
#pragma once
// What the Navi bring-up files (gfx10.cpp to gfx12.cpp) share: waiting, VRAM access and amdgpu's firmware files.
#include "gfx10.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <functional>
#include <string>
#include <sys/file.h>
#include <unistd.h>
#include <vector>

namespace windfall::amdgpu {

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

// The PSP's and the SMU's mailboxes take one message at a time, and more than one process may run on a started card:
// the display's, the video encoder's, `clocks`. Nests; for one thread at a time.
class CardLock {
public:
    CardLock() {
        if (depth_++) return;
        fd_ = open("/var/run/windfall-card.lock", O_CREAT | O_RDWR | O_CLOEXEC, 0644);
        if (fd_ >= 0) flock(fd_, LOCK_EX);
    }
    CardLock(const CardLock &) = delete;
    ~CardLock() {
        if (!--depth_ && fd_ >= 0) close(fd_);
    }

private:
    static inline int depth_ = 0, fd_ = -1;
};

constexpr uint64_t kMiB = 1u << 20;
constexpr uint64_t kHugePage = 2 * kMiB;

// The start of VRAM is also at its offset, for radeonsi's buffers with 32-bit addresses; address 0 stays a fault.
inline uint64_t low_vram(const Card &g) {
    // As far as the host window: every app's renderer needs a piece, and with ten apps open 2 GiB was too little.
    const uint64_t most = !g.bus.hostBytes ? 2048 * kMiB : g.bus.hostBus < 4096 * kMiB ? g.bus.hostBus : 4096 * kMiB;
    return most < g.memBytes ? most : g.memBytes;
}

// leaf: the bit that ends the walk at a 2 MiB page (AMDGPU_PDE_PTE; GFX12 has it elsewhere).
inline bool fill_client_table(const Card &g, uint64_t table, uint64_t tableEnd, uint64_t leaf = 1ull << 54) {
    // Shaders run in VMID 1, whose table maps all of VRAM at its MC address, so one address works in both VMIDs. One
    // level of 2 MiB pages (fragment 9), MTYPE_NC as Linux has it; everything else faults.
    const uint64_t vmEnd = g.fbMc + g.memBytes;
    if (table + vmEnd / kHugePage * 8 > tableEnd) {
        printf("VRAM lies too high for the page table (MC 0x%llx)\n", (unsigned long long)g.fbMc);
        return false;
    }
    // The host window is there too, at its bus address: AMDGPU_PTE_SYSTEM and SNOOPED, as Linux maps cached host memory.
    const uint64_t host = g.bus.hostBus, hostEnd = host + g.bus.hostBytes;
    if ((host | hostEnd) % kHugePage || hostEnd < host || hostEnd > g.fbMc) {
        printf("The host window 0x%llx+0x%llx does not fit the page table\n", (unsigned long long)host,
               (unsigned long long)g.bus.hostBytes);
        return false;
    }
    const uint64_t low = low_vram(g);
    for (uint64_t va = 0; va < vmEnd; va += kHugePage) {
        const uint64_t bits = 0x71 | 9u << 7 | leaf;
        const uint64_t e = va >= g.fbMc                 ? g.pa(va - g.fbMc) | bits
                           : va >= host && va < hostEnd ? va | bits | 6
                           : va && va < low             ? g.pa(va) | bits
                                                        : 0;
        g.vw(table + va / kHugePage * 8, uint32_t(e));
        g.vw(table + va / kHugePage * 8 + 4, uint32_t(e >> 32));
    }
    return true;
}

// One "name value..." line per fact, for radeonsi's ac_windfall_drm.c. gc: the discovery table's gc_info_v1_0 from gc_num_se on.
inline void write_card_head(FILE *f, const Card &g, unsigned major, unsigned minor, unsigned rev, uint32_t chipRev,
                            uint32_t gbAddrConfig, const uint32_t *gc) {
    fprintf(f, "# written by windfall-amdgpu: what the card, its VBIOS and its firmware files say\n");
    fprintf(f, "gc_version %u %u %u\n", major, minor, rev);
    fprintf(f, "device 0x%x 0x%x %u\n", g.bus.deviceId, g.bus.revision, chipRev);
    fprintf(f, "vram_mib %llu\nlow_vram_mib %llu\n", (unsigned long long)g.memBytes >> 20,
            (unsigned long long)low_vram(g) >> 20);
    fprintf(f, "gb_addr_config 0x%x\n", gbAddrConfig);
    const char *const names[] = {"num_se", "num_wgp0_per_sa", "num_wgp1_per_sa", "num_rb_per_se", "num_gl2c", "num_gprs",
                                 "num_max_gs_thds", "gs_table_depth", "gsprim_buff_depth", "parameter_cache_depth",
                                 "double_offchip_lds_buffer", "wave_size", "max_waves_per_simd", "max_scratch_slots_per_cu",
                                 "lds_size", "num_sc_per_se", "num_sa_per_se"};
    for (unsigned i = 0; i < 17; ++i) fprintf(f, "%s %u\n", names[i], gc[i]);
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
// The clocks, and each firmware file's ucode_version and feature version; closes f.
inline bool write_card_tail(FILE *f, const Gfx10Vbios &vbios, const std::string &firmware, const char *suffix = ".bin") {
    fprintf(f, "clocks_10khz %u %u %u\n", vbios.refClock, vbios.engineClock, vbios.memoryClock);
    bool ok = true;
    for (const char *name : {"pfp", "me", "mec"}) {
        std::vector<uint8_t> raw;
        ok = ok && load_file(firmware + name + suffix, raw);
        const Bytes b{raw};
        fprintf(f, "fw_%s %u %u\n", name, b.u32(16), b.u32(32));
    }
    ok = !ferror(f) && ok;
    return !fclose(f) && ok;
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

} // namespace windfall::amdgpu

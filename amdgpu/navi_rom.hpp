// SPDX-License-Identifier: MIT
#pragma once
// A Navi card's VBIOS, read from its own ROM chip through the SMUIO block's registers, as Linux does when no firmware has
// a copy (amdgpu_soc15_read_bios_from_rom in amdgpu_bios.c, v6.18; offsets from smuio_11_0_0_offset.h, smuio_11_0_6_offset.h
// and nbio_4_3_0_offset.h). It works before ASIC_Init, once the card's own boot firmware has finished: that leaves the
// table that says where the blocks are. rd and wr take dword offsets, vram takes a byte offset.
// Only while nothing else uses the card: the SMU's firmware shares the block, and a hang of a running card about a minute
// after a write to ROM_INDEX is not explained yet. So each start keeps a copy in a file for the commands that come later.
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace windfall {

struct NaviRom {
    uint32_t index = 0, data = 0; // ROM_INDEX and ROM_DATA; 0: not found
    uint32_t start = 0;           // REGS_ROM_OFFSET_CTRL: which 128 KiB piece of the chip the card booted from
};

// From the IP discovery table (discovery.h), 64 KiB below the end of VRAM
template <class Vram> NaviRom find_navi_rom(Vram vram, uint64_t vramBytes) {
    constexpr uint32_t kBytes = 10u << 10;
    std::vector<uint8_t> t;
    for (uint32_t i = 0; i < kBytes; i += 4) {
        const uint32_t v = vram(vramBytes - (64u << 10) + i);
        if (!i && v != 0x28211407) return {};
        for (unsigned s = 0; s < 32; s += 8) t.push_back(uint8_t(v >> s));
    }
    const auto u8 = [&](uint32_t at) { return at < kBytes ? uint32_t(t[at]) : 0; };
    const auto u16 = [&](uint32_t at) { return u8(at) | u8(at + 1) << 8; };
    const auto u32 = [&](uint32_t at) { return u16(at) | u16(at + 2) << 16; };
    const uint32_t size = u16(10), ips = u16(12);
    uint32_t sum = 0;
    for (uint32_t i = 10; i < size; ++i) sum += u8(i);
    if (size > kBytes || (sum & 0xffff) != u16(8) || u32(ips) != 0x53445049 || (u16(ips + 4) >= 4 && u8(ips + 78) & 1)) return {};
    NaviRom r;
    const uint32_t die = u16(ips + 16); // the first one has both blocks
    for (uint32_t at = die + 4, n = u16(die + 2); n && at < kBytes; --n) {
        const uint32_t hwid = u16(at), inst = u8(at + 2), bases = u8(at + 3), version = u8(at + 4) << 16 | u8(at + 5) << 8 | u8(at + 6);
        if (hwid == 4 && !inst && bases) { // SMUIO_HWID
            // smuio_v11_0_6.c's chips have both registers one further (amdgpu_discovery_set_smuio_ip_blocks)
            const bool further = version == 0x0b0006 || version == 0x0b000a || version == 0x0b000b || version == 0x0d0009 || version == 0x0d000a;
            r.index = u32(at + 8) + (further ? 0xe5 : 0xe4), r.data = r.index + 1;
        }
        if (hwid == 108 && !inst && bases > 5 && version >= 0x040000) r.start = u32(at + 8 + 4 * 5) + 0xcc23; // NBIF_HWID, RDNA3 on
        at += 8 + 4 * bases;
    }
    return r;
}

// The first image: its header, and its bytes add up to 0. A file can have more behind it.
inline bool whole_rom(const std::vector<uint8_t> &rom) {
    if (rom.size() < 512 || rom[0] != 0x55 || rom[1] != 0xaa || !rom[2] || rom.size() < size_t(rom[2]) * 512) return false;
    uint8_t sum = 0;
    for (size_t i = 0; i < size_t(rom[2]) * 512; ++i) sum = uint8_t(sum + rom[i]);
    return !sum;
}

// Empty: not a ROM image, or not read right
template <class Read, class Write> std::vector<uint8_t> navi_rom(Read rd, Write wr, const NaviRom &r) {
    std::vector<uint8_t> out;
    if (!r.index) return out;
    wr(r.index, r.start ? (rd(r.start) & 0x7f) << 17 : 0);
    size_t bytes = 512; // until the header says how long the image is
    while (out.size() < bytes) {
        const uint32_t v = rd(r.data); // counts on by itself
        for (unsigned i = 0; i < 32; i += 8) out.push_back(uint8_t(v >> i));
        if (out.size() == 4) {
            if (out[0] != 0x55 || out[1] != 0xaa || !out[2]) break;
            bytes = size_t(out[2]) * 512;
        }
    }
    if (out.size() != bytes || !whole_rom(out)) out.clear();
    return out;
}

// The copy: written beside the old one first, so that nobody reads half of it
inline bool save_rom_copy(const std::string &path, const std::vector<uint8_t> &rom) {
    const std::string fresh = path + ".new";
    FILE *f = fopen(fresh.c_str(), "wb");
    if (!f) return false;
    const bool written = fwrite(rom.data(), 1, rom.size(), f) == rom.size();
    if (fclose(f) || !written || rename(fresh.c_str(), path.c_str())) return remove(fresh.c_str()), false;
    return true;
}
// Empty: there is none, or it is damaged
inline std::vector<uint8_t> load_rom_copy(const std::string &path) {
    std::vector<uint8_t> out;
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return out;
    uint8_t buf[4096];
    for (size_t n; (n = fread(buf, 1, sizeof buf, f)) > 0;) out.insert(out.end(), buf, buf + n);
    fclose(f);
    if (!whole_rom(out)) out.clear();
    return out;
}

} // namespace windfall

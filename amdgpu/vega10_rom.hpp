// SPDX-License-Identifier: MIT
#pragma once
// A Vega 10 card's VBIOS, read from its own ROM chip through the SMUIO block's registers, as Linux does when no
// firmware has a copy (amdgpu_soc15_read_bios_from_rom and check_atom_bios in amdgpu_bios.c, smuio_v9_0.c, v6.18;
// offsets from vega10_ip_offset.h SMUIO_BASE__INST0_SEG0 = 0x16800 and smuio_9_0_offset.h mmROM_INDEX = 0x28,
// mmROM_DATA = 0x29). NBIO 6.1 has no REGS_ROM_OFFSET_CTRL, so reading starts at index 0. Works before ASIC_Init.
// rd and wr take dword offsets.
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace windfall {

// Empty: not a valid ATOM VBIOS image, or not read right.
template <class Read, class Write> std::vector<uint8_t> vega10_rom(Read rd, Write wr) {
    constexpr uint32_t kRomIndex = 0x16828, kRomData = 0x16829; // SMUIO seg 0 + mmROM_INDEX / mmROM_DATA
    constexpr size_t kSigOffset = 0x30, kMinBytes = 0x50, kMaxBytes = 512u << 10;
    constexpr const char kAmdSig[10] = {' ', '7', '6', '1', '2', '9', '5', '5', '2', '0'};
    wr(kRomIndex, 0);
    std::vector<uint8_t> out;
    size_t bytes = 512; // until the header says how long the image is
    while (out.size() < bytes) {
        const uint32_t v = rd(kRomData); // counts on by 4 bytes per read
        for (unsigned i = 0; i < 32; i += 8) out.push_back(uint8_t(v >> i));
        if (out.size() == 4) {
            if (out[0] != 0x55 || out[1] != 0xaa || !out[2]) return {};
            bytes = size_t(out[2]) * 512;
            if (bytes < kMinBytes || bytes > kMaxBytes) return {};
        }
    }
    if (out.size() != bytes || std::memcmp(out.data() + kSigOffset, kAmdSig, sizeof kAmdSig)) return {};
    const size_t hdr = size_t(out[0x48]) | (size_t(out[0x49]) << 8);
    if (!hdr || hdr + 8 > out.size()) return {};
    if (std::memcmp(out.data() + hdr + 4, "ATOM", 4) && std::memcmp(out.data() + hdr + 4, "MOTA", 4)) return {};
    uint8_t sum = 0;
    for (const uint8_t b : out) sum = uint8_t(sum + b);
    if (sum) return {};
    return out;
}

} // namespace windfall

// SPDX-License-Identifier: MIT
#pragma once
// The picture `modeset` put up on a Vega 10 card (DCE 12.0), for whoever shows frames in it: where it is, flips at the
// vertical blank and the hardware cursor. Mirrors dce11_screen.hpp. Sequences follow Linux v6.18
// dc/dce/dce_mem_input.c (dce_mi_program_surface_flip_and_addr) and dc/dce/dce_ipp.c; register offsets and masks from
// vega10_ip_offset.h (DCE_BASE.instance[0].segment[2] = 0x34c0), dce_12_0_offset.h and dce_12_0_sh_mask.h, in dwords,
// for pipe 0. Card: rd(reg) and wr(reg, value).
#include "gfx10.hpp"

#include <algorithm>
#include <cstdio>
#include <vector>

namespace windfall::dce12 {

constexpr uint32_t kCrtcOffset[6] = {0x0, 0x200, 0x400, 0x600, 0x800, 0xa00}; // add for DCPn / CRTCn (pipe 0..5)
enum : uint32_t {
    mmDCHUB_FB_LOCATION = 0x35e6,                  // 0x34c0 + 0x0126
    mmGRPH_ENABLE = 0x3a1a,                        // mmDCP0_GRPH_ENABLE
    mmGRPH_PRIMARY_SURFACE_ADDRESS = 0x3a1e,       // mmDCP0_GRPH_PRIMARY_SURFACE_ADDRESS
    mmGRPH_PITCH = 0x3a20,                         // mmDCP0_GRPH_PITCH
    mmGRPH_PRIMARY_SURFACE_ADDRESS_HIGH = 0x3a21,  // mmDCP0_GRPH_PRIMARY_SURFACE_ADDRESS_HIGH
    mmGRPH_X_END = 0x3a27,                         // mmDCP0_GRPH_X_END
    mmGRPH_Y_END = 0x3a28,                         // mmDCP0_GRPH_Y_END
    mmGRPH_UPDATE = 0x3a2a,                        // mmDCP0_GRPH_UPDATE
    mmGRPH_FLIP_CONTROL = 0x3a2b,                  // mmDCP0_GRPH_FLIP_CONTROL
    mmCUR_CONTROL = 0x3a69,                        // mmDCP0_CUR_CONTROL (rows of 128 pixels)
    mmCUR_SURFACE_ADDRESS = 0x3a6a,                // mmDCP0_CUR_SURFACE_ADDRESS
    mmCUR_SIZE = 0x3a6b,                           // mmDCP0_CUR_SIZE
    mmCUR_SURFACE_ADDRESS_HIGH = 0x3a6c,           // mmDCP0_CUR_SURFACE_ADDRESS_HIGH
    mmCUR_POSITION = 0x3a6d,                       // mmDCP0_CUR_POSITION
    mmCUR_HOT_SPOT = 0x3a6e,                       // mmDCP0_CUR_HOT_SPOT
    mmCUR_UPDATE = 0x3a71,                         // mmDCP0_CUR_UPDATE
    mmCRTC_CONTROL = 0x3baf,                       // mmCRTC0_CRTC_CONTROL
};
constexpr uint32_t kSurfacePending = 0x4;          // DCP0_GRPH_UPDATE__GRPH_SURFACE_UPDATE_PENDING_MASK
constexpr uint32_t kUpdateLock = 0x10000;          // DCP0_GRPH_UPDATE__GRPH_UPDATE_LOCK_MASK
constexpr uint32_t kCursorUpdateLock = 0x10000;    // DCP0_CUR_UPDATE__CURSOR_UPDATE_LOCK_MASK
constexpr uint32_t kCursorEnable = 0x1;            // DCP0_CUR_CONTROL__CURSOR_EN_MASK
constexpr uint32_t kCursorMode32Premul = 2u << 8;  // DCP0_CUR_CONTROL__CURSOR_MODE__SHIFT (8)
constexpr uint64_t kModesetSurface = 16u << 20;    // into VRAM

template <class Card> uint64_t fb_base(const Card &c) { return uint64_t(c.rd(mmDCHUB_FB_LOCATION) & 0xffffu) << 24; }

// Register offsets of the CRTCs that show CRTC 0's surface (clones); CRTC 0 first.
inline std::vector<uint32_t> g_crtcs = {0};
template <class Card> void find_clones(const Card &c) {
    g_crtcs = {0};
    const uint32_t addr = c.rd(mmGRPH_PRIMARY_SURFACE_ADDRESS), hi = c.rd(mmGRPH_PRIMARY_SURFACE_ADDRESS_HIGH);
    for (uint8_t n = 1; n < 6; ++n) {
        const uint32_t o = kCrtcOffset[n];
        if (!(c.rd(mmCRTC_CONTROL + o) & 1) || !(c.rd(mmGRPH_ENABLE + o) & 1)) continue;
        if (c.rd(mmGRPH_PRIMARY_SURFACE_ADDRESS + o) != addr || c.rd(mmGRPH_PRIMARY_SURFACE_ADDRESS_HIGH + o) != hi)
            continue;
        if (c.rd(mmGRPH_X_END + o) != c.rd(mmGRPH_X_END) || c.rd(mmGRPH_Y_END + o) != c.rd(mmGRPH_Y_END) ||
            c.rd(mmGRPH_PITCH + o) != c.rd(mmGRPH_PITCH)) {
            printf("  CRTC%u shows the surface at another size: not mirrored to it\n", n);
            continue;
        }
        g_crtcs.push_back(o);
        printf("  CRTC%u shows the same surface: mirrored to it too\n", n);
    }
}

// At the next vertical blank (GRPH_SURFACE_UPDATE_H_RETRACE_EN = 0). Lock around HIGH/LOW so both halves land together.
template <class Card> void flip(const Card &c, uint64_t mc, const std::vector<uint32_t> &crtcs = g_crtcs) {
    for (const uint32_t o : crtcs) {
        const uint32_t upd = c.rd(mmGRPH_UPDATE + o);
        c.wr(mmGRPH_UPDATE + o, upd | kUpdateLock);
        c.wr(mmGRPH_PRIMARY_SURFACE_ADDRESS_HIGH + o, uint32_t(mc >> 32));
        c.wr(mmGRPH_PRIMARY_SURFACE_ADDRESS + o, uint32_t(mc));
        c.wr(mmGRPH_UPDATE + o, upd & ~kUpdateLock);
    }
    (void)c.rd(mmGRPH_PRIMARY_SURFACE_ADDRESS);
}
template <class Card> bool flip_pending(const Card &c, uint32_t o = 0) { return c.rd(mmGRPH_UPDATE + o) & kSurfacePending; }

// w x h premultiplied BGRA pixels at mc, 128 to a row, their corner at x, y (may be negative); mc 0 hides the cursor.
template <class Card> void cursor(const Card &c, uint64_t mc, uint32_t w, uint32_t h, int32_t x, int32_t y,
                                  const std::vector<uint32_t> &crtcs = g_crtcs) {
    const auto wr = [&](uint32_t reg, uint32_t v) {
        for (const uint32_t o : crtcs) c.wr(reg + o, v);
    };
    wr(mmCUR_UPDATE, kCursorUpdateLock); // the changes below land together
    if (mc) {
        // The position is unsigned: a cursor past the left or top edge moves its hot spot instead
        const uint32_t hx = uint32_t(std::clamp(-x, 0, int32_t(w) - 1)), hy = uint32_t(std::clamp(-y, 0, int32_t(h) - 1));
        wr(mmCUR_SURFACE_ADDRESS_HIGH, uint32_t(mc >> 32));
        wr(mmCUR_SURFACE_ADDRESS, uint32_t(mc));
        wr(mmCUR_SIZE, (w - 1) << 16 | (h - 1));
        wr(mmCUR_HOT_SPOT, hx << 16 | hy);
        wr(mmCUR_POSITION, uint32_t(std::max(x, 0)) << 16 | uint32_t(std::max(y, 0)));
        wr(mmCUR_CONTROL, kCursorEnable | kCursorMode32Premul);
    } else {
        wr(mmCUR_CONTROL, 0);
    }
    wr(mmCUR_UPDATE, 0);
}

// What CRTC 0 shows. False without a picture that a program can copy into.
template <class Card> bool screen(const Card &c, uint64_t vramSize, amdgpu::Gfx10Screen &out) {
    out = {};
    out.width = out.modeWidth = c.rd(mmGRPH_X_END), out.height = out.modeHeight = c.rd(mmGRPH_Y_END);
    out.pitch = c.rd(mmGRPH_PITCH);
    out.home = fb_base(c) + kModesetSurface;
    out.shown = uint64_t(c.rd(mmGRPH_PRIMARY_SURFACE_ADDRESS_HIGH)) << 32 | c.rd(mmGRPH_PRIMARY_SURFACE_ADDRESS);
    if (!(c.rd(mmCRTC_CONTROL) & 1) || !(c.rd(mmGRPH_ENABLE) & 1) || !out.width || !out.height || out.pitch < out.width)
        return printf("The card shows no picture: run 'modeset' first\n"), false;
    if (kModesetSurface + uint64_t(out.pitch) * out.height * 4 > vramSize)
        return printf("The CPU doesn't reach all of the card's %ux%u picture\n", out.width, out.height), false;
    return true;
}

// The same for desktop's code, which knows the card as a Bus.
struct Registers {
    const amdgpu::Bus &bus;
    uint32_t rd(uint32_t reg) const { return bus.rd(bus.cookie, reg); }
    void wr(uint32_t reg, uint32_t v) const { bus.wr(bus.cookie, reg, v); }
};
inline const amdgpu::ScreenCalls kScreenCalls = {
    [](const amdgpu::Bus &, amdgpu::Gfx10Screen &, uint32_t, uint32_t) { return false; },
    [](const amdgpu::Bus &bus, const amdgpu::Gfx10Screen &, uint64_t mc) { flip(Registers{bus}, mc); },
    [](const amdgpu::Bus &bus, const amdgpu::Gfx10Screen &) { return flip_pending(Registers{bus}); },
    [](const amdgpu::Bus &bus, const amdgpu::Gfx10Screen &, uint64_t mc, int32_t x, int32_t y) {
        cursor(Registers{bus}, mc, amdgpu::kGfx10CursorSide, amdgpu::kGfx10CursorSide, x, y);
    },
    nullptr,
};

} // namespace windfall::dce12

// SPDX-License-Identifier: MIT
// dce12_screen.hpp against a simulated Vega 10 (DCE 12.0) display engine, checking atomic GRPH_UPDATE_LOCK flips,
// vertical-blank pending state, clone mirroring, screen validation, and locked cursor updates across pipes 0..5.
// ci/dce12_sim.sh builds and runs it.
#include "dce12_screen.hpp"

#include <map>

using namespace windfall::dce12;

namespace {

constexpr uint64_t kFb = 0xf400000000ull, kHome = kFb + kModesetSurface;

struct Engine {
    std::map<uint32_t, uint32_t> reg;
    uint64_t shown[6] = {}, next[6] = {};
    bool grphLocked[6] = {}, cursorLocked[6] = {}, tornFlip = false, tornCursor = false;

    static int crtc(uint32_t r, uint32_t base) {
        for (int i = 0; i < 6; ++i)
            if (r == base + kCrtcOffset[i]) return i;
        return -1;
    }
    uint32_t rd(uint32_t r) {
        const int i = crtc(r, mmGRPH_UPDATE);
        if (i >= 0) return (reg[r] & ~kSurfacePending) | (shown[i] != next[i] ? kSurfacePending : 0u);
        return reg[r];
    }
    void wr(uint32_t r, uint32_t v) {
        reg[r] = v;
        if (const int i = crtc(r, mmGRPH_UPDATE); i >= 0) grphLocked[i] = (v & kUpdateLock) != 0;
        if (const int i = crtc(r, mmGRPH_PRIMARY_SURFACE_ADDRESS_HIGH); i >= 0) tornFlip |= !grphLocked[i];
        if (const int i = crtc(r, mmGRPH_PRIMARY_SURFACE_ADDRESS); i >= 0) {
            tornFlip |= !grphLocked[i];
            next[i] = uint64_t(reg[mmGRPH_PRIMARY_SURFACE_ADDRESS_HIGH + kCrtcOffset[i]]) << 32 | v;
        }
        if (const int i = crtc(r, mmCUR_UPDATE); i >= 0) cursorLocked[i] = (v & kCursorUpdateLock) != 0;
        for (const uint32_t c : {mmCUR_CONTROL, mmCUR_SURFACE_ADDRESS, mmCUR_SURFACE_ADDRESS_HIGH, mmCUR_SIZE, mmCUR_POSITION, mmCUR_HOT_SPOT})
            if (const int i = crtc(r, c); i >= 0) tornCursor |= !cursorLocked[i];
    }
    void vblank() {
        for (int i = 0; i < 6; ++i) shown[i] = next[i];
    }
    void picture(int i, uint32_t w, uint32_t h, uint64_t mc) {
        const uint32_t o = kCrtcOffset[i];
        reg[mmCRTC_CONTROL + o] = reg[mmGRPH_ENABLE + o] = 1;
        reg[mmGRPH_X_END + o] = w, reg[mmGRPH_Y_END + o] = h, reg[mmGRPH_PITCH + o] = (w + 63) & ~63u;
        reg[mmGRPH_PRIMARY_SURFACE_ADDRESS_HIGH + o] = uint32_t(mc >> 32);
        reg[mmGRPH_PRIMARY_SURFACE_ADDRESS + o] = uint32_t(mc);
        shown[i] = next[i] = mc;
    }
};
uint32_t bus_rd(void *c, uint32_t r) { return static_cast<Engine *>(c)->rd(r); }
void bus_wr(void *c, uint32_t r, uint32_t v) { static_cast<Engine *>(c)->wr(r, v); }

unsigned g_failed = 0;
void check(bool ok, const char *what) {
    printf("%s: %s\n", ok ? "ok" : "FAILED", what);
    g_failed += !ok;
}

} // namespace

int main() {
    using windfall::amdgpu::Gfx10Screen;
    constexpr uint64_t kBar = 256u << 20;
    Engine e;
    e.reg[mmDCHUB_FB_LOCATION] = 0xf4fff400; // FB_BASE = 0xf400 (<< 24 = 0xf4_0000_0000)
    const windfall::amdgpu::Bus bus{&e, bus_rd, bus_wr, nullptr, kBar, 0x687f, 0xc3};
    const Registers regs{bus};
    const windfall::amdgpu::ScreenCalls &calls = kScreenCalls;
    Gfx10Screen s;

    check(!screen(regs, kBar, s), "no picture before modeset");
    e.picture(0, 1920, 1080, kHome);
    check(screen(regs, kBar, s) && s.width == 1920 && s.height == 1080 && s.pitch == 1920 && s.modeWidth == 1920 && s.modeHeight == 1080 &&
              s.home == kHome && s.shown == kHome, "the picture that modeset put up");
    check(!screen(regs, 18u << 20, s), "not one that the CPU can't reach");

    // Pipe 1 clones pipe 0, pipe 3 has another size, pipe 4 has another surface, pipe 5 clones pipe 0 (tests stride 0x200..0xa00)
    const uint64_t other = kFb + (300ull << 20);
    e.picture(0, 1920, 1080, kHome), e.picture(1, 1920, 1080, kHome), e.picture(3, 1280, 720, kHome);
    e.picture(4, 1920, 1080, other + 4096), e.picture(5, 1920, 1080, kHome);
    // Preserve an unrelated bit in GRPH_UPDATE across flip's RMW lock/unlock
    e.reg[mmGRPH_UPDATE] = 1u << 28;
    find_clones(regs);
    check(g_crtcs == std::vector<uint32_t>{0, 0x200, 0xa00}, "the CRTCs that show the same surface");
    check(!calls.flip_pending(bus, s), "no flip is under way at first");
    calls.flip(bus, s, other);
    check(calls.flip_pending(bus, s) && e.shown[0] == kHome && !e.tornFlip && !e.grphLocked[0] && !e.grphLocked[1] && !e.grphLocked[5],
          "a locked flip waits for the vertical blank");
    check((e.reg[mmGRPH_UPDATE] & (1u << 28)) != 0, "flip preserves unrelated GRPH_UPDATE bits");
    e.vblank();
    check(!calls.flip_pending(bus, s) && e.shown[0] == other && e.shown[1] == other && e.shown[5] == other &&
              e.shown[3] == kHome && e.shown[4] == other + 4096,
          "and is taken by CRTC 0 and its clones alone");
    check(screen(regs, kBar, s) && s.home == kHome && s.shown == other, "home is still modeset's surface");

    calls.cursor(bus, s, other, -5, 600);
    check(e.reg[mmCUR_CONTROL] == 0x201 && e.reg[mmCUR_CONTROL + 0x200] == 0x201 && e.reg[mmCUR_CONTROL + 0xa00] == 0x201 &&
              e.reg[mmCUR_SURFACE_ADDRESS] == uint32_t(other) && e.reg[mmCUR_SURFACE_ADDRESS_HIGH] == uint32_t(other >> 32) &&
              e.reg[mmCUR_SIZE] == (127u << 16 | 127) && e.reg[mmCUR_POSITION] == 600 && e.reg[mmCUR_HOT_SPOT] == 5u << 16,
          "the cursor, partly past the left edge");
    calls.cursor(bus, s, other, 30, -4000);
    check(e.reg[mmCUR_POSITION] == 30u << 16 && e.reg[mmCUR_HOT_SPOT] == 127, "and far past the top");
    calls.cursor(bus, s, 0, 0, 0);
    check(!(e.reg[mmCUR_CONTROL] & 1) && !(e.reg[mmCUR_CONTROL + 0x200] & 1) && !(e.reg[mmCUR_CONTROL + 0xa00] & 1) &&
              !e.cursorLocked[0] && !e.tornCursor,
          "and gone, each change under its lock");

    // Single-CRTC flip and cursor on pipe 1
    e.picture(0, 1920, 1080, kHome), e.picture(1, 1280, 720, other);
    flip(regs, other + 8192, {kCrtcOffset[1]});
    check(flip_pending(regs, kCrtcOffset[1]) && !flip_pending(regs) && !e.tornFlip, "a locked flip on one CRTC alone");
    e.vblank();
    check(e.shown[0] == kHome && e.shown[1] == other + 8192 && !flip_pending(regs, kCrtcOffset[1]), "leaves the other's picture");
    cursor(regs, other, 128, 128, 7, 8, {kCrtcOffset[1]});
    check(!(e.reg[mmCUR_CONTROL] & 1) && e.reg[mmCUR_CONTROL + 0x200] == 0x201 &&
              e.reg[mmCUR_POSITION + 0x200] == (7u << 16 | 8) && !e.tornCursor,
          "and the cursor too");

    if (g_failed) printf("%u checks FAILED\n", g_failed);
    return g_failed ? 1 : 0;
}

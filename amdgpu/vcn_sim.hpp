// SPDX-License-Identifier: MIT
#pragma once
// The video block (VCN 4.0) of a simulated card, for gfx11_sim.cpp. It wants navi_video.inc's steps in order, and reads
// vcn_encode.hpp's packages as the firmware would. Its pictures are real streams for a decoder only in H.264 Baseline: a
// key frame holds the input's samples, and every other frame repeats the last. For the rest only the headers are right.
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <vector>

#include "asic_reg/vcn/vcn_4_0_0_offset.h"
#include "asic_reg/vcn/vcn_4_0_0_sh_mask.h"
#include "vcn_encode.hpp"

struct VcnSim {
    static constexpr uint32_t kBase = 0x7e00, kFirmware = 0x18000; // the second base address; bytes in the file
    std::map<uint32_t, uint32_t> &reg;
    std::function<uint32_t *(uint64_t)> at; // a dword of VRAM
    std::function<void(const char *, uint64_t)> bad;
    bool firmware = false; // the PSP has it
    bool powered = false, running = false, hang = false;
    unsigned frames = 0, sessions = 0;
    uint32_t rptr = 0;

    static constexpr uint32_t r(uint32_t offset) { return kBase + offset; }
    uint32_t get(uint32_t offset) { return reg[r(offset)]; }
    uint64_t pair(uint32_t low, uint32_t high) { return uint64_t(get(high)) << 32 | get(low); }

    void power(bool on, uint32_t arg) {
        if (arg != 1u << 16) bad("power for the wrong video block", arg); // the first one is fused off
        if (on == powered) bad("the video block's power is switched twice", on);
        if (!on && get(regUVD_POWER_STATUS) & UVD_POWER_STATUS__UVD_PG_MODE_MASK) bad("the video block loses its power while it runs", 0);
        powered = on, running = false;
        if (on) reg[r(regUVD_STATUS)] = 0, reg[r(regUVD_POWER_STATUS)] = 0, reg[r(regUVD_VCPU_CNTL)] = 0x1ff00000;
    }
    void check(uint32_t x) { // on the real card nothing answers without power
        if (!powered && x >= kBase && x < kBase + 0x1000) bad("a video register without power", x);
    }

    // The real card keeps these for the PSP: a write from outside changes nothing.
    static bool guarded(uint32_t offset) {
        for (const uint32_t x : {regUVD_VCPU_CNTL, regUVD_LMI_VCPU_CACHE_64BIT_BAR_LOW, regUVD_LMI_VCPU_CACHE_64BIT_BAR_HIGH, regUVD_VCPU_CACHE_SIZE0})
            if (offset == uint32_t(x)) return true;
        return false;
    }
    void write(uint32_t x, uint32_t before, uint32_t v) {
        check(x);
        if (x >= kBase && x < kBase + 0x1000 && guarded(x - kBase)) reg[x] = before;
        if (x == r(regUVD_RB_WPTR) && running) ring(v);
    }

    // The PSP's part: a list of registers, by their addresses within the block, and values
    void load(const uint32_t *list, uint32_t bytes) {
        if (!firmware || !powered) return bad("the video registers come too early", 0);
        const uint32_t mode = UVD_POWER_STATUS__UVD_PG_MODE_MASK | UVD_POWER_STATUS__UVD_PG_EN_MASK;
        if ((get(regUVD_POWER_STATUS) & (mode | 3)) != (mode | 1)) return bad("the video block's power mode is wrong", get(regUVD_POWER_STATUS));
        if (bytes % 8 || bytes > 512) return bad("a bad list of video registers", bytes);
        for (uint32_t i = 0; i < bytes / 4; i += 2) {
            const uint32_t a = list[i], offset = a >= 0xc000 ? a - 0xc000 : a + 0xc0;
            if (a >= 0xc0c0 || (a < 0xc000 && a >= 0x980)) return bad("a register outside the video block", a);
            const bool held = get(regUVD_VCPU_CNTL) & UVD_VCPU_CNTL__BLK_RST_MASK;
            reg[r(offset)] = list[i + 1];
            if (offset == regUVD_VCPU_CNTL && held && list[i + 1] == (0x0ff00000 | UVD_VCPU_CNTL__CLK_EN_MASK)) boot();
        }
        if (get(regUVD_LMI_CTRL2) & UVD_LMI_CTRL2__STALL_ARB_UMC_MASK || !(get(regUVD_MASTINT_EN) & UVD_MASTINT_EN__VCPU_EN_MASK))
            bad("the video core's way to memory is shut", 0);
    }
    void boot() {
        if (pair(regUVD_LMI_VCPU_CACHE_64BIT_BAR_LOW, regUVD_LMI_VCPU_CACHE_64BIT_BAR_HIGH) || get(regUVD_VCPU_CACHE_SIZE0) ||
            pair(regUVD_LMI_VCPU_CACHE1_64BIT_BAR_LOW, regUVD_LMI_VCPU_CACHE1_64BIT_BAR_HIGH))
            return bad("the PSP fills in where the video firmware is", 0);
        const uint64_t shared = pair(regUVD_LMI_VCPU_NC0_64BIT_BAR_LOW, regUVD_LMI_VCPU_NC0_64BIT_BAR_HIGH);
        if (*at(shared) != 0x804 || *at(shared + 16) != 1) return bad("the video firmware's settings are wrong", *at(shared));
        const uint64_t context = pair(regUVD_LMI_VCPU_CACHE2_64BIT_BAR_LOW, regUVD_LMI_VCPU_CACHE2_64BIT_BAR_HIGH);
        if (get(regUVD_VCPU_CACHE_SIZE1) != 128u << 10 || get(regUVD_VCPU_CACHE_SIZE2) != 512u << 10 || *at(context))
            return bad("the video firmware's memory is wrong", context);
        running = true, rptr = 0;
    }

    void ring(uint32_t wptr) {
        if (!(get(regVCN_RB_ENABLE) & VCN_RB_ENABLE__RB1_EN_MASK)) return;
        const uint64_t base = pair(regUVD_RB_BASE_LO, regUVD_RB_BASE_HI);
        const uint32_t dwords = get(regUVD_RB_SIZE);
        if (dwords != 512 || wptr >= dwords || wptr % 64) return bad("the video ring's pointer is wrong", wptr);
        const auto next = [&] { const uint32_t v = *at(base + rptr * 4); rptr = (rptr + 1) % dwords; return v; };
        while (rptr != wptr && !hang) {
            switch (const uint32_t op = next()) {
            case 0: case 1: case 4: break;
            case 2: {
                if (next()) bad("a video command buffer outside VMID 0", 0);
                const uint32_t lo = next(), hi = next(), n = next();
                std::vector<uint32_t> ib(n);
                for (uint32_t i = 0; i < n; ++i) ib[i] = *at((uint64_t(hi) << 32 | lo) + i * 4);
                run(ib);
                break;
            }
            case 3: {
                const uint32_t lo = next(), hi = next();
                *at(uint64_t(hi) << 32 | lo) = next();
                break;
            }
            default: return bad("unknown video command", op);
            }
        }
        reg[r(regUVD_RB_RPTR)] = rptr;
    }

    using Package = std::vector<uint32_t>;
    struct Session { Package init, control, spec, header, params, target, feedback, blocks; };
    std::map<uint64_t, Session> open{};

    void run(const std::vector<uint32_t> &ib) {
        if (ib.size() < 4 || ib[0] != 16 || ib[1] != 0x30000001 || ib[2] != 2 || ib[3] != ib.size() * 4) return bad("a bad video buffer", ib.size());
        uint64_t id = 0;
        Session *s = nullptr;
        for (size_t i = 4; i < ib.size();) {
            const uint32_t n = ib[i] / 4, what = ib[i + 1];
            if (ib[i] % 4 || n < 2 || i + n > ib.size()) return bad("a video package runs past the end", what);
            const Package p(ib.begin() + long(i) + 2, ib.begin() + long(i + n));
            const auto sized = [&](size_t want) { if (p.size() != want) bad("a video package has the wrong size", what); };
            if (what == 1) {
                sized(4), id = uint64_t(p[1]) << 32 | p[2];
                if (p[0] != (1u << 16 | 15)) bad("the video interface is wrong", p[0]);
                at(id), at(id + windfall::vcn::kSessionBytes - 4);
            }
            if (what == 2 && (sized(3), p[0] != (ib.size() - i) * 4)) bad("a video task has the wrong size", p[0]);
            if (what == 0x01000001) s = &open[id], ++sessions;
            else if (!s && open.count(id)) s = &open[id];
            if (!s && what > 2) return bad("a video package without a session", what);
            switch (what) {
            case 3: sized(11), s->init = p; break;
            case 0xb: sized(48), s->header = p; break;
            case 0xf: sized(11), s->params = p; break;
            case 0x10: sized(3); break;
            case 0x11: references(p, *s); break;
            case 0x12: sized(5), s->target = p; break;
            case 0x15: sized(5), s->feedback = p; break;
            case 0x100001: case 0x200001: s->blocks = p; break;
            case 0x200002: sized(9), s->spec = p; break;
            case 0x01000002: open.erase(id), --sessions; return;
            case 0x01000003: encode(*s); break;
            }
            i += n;
        }
    }
    void references(const Package &p, const Session &s) {
        const uint64_t base = uint64_t(p[0]) << 32 | p[1];
        if (p.size() != 6 + 4 * 34 + 2 + 4 * 34 + 5 || p[2] != 2 || p[3] < s.init[1]) return bad("the video references are wrong", p.size());
        for (unsigned i = 0; i < 2; ++i) at(base + p[6 + 4 * i]), at(base + p[7 + 4 * i] + uint64_t(p[4]) * s.init[2] / 2 - 4);
        if (p[7] < uint64_t(p[3]) * s.init[2] || p[10] < p[7] + uint64_t(p[4]) * s.init[2] / 2) bad("the video references overlap", p[7]);
    }

    void encode(Session &s) {
        using windfall::vcn::Bits;
        ++frames;
        const bool h264 = s.init[0] == 1, key = s.params[0] == 2;
        const uint32_t width = s.init[1], height = s.init[2];
        // The header from its template
        Bits b;
        size_t word = 0;
        bool ended = false;
        for (size_t k = 0; k < 16 && !ended; ++k) {
            const uint32_t step = s.header[16 + 2 * k], bits = s.header[17 + 2 * k];
            switch (step) {
            case 0: ended = true; break;
            case 1:
                for (uint32_t i = 0; i < bits; ++i) b.u(s.header[word + i / 32] >> (31 - i % 32) & 1, 1);
                word += (bits + 31) / 32;
                break;
            case 0x20000: b.ue(0); break;                            // first_mb_in_slice
            case 0x20001: b.se(0); break;                            // slice_qp_delta
            case 0x10000: break;                                     // where a dependent slice's header would end
            case 0x10001: b.u(1, 1); break;                          // first_slice_segment_in_pic_flag
            case 0x10002: break;                                     // no address in the first one
            case 0x10003: b.se(0); break;
            case 0x10004: b.u(3, 2); break;                          // SAO for luma and chroma
            case 0x10005: b.u(1, 1); break;
            default: bad("an unknown step in a slice header", step);
            }
        }
        if (h264 && !s.spec[1]) {
            const uint64_t luma = uint64_t(s.params[2]) << 32 | s.params[3], chroma = uint64_t(s.params[4]) << 32 | s.params[5];
            const auto sample = [&](uint64_t from) { return uint8_t(*at(from & ~3ull) >> 8 * (from & 3)); };
            if (!key) b.ue(width / 16 * (height / 16)); // mb_skip_run
            for (uint32_t my = 0; key && my < height; my += 16)
                for (uint32_t mx = 0; mx < width; mx += 16) {
                    b.ue(25); // I_PCM
                    if (b.count() % 8) b.u(0, 8 - b.count() % 8);
                    for (uint32_t i = 0; i < 256; ++i) b.u(sample(luma + (my + i / 16) * s.params[6] + mx + i % 16), 8);
                    for (uint32_t c = 0; c < 2; ++c)
                        for (uint32_t i = 0; i < 64; ++i) b.u(sample(chroma + (my / 2 + i / 8) * s.params[7] * 2 + mx + i % 8 * 2 + c), 8);
                }
        }
        const bool cabac = h264 && s.spec[1];
        while (cabac && b.count() % 8) b.u(1, 1); // cabac_alignment_one_bit
        if (!cabac) b.trailing();
        if (cabac || !h264) b.u(0x5a5a, 16); // instead of the picture
        std::vector<uint8_t> out;
        windfall::vcn::put_nal(out, b, h264 ? 1 : 2);
        const uint64_t to = (uint64_t(s.target[1]) << 32 | s.target[2]) + s.target[4], back = uint64_t(s.feedback[1]) << 32 | s.feedback[2];
        if (out.size() > s.target[3] - s.target[4] || s.params[1] != s.target[3] - s.target[4]) return bad("the picture does not fit", out.size());
        const uint32_t bytes = uint32_t(out.size());
        out.resize((bytes + 3) & ~size_t(3));
        for (uint32_t i = 0; i < bytes; i += 4) *at(to + i) = uint32_t(out[i] | out[i + 1] << 8 | out[i + 2] << 16) | uint32_t(out[i + 3]) << 24;
        *at(back + 4) = 1, *at(back + 24) = s.target[4] + bytes, *at(back + 32) = s.target[4];
    }
};

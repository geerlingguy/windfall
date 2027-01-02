// SPDX-License-Identifier: MIT
#pragma once
// The video block of a simulated card, for gfx10_sim.cpp (Navi 14's VCN 2.0), gfx11_sim.cpp (VCN 4.0) and gfx12_sim.cpp (VCN 5.0), which define
// VCN2 and VCN5. It wants navi_video.inc's or vcn2_video.inc's steps in order, and reads
// vcn_encode.hpp's and vcn_decode.hpp's packages as the firmware would. Its pictures are real streams for a decoder only in H.264 Baseline: a
// key frame holds the input's samples, and every other frame repeats the last. For the rest only the headers are right.
// It decodes just that kind of stream.
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <vector>

#if VCN2
#include "asic_reg/vcn/vcn_2_0_0_offset.h"
#include "asic_reg/vcn/vcn_2_0_0_sh_mask.h"
#define regUVD_VCPU_CNTL mmUVD_VCPU_CNTL
#define regUVD_LMI_VCPU_CACHE_64BIT_BAR_LOW mmUVD_LMI_VCPU_CACHE_64BIT_BAR_LOW
#define regUVD_LMI_VCPU_CACHE_64BIT_BAR_HIGH mmUVD_LMI_VCPU_CACHE_64BIT_BAR_HIGH
#define regUVD_VCPU_CACHE_SIZE0 mmUVD_VCPU_CACHE_SIZE0
#define regUVD_LMI_VCPU_CACHE1_64BIT_BAR_LOW mmUVD_LMI_VCPU_CACHE1_64BIT_BAR_LOW
#define regUVD_LMI_VCPU_CACHE1_64BIT_BAR_HIGH mmUVD_LMI_VCPU_CACHE1_64BIT_BAR_HIGH
#define regUVD_LMI_VCPU_NC0_64BIT_BAR_LOW mmUVD_LMI_VCPU_NC0_64BIT_BAR_LOW
#define regUVD_LMI_VCPU_NC0_64BIT_BAR_HIGH mmUVD_LMI_VCPU_NC0_64BIT_BAR_HIGH
#define regUVD_LMI_VCPU_CACHE2_64BIT_BAR_LOW mmUVD_LMI_VCPU_CACHE2_64BIT_BAR_LOW
#define regUVD_LMI_VCPU_CACHE2_64BIT_BAR_HIGH mmUVD_LMI_VCPU_CACHE2_64BIT_BAR_HIGH
#define regUVD_VCPU_CACHE_SIZE1 mmUVD_VCPU_CACHE_SIZE1
#define regUVD_VCPU_CACHE_SIZE2 mmUVD_VCPU_CACHE_SIZE2
#define regUVD_POWER_STATUS mmUVD_POWER_STATUS
#define regUVD_STATUS mmUVD_STATUS
#define regUVD_RB_WPTR mmUVD_RB_WPTR
#define regUVD_RB_RPTR mmUVD_RB_RPTR
#define regUVD_RB_BASE_LO mmUVD_RB_BASE_LO
#define regUVD_RB_BASE_HI mmUVD_RB_BASE_HI
#define regUVD_RB_SIZE mmUVD_RB_SIZE
#define regUVD_LMI_CTRL2 mmUVD_LMI_CTRL2
#define regUVD_MASTINT_EN mmUVD_MASTINT_EN
#elif VCN5
#include "asic_reg/vcn/vcn_5_0_0_offset.h"
#include "asic_reg/vcn/vcn_5_0_0_sh_mask.h"
#else
#include "asic_reg/vcn/vcn_4_0_0_offset.h"
#include "asic_reg/vcn/vcn_4_0_0_sh_mask.h"
#endif
#include "../video/stream.hpp"

struct VcnSim {
    static constexpr uint32_t kBase = 0x7e00, kFirmware = 0x18000; // the second base address; bytes in the file
    static constexpr uint32_t kInstance = !VCN5 && !VCN2 && !NAVI33, kFirst = VCN2 ? 0x80 : VCN5 ? 0x100 : 0xc0; // the block in use; its first register that isn't always on
    static constexpr uint32_t kGeneration = VCN2 ? 2 : 4 + VCN5, kRing = VCN2 ? 1024 : 512, kInterface = VCN2 ? 20 : VCN5 ? 10 : 15;
    static constexpr uint32_t kEncoder = VCN5 ? 10 : 24, kVersion = 0x09100037 | kEncoder << 12; // the firmware's
    std::map<uint32_t, uint32_t> &reg;
    std::function<uint32_t *(uint64_t)> at; // a dword of VRAM
    std::function<void(const char *, uint64_t)> bad;
    bool firmware = false; // the PSP has it
    bool powered = false, running = false, hang = false;
    unsigned frames = 0, sessions = 0, decoded = 0;
    uint32_t rptr = 0;

    static constexpr uint32_t r(uint32_t offset) { return kBase + offset; }
    uint32_t get(uint32_t offset) { return reg[r(offset)]; }
    uint64_t pair(uint32_t low, uint32_t high) { return uint64_t(get(high)) << 32 | get(low); }

    void power(bool on, uint32_t arg) {
        if (arg != (VCN2 ? on : kInstance << 16)) bad("power for the wrong video block", arg); // Navi 32's first one is fused off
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
#if VCN2
        if (x == r(mmUVD_PGFSM_CONFIG)) reg[r(mmUVD_PGFSM_STATUS)] = v;
        if (x == r(mmUVD_DPG_PAUSE)) { // the encoding rings start from nothing
            const bool on = v & UVD_DPG_PAUSE__NJ_PAUSE_DPG_REQ_MASK;
            if (on && !running) bad("the power saving pauses too early", v);
            if (on && !paused) rptr = ~0u;
            paused = on;
            reg[x] = (v & ~UVD_DPG_PAUSE__NJ_PAUSE_DPG_ACK_MASK) | (on ? UVD_DPG_PAUSE__NJ_PAUSE_DPG_ACK_MASK : 0);
            reg[r(regUVD_POWER_STATUS)] = (get(regUVD_POWER_STATUS) & ~3u) | (on ? 2 : 1);
        }
        if (x == r(mmUVD_RBC_RB_WPTR) && running && !(get(regUVD_POWER_STATUS) >> 31)) decode_ring(v);
        if (x == r(regUVD_RB_WPTR) && get(regUVD_POWER_STATUS) >> 31) { // stalled: the firmware is told of a reset
            if (!(*at(pair(regUVD_LMI_VCPU_NC0_64BIT_BAR_LOW, regUVD_LMI_VCPU_NC0_64BIT_BAR_HIGH) + 56) >> 16 & 1)) bad("the encoding ring resets behind the firmware's back", v);
            rptr = v;
            return;
        }
        if (x == r(regUVD_RB_WPTR) && (!paused || rptr == ~0u)) return bad("the encoding ring moves before the power saving pauses", v);
#endif
        if (x == r(regUVD_RB_WPTR) && running) ring(v);
    }

    // The PSP's part: a list of registers, by their addresses within the block, and values
    void load(const uint32_t *list, uint32_t bytes) {
        if (!firmware || !powered) return bad("the video registers come too early", 0);
        const uint32_t mode = UVD_POWER_STATUS__UVD_PG_MODE_MASK | UVD_POWER_STATUS__UVD_PG_EN_MASK;
        if ((get(regUVD_POWER_STATUS) & (mode | 3)) != (mode | 1)) return bad("the video block's power mode is wrong", get(regUVD_POWER_STATUS));
        if (bytes % 8 || bytes > 512) return bad("a bad list of video registers", bytes);
        for (uint32_t i = 0; i < bytes / 4; i += 2) {
            const uint32_t a = list[i], offset = a >= 0xc000 ? a - 0xc000 : a + kFirst;
            if (a >= 0xc000 + kFirst || (a < 0xc000 && a >= 0x980)) return bad("a register outside the video block", a);
#if VCN2
            reg[r(offset)] = list[i + 1];
#else
            const bool held = get(regUVD_VCPU_CNTL) & UVD_VCPU_CNTL__BLK_RST_MASK;
            reg[r(offset)] = list[i + 1];
            if (offset == regUVD_VCPU_CNTL && held && list[i + 1] == (0x0ff00000 | UVD_VCPU_CNTL__CLK_EN_MASK)) boot();
#endif
        }
#if VCN2
        if (get(mmUVD_PGFSM_STATUS) != 0xaaaaa || get(regUVD_VCPU_CNTL) != 0x0ff20200 || get(0x26c) != 0x10 || get(0x26b) != 3) return bad("the video registers are wrong", get(regUVD_VCPU_CNTL));
        boot();
#endif
        if (get(regUVD_LMI_CTRL2) & UVD_LMI_CTRL2__STALL_ARB_UMC_MASK || !(get(regUVD_MASTINT_EN) & UVD_MASTINT_EN__VCPU_EN_MASK))
            bad("the video core's way to memory is shut", 0);
    }
    void boot() {
        if (pair(regUVD_LMI_VCPU_CACHE_64BIT_BAR_LOW, regUVD_LMI_VCPU_CACHE_64BIT_BAR_HIGH) || get(regUVD_VCPU_CACHE_SIZE0) ||
            pair(regUVD_LMI_VCPU_CACHE1_64BIT_BAR_LOW, regUVD_LMI_VCPU_CACHE1_64BIT_BAR_HIGH))
            return bad("the PSP fills in where the video firmware is", 0);
        const uint64_t shared = pair(regUVD_LMI_VCPU_NC0_64BIT_BAR_LOW, regUVD_LMI_VCPU_NC0_64BIT_BAR_HIGH);
        if (*at(shared) != (VCN2 ? 0x100 : VCN5 ? 4 : 0x804) || *at(shared + 16) != !VCN2) return bad("the video firmware's settings are wrong", *at(shared));
        const uint64_t context = pair(regUVD_LMI_VCPU_CACHE2_64BIT_BAR_LOW, regUVD_LMI_VCPU_CACHE2_64BIT_BAR_HIGH);
        if (get(regUVD_VCPU_CACHE_SIZE1) != 128u << 10 || get(regUVD_VCPU_CACHE_SIZE2) != 512u << 10 || *at(context))
            return bad("the video firmware's memory is wrong", context);
        running = true, rptr = decodeRptr = 0, paused = false, decoders.clear();
    }

    void ring(uint32_t wptr) {
#if !VCN2
        if (!(get(regVCN_RB_ENABLE) & VCN_RB_ENABLE__RB1_EN_MASK)) return;
#endif
        const uint64_t base = pair(regUVD_RB_BASE_LO, regUVD_RB_BASE_HI);
        const uint32_t dwords = get(regUVD_RB_SIZE);
        if (dwords != kRing || wptr >= dwords || wptr % 64) return bad("the video ring's pointer is wrong", wptr);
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

#if VCN2
    void decode_ring(uint32_t wptr) { // pairs of a register's own address and a value
        const uint64_t base = pair(mmUVD_LMI_RBC_RB_64BIT_BAR_LOW, mmUVD_LMI_RBC_RB_64BIT_BAR_HIGH);
        if (get(mmUVD_SCRATCH2) != (wptr | 0x80000000)) bad("the firmware would lose the decoding ring's pointer", wptr);
        if (wptr >= kRing || wptr % 16 || (2u << (get(mmUVD_RBC_RB_CNTL) & 31)) != kRing * 8) return bad("the decoding ring's pointer is wrong", wptr);
        bool begun = false;
        for (std::map<uint32_t, uint32_t> x; decodeRptr != wptr && !hang; decodeRptr = (decodeRptr + 2) % kRing) {
            const uint32_t to = *at(base + decodeRptr * 4), v = *at(base + decodeRptr * 4 + 4);
            x[to] = v;
            if (to == 0x1e2) {
                if (!begun || x[0x1e1]) bad("a decoding buffer out of place", v);
                std::vector<uint32_t> ib(v);
                for (uint32_t i = 0; i < v; ++i) ib[i] = *at((uint64_t(x[0x5a6]) << 32 | x[0x5a7]) + i * 4);
                run_decoder(ib);
            }
            if (to != 0x503) continue;
            switch (v) {
            case 0x80000014: begun = true; break;
            case 0x80000016: begun = false; break;
            case 0x80000000: *at(uint64_t(x[0x505]) << 32 | x[0x504]) = x[0x1fd]; break;
            case 0x80000002: break;
            default: return bad("unknown decoding command", v);
            }
        }
        reg[r(mmUVD_RBC_RB_RPTR)] = decodeRptr;
    }
#endif
    uint32_t decodeRptr = 0; // VCN 2's other ring
    bool paused = false;     // and its power saving

    using Package = std::vector<uint32_t>;
    struct Session { Package init, control, spec, header, params, target, feedback, blocks; uint32_t before = 0; };
    std::map<uint64_t, Session> open{};

    void run(const std::vector<uint32_t> &ib) {
        if (!VCN2 && ib.size() == 39 && ib[2] == 3) return run_decoder(ib);
        if (!VCN2) if (ib.size() < 4 || ib[0] != 16 || ib[1] != 0x30000001 || ib[2] != 2 || ib[3] != ib.size() * 4) return bad("a bad video buffer", ib.size());
        uint64_t id = 0;
        Session *s = nullptr;
        for (size_t i = VCN2 ? 0 : 4; i < ib.size();) {
            if (i + 2 > ib.size()) return bad("a video package runs past the end", i);
            const uint32_t n = ib[i] / 4, what = ib[i + 1];
            if (ib[i] % 4 || n < 2 || i + n > ib.size()) return bad("a video package runs past the end", what);
            const Package p(ib.begin() + long(i) + 2, ib.begin() + long(i + n));
            const auto sized = [&](size_t want) { if (p.size() != want) bad("a video package has the wrong size", what); };
            if (what == 1) {
                sized(4), id = uint64_t(p[1]) << 32 | p[2];
                if (p[0] != (1u << 16 | kInterface) || p[3] != VCN2) bad("the video interface is wrong", p[0]);
                at(id), at(id + windfall::vcn::kSessionBytes - 4);
            }
            if (what == 2 && (sized(3), p[0] != (ib.size() - i) * 4)) bad("a video task has the wrong size", p[0]);
            if (what == 0x01000001) s = &open[id], ++sessions;
            else if (!s && open.count(id)) s = &open[id];
            if (!s && what > 2) return bad("a video package without a session", what);
            switch (what) {
            case 3: sized(VCN2 ? 8 : VCN5 ? 10 : 11), s->init = p; break;
            case VCN5 ? 8 : 0x1d: sized(VCN2 ? 15 : 16); break; // the rate control's limits
            case 0xb: sized(48), s->header = p; break;
            case 0xd: sized(VCN5 ? 5 : 4); break;
            case 0xf:
                sized(VCN5 ? 10 : 11), s->params = p;
                if (!VCN5) s->before = p[9];
                break;
            case 0x10: sized(3); break;
            case 0x11: references(p, *s); break;
            case 0x12: sized(5), s->target = p; break;
            case 0x15: sized(5), s->feedback = p; break;
            case 0x100001: case 0x200001: s->blocks = p; break;
            case 0x18: if (VCN2) bad("a package this firmware does not know", what); break;
            case 0x100002: sized(VCN2 ? 8 : VCN5 ? 10 : 9); break;
            case 0x100004: case 0x200003: lists(p, *s, what == 0x100004); break;
            case 0x200002: sized(VCN2 ? 7 : VCN5 ? 10 : 9), s->spec = p; break;
            case 0x01000002: open.erase(id), --sessions; return;
            case 0x01000003: encode(*s); break;
            }
            i += n;
        }
    }
    std::map<uint32_t, uint32_t> decoders{}; // the codec of each handle
    void run_decoder(const std::vector<uint32_t> &ib) {
        using namespace windfall;
#if VCN2
        std::map<uint32_t, uint64_t> given;
        uint64_t data = 0;
        bool starts = false;
        for (size_t i = 0; i + 1 < ib.size(); i += 2) {
            if (ib[i] == 0x504) data = (data & ~0xffffffffull) | ib[i + 1];
            else if (ib[i] == 0x505) data = (data & 0xffffffff) | uint64_t(ib[i + 1]) << 32;
            else if (ib[i] == 0x503) given[ib[i + 1]] = data;
            else if (ib[i] == 0x506) starts = ib[i + 1] == 1;
            else if (ib[i] != 0x53f) bad("a register the decoder's buffers do not write", ib[i]);
        }
        const auto buffer = [&](uint32_t what) {
            if (!given.count(what << 1)) bad("the decoder lacks a buffer", what);
            return given[what << 1];
        };
        const uint64_t session = buffer(5), message = buffer(0);
#else
        if (ib[0] != 16 || ib[1] != 0x30000001 || ib[3] != 39 * 4 || ib[4] != 35 * 4 || ib[5] != 1) return bad("a bad decoding buffer", ib[3]);
        const auto buffer = [&](uint32_t flag, uint32_t place) {
            if (!(ib[6] & flag)) bad("the decoder lacks a buffer", flag);
            return uint64_t(ib[6 + place]) << 32 | ib[7 + place];
        };
        const uint64_t session = buffer(0x100000, 7), message = buffer(1, 1);
        const bool starts = true;
#endif
        at(session), at(session + vcn::kSessionBytes - 4);
        std::vector<uint32_t> m(1024);
        for (uint32_t i = 0; i < m.size(); ++i) m[i] = *at(message + 4 * i);
        const auto part = [&](uint32_t id, uint32_t bytes) -> const uint32_t * { // by its index
            for (uint32_t i = 0; i < m[2] && i < 4; ++i)
                if (const uint32_t *x = &m[6 + 4 * i]; x[0] == id && x[2] == bytes && x[1] % 4 == 0 && x[1] + bytes <= m[1] && m[1] <= 4096) return &m[x[1] / 4];
            return bad("a decoding message lacks a part", id), nullptr;
        };
        if (m[0] != 40 || !m[4]) return bad("a bad decoding message", m[0]);
        if (!m[3]) {
            const uint32_t *p = part(1, 16);
            for (uint32_t i = 0; i < vcn::kSessionBytes; i += 4096)
                if (*at(session + i)) return bad("a decoding session with leftovers in it", i);
            if (p && !decoders.emplace(m[4], p[0]).second) bad("two decoders with one handle", m[4]);
            return;
        }
#if VCN2
        uint32_t pool[42] = {}; // the surfaces, as its firmware divides the one buffer
        const uint32_t *d = part(2, 188), *s = pool;
#else
        const uint32_t *d = part(2, 188), *s = part(0x10, 168);
#endif
        const bool hevc = decoders[m[4]] == 0x10;
        const uint32_t *codec = hevc ? part(0xd, sizeof(vcn::HevcMessage)) : part(6, sizeof(vcn::AvcMessage));
        if (!d || !s || !codec || d[0] != decoders[m[4]] || d[1] != !VCN2 || d[21] != (VCN2 ? 0 : VCN5 ? 1 : 2) || !starts) return bad("a bad decoding message", m[3]);
#if VCN2
        const uint64_t context = buffer(0x206), stream = buffer(0x100), target = buffer(2), lists = buffer(0x204), references = buffer(1);
        if (*at(buffer(3)) != 44) bad("the decoder's feedback has the wrong size", *at(buffer(3)));
        const bool wide = hevc && reinterpret_cast<const vcn::HevcMessage *>(codec)->p010;
        const uint32_t each = vcn::align(d[18] * vcn::align(d[3], 64) / 4 * (wide ? 9 : 6), 1024), now = hevc ? reinterpret_cast<const vcn::HevcMessage *>(codec)->slot : reinterpret_cast<const vcn::AvcMessage *>(codec)->slot;
        pool[1] = d[18], pool[2] = d[19], pool[3] = d[18] * d[19] * (1 + wide), pool[6] = pool[3] / 2;
        pool[7] = hevc ? 0 : reinterpret_cast<const vcn::AvcMessage *>(codec)->references;
        const auto place = [&](uint32_t slot, uint32_t lo, uint32_t hi) {
            const uint64_t a = references + uint64_t(slot) * each;
            if (uint64_t(slot + 1) * each > d[5]) bad("a reference outside the decoder's buffer", slot);
            pool[lo] = uint32_t(a), pool[hi] = uint32_t(a >> 32);
        };
        place(now, 8, 9);
        for (uint32_t i = 0; i < 16; ++i) {
            const uint32_t slot = hevc ? reinterpret_cast<const vcn::HevcMessage *>(codec)->slots[i] : reinterpret_cast<const vcn::AvcMessage *>(codec)->slots[i];
            place(slot == (hevc ? 0x7fu : 0xffu) ? now : slot & 0x7f, 10 + i, 26 + i);
        }
#else
        if ((d[17] | 0x100000) != ib[6]) return bad("a bad decoding message", d[17]);
        const uint64_t context = buffer(0x800, 11), stream = buffer(4, 9), target = buffer(8, 5), lists = buffer(0x200, 21);
#endif
        at(context), at(context + d[9] - 4), at(lists + 991 - 3), at(target + d[6] - 4), at(stream + d[4] - 4);
        const uint32_t width = d[2], height = d[3];
        if (d[25] < width || d[36] < d[25] * height || d[6] < d[36] + d[26] * 2 * (height / 2)) bad("the shown picture does not fit", d[6]);
        const uint32_t sample = d[25] == d[26] * 2 && hevc && reinterpret_cast<const vcn::HevcMessage *>(codec)->p010 ? 2 : 1;
        if (d[18] != s[1] || s[1] < width || s[2] < height || s[3] != s[1] * s[2] * sample || s[6] != s[3] / 2 || d[4] % 128 || (VCN5 && (s[1] | s[2]) % 64)) bad("the surfaces are wrong", s[3]);
        const uint64_t surface = uint64_t(s[9]) << 32 | s[8];
        at(surface), at(surface + s[3] + s[6] - 4);
        for (uint32_t i = 0; i < 16; ++i) at((uint64_t(s[26 + i]) << 32 | s[10 + i]) + s[3] + s[6] - 4);
        ++decoded;
        if (hevc) return;

        const auto &a = *reinterpret_cast<const vcn::AvcMessage *>(codec);
        std::vector<uint8_t> coded(d[4]);
        for (uint32_t i = 0; i < d[4]; i += 4) memcpy(&coded[i], at(stream + i), 4);
        const auto units = vcn::nal_units(coded.data(), coded.size());
        if (units.size() != 1 || (a.ppsFlags & 1u << 8)) return bad("not a stream for the simulated decoder", units.size());
        const uint8_t *nal = &coded[units[0].first];
        const bool key = (nal[0] & 31) == 5;
        video::BitReader b(nal + 1, units[0].second - 1, SIZE_MAX);
        b.ue(), b.ue(), b.ue();
        if (b.u(a.frameNumBits + 4u) != a.frameNum) bad("the frame number is wrong", a.frameNum);
        if (key) b.ue();
        if (int32_t(b.u(a.pocBits + 4u)) != a.poc[0]) bad("the picture's order is wrong", uint32_t(a.poc[0]));
        b.u(key ? 2 : 3), b.se();
        const auto sample_of = [&](uint64_t mc) -> uint8_t & { return reinterpret_cast<uint8_t *>(at(mc & ~3ull))[mc & 3]; };
        const auto put = [&](uint32_t x, uint32_t y, bool chroma, uint8_t v) {
            sample_of(surface + (chroma ? s[3] : 0) + uint64_t(y) * s[1] + x) = v;
            sample_of(target + (chroma ? d[36] : 0) + uint64_t(y) * d[25] + x) = v;
        };
        if (!key) { // all skipped: the picture before
            uint32_t last = 16;
            for (uint32_t i = 0; i < s[7]; ++i)
                if (a.slots[i] < 16 && a.frameNums[i] + 1 == a.frameNum) last = i;
            if (last == 16 || b.ue() != width / 16 * (height / 16)) return bad("the last picture is not a reference", a.frameNum);
            const uint64_t from = uint64_t(s[26 + last]) << 32 | s[10 + last];
            if (from == surface) bad("a picture goes over its reference", from);
            for (uint32_t y = 0; y < height * 3 / 2; ++y)
                for (uint32_t x = 0; x < width; ++x) {
                    const bool chroma = y >= height;
                    put(x, chroma ? y - height : y, chroma, sample_of(from + (chroma ? s[3] + uint64_t(y - height) * s[1] : uint64_t(y) * s[1]) + x));
                }
            return;
        }
        for (uint32_t my = 0; my < height; my += 16)
            for (uint32_t mx = 0; mx < width; mx += 16) {
                if (b.ue() != 25) return bad("not a block for the simulated decoder", my);
                b.skip((8 - b.at() % 8) % 8);
                for (uint32_t i = 0; i < 256; ++i) put(mx + i % 16, my + i / 16, false, uint8_t(b.u(8)));
                for (uint32_t c = 0; c < 2; ++c)
                    for (uint32_t i = 0; i < 64; ++i) put(mx + i % 8 * 2 + c, my / 2 + i / 8, true, uint8_t(b.u(8)));
            }
    }
    // VCN 5 has the reference picture in a list of its codec's
    void lists(const Package &p, Session &s, bool hevc) {
        if (!VCN5) {
            if (hevc || p.size() != (VCN2 ? 4 : 18)) bad("a video package has the wrong size", p.size());
            return;
        }
        if (p.size() != (hevc ? 17 : 75)) return bad("the reference lists have the wrong size", p.size());
        s.before = p[hevc ? 0 : 5];
        const bool none = s.before == ~0u;
        if (p[hevc ? 15 : 37] != !none || (!hevc && (p[72] != (none ? ~0u : 0) || p[74] != ~0u))) bad("the reference lists are wrong", s.before);
    }
    void references(const Package &p, const Session &s) {
#if VCN5
        if (p.size() != 3 + 2 * 15 * 34 + 6 || p[2] != 2) return bad("the video references are wrong", p.size());
        uint64_t end = 0;
        for (unsigned i = 0; i < 2; ++i) {
            const uint32_t *x = &p[3 + 15 * i];
            const uint64_t luma = uint64_t(x[0]) << 32 | x[1], chroma = uint64_t(x[3]) << 32 | x[4], notes = uint64_t(x[10]) << 32 | x[11];
            if (x[2] < s.init[1] || x[5] != x[2] / 2 || x[9] != 1 || (luma | chroma | notes) % 256 || x[12] != (s.init[0] ? ~0u : 0))
                bad("a video reference is wrong", i);
            if (luma < end || chroma < luma + uint64_t(x[2]) * s.init[2]) bad("the video references overlap", luma);
            end = chroma + uint64_t(x[2]) * s.init[2] / 2;
            at(luma), at(end - 4), at(notes), at(notes + 1020);
            if (notes < end) bad("the encoder's notes are in a picture", notes);
        }
        return;
#endif
        const uint64_t base = uint64_t(p[0]) << 32 | p[1];
#if VCN2
        if (p.size() != 6 + 2 * 34 + 2 + 2 * 34 + 6 || p[2] != 1 || p[3] < s.init[1]) return bad("the video references are wrong", p.size());
        for (unsigned i = 0; i < 2; ++i) at(base + p[6 + 2 * i]), at(base + p[7 + 2 * i] + uint64_t(p[4]) * s.init[2] / 2 - 4);
        if (p[7] < uint64_t(p[3]) * s.init[2] || p[8] < p[7] + uint64_t(p[4]) * s.init[2] / 2) bad("the video references overlap", p[7]);
        return;
#endif
        if (p.size() != 6 + 4 * 34 + 2 + 4 * 34 + 5 || p[2] != 2 || p[3] < s.init[1]) return bad("the video references are wrong", p.size());
        for (unsigned i = 0; i < 2; ++i) at(base + p[6 + 4 * i]), at(base + p[7 + 4 * i] + uint64_t(p[4]) * s.init[2] / 2 - 4);
        if (p[7] < uint64_t(p[3]) * s.init[2] || p[10] < p[7] + uint64_t(p[4]) * s.init[2] / 2) bad("the video references overlap", p[7]);
    }

    void encode(Session &s) {
        using windfall::vcn::Bits;
        ++frames;
        const bool h264 = s.init[0] == 1, key = s.params[0] == 2;
        const uint32_t width = s.init[1], height = s.init[2], recon = s.params[VCN5 ? 9 : 10];
        if (recon > 1 || s.before != (key ? ~0u : recon ^ 1)) bad("the wrong reference picture", s.before);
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
            case 0x10002: case 0x10006:                              // no address in the first one
                if ((step == 0x10006) != VCN5) bad("the slice's address in another block's way", step);
                break;
            case 0x10007: break;                                     // nor whether it is a dependent one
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

// SPDX-License-Identifier: MIT
// Runs accel.hpp, the part of the Mac driver extension that needs no DriverKit, against a made-up card: a ring that a
// small command processor reads. Usage: hosts/mac/test.sh
#include "accel.hpp"
#include "dext/large_window.hpp"
#include "navi_rom.hpp"
#include "polaris_rom.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <unistd.h>
#include <vector>

using namespace windfall::mac;

namespace {
constexpr uint64_t kMiB = 1u << 20, kFbMc = 0x8000000000ull;
constexpr uint32_t kRptr = 0x100, kWptr = 0x104, kFlush = 0x200, kInvalidate = 0x201, kRingDwords = 256;

struct Card {
    std::vector<uint32_t> regs = std::vector<uint32_t>(65536), vram = std::vector<uint32_t>(4 * kMiB / 4);
    uint32_t rptr = 0, locks = 0, dma = 0, ran = 0;
    uint64_t slept = 0;
    uint32_t dmaOff = 0, resets = 0, restores = 0, replugs = 0;
    Result resetResult = kSuccess;
    bool run = true, unplugged = false, flushed = false, badPacket = false, gfx12 = true;
    uint64_t lastIb = 0;
    uint32_t rptrReg = kRptr, wptrReg = kWptr, flushReg = kFlush;
    bool gfx8 = false;
    void polaris() { gfx8 = true, gfx12 = false, rptrReg = kRb0Rptr, wptrReg = kRb0Wptr, flushReg = kHdpFlush, regs[kConfigMemsize] = 64; }

    // The command processor, up to the write pointer
    void step() {
        const uint64_t wptr = gfx8 ? regs[wptrReg] : uint64_t(regs[wptrReg + 1]) << 32 | regs[wptrReg];
        badPacket |= gfx8 && wptr >= kRingDwords;
        const auto at = [&](uint32_t i) { return vram[(rptr + i) % kRingDwords]; };
        while (run && rptr != wptr % kRingDwords) {
            const uint32_t header = at(0), op = header >> 8 & 0xff, count = header >> 16 & 0x3fff;
            uint32_t length = count + 2;
            if (header >> 30 != 3) badPacket = true, length = 1;
            else if (op == 0x10 && count == 0x3fff) length = 1;
            else if (op == 0x3f) {
                lastIb = uint64_t(at(2)) << 32 | at(1);
                badPacket |= at(3) >> 24 != (gfx8 ? 0u : uint32_t(WF10_VMID)) || length != 4;
                ++ran;
            } else if (op == 0x47 && gfx8) {
                const uint64_t to = (uint64_t(at(3) & 0xffff) << 32 | at(2)) - kFbMc;
                badPacket |= length != 6 || to / 4 >= vram.size() || at(3) >> 29 != 1;
                if (to / 4 < vram.size()) vram[to / 4] = at(4);
            } else if (op == 0x49 && !gfx8) {
                const uint64_t to = (uint64_t(at(4)) << 32 | at(3)) - kFbMc;
                badPacket |= length != 8 || to / 4 >= vram.size() || (at(1) >> 12 & 3) != (gfx12 ? 0u : 3u);
                if (to / 4 < vram.size()) vram[to / 4] = at(5);
            } else if (op != 0x58 || gfx8) badPacket = true;
            rptr = (rptr + length) % kRingDwords;
        }
    }
};
Card *card(void *ctx) { return static_cast<Card *>(ctx); }

const Io kIo = {
    nullptr,
    [](void *c, uint64_t at) {
        if (card(c)->unplugged) return 0xffffffffu;
        card(c)->step();
        return at == card(c)->rptrReg * 4 ? card(c)->rptr : card(c)->regs[at / 4];
    },
    [](void *c, uint64_t at, uint32_t v) {
        if (at == card(c)->flushReg * 4) card(c)->flushed = true;
        if (at == card(c)->wptrReg * 4) card(c)->badPacket |= !card(c)->flushed, card(c)->flushed = false;
        card(c)->regs[at / 4] = v;
    },
    [](void *c, uint64_t at) { return card(c)->unplugged ? 0xffffffffu : card(c)->vram[at / 4]; },
    [](void *c, uint64_t at, uint32_t v) { card(c)->vram[at / 4] = v; },
    [](void *c) { ++card(c)->dma; },
    [](void *c) { ++card(c)->dmaOff; },
    [](void *c, uint64_t how) {
        ++(how == WF_RESET_RESTORE ? card(c)->restores : how == WF_RESET_REPLUG ? card(c)->replugs : card(c)->resets);
        if (!card(c)->resetResult) card(c)->unplugged = false, card(c)->rptr = 0, card(c)->regs[card(c)->wptrReg] = card(c)->regs[card(c)->wptrReg + 1] = 0;
        return card(c)->resetResult;
    },
    [](void *c) { ++card(c)->locks; },
    [](void *c) { --card(c)->locks; },
    [](void *c, uint64_t us) { card(c)->slept += us; },
};

int failures = 0, checks = 0;
void check(bool ok, const char *what) {
    ++checks;
    if (ok) return;
    ++failures;
    printf("FAILED: %s\n", what);
}

struct Run {
    Card hw;
    Accel *a = new Accel{};
    Run() {
        a->io = kIo;
        a->io.ctx = &hw;
        a->vramBytes = 4 * kMiB, a->regsBytes = 65536 * 4;
        a->hostBus = 0x80400000, a->hostBytes = 16 * kMiB;
        a->device = 0x7550, a->revision = 0xc0, a->subsystem = 0x12341da2;
        a->caps = WF_CAP_HOST_WINDOW | WF_CAP_COHERENT | WF_CAP_IDS;
    }
    ~Run() { delete a; }
    Result call(const void *client, uint64_t selector, std::vector<uint64_t> in, uint64_t *out = nullptr, uint32_t room = 0) {
        const Result r = windfall::mac::call(*a, client, selector, in.data(), uint32_t(in.size()), out, &room);
        check(!hw.locks, "the lock is free after a call");
        return r;
    }
    std::vector<uint64_t> start(uint64_t gfx = 12) const {
        if (gfx == 8) return {0, kRingDwords, 0, 0x1000, 7, kFbMc, kMiB, 3 * kMiB};
        return {0, kRingDwords, 0, 0x1000, 7, kFbMc, kMiB, 3 * kMiB, gfx, kRptr, kWptr, kFlush, kInvalidate, 64};
    }
};

void ring(uint64_t gfx) {
    Run t;
    t.hw.gfx12 = gfx == 12;
    if (gfx == 8) t.hw.polaris(), t.a->device = 0x67df;
    int client = 0;
    uint64_t out[9] = {}, fence = 0;
    check(t.call(&client, WF_SEL_SUBMIT, {kFbMc, 16}, out, 1) == kNotReady, "no SUBMIT before HANDOFF");
    check(t.call(&client, WF_SEL_INFO, {}, out, 9) == kSuccess && !out[0], "INFO says the ring is not ready");
    check(t.hw.dma == 0, "no bus mastering before HANDOFF");
    check(t.call(&client, WF_SEL_HANDOFF, t.start(gfx)) == kSuccess && t.hw.dma == 1, "HANDOFF");
    t.hw.vram[0x1000 / 4] = 7;
    for (unsigned i = 0; i < 1000; ++i) { // many times around the ring
        const uint64_t ib = kFbMc + 0x200000 + i * 256;
        uint64_t last = 0;
        if (t.call(&client, WF_SEL_SUBMIT, {ib, 16}, &fence, 1) != kSuccess ||
            t.call(&client, WF_SEL_WAIT, {fence, 1000}, &last, 1) != kSuccess || last != fence || t.hw.lastIb != ib ||
            fence != 8 + i)
            return check(false, "SUBMIT and WAIT");
    }
    check(t.hw.ran == 1000 && !t.hw.badPacket, "the card ran every buffer, with well-formed packets");
    check(t.a->wptr > kRingDwords, "the write pointer counts on past the ring's end");
    check(t.call(&client, WF_SEL_INFO, {}, out, 9) == kSuccess && out[0] == 1 && out[6] == fence && out[7] == WF_ABI_VERSION &&
              !(out[8] & WF_CAP_GFX10) == (gfx == 8) && out[2] == 64 && !(out[8] & WF_CAP_GFX12) == (gfx != 12) && !(out[8] & WF_CAP_GFX11) == (gfx != 11 && gfx != WF_HANDOFF_NAVI33) &&
              !(out[8] & WF_CAP_NAVI33) == (gfx != WF_HANDOFF_NAVI33),
          "INFO of a running card");
    if (gfx == 8)
        check(t.hw.regs[kAgpBase] == 0x80400000 >> 22 && t.hw.regs[kAgpBot] == 0x80400000 >> 22 &&
                  t.hw.regs[kAgpTop] == (0x80400000 + 16 * kMiB - 1) >> 22 && !t.hw.regs[kApertureLow] && t.hw.regs[kApertureHigh] == 0x0fffffff,
              "the AGP aperture shows the host window, and nothing else leaves the card");

    t.hw.run = false;
    unsigned filled = 0;
    while (filled < 100 && t.call(&client, WF_SEL_SUBMIT, {kFbMc, 4}, &fence, 1) == kSuccess) ++filled;
    check(filled > 4 && filled < (gfx == 8 ? 16u : 12u), "SUBMIT says busy when the ring is full");
    check(t.call(&client, WF_SEL_WAIT, {fence, 5000}, out, 1) == kTimeout && t.hw.slept >= 5000, "WAIT times out");
    t.hw.run = true;
    check(t.call(&client, WF_SEL_WAIT, {fence, 5000}, out, 1) == kSuccess && !t.hw.badPacket, "and the card catches up");

    t.hw.unplugged = true;
    check(t.call(&client, WF_SEL_WAIT, {fence + 1, 1000000}, out, 1) == kNotAttached, "WAIT ends when the card is unplugged");
    check(t.call(&client, WF_SEL_SUBMIT, {kFbMc, 4}, out, 1) == kNotAttached, "SUBMIT too");
}

void bad_handoffs() {
    Run t;
    const auto refused = [&](unsigned i, uint64_t v) {
        auto in = t.start();
        in[i] = v;
        return t.call(nullptr, WF_SEL_HANDOFF, in) != kSuccess && !t.a->ready;
    };
    check(refused(1, 0) && refused(1, 100) && refused(1, 1u << 17), "the ring's size");
    check(refused(0, 4 * kMiB) && refused(0, ~0ull - 3) && refused(0, 2) && refused(3, 4 * kMiB), "ring and fence in the BAR");
    check(refused(2, kRingDwords) && refused(8, 8) && refused(8, 13), "the write pointer and the generation");
    check(refused(6, 2 * kMiB) && refused(7, ~0ull), "the client area in the BAR");
    check(refused(9, 0) && refused(10, 0xffff) && refused(12, 1u << 30) && refused(13, 0) && refused(13, 1), "registers and VRAM");
    auto in = t.start();
    in.resize(8);
    check(t.call(nullptr, WF_SEL_HANDOFF, in) == kUnsupported, "a GFX8 card's, on another card");
    for (const uint16_t device : {0x67ef, 0x67ff, 0x67df}) {
        t.a->device = device;
        check(t.call(nullptr, WF_SEL_HANDOFF, t.start()) == kUnsupported, "a Navi card's, on Polaris");
    }
    check(t.call(nullptr, WF_SEL_HANDOFF, t.start(8)) == kBadArgument, "Polaris without its VRAM's size");
    t.hw.polaris();
    in = t.start(8), in[5] = 0x80000000;
    check(t.call(nullptr, WF_SEL_HANDOFF, in) == kBadArgument, "Polaris with its VRAM over the host window");
    check(!t.hw.dma, "none of them started bus mastering");
}

void memory() {
    Run t;
    int one = 0, two = 0;
    uint64_t a = 0, b = 0, c = 0, out[7] = {};
    check(t.call(&one, WF_SEL_HANDOFF, t.start()) == kSuccess, "HANDOFF");
    check(t.call(&one, WF_SEL_ALLOC, {100}, &a, 1) == kSuccess && a == kMiB, "ALLOC in the client area");
    check(t.call(&two, WF_SEL_ALLOC, {65537}, &b, 1) == kSuccess && b == kMiB + 65536, "the next client's follows");
    check(t.call(&two, WF_SEL_ALLOC, {kMiB, WF_ALLOC_HOST}, &c, 1) == kSuccess && c == WF_HOST_OFFSET, "in the host window");
    check(t.call(&two, WF_SEL_ALLOC, {16 * kMiB, WF_ALLOC_HOST}, &c, 1) == kNoMemory, "no more than the host window");
    check(t.call(&two, WF_SEL_ALLOC, {kMiB, WF_ALLOC_HIGH}, &c, 1) == kSuccess && c == 4 * kMiB, "above the BAR");
    check(t.call(&two, WF_SEL_ALLOC, {0}, &c, 1) == kNoMemory && t.call(&two, WF_SEL_ALLOC, {~0ull}, &c, 1) == kNoMemory, "odd sizes");
    check(t.call(&two, WF_SEL_FREE, {a}) == kSuccess && t.a->blockCount == 4, "FREE leaves other clients' blocks");
    client_closed(*t.a, &two);
    check(t.a->blockCount == 1, "a closed client's blocks are free");
    check(t.call(&one, WF_SEL_HOST, {}, out, 2) == kSuccess && out[0] == 0x80400000 && out[1] == 16 * kMiB, "HOST");
    check(t.call(&one, WF_SEL_IDS, {}, out, 7) == kSuccess && out[0] == 0x7550 && out[2] == 0x1da2 && out[3] == 0x1234 && !out[4], "IDS");
    check(t.call(&one, WF_SEL_INFO, {}, out, 6) == kBadArgument && t.call(&one, WF_SEL_ALLOC, {}, out, 1) == kBadArgument, "too few values");
    check(t.call(&one, WF_SEL_MIRROR, {0, 0, 0, 0}) == kUnsupported && t.call(&one, 99, {}) == kUnsupported, "other hosts' selectors");
    check(t.call(&one, WF_SEL_HANDOFF, t.start()) == kSuccess && !t.a->blockCount, "a new HANDOFF forgets them all");
}

// The Mac sleeps, or the card is reset
void resets() {
    Run t;
    int client = 0;
    uint64_t out[10] = {}, at = 0, fence = 0;
    const auto work = [&] {
        return t.call(&client, WF_SEL_SUBMIT, {kFbMc + 0x200000, 16}, &fence, 1) == kSuccess && t.call(&client, WF_SEL_WAIT, {fence, 1000}, out, 1) == kSuccess;
    };
    check(t.call(&client, WF_SEL_HANDOFF, t.start()) == kSuccess && work() && work(), "a running card");
    check(t.call(&client, WF_SEL_INFO, {}, out, 10) == kSuccess && out[9] == 2, "INFO counts the submissions");
    t.hw.run = false;
    check(t.call(&client, WF_SEL_SUBMIT, {kFbMc, 4}, &fence, 1) == kSuccess && t.call(&client, WF_SEL_ALLOC, {100}, &at, 1) == kSuccess, "work that is under way");
    const uint64_t slept = t.hw.slept;
    quiet(*t.a);
    check(t.hw.dmaOff == 1 && !t.hw.locks && t.hw.slept - slept >= 5000, "before the Mac sleeps the DMA goes off, and nobody looks at the card any more");
    t.hw.unplugged = true; // any read would say so
    check(t.call(&client, WF_SEL_WAIT, {fence, 1000000}, out, 1) == kNotReady && t.call(&client, WF_SEL_SUBMIT, {kFbMc, 4}, out, 1) == kNotReady &&
              t.call(&client, WF_SEL_INFO, {}, out, 9) == kSuccess && !out[0] && !t.a->gone, "clients get errors, and the card isn't taken for unplugged");
    client_closed(*t.a, &client);
    t.hw.unplugged = false, t.hw.run = true;
    check(t.call(&client, WF_SEL_RESET, {0}) == kBadArgument && t.call(&client, WF_SEL_RESET, {5}) == kBadArgument && t.call(&client, WF_SEL_RESET, {}) == kBadArgument, "odd RESETs");
    check(t.call(&client, WF_SEL_RESET, {WF_RESET_BUS}) == kSuccess && t.hw.resets == 1 && t.hw.dma == 1, "a reset, with the DMA still off");
    check(t.call(&client, WF_SEL_HANDOFF, t.start()) == kSuccess && t.hw.dma == 2 && work(), "and the card starts again");

    check(t.call(&client, WF_SEL_RESET, {WF_RESET_RESTORE}) == kBusy && !t.hw.restores && work(), "no RESTORE under a running card");
    check(t.call(&client, WF_SEL_RESET, {WF_RESET_STOP}) == kSuccess && t.call(&client, WF_SEL_SUBMIT, {kFbMc, 4}, out, 1) == kNotReady && t.hw.resets == 1, "STOP");
    check(t.call(&client, WF_SEL_RESET, {WF_RESET_RESTORE}) == kSuccess && t.hw.restores == 1, "RESTORE after the card's own reset");

    check(t.call(&client, WF_SEL_HANDOFF, t.start()) == kSuccess && work(), "once more");
    t.hw.unplugged = true;
    check(t.call(&client, WF_SEL_WAIT, {fence + 1, 1000}, out, 1) == kNotAttached && t.a->gone, "a card that went silent");
    t.hw.resetResult = kTimeout;
    check(t.call(&client, WF_SEL_RESET, {WF_RESET_BUS}) == kTimeout && t.a->gone, "stays gone if the reset fails");
    t.hw.resetResult = kSuccess;
    check(t.call(&client, WF_SEL_RESET, {WF_RESET_BUS}) == kSuccess && !t.a->gone && t.call(&client, WF_SEL_HANDOFF, t.start()) == kSuccess && work(), "and comes back with one that works");
    check(t.call(&client, WF_SEL_RESET, {WF_RESET_REPLUG}) == kSuccess && t.hw.replugs == 1 && t.a->gone && t.call(&client, WF_SEL_INFO, {}, out, 9) == kNotAttached,
          "after REPLUG only macOS's new service has the card");
    const uint32_t before = t.hw.resets;
    t.a->closed = true;
    t.a->gone = true;
    check(t.call(&client, WF_SEL_RESET, {WF_RESET_BUS}) == kNotAttached && t.hw.resets == before, "no RESET once macOS has the card back");
}

void windows() {
    uint64_t at = 0;
    check(host_window(0x80000000, 256 * kMiB, at) == 256 * kMiB && !at, "an aligned segment is used whole");
    check(host_window(0x80204000, 260 * kMiB, at) == 256 * kMiB && at == 2 * kMiB - 0x4000, "another from its first 4 MiB piece");
    check(!host_window(0x80004000, 4 * kMiB, at) && !host_window(0, 256 * kMiB, at), "too small, or at address 0");
    check(!host_window(kFbMc - 4 * kMiB, 8 * kMiB, at), "over the card's own addresses");
}

// A Polaris card's ROM behind its index and data registers
void card_rom() {
    std::vector<uint8_t> image(1024);
    for (size_t i = 0; i < image.size(); ++i) image[i] = uint8_t(i * 7);
    image[0] = 0x55, image[1] = 0xaa, image[2] = 2, image[1023] = 0;
    uint8_t sum = 0;
    for (const uint8_t b : image) sum = uint8_t(sum + b);
    image[1023] = uint8_t(-sum);
    uint32_t bus = 0x12, cntl = 0x40, index = 0, at = 0;
    const auto rd = [&](uint32_t reg) -> uint32_t {
        if (reg == 0x1508) return bus;
        if (reg != 0x1ad) return 0;
        if (index == 0xc0600000) return cntl;
        if (index != 0xc0600014 || (bus & 2) || !(cntl & 2) || at + 4 > image.size()) return 0xffffffffu;
        at += 4;
        return image[at - 4] | uint32_t(image[at - 3]) << 8 | uint32_t(image[at - 2]) << 16 | uint32_t(image[at - 1]) << 24;
    };
    const auto wr = [&](uint32_t reg, uint32_t v) {
        if (reg == 0x1508) bus = v;
        else if (reg == 0x1ac) index = v;
        else if (reg == 0x1ad && index == 0xc0600000) cntl = v;
        else if (reg == 0x1ad && index == 0xc0600010) at = v;
    };
    check(windfall::polaris_rom(rd, wr) == image && bus == 0x12 && cntl == 0x40, "the VBIOS from the card's ROM");
    image[500] ^= 1;
    check(windfall::polaris_rom(rd, wr).empty(), "not with a wrong checksum");
    image[0] = 0;
    check(windfall::polaris_rom(rd, wr).empty() && bus == 0x12 && cntl == 0x40, "nor without a ROM");
}
// A Navi card's, behind the registers that its discovery table leads to
void navi_card_rom(uint32_t version, uint32_t nbio, uint32_t index, uint32_t start) {
    constexpr uint64_t kVram = 64 * kMiB, kTable = kVram - (64 << 10);
    std::vector<uint8_t> t(10 << 10), image(1024);
    const auto p16 = [&](size_t at, uint32_t v) { t[at] = uint8_t(v), t[at + 1] = uint8_t(v >> 8); };
    const auto p32 = [&](size_t at, uint32_t v) { p16(at, v & 0xffff), p16(at + 2, v >> 16); };
    const auto block = [&](size_t at, uint32_t hwid, uint32_t v, std::vector<uint32_t> bases) {
        p16(at, hwid), t[at + 3] = uint8_t(bases.size()), t[at + 4] = uint8_t(v >> 16), t[at + 5] = uint8_t(v >> 8), t[at + 6] = uint8_t(v);
        for (size_t i = 0; i < bases.size(); ++i) p32(at + 8 + 4 * i, bases[i]);
        return at + 8 + 4 * bases.size();
    };
    p32(0, 0x28211407), p16(12, 64), p32(64, 0x53445049), p16(64 + 4, 3), p16(64 + 12, 1), p16(64 + 16, 256), p16(256 + 2, 3);
    block(block(block(260, 11, 0x0b0003, {0x1260, 0xa000}), 108, nbio, {0, 0x14, 0xd20, 0x10400, 0x241b000, 0x4040000}), 4, version, {0x16800, 0x16a00});
    p16(10, 400);
    uint32_t sum = 0;
    for (size_t i = 10; i < 400; ++i) sum += t[i];
    p16(8, sum & 0xffff);
    const auto vram = [&](uint64_t at) { return at < kTable ? 0 : uint32_t(t[at - kTable] | t[at - kTable + 1] << 8 | t[at - kTable + 2] << 16) | uint32_t(t[at - kTable + 3]) << 24; };
    const windfall::NaviRom found = windfall::find_navi_rom(vram, kVram);
    check(found.index == index && found.data == index + 1 && found.start == start, "a Navi card's ROM registers");
    t[300] ^= 1;
    check(!windfall::find_navi_rom(vram, kVram).index, "not from a broken table");
    for (size_t i = 0; i < image.size(); ++i) image[i] = uint8_t(i * 7);
    image[0] = 0x55, image[1] = 0xaa, image[2] = 2, image[1023] = 0;
    uint8_t bytes = 0;
    for (const uint8_t b : image) bytes = uint8_t(bytes + b);
    image[1023] = uint8_t(-bytes);
    uint32_t at = 7;
    bool wrong = false;
    const uint32_t piece = start ? 2u << 17 : 0;
    const auto rd = [&](uint32_t reg) -> uint32_t {
        if (start && reg == start) return 0x102; // only the low seven bits count
        if (reg != index + 1) { wrong = true; return 0; }
        const uint32_t i = at - piece;
        at += 4;
        return i + 4 > image.size() ? 0xffffffffu : image[i] | uint32_t(image[i + 1]) << 8 | uint32_t(image[i + 2]) << 16 | uint32_t(image[i + 3]) << 24;
    };
    const auto wr = [&](uint32_t reg, uint32_t v) { if (reg == index) at = v; else wrong = true; };
    check(windfall::navi_rom(rd, wr, found) == image && !wrong, "a Navi card's VBIOS from its ROM");
    char copy[] = "/tmp/windfall-rom-XXXXXX";
    const int fd = mkstemp(copy);
    check(fd >= 0 && !close(fd) && windfall::load_rom_copy(copy).empty(), "no copy of the VBIOS in an empty file");
    check(windfall::save_rom_copy(copy, image) && windfall::load_rom_copy(copy) == image, "a copy of the VBIOS for later commands");
    image[500] ^= 1;
    check(windfall::save_rom_copy(copy, image) && windfall::load_rom_copy(copy).empty(), "not a damaged one");
    unlink(copy);
    check(windfall::load_rom_copy(copy).empty() && !windfall::save_rom_copy("/nowhere/rom", image), "nor without a file");
    check(windfall::navi_rom(rd, wr, found).empty(), "not with a wrong checksum");
}
// An Nvidia card: channels whose entries lead to commands in VRAM, and a doorbell
struct NvidiaCard {
    static constexpr uint64_t kRing = 0x10000, kStride = 0x10000, kFence = 0x8000, kUserd = 0x100000, kBase = 1ull << 37;
    static constexpr uint32_t kDoorbell = 5u << 16 | 3u, kCopyDoorbell = 2u << 16 | 3u, kDrawing = 3, kCopies = 2, kCount = kDrawing + kCopies;
    std::vector<uint32_t> vram = std::vector<uint32_t>(4 * kMiB / 4);
    uint32_t get[kCount] = {}, dma = 0, dmaOff = 0;
    std::vector<uint64_t> ran[kCount]; // the clients' entries
    bool run = true, unplugged = false, bad = false, held[kCount] = {};
    void kick(uint32_t channel) {
        while (run && !held[channel] && get[channel] != vram[(kUserd + channel * kStride + WF_NV_GP_PUT) / 4]) {
            const uint64_t at = (kRing + channel * kStride + get[channel] * 8) / 4, entry = uint64_t(vram[at + 1]) << 32 | vram[at];
            const uint64_t from = (entry & ((1ull << 40) - 1)) - kBase;
            const auto next = [&] { get[channel] = (get[channel] + 1) % WF_NV_RING_ENTRIES; };
            if (from < kRing || from >= kRing + kCount * kStride) { ran[channel].push_back(entry), next(); continue; }
            const uint32_t *p = &vram[from / 4];
            const uint64_t to = (uint64_t(p[2]) << 32 | p[1]) - kBase;
            const bool waits = p[5] == (3u | 1u << 12);
            const uint64_t first = kRing + kFence, at2 = to - first;
            bad |= p[0] != wf_nv_method(WF_NV_HOST, 0x005c, 5) || entry >> 42 != WF_NV_FENCE_DWORDS || p[4] || (!waits && p[5] != 0x100001);
            bad |= waits ? to < first || at2 % kStride || at2 / kStride >= kCount || (at2 / kStride < kDrawing) == (channel < kDrawing) : at2 != channel * kStride;
            if (bad) return;
            if (waits && int32_t(vram[to / 4] - p[3]) < 0) return; // goes on when that channel has come so far
            next();
            if (waits) continue;
            vram[to / 4] = p[3];
            for (uint32_t i = 0; i < kCount; ++i)
                if (i != channel) kick(i);
        }
    }
};
NvidiaCard *nvidia(void *ctx) { return static_cast<NvidiaCard *>(ctx); }
const Io kNvidiaIo = {
    nullptr,
    [](void *c, uint64_t at) { return nvidia(c)->unplugged ? 0xffffffffu : at ? 0u : 0xb76000a1u; },
    [](void *c, uint64_t at, uint32_t v) {
        const bool copy = v >> 16 == NvidiaCard::kCopyDoorbell >> 16;
        const uint32_t channel = copy ? v - NvidiaCard::kCopyDoorbell + NvidiaCard::kDrawing : v - NvidiaCard::kDoorbell;
        if (at != WF_NV_DOORBELL || channel >= (copy ? NvidiaCard::kCount : NvidiaCard::kDrawing)) nvidia(c)->bad = true;
        else nvidia(c)->kick(channel);
    },
    [](void *c, uint64_t at) { return nvidia(c)->unplugged ? 0xffffffffu : nvidia(c)->vram[at / 4]; },
    [](void *c, uint64_t at, uint32_t v) { nvidia(c)->vram[at / 4] = v; },
    [](void *c) { ++nvidia(c)->dma; },
    [](void *c) { ++nvidia(c)->dmaOff; },
    [](void *c, uint64_t) { nvidia(c)->unplugged = false; return kSuccess; },
    [](void *) {}, [](void *) {}, [](void *, uint64_t) {},
};

void channels() {
    using N = NvidiaCard;
    N hw;
    auto a = std::make_unique<Accel>();
    a->io = kNvidiaIo, a->io.ctx = &hw;
    a->vramBytes = 4 * kMiB, a->regsBytes = 16 * kMiB, a->hostBus = 0x80400000, a->hostBytes = 16 * kMiB;
    a->device = 0x2503, a->nvidia = true;
    a->caps = WF_CAP_HOST_WINDOW | WF_CAP_COHERENT | WF_CAP_IDS;
    const std::vector<uint64_t> good = {N::kRing, 2 * WF_NV_RING_ENTRIES, 0, N::kRing + N::kFence, 0, N::kBase, 2 * kMiB, 2 * kMiB, WF_NV_CARD,
                                        N::kUserd, N::kDoorbell, kMiB, WF_NV_CHANNELS(N::kDrawing, N::kStride), 64};
    int one = 0, two = 0, three = 0; // clients
    uint64_t out[9] = {};
    const auto call = [&](const void *client, uint64_t selector, std::vector<uint64_t> in, std::vector<uint64_t> entries = {}) {
        uint32_t room = selector == WF_SEL_INFO ? 9 : selector == WF_SEL_HANDOFF || selector == WF_SEL_FREE ? 0 : 1;
        return windfall::mac::call(*a, client, selector, in.data(), uint32_t(in.size()), out, &room, entries.data(), entries.size() * 8);
    };
    const auto refused = [&](unsigned i, uint64_t v) {
        auto in = good;
        in[i] = v;
        return call(&one, WF_SEL_HANDOFF, in) != kSuccess && !a->ready;
    };
    check(refused(8, 12) && refused(1, 512) && refused(2, 512) && refused(11, 17 * kMiB) && refused(13, 0), "Nvidia: bad handoffs");
    check(refused(12, WF_NV_CHANNELS(33, N::kStride)) && refused(12, WF_NV_CHANNELS(3, 0x1000)) && refused(12, WF_NV_CHANNELS(32, 1 << 20)), "and channels");
    check(refused(0, 4 * kMiB) && refused(3, 0) && refused(9, 4 * kMiB) && refused(9, ~3ull) && refused(6, 3 * kMiB), "and places in VRAM");
    check(call(&one, WF_SEL_INFO, {}) == kSuccess && !(out[8] & WF_CAP_NVIDIA), "INFO before HANDOFF");
    hw.vram[(N::kRing + N::kStride + N::kFence) / 4] = 41; // where the second channel stands
    check(call(&one, WF_SEL_HANDOFF, good) == kSuccess && !hw.dma, "an Nvidia card's HANDOFF");
    check(call(&one, WF_SEL_INFO, {}) == kSuccess && !out[0] && out[8] & WF_CAP_NVIDIA && out[8] & WF_CAP_CHANNELS && out[3] == N::kBase, "INFO hides it from AMD's clients");
    check(call(&one, WF_SEL_ALLOC, {kMiB, WF_ALLOC_HOST}) == kSuccess && out[0] == WF_HOST_OFFSET + kMiB, "windfall-nvidia keeps the host window's start");

    bool fine = true;
    for (uint32_t i = 1; i <= 1000; ++i) { // SUBMIT, around the ring
        fine = fine && call(&one, WF_SEL_SUBMIT, {N::kBase + 2 * kMiB + i * 16, 4}) == kSuccess && out[0] == i;
        fine = fine && call(&one, WF_SEL_WAIT, {i, 1000}) == kSuccess && out[0] == i;
    }
    check(fine && hw.ran[0].size() == 1000 && hw.ran[0].back() == wf_nv_entry(N::kBase + 2 * kMiB + 16000, 4), "SUBMIT and WAIT");
    const uint64_t entry = wf_nv_entry(N::kBase + 3 * kMiB, 8);
    for (uint32_t i = 1; i <= 1000; ++i) { // PUSH counts for itself
        fine = fine && call(&two, WF_SEL_PUSH, {0}, {entry, entry | WF_NV_ENTRY_WAIT}) == kSuccess && out[0] == i;
        fine = fine && call(&two, WF_SEL_WAIT, {i, 1000}) == kSuccess && out[0] == i;
    }
    check(fine && hw.ran[1].size() == 2000 && !hw.bad, "PUSH and WAIT");
    check(call(&two, WF_SEL_SUBMIT, {N::kBase + 2 * kMiB, 4}) == kBadArgument, "no SUBMIT after a PUSH");
    check(call(&two, WF_SEL_PUSH, {0}, {}) == kBadArgument && call(&two, WF_SEL_PUSH, {0}, {entry | 1}) == kBadArgument && call(&two, WF_SEL_PUSH, {0}, {N::kBase}) == kBadArgument &&
              call(&two, WF_SEL_PUSH, {0}, std::vector<uint64_t>(WF_PUSH_MAX + 1, entry)) == kBadArgument, "odd PUSHes");
    check(call(&three, WF_SEL_PUSH, {0}, {entry}) == kSuccess && out[0] == 1, "another client gets the third channel");
    check(call(&one, WF_SEL_PUSH, {0}, {entry}) == kNoResources, "and then there is none");

    hw.run = false;
    unsigned filled = 0;
    while (filled < 600 && call(&one, WF_SEL_SUBMIT, {N::kBase + 2 * kMiB, 4}) == kSuccess) ++filled;
    check(filled == 255, "SUBMIT says busy when the ring is full");
    for (filled = 0; filled < 600 && call(&two, WF_SEL_PUSH, {0}, {entry}) == kSuccess;) ++filled;
    check(filled > 250 && filled < 256, "PUSH too");
    check(call(&two, WF_SEL_WAIT, {1000 + filled, 100}) == kTimeout, "WAIT times out");
    check(call(&two, WF_SEL_ALLOC, {kMiB}) == kSuccess, "ALLOC");
    const uint32_t blocks = a->blockCount;
    client_closed(*a, &two);
    check(a->blockCount == blocks && call(&one, WF_SEL_PUSH, {0}, {entry}) == kBusy, "the card still uses what a client left");
    hw.run = true;
    for (uint32_t i = 0; i < N::kCount; ++i) hw.kick(i);
    check(call(&one, WF_SEL_PUSH, {0}, {entry}) == kSuccess && out[0] == 1 && a->blockCount == blocks - 1, "and gives it back afterwards");

    hw.vram[(N::kRing + 2 * N::kStride + N::kFence + WF_NV_LOST) / 4] = 1;
    check(call(&three, WF_SEL_PUSH, {0}, {entry}) == kNotReady && call(&three, WF_SEL_WAIT, {99, 100}) != kNotAttached, "a channel off the card");
    check(call(&one, WF_SEL_PUSH, {0}, {entry}) == kSuccess && !hw.bad, "leaves the others alone");

    auto stop = good;
    stop[1] = 0;
    check(call(&one, WF_SEL_HANDOFF, stop) == kSuccess && call(&one, WF_SEL_PUSH, {0}, {entry}) == kNotReady, "windfall-nvidia stops the card");
    hw.vram[(N::kRing + 2 * N::kStride + N::kFence + WF_NV_LOST) / 4] = 0;
    check(call(&one, WF_SEL_HANDOFF, good) == kSuccess && !a->blockCount && call(&one, WF_SEL_PUSH, {0}, {entry}) == kSuccess, "and starts it again");
    const uint32_t dma = hw.dma;
    check(windfall::mac::reset(*a, WF_RESET_BUS) == kSuccess && hw.dmaOff == 1 && hw.dma == dma + 1 && call(&one, WF_SEL_PUSH, {0}, {entry}) == kNotReady,
          "after a reset the firmware may use the host window again");
    check(call(&one, WF_SEL_HANDOFF, good) == kSuccess && call(&one, WF_SEL_PUSH, {0}, {entry}) == kSuccess, "and the card goes on");
    hw.unplugged = true;
    check(call(&one, WF_SEL_WAIT, {5, 1000000}) == kNotAttached && call(&one, WF_SEL_PUSH, {0}, {entry}) == kNotAttached, "WAIT and PUSH end when it is unplugged");
}

// Channels on another copy engine, which run beside those for drawing
void copy_channels() {
    using N = NvidiaCard;
    N hw;
    auto a = std::make_unique<Accel>();
    a->io = kNvidiaIo, a->io.ctx = &hw;
    a->vramBytes = 4 * kMiB, a->regsBytes = 16 * kMiB, a->hostBus = 0x80400000, a->hostBytes = 16 * kMiB;
    a->device = 0x2503, a->nvidia = true, a->caps = WF_CAP_HOST_WINDOW | WF_CAP_COHERENT | WF_CAP_IDS;
    std::vector<uint64_t> good = {N::kRing, 2 * WF_NV_RING_ENTRIES, 0, N::kRing + N::kFence, 0, N::kBase, 2 * kMiB, 2 * kMiB, WF_NV_CARD,
                                  N::kUserd, N::kDoorbell, kMiB, WF_NV_CHANNELS(N::kDrawing, N::kStride), 64};
    int one = 0, two = 0, three = 0;
    uint64_t out[9] = {};
    const auto call = [&](const void *client, uint64_t selector, std::vector<uint64_t> in, std::vector<uint64_t> entries = {}) {
        uint32_t room = selector == WF_SEL_INFO ? 9 : selector == WF_SEL_HANDOFF || selector == WF_SEL_FREE ? 0 : 1;
        return windfall::mac::call(*a, client, selector, in.data(), uint32_t(in.size()), out, &room, entries.data(), entries.size() * 8);
    };
    const auto entry = [](uint32_t i) { return wf_nv_entry(N::kBase + 3 * kMiB + i * 64, 8); };
    const auto draw = [&](const void *c, uint32_t i, uint64_t after = 0) { return call(c, WF_SEL_PUSH, {0, after}, {entry(i)}); };
    const auto copy = [&](const void *c, uint32_t i, uint64_t after = 0) { return call(c, WF_SEL_PUSH, {WF_PUSH_COPY, after}, {entry(i)}); };
    const auto drawn = [&](const void *c, uint32_t seq) { return call(c, WF_SEL_WAIT, {seq, 100}) == kSuccess; };
    const auto copied = [&](const void *c, uint32_t seq) { return call(c, WF_SEL_WAIT, {seq, 100, WF_PUSH_COPY}) == kSuccess; };
    const auto hold = [&](uint32_t channel, bool on) { hw.held[channel] = on; if (!on) hw.kick(channel); };

    check(call(&one, WF_SEL_HANDOFF, good) == kSuccess && draw(&one, 0) == kSuccess && copy(&one, 1) == kBadArgument, "an older windfall-nvidia: no channels for copies");
    check(call(&one, WF_SEL_INFO, {}) == kSuccess && out[8] & WF_CAP_CHANNELS && !(out[8] & WF_CAP_COPY_CHANNELS), "and INFO says so");
    good.push_back(WF_NV_COPIES(WF_NV_MAX_COPIES + 1, N::kCopyDoorbell));
    check(call(&one, WF_SEL_HANDOFF, good) != kSuccess, "too many of them");
    good[14] = WF_NV_COPIES(N::kCopies, N::kCopyDoorbell);
    for (uint32_t i = 1; i < N::kCount; ++i) hw.vram[(N::kRing + i * N::kStride + N::kFence) / 4] = 0xfffffffeu - i * 300; // the numbers come around
    check(call(&one, WF_SEL_HANDOFF, good) == kSuccess && call(&one, WF_SEL_INFO, {}) == kSuccess && out[8] & WF_CAP_COPY_CHANNELS, "channels for copies");

    // One texture, drawn into and copied again and again. Whichever channel is slower, the other waits for it
    bool fine = true;
    uint32_t d = 0, c = 0;
    hw.ran[1].clear();
    for (uint32_t i = 0; i < 1500 && fine; ++i) {
        const uint32_t slow = i % 3; // 1: drawing, 2: the copy
        hold(1, slow == 1), hold(3, slow == 2);
        const size_t draws = hw.ran[1].size(), copies = hw.ran[3].size();
        fine = draw(&one, i, c) == kSuccess && out[0] == ++d && copy(&one, i, d) == kSuccess && out[0] == ++c && draw(&one, i, c) == kSuccess && out[0] == ++d;
        fine = fine && hw.ran[1].size() - draws == (slow == 1 ? 0 : slow == 2 ? 1 : 2) && hw.ran[3].size() - copies == (slow ? 0 : 1);
        fine = fine && (!slow || (!copied(&one, c) && !drawn(&one, d))) && (slow != 2 || drawn(&one, d - 1));
        hold(1, false), hold(3, false);
        fine = fine && copied(&one, c) && out[0] == c && drawn(&one, d) && out[0] == d;
    }
    check(fine && !hw.bad && hw.ran[1].size() == 3000 && hw.ran[3].size() == 1500, "copies wait for drawing, and drawing for copies");
    check(draw(&one, 0, c + 1) == kBadArgument && copy(&one, 0, d + 1) == kBadArgument && copy(&one, 0, 1ull << 32) == kBadArgument &&
              call(&one, WF_SEL_PUSH, {2}, {entry(0)}) == kBadArgument, "never for what isn't there yet");
    check(copy(&two, 0, 1) == kBadArgument && draw(&two, 0, 1) == kBadArgument, "nor for another client's");
    check(copy(&two, 0) == kSuccess && out[0] == 1 && copied(&two, 1), "copies need no drawing");
    check(copy(&three, 0) == kNoResources && draw(&three, 0) == kSuccess && !a->blockCount, "and then there is none, but room to draw");

    // A client that ends: its memory is in use until both of its channels are done, whichever is first
    for (const uint32_t last : {1u, 3u}) {
        check(call(&one, WF_SEL_ALLOC, {kMiB}) == kSuccess && a->blockCount == 1, "ALLOC");
        hold(1, true), hold(3, true);
        check(draw(&one, 0) == kSuccess && copy(&one, 0) == kSuccess, "both at work");
        client_closed(*a, &one);
        hold(4 - last, false);
        check(copy(&three, 0) == (last == 1 ? kSuccess : kBusy) && a->blockCount == 1, "the slower channel keeps what a client left");
        if (last == 1) client_closed(*a, &three), check(copy(&two, 0) == kSuccess && a->blockCount == 1, "also when the other one has a new client");
        hold(last, false);
        check(draw(&one, 0) == kSuccess && out[0] == 1 && !a->blockCount, "and gives it back");
        client_closed(*a, &three);
        check(copy(&one, 0) == kSuccess && out[0] == 1, "with its channel");
        check(draw(&three, 0) == kSuccess, "a third client");
    }

    // The firmware takes a client's drawing channel off the card, and a copy waits for it
    const auto lose = [&](uint32_t channel, uint32_t v) { hw.vram[(N::kRing + channel * N::kStride + N::kFence + WF_NV_LOST) / 4] = v; };
    check(call(&one, WF_SEL_ALLOC, {kMiB}) == kSuccess && a->blockCount == 1, "ALLOC");
    hold(3, true);
    check(copy(&one, 1) == kSuccess && call(&one, WF_SEL_INFO, {}) == kSuccess, "a copy that waits for nothing");
    const uint32_t before = uint32_t(a->channels.channel[3].seq - a->channels.channel[3].base);
    hold(1, true);
    check(draw(&one, 2) == kSuccess && copy(&one, 3, out[0]) == kSuccess, "and one that waits for drawing");
    lose(1, 1);
    check(!copied(&one, before), "the first still runs");
    hold(3, false);
    check(copied(&one, before + 1) && copy(&one, 4) == kNotReady && draw(&one, 4) == kNotReady, "the second never does, and the client hears of it");
    client_closed(*a, &one);
    check(!a->blockCount && copy(&two, 1) == kSuccess && copied(&two, 2) && draw(&three, 1) == kSuccess && !hw.bad, "the others go on");
    client_closed(*a, &two);
    check(copy(&three, 1) == kSuccess && copy(&one, 1) == kNoResources, "nobody gets a channel that is stuck");
    lose(1, 0), hold(1, false);
    check(call(&one, WF_SEL_HANDOFF, good) == kSuccess && draw(&one, 0) == kSuccess && copy(&one, 0, 1) == kSuccess && copied(&one, 1), "until the card starts again");
    hw.unplugged = true;
    check(call(&one, WF_SEL_WAIT, {5, 1000000, WF_PUSH_COPY}) == kNotAttached && copy(&one, 0) == kNotAttached, "WAIT ends when it is unplugged");
}
} // namespace

// The registers of the RTX 5090 Laptop GPU in issue 498, whose function reset brings its 32 GiB back
struct Config {
    static constexpr uint32_t kId = 0x2c1810de, kControl = 0x138;
    uint32_t at[1024] = {};
    int tick = 0, resetAt = 5, backAt = 12, endsAt = 40, again = -1; // in steps of the watcher
    bool fixed = false;
    Watch watch;
    Config() {
        at[0] = kId;
        at[0x100 / 4] = 0x13010001; // another capability, then Resizable BAR for BAR 1 alone
        at[0x130 / 4] = 0x00010015, at[0x134 / 4] = 0x000ffc00, at[kControl / 4] = 0xf21;
    }
    bool busy() const { return tick >= resetAt && tick < backAt; }
    PciConfig io() {
        return {this,
                [](void *c, uint32_t a) { auto &h = *static_cast<Config *>(c); return h.busy() || h.tick >= h.endsAt ? 0xffffffffu : h.at[a / 4]; },
                [](void *c, uint32_t a, uint32_t v) {
                    auto &h = *static_cast<Config *>(c);
                    check(a == kControl, "only the window's register is written");
                    if (!h.busy() && !h.fixed && h.tick < h.endsAt) h.at[a / 4] = v;
                }};
    }
    static void step(void *c) {
        auto &h = *static_cast<Config *>(c);
        ++h.tick;
        if (h.tick == h.resetAt || h.tick == h.again) h.at[kControl / 4] = 0xf21;
        if (h.tick == h.endsAt + 3) h.watch.done = true;
    }
    void run() {
        const PciConfig c = io();
        const Window w = find_window(c, 1);
        check(set_window(c, w, kSmallWindow), "the window is small before the reset");
        keep_small(c, w, kId, watch, step, this);
    }
};
void large_windows() {
    Config card;
    const Window w = find_window(card.io(), 1);
    check(w.control == Config::kControl && w.sizes == 0xffc0 && window_size(0xf21) == 15, "BAR 1's sizes, 64 MiB to 32 GiB");
    check(!find_window(card.io(), 0).control, "BAR 0 has one size");
    card.run();
    check(card.watch.held && card.watch.writes == 1 && card.at[Config::kControl / 4] == 0x821, "256 MiB again after the reset, the other bits as they were");
    Config twice;
    twice.again = 20;
    twice.run();
    check(twice.watch.held && twice.watch.writes == 2 && window_size(twice.at[Config::kControl / 4]) == kSmallWindow, "also if the card takes it back once");
    Config late;
    late.backAt = 100;
    late.run();
    check(!late.watch.held && !late.watch.writes, "a card that is back too late isn't written to");
    Config none;
    none.resetAt = none.backAt = 1000;
    none.run();
    check(!none.watch.held, "without a reset it doesn't say that it worked");
    Config fixed;
    fixed.fixed = true;
    check(!set_window(fixed.io(), find_window(fixed.io(), 1), kSmallWindow), "a card that keeps its size");
    Config circle;
    circle.at[0x130 / 4] = 0x13010001;
    check(!find_window(circle.io(), 1).control, "a list of capabilities that goes in a circle ends");
}

int main() {
    large_windows();
    for (uint64_t gfx : {8, 10, 11, int(WF_HANDOFF_NAVI33), 12}) ring(gfx);
    bad_handoffs();
    memory();
    resets();
    windows();
    card_rom();
    navi_card_rom(0x0b0008, 0x030301, 0x168e4, 0);         // RX 6000
    navi_card_rom(0x0b000b, 0x030301, 0x168e5, 0);         // those of them with the registers one further
    navi_card_rom(0x0d0006, 0x040300, 0x168e4, 0x404cc23); // RX 7000
    channels();
    copy_channels();
    printf("%d of %d checks passed\n", checks - failures, checks);
    return failures != 0;
}

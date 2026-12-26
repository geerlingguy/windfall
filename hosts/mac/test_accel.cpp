// SPDX-License-Identifier: MIT
// Runs accel.hpp, the part of the Mac driver extension that needs no DriverKit, against a made-up card: a ring that a
// small command processor reads. Usage: hosts/mac/test.sh
#include "accel.hpp"
#include <cstdio>
#include <cstring>
#include <vector>

using namespace windfall::mac;

namespace {
constexpr uint64_t kMiB = 1u << 20, kFbMc = 0x8000000000ull;
constexpr uint32_t kRptr = 0x100, kWptr = 0x104, kFlush = 0x200, kInvalidate = 0x201, kRingDwords = 256;

struct Card {
    std::vector<uint32_t> regs = std::vector<uint32_t>(65536), vram = std::vector<uint32_t>(4 * kMiB / 4);
    uint32_t rptr = 0, locks = 0, dma = 0, ran = 0;
    uint64_t slept = 0;
    bool run = true, unplugged = false, flushed = false, badPacket = false, gfx12 = true;
    uint64_t lastIb = 0;

    // The command processor, up to the write pointer
    void step() {
        const uint64_t wptr = uint64_t(regs[kWptr + 1]) << 32 | regs[kWptr];
        const auto at = [&](uint32_t i) { return vram[(rptr + i) % kRingDwords]; };
        while (run && rptr != wptr % kRingDwords) {
            const uint32_t header = at(0), op = header >> 8 & 0xff, count = header >> 16 & 0x3fff;
            uint32_t length = count + 2;
            if (header >> 30 != 3) badPacket = true, length = 1;
            else if (op == 0x10 && count == 0x3fff) length = 1;
            else if (op == 0x3f) {
                lastIb = uint64_t(at(2)) << 32 | at(1);
                badPacket |= at(3) >> 24 != WF10_VMID || length != 4;
                ++ran;
            } else if (op == 0x49) {
                const uint64_t to = (uint64_t(at(4)) << 32 | at(3)) - kFbMc;
                badPacket |= length != 8 || to / 4 >= vram.size() || (at(1) >> 12 & 3) != (gfx12 ? 0u : 3u);
                if (to / 4 < vram.size()) vram[to / 4] = at(5);
            } else if (op != 0x58) badPacket = true;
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
        return at == kRptr * 4 ? card(c)->rptr : card(c)->regs[at / 4];
    },
    [](void *c, uint64_t at, uint32_t v) {
        if (at == kFlush * 4) card(c)->flushed = true;
        if (at == kWptr * 4) card(c)->badPacket |= !card(c)->flushed, card(c)->flushed = false;
        card(c)->regs[at / 4] = v;
    },
    [](void *c, uint64_t at) { return card(c)->unplugged ? 0xffffffffu : card(c)->vram[at / 4]; },
    [](void *c, uint64_t at, uint32_t v) { card(c)->vram[at / 4] = v; },
    [](void *c) { ++card(c)->dma; },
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
        a->hostBus = 0x80200000, a->hostBytes = 16 * kMiB;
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
        return {0, kRingDwords, 0, 0x1000, 7, kFbMc, kMiB, 3 * kMiB, gfx, kRptr, kWptr, kFlush, kInvalidate, 64};
    }
};

void ring(uint64_t gfx) {
    Run t;
    t.hw.gfx12 = gfx == 12;
    int client;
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
              (out[8] & WF_CAP_GFX10) && !(out[8] & WF_CAP_GFX12) == (gfx != 12) && !(out[8] & WF_CAP_GFX11) == (gfx != 11),
          "INFO of a running card");

    t.hw.run = false;
    unsigned filled = 0;
    while (filled < 100 && t.call(&client, WF_SEL_SUBMIT, {kFbMc, 4}, &fence, 1) == kSuccess) ++filled;
    check(filled > 4 && filled < 12, "SUBMIT says busy when the ring is full");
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
    check(t.call(nullptr, WF_SEL_HANDOFF, in) == kUnsupported, "a GFX8 card's");
    check(!t.hw.dma, "none of them started bus mastering");
}

void memory() {
    Run t;
    int one, two;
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
    check(t.call(&one, WF_SEL_HOST, {}, out, 2) == kSuccess && out[0] == 0x80200000 && out[1] == 16 * kMiB, "HOST");
    check(t.call(&one, WF_SEL_IDS, {}, out, 7) == kSuccess && out[0] == 0x7550 && out[2] == 0x1da2 && out[3] == 0x1234 && !out[4], "IDS");
    check(t.call(&one, WF_SEL_INFO, {}, out, 6) == kBadArgument && t.call(&one, WF_SEL_ALLOC, {}, out, 1) == kBadArgument, "too few values");
    check(t.call(&one, WF_SEL_MIRROR, {0, 0, 0, 0}) == kUnsupported && t.call(&one, 99, {}) == kUnsupported, "other hosts' selectors");
    check(t.call(&one, WF_SEL_HANDOFF, t.start()) == kSuccess && !t.a->blockCount, "a new HANDOFF forgets them all");
}

void windows() {
    uint64_t at = 0;
    check(host_window(0x80000000, 256 * kMiB, at) == 256 * kMiB && !at, "an aligned segment is used whole");
    check(host_window(0x80004000, 258 * kMiB, at) == 256 * kMiB && at == 2 * kMiB - 0x4000, "another from its first 2 MiB page");
    check(!host_window(0x80004000, 2 * kMiB, at) && !host_window(0, 256 * kMiB, at), "too small, or at address 0");
    check(!host_window(kFbMc - 2 * kMiB, 4 * kMiB, at), "over the card's own addresses");
}
} // namespace

int main() {
    for (uint64_t gfx : {10, 11, 12}) ring(gfx);
    bad_handoffs();
    memory();
    windows();
    printf("%d of %d checks passed\n", checks - failures, checks);
    return failures != 0;
}

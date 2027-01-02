// SPDX-License-Identifier: MIT
// WindfallAccelerator for a stock Mac: the part of the driver extension that needs no DriverKit, so that
// test_accel.cpp runs it against a made-up card. The same interface (windfall_abi.h) and the same ring code as
// kernel/windfall_accel.cpp, for the Navi cards, Polaris 10 and 11 and Nvidia's GA10x: no display, and nothing that takes physical
// addresses.
#pragma once
#include "windfall_abi.h"
#include "windfall_blocks.h"
#include "windfall_channels.hpp"
#include "windfall_gfx10_pm4.h"

namespace windfall::mac {

using Result = int32_t; // IOReturn.h
constexpr Result kSuccess = 0, kNoMemory = Result(0xe00002bd),
                 kBadArgument = Result(0xe00002c2), kUnsupported = Result(0xe00002c7), kBusy = Result(0xe00002d5),
                 kTimeout = Result(0xe00002d6), kNotReady = Result(0xe00002d8), kNotAttached = Result(0xe00002d9),
                 kNoResources = Result(0xe00002be);

// How the driver reaches the card. Offsets are in bytes.
struct Io {
    void *ctx;
    uint32_t (*regRead)(void *, uint64_t);
    void (*regWrite)(void *, uint64_t, uint32_t);
    uint32_t (*vramRead)(void *, uint64_t);
    void (*vramWrite)(void *, uint64_t, uint32_t);
    void (*startDma)(void *); // PCI bus mastering, off until the card's page table is there
    void (*stopDma)(void *);
    Result (*reset)(void *, uint64_t how); // WF_RESET_BUS, _REPLUG, or _RESTORE: its PCI configuration as stopDma found it
    void (*lock)(void *);
    void (*unlock)(void *);
    void (*sleepUs)(void *, uint64_t);
};

struct Accel {
    Io io;
    uint64_t vramBytes, regsBytes;  // the BARs
    uint64_t hostBus, hostBytes;    // the host window, 0 bytes without one
    uint32_t vramMiB, caps, subsystem;
    uint16_t device;
    uint8_t revision;
    bool nvidia; // windfall-nvidia starts it, and hands over GPU channels instead of a ring
    volatile bool ready, gone;      // gone: the card doesn't answer any more, unplugged as a rule
    volatile bool closed;           // and closed: the driver has given it back to macOS
    uint64_t ringOffset, fenceOffset, fbMc, clientOffset, clientBytes, wptr;
    uint64_t work;                  // submissions from everyone, for whoever keeps the Mac awake meanwhile
    uint32_t ringMask, seq, rptrReg, wptrReg, hdpFlushReg, hdpInvalidateReg;
    uint64_t userdOffset;           // Nvidia: the first channel's, and its doorbell and all channels
    uint64_t hostTaken;             // the start of the host window is windfall-nvidia's
    uint32_t doorbell, copyDoorbell; // copyDoorbell: the first of the channels for copies
    Channels channels;
    uint32_t blockCount;
    wf_block blocks[WF_MAX_BLOCKS];
};

// GFX8's registers (dword offsets) and packets, as kernel/windfall_accel.cpp has them
constexpr uint32_t kHdpDebug0 = 0xbcc, kHdpFlush = 0x1520, kRb0Rptr = 0x21c0, kRb0Wptr = 0x3045, kConfigMemsize = 0x150a;
constexpr uint32_t kAgpTop = 0x80a, kAgpBot = 0x80b, kAgpBase = 0x80c, kApertureLow = 0x80d, kApertureHigh = 0x80e;
constexpr uint32_t kEopFlush = 1u << 15 | 1u << 16 | 1u << 17 | 0x14u | 5u << 8;
constexpr bool polaris(uint16_t device) { return device == 0x67df || device == 0x67ef || device == 0x67ff; }

inline uint32_t rd(Accel &a, uint32_t reg) { return a.io.regRead(a.io.ctx, uint64_t(reg) * 4); }
inline void wr(Accel &a, uint32_t reg, uint32_t v) { a.io.regWrite(a.io.ctx, uint64_t(reg) * 4, v); }

// A card that left the bus reads as all ones, which this register (a place in the ring, or Nvidia's chip ID) never is.
inline bool lost(Accel &a) {
    if (!a.gone && rd(a, a.rptrReg) == 0xffffffffu) a.gone = true;
    return a.gone;
}

inline uint32_t fence_value(Accel &a) {
    if (a.hdpInvalidateReg) { // GFX11 on has none
        wr(a, a.hdpInvalidateReg, 1);
        (void)rd(a, a.hdpInvalidateReg);
    }
    return a.io.vramRead(a.io.ctx, a.fenceOffset);
}

// An Nvidia card's channels, as kernel/windfall_accel.cpp has them. The first one is everyone's, for SUBMIT; the others belong
// to one client each, which PUSHes.
inline uint64_t channel_at(const Accel &a, const Channel &c) { return uint64_t(&c - a.channels.channel) * a.channels.stride; }
// The firmware took it off the card after a fault. The first channel's loss ends everything instead.
inline bool channel_lost(Accel &a, const Channel &c) {
    const uint32_t v = a.io.vramRead(a.io.ctx, a.fenceOffset + channel_at(a, c) + WF_NV_LOST);
    if (v == 0xffffffffu) (void)lost(a);
    return v;
}
inline uint32_t channel_word(Accel &a, const Channel &c) { return a.io.vramRead(a.io.ctx, a.fenceOffset + channel_at(a, c)); }
inline uint32_t channel_fence(Accel &a, Channel &c) {
    if (c.stuck || channel_lost(a, c)) return c.seq; // nothing will come of what is left there
    const uint32_t now = channel_word(a, c), next = (now + 1) % WF_NV_RING_ENTRIES;
    // All before `next` is done, and it can't start any more
    if (now != c.seq && c.waits[next] && int32_t(c.number[next] - channel_word(a, *c.other)) > 0 && channel_lost(a, *c.other) && !a.gone)
        return c.stuck = true, c.seq;
    return now;
}
// A client's memory that the card may still use goes to a channel of its own that isn't done yet. False: there is none.
inline bool leave_to(Accel &a, const void *owner, Channel *c) {
    if (!c || c->client || c->base == c->seq) return false;
    wf_blocks_give(a.blocks, a.blockCount, owner, c);
    return true;
}
// Gives back the memory of clients that are gone once the card has finished their work. True while some is still waiting.
inline bool look_at_channels(Accel &a) {
    bool leftovers = false;
    for (uint32_t i = 1; a.ready && i < a.channels.count + a.channels.copies; ++i) {
        Channel &c = a.channels.channel[i];
        if (c.client || c.base == c.seq) continue;
        if (channel_fence(a, c) == c.seq) {
            c.base = c.seq;
            if (!leave_to(a, &c, const_cast<Channel *>(c.other))) wf_blocks_free(a.blocks, &a.blockCount, &c, 0, 1);
        }
        else leftovers = true;
    }
    return leftovers;
}

constexpr uint64_t kTopReserve = 16u << 20; // as kernel/windfall_accel.cpp: the VBIOS may keep the top for itself
inline Result alloc(Accel &a, const void *client, uint64_t bytes, uint64_t flags, uint64_t *offset) {
    if (!bytes || bytes > uint64_t(1) << 40) return kNoMemory;
    const uint64_t size = (bytes + 0xffff) & ~uint64_t(0xffff);
    const uint64_t vramEnd = uint64_t(a.vramMiB) << 20;
    const bool high = flags & WF_ALLOC_HIGH;
    uint64_t lo = high ? a.vramBytes : a.clientOffset;
    uint64_t hi = high ? (vramEnd > lo + kTopReserve ? vramEnd - kTopReserve : lo) : lo + a.clientBytes;
    if (flags & WF_ALLOC_HOST) lo = WF_HOST_OFFSET + a.hostTaken, hi = WF_HOST_OFFSET + a.hostBytes;
    const bool top = (flags & (WF_ALLOC_HIGH | WF_ALLOC_HOST | WF_ALLOC_TOP)) == WF_ALLOC_TOP;
    if (top) lo += wf_reserve(a.clientBytes);
    return wf_blocks_alloc(a.blocks, &a.blockCount, client, size, lo, hi, top, offset) ? kSuccess : kNoMemory;
}

inline Result handoff_nvidia(Accel &a, const uint64_t *in, uint32_t inputs) {
    if (inputs < 14 || (in[8] != WF_NV_CARD && in[8] != WF_NV_CARD_BLACKWELL)) return kUnsupported;
    if (!in[1]) { // windfall-nvidia stops the card, or it failed
        a.ready = false;
        return kSuccess;
    }
    if (!in[13] || in[13] > (1u << 20) || a.regsBytes <= WF_NV_DOORBELL) return kBadArgument;
    const uint64_t vram = in[13] << 20, bar = a.vramBytes < vram ? a.vramBytes : vram;
    const auto inside = [bar](uint64_t at, uint64_t bytes) { return bytes <= bar && at <= bar - bytes; };
    const uint32_t count = in[12] ? uint32_t(in[12]) : 1u, stride = uint32_t(in[12] >> 32);
    constexpr uint64_t kRing = WF_NV_PUSH + WF_NV_RING_ENTRIES * WF_NV_PUSH_SLOT;
    if (in[1] != 2 * WF_NV_RING_ENTRIES || in[2] >= WF_NV_RING_ENTRIES || !count || count > WF_NV_MAX_CHANNELS || in[11] > a.hostBytes)
        return kBadArgument;
    if (count > 1 && (stride < kRing || stride > (1u << 20) || stride & 3 || in[3] < in[0] || in[3] - in[0] > stride - WF_NV_LOST - 4))
        return kBadArgument;
    const uint32_t copies = inputs > 14 && count > 1 ? uint32_t(in[14]) : 0;
    if (copies > WF_NV_MAX_COPIES) return kBadArgument;
    const uint64_t more = uint64_t(count + copies - 1) * stride;
    if ((in[0] | in[3] | in[9]) & 3 || !inside(in[0], more + kRing) || !inside(in[3], more + WF_NV_LOST + 4) ||
        !inside(in[9], more + WF_NV_GP_PUT + 4) || !inside(in[6], in[7]))
        return kBadArgument;
    a.ready = false;
    a.rptrReg = 0; // the chip's ID, for lost()
    if (lost(a)) return kNotAttached;
    a.ringOffset = in[0], a.ringMask = WF_NV_RING_ENTRIES - 1, a.wptr = in[2];
    a.fenceOffset = in[3], a.seq = uint32_t(in[4]), a.fbMc = in[5];
    a.clientOffset = in[6], a.clientBytes = in[7];
    a.userdOffset = in[9], a.doorbell = uint32_t(in[10]), a.hostTaken = in[11];
    a.hdpFlushReg = a.hdpInvalidateReg = 0;
    a.vramMiB = uint32_t(in[13]), a.vramBytes = bar;
    a.blockCount = 0;
    a.io.vramWrite(a.io.ctx, a.fenceOffset, a.seq);
    a.channels = {};
    a.channels.count = count, a.channels.stride = stride, a.channels.copies = copies;
    a.copyDoorbell = copies ? uint32_t(in[14] >> 32) : 0;
    for (uint32_t i = 1; i < count + copies; ++i) { // where they stand
        Channel &c = a.channels.channel[i];
        c.put = a.io.vramRead(a.io.ctx, a.userdOffset + channel_at(a, c) + WF_NV_GP_PUT) % WF_NV_RING_ENTRIES;
        c.seq = c.base = channel_fence(a, c);
        c.after[c.seq % WF_NV_RING_ENTRIES] = uint16_t(c.put);
    }
    a.caps = (a.caps & ~(WF_CAP_CHANNELS | WF_CAP_COPY_CHANNELS | WF_CAP_NVIDIA_BLACKWELL)) | WF_CAP_NVIDIA | (count > 1 ? WF_CAP_CHANNELS : 0u) |
             (copies ? WF_CAP_COPY_CHANNELS : 0u) |
             (in[8] == WF_NV_CARD_BLACKWELL ? WF_CAP_NVIDIA_BLACKWELL : 0u);
    a.ready = true; // the card's DMA has been on since the driver opened it: its firmware needs it earlier
    return kSuccess;
}

inline Result handoff(Accel &a, const uint64_t *given, uint32_t inputs) {
    if (a.nvidia) return handoff_nvidia(a, given, inputs);
    const bool gfx8 = polaris(a.device);
    if (gfx8 ? inputs != 8 : inputs < 14 || given[8] < 10 || (given[8] > 12 && given[8] != WF_HANDOFF_NAVI33)) return kUnsupported;
    uint64_t in[14] = {};
    for (unsigned i = 0; i < (gfx8 ? 8u : 14u); ++i) in[i] = given[i];
    if (gfx8) in[8] = 8, in[9] = kRb0Rptr, in[10] = kRb0Wptr, in[11] = kHdpFlush, in[12] = kHdpDebug0, in[13] = rd(a, kConfigMemsize);
    const uint64_t dwords = in[1];
    for (unsigned i = 9; i <= 12; ++i)
        if (in[i] * 4 + 8 > a.regsBytes || in[i] >= 0xffff) return kBadArgument;
    if (!in[9] || !in[10] || !in[11] || !in[13] || in[13] > (1u << 20)) return kBadArgument;
    if (!dwords || dwords > (1u << 16) || (dwords & (dwords - 1)) || in[2] >= dwords) return kBadArgument;
    const uint64_t vram = in[13] << 20, bar = a.vramBytes < vram ? a.vramBytes : vram; // the BAR is a power of two
    const auto inside = [bar](uint64_t at, uint64_t bytes) { return bytes <= bar && at <= bar - bytes; };
    if (in[0] % 4 || in[3] % 4 || !inside(in[0], dwords * 4) || !inside(in[3], 4) || !inside(in[6], in[7]))
        return kBadArgument;
    if (gfx8 && a.hostBytes && in[5] < a.hostBus + a.hostBytes) return kBadArgument; // VRAM is above any host window
    a.ready = false;
    a.ringOffset = in[0], a.ringMask = uint32_t(dwords - 1), a.wptr = in[2];
    a.fenceOffset = in[3], a.seq = uint32_t(in[4]), a.fbMc = in[5];
    a.clientOffset = in[6], a.clientBytes = in[7];
    a.rptrReg = uint32_t(in[9]), a.wptrReg = uint32_t(in[10]);
    a.hdpFlushReg = uint32_t(in[11]), a.hdpInvalidateReg = uint32_t(in[12]);
    a.vramMiB = uint32_t(in[13]), a.vramBytes = bar;
    a.blockCount = 0; // a new GPU start: earlier allocations are gone
    if (!gfx8 && inputs >= 16 && given[15] && !(given[15] & 0xffff)) { // the firmware's memory: a block that nobody frees
        uint64_t at;
        if (given[14] > ~given[15] || !wf_blocks_alloc(a.blocks, &a.blockCount, &a, given[15], given[14], given[14] + given[15], 0, &at)) return kBadArgument;
    }
    a.caps = (a.caps & ~(WF_CAP_GFX10 | WF_CAP_GFX11 | WF_CAP_NAVI33 | WF_CAP_GFX12)) | (gfx8 ? 0u : WF_CAP_GFX10) |
             (in[8] == 11 ? WF_CAP_GFX11 : in[8] == WF_HANDOFF_NAVI33 ? WF_CAP_GFX11 | WF_CAP_NAVI33 : in[8] == 12 ? WF_CAP_GFX12 : 0u);
    if (lost(a)) return kNotAttached;
    if (gfx8) { // no page table: the AGP aperture shows the host window at its bus address, in units of 4 MiB
        if (a.hostBytes) {
            wr(a, kAgpBase, uint32_t(a.hostBus >> 22));
            wr(a, kAgpBot, uint32_t(a.hostBus >> 22));
            wr(a, kAgpTop, uint32_t((a.hostBus + a.hostBytes - 1) >> 22));
        }
        wr(a, kApertureLow, 0); // all 40 bits: what misses VRAM and the window goes to the scratch page, not to the Mac
        wr(a, kApertureHigh, 0x0fffffffu);
    }
    a.io.startDma(a.io.ctx);
    a.ready = true;
    return kSuccess;
}

// An entry of the ring that starts at the BAR offset `ring`
inline void put_entry(Accel &a, uint64_t ring, uint32_t index, uint64_t v) {
    a.io.vramWrite(a.io.ctx, ring + index * 8, uint32_t(v));
    a.io.vramWrite(a.io.ctx, ring + index * 8 + 4, uint32_t(v >> 32));
}
// Our own commands for that entry: a fence that stores value at the BAR offset `at`, or waits until it is there
inline void put_fence(Accel &a, uint64_t ring, uint32_t index, uint64_t at, uint32_t value, bool await = false) {
    const uint64_t slot = ring + WF_NV_PUSH + index * WF_NV_PUSH_SLOT;
    uint32_t fence[WF_NV_FENCE_DWORDS];
    (void)(await ? wf_nv_await : wf_nv_fence)(fence, a.fbMc + at, value);
    static_assert(WF_NV_AWAIT_DWORDS == WF_NV_FENCE_DWORDS);
    for (uint32_t i = 0; i < WF_NV_FENCE_DWORDS; ++i) a.io.vramWrite(a.io.ctx, slot + i * 4, fence[i]);
    put_entry(a, ring, index, wf_nv_entry(a.fbMc + slot, WF_NV_FENCE_DWORDS));
    (void)a.io.vramRead(a.io.ctx, slot); // a read pushes the writes ahead of it into VRAM, also the client's
}
inline void ring_goes_to(Accel &a, uint64_t userd, uint32_t put, uint32_t doorbell) {
    a.io.vramWrite(a.io.ctx, userd + WF_NV_GP_PUT, put);
    (void)a.io.vramRead(a.io.ctx, userd + WF_NV_GP_PUT);
    wr(a, WF_NV_DOORBELL / 4, doorbell);
}
inline Result submit_nvidia(Accel &a, const void *client, uint64_t commands, uint64_t dwords, uint64_t *seq) {
    if (!dwords || dwords > 0xfffff || commands & 3 || commands >> 40 || channel_of(a.channels, client)) return kBadArgument;
    // The channel doesn't report reliably how far it has read; the fences tell.
    if ((a.seq + 1 - a.io.vramRead(a.io.ctx, a.fenceOffset)) * 2 >= WF_NV_RING_ENTRIES) return lost(a) ? kNotAttached : kBusy;
    put_entry(a, a.ringOffset, uint32_t(a.wptr++ & a.ringMask), wf_nv_entry(commands, uint32_t(dwords)));
    put_fence(a, a.ringOffset, uint32_t(a.wptr++ & a.ringMask), a.fenceOffset, ++a.seq);
    ring_goes_to(a, a.userdOffset, uint32_t(a.wptr & a.ringMask), a.doorbell);
    *seq = a.seq;
    return kSuccess;
}
// A client's entries and a fence behind them, on a channel of its own that it gets here the first time. after: a sequence of its
// other channel to wait for, or 0. Only what is there already, so the two never wait for each other in a circle.
inline Result push(Accel &a, const void *client, const uint64_t *entries, uint64_t bytes, bool copies, uint32_t after, uint64_t *seq) {
    Channels &all = a.channels;
    const uint64_t count = bytes / 8;
    if (!entries || !count || bytes % 8 || count > WF_PUSH_MAX || !(a.caps & WF_CAP_CHANNELS)) return kBadArgument;
    for (uint32_t i = 0; i < count; ++i)
        if (!(entries[i] >> 42 & 0x1fffff) || entries[i] & (3ull << 40 | 3)) return kBadArgument; // not plain commands
    if (copies && !all.copies) return kBadArgument;
    const Channel *other = after ? channel_of(all, client, !copies) : nullptr;
    if (after && (!other || int32_t(other->base + after - other->seq) > 0)) return kBadArgument;
    if (other && (other->stuck || channel_lost(a, *other))) return a.gone ? kNotAttached : kNotReady;
    Channel *c = channel_of(all, client, copies);
    if (!c) {
        const uint32_t first = copies ? all.count : 1, end = copies ? all.count + all.copies : all.count;
        const bool busy = look_at_channels(a); // one may be free once what is left there has run
        for (uint32_t i = first; !c && i < end; ++i)
            if (!all.channel[i].client && all.channel[i].base == all.channel[i].seq && !all.channel[i].stuck && !channel_lost(a, all.channel[i])) c = &all.channel[i];
        if (!c) return a.gone ? kNotAttached : busy ? kBusy : kNoResources;
    }
    if (c->stuck || channel_lost(a, *c)) return a.gone ? kNotAttached : kNotReady;
    if (!channel_room(*c, channel_fence(a, *c), uint32_t(count) + 1 + !!other)) return c->stuck ? kNotReady : kBusy;
    if (!c->client) c->other = nullptr;
    c->client = client;
    const uint32_t mark = (c->seq + 1) % WF_NV_RING_ENTRIES;
    c->waits[mark] = other;
    if (other) c->other = other, c->number[mark] = other->base + after;
    const uint64_t at = channel_at(a, *c);
    const auto next = [c] { const uint32_t i = c->put; c->put = (i + 1) % WF_NV_RING_ENTRIES; return i; };
    if (other) put_fence(a, a.ringOffset + at, next(), a.fenceOffset + channel_at(a, *other), other->base + after, true);
    for (uint32_t i = 0; i < count; ++i) put_entry(a, a.ringOffset + at, next(), entries[i]);
    put_fence(a, a.ringOffset + at, next(), a.fenceOffset + at, ++c->seq);
    c->after[c->seq % WF_NV_RING_ENTRIES] = uint16_t(c->put);
    ring_goes_to(a, a.userdOffset + at, c->put, copies ? a.copyDoorbell + uint32_t(c - all.channel) - all.count : a.doorbell + uint32_t(c - all.channel));
    *seq = c->seq - c->base;
    return kSuccess;
}

// One INDIRECT_BUFFER and an end-of-pipe fence, padded to 8 dwords, as the kernel module's submit().
inline Result submit(Accel &a, uint64_t ib, uint64_t dwords, uint64_t *seq) {
    if (!dwords || dwords > 0xfffff || (ib & 3)) return kBadArgument;
    const uint32_t rptr = rd(a, a.rptrReg);
    if (rptr == 0xffffffffu) return a.gone = true, kNotAttached;
    const uint32_t used = uint32_t(a.wptr - rptr) & a.ringMask;
    if (a.ringMask - used < 32) return kBusy;
    const auto emit = [&a](uint32_t v) {
        a.io.vramWrite(a.io.ctx, a.ringOffset + uint64_t(uint32_t(a.wptr++) & a.ringMask) * 4, v);
    };
    const bool gfx10 = a.caps & WF_CAP_GFX10;
    uint32_t packet[WF10_PACKET_DWORDS];
    unsigned n = gfx10 ? wf10_acquire(packet, 1) : 0; // the CP reads IBs through L2, which may hold what was there before
    for (unsigned i = 0; i < n; ++i) emit(packet[i]);
    emit(3u << 30 | 2u << 16 | 0x3fu << 8); // INDIRECT_BUFFER
    emit(uint32_t(ib));
    emit(uint32_t(ib >> 32) & 0xffff);
    emit(uint32_t(dwords) | (gfx10 ? uint32_t(WF10_VMID) << 24 : 0u));
    *seq = ++a.seq;
    const uint64_t fence = a.fbMc + a.fenceOffset;
    if (gfx10) {
        n = (a.caps & WF_CAP_GFX12 ? wf12_release : wf10_release)(packet, WF10_CACHE_FLUSH_AND_INV_TS, 1, fence, a.seq);
        for (unsigned i = 0; i < n; ++i) emit(packet[i]);
    } else {
        emit(3u << 30 | 4u << 16 | 0x47u << 8); // EVENT_WRITE_EOP
        emit(kEopFlush);
        emit(uint32_t(fence));
        emit((uint32_t(fence >> 32) & 0xffff) | 1u << 29); // DATA_SEL 1: 32-bit value
        emit(a.seq);
        emit(0);
    }
    while (a.wptr & 7) emit(3u << 30 | 0x3fffu << 16 | 0x10u << 8); // NOP
    // The client wrote the IB, and we the ring, through the BAR: drain the HDP before the CP reads them.
    wr(a, a.hdpFlushReg, 1);
    (void)rd(a, a.hdpFlushReg);
    if (gfx10) {
        wr(a, a.wptrReg, uint32_t(a.wptr));
        wr(a, a.wptrReg + 1, uint32_t(a.wptr >> 32));
    } else {
        wr(a, a.wptrReg, uint32_t(a.wptr) & a.ringMask);
    }
    return kSuccess;
}

// This client's last submission that is done
inline uint32_t client_fence(Accel &a, const void *client, bool copies = false) {
    Channel *c = a.nvidia ? channel_of(a.channels, client, copies) : nullptr;
    if (copies && !c) return 0;
    return c ? channel_fence(a, *c) - c->base : fence_value(a); // PUSH counts for itself
}

// Without the lock, so that others submit meanwhile: it only reads, and a client's channel stays its own while it waits.
inline Result wait(Accel &a, const void *client, uint32_t seq, uint64_t timeoutUs, bool copies, uint64_t *last) {
    for (uint64_t waited = 0;;) {
        const uint32_t now = client_fence(a, client, copies);
        *last = now;
        if (a.gone || (now == 0xffffffffu && lost(a))) return kNotAttached;
        if (int32_t(now - seq) >= 0) return kSuccess;
        if (a.gone || !a.ready) return kNotAttached;
        if (waited >= timeoutUs) return kTimeout;
        const uint64_t step = waited < 2000 ? 50 : 1000;
        a.io.sleepUs(a.io.ctx, step);
        waited += step;
    }
}

// The card is about to lose its state: the Mac goes to sleep, or a reset follows. Clients get errors until the next HANDOFF.
inline void quiet(Accel &a) {
    a.io.lock(a.io.ctx);
    const bool ran = a.ready;
    a.ready = false;
    a.io.stopDma(a.io.ctx);
    a.io.unlock(a.io.ctx);
    if (ran) a.io.sleepUs(a.io.ctx, 5000); // a WAIT looks every millisecond, without the lock: none reads the card after this
}

inline Result reset(Accel &a, uint64_t how) {
    if (how < WF_RESET_STOP || how > WF_RESET_REPLUG) return kBadArgument;
    if (how == WF_RESET_RESTORE && a.ready) return kBusy; // without a STOP there is nothing to restore
    if (how != WF_RESET_RESTORE) quiet(a);
    a.io.lock(a.io.ctx);
    Result r = how == WF_RESET_STOP ? kSuccess : a.io.reset(a.io.ctx, how);
    if (!r && how == WF_RESET_REPLUG) a.gone = true; // this service's days are over
    else if (!r && how != WF_RESET_STOP) {
        a.gone = false; // it may have been silent until now
        if (a.nvidia) a.io.startDma(a.io.ctx); // its firmware needs that before HANDOFF
    }
    a.io.unlock(a.io.ctx);
    return r;
}

// The user client's external methods. outputs: the room in out, then the values written.
inline Result call(Accel &a, const void *client, uint64_t selector, const uint64_t *in, uint32_t inputs, uint64_t *out,
                   uint32_t *outputs, const void *data = nullptr, uint64_t dataBytes = 0) {
    struct Shape { uint8_t in, out; };
    Shape shape;
    switch (selector) {
    case WF_SEL_INFO: shape = {0, 7}; break;
    case WF_SEL_SUBMIT: shape = {2, 1}; break;
    case WF_SEL_WAIT: shape = {2, 1}; break;
    case WF_SEL_HANDOFF: shape = {8, 0}; break;
    case WF_SEL_ALLOC: shape = {1, 1}; break;
    case WF_SEL_FREE: shape = {1, 0}; break;
    case WF_SEL_IDS: shape = {0, 7}; break;
    case WF_SEL_HOST: shape = {0, 2}; break;
    case WF_SEL_RESET: shape = {1, 0}; break;
    case WF_SEL_PUSH:
        if (!a.nvidia) return kUnsupported;
        shape = {1, 1};
        break;
    default: return kUnsupported;
    }
    const uint32_t room = *outputs;
    if (inputs < shape.in || (shape.in && !in) || room < shape.out || (shape.out && !out)) return kBadArgument;
    *outputs = shape.out;
    if (selector == WF_SEL_RESET) return a.closed ? kNotAttached : reset(a, in[0]);
    if (a.gone) return kNotAttached;
    if (selector == WF_SEL_IDS) {
        const uint64_t ids[7] = {a.device, a.revision, a.subsystem & 0xffffu, a.subsystem >> 16, 0, // no ROM copy
                                 a.regsBytes, a.vramBytes};
        for (unsigned i = 0; i < 7; ++i) out[i] = ids[i];
        return kSuccess;
    }
    if (selector == WF_SEL_HOST) {
        if (!a.hostBytes) return kNotReady;
        out[0] = a.hostBus, out[1] = a.hostBytes;
        return kSuccess;
    }
    if (selector != WF_SEL_INFO && selector != WF_SEL_HANDOFF && !a.ready) return kNotReady;
    if (selector == WF_SEL_WAIT) return wait(a, client, uint32_t(in[0]), in[1], inputs > 2 && in[2] == WF_PUSH_COPY, out);
    a.io.lock(a.io.ctx);
    Result r = kSuccess;
    if (selector == WF_SEL_INFO) {
        const uint64_t info[10] = {a.ready && !a.nvidia, a.vramBytes, a.vramMiB, a.fbMc, a.clientOffset, a.clientBytes, // windfall_abi.h: WF_CAP_NVIDIA
                                  a.ready ? client_fence(a, client) : 0, WF_ABI_VERSION, a.ready ? a.caps : a.caps & ~WF_CAP_NVIDIA, a.work};
        *outputs = room >= 10 ? 10 : room >= 9 ? 9 : 7;
        for (unsigned i = 0; i < *outputs; ++i) out[i] = info[i];
    } else if (selector == WF_SEL_SUBMIT) {
        r = a.nvidia ? submit_nvidia(a, client, in[0], in[1], out) : submit(a, in[0], in[1], out);
        a.work += !r;
    } else if (selector == WF_SEL_PUSH) {
        r = in[0] > WF_PUSH_COPY || (inputs > 1 && in[1] >> 32) ? kBadArgument
            : push(a, client, static_cast<const uint64_t *>(data), dataBytes, in[0], inputs > 1 ? uint32_t(in[1]) : 0, out);
        a.work += !r;
    } else if (selector == WF_SEL_ALLOC) {
        (void)look_at_channels(a); // may free some
        r = alloc(a, client, in[0], inputs > 1 ? in[1] : 0, out);
    } else if (selector == WF_SEL_FREE) {
        wf_blocks_free(a.blocks, &a.blockCount, client, in[0], 0);
    } else {
        r = handoff(a, in, inputs);
    }
    a.io.unlock(a.io.ctx);
    return r;
}

inline void client_closed(Accel &a, const void *client) {
    a.io.lock(a.io.ctx);
    // The card may still write there: the memory is the channel's until that ends, then that of the other one
    Channel *c = channel_of(a.channels, client), *copies = channel_of(a.channels, client, true);
    if (c) c->client = nullptr;
    if (copies) copies->client = nullptr;
    if (c && copies) c->other = copies, copies->other = c;
    if (a.ready && !a.gone) (void)(leave_to(a, client, c) || leave_to(a, client, copies));
    (void)look_at_channels(a);
    wf_blocks_free(a.blocks, &a.blockCount, client, 0, 1);
    a.io.unlock(a.io.ctx);
}

constexpr uint64_t kHostPage = 4u << 20;
// The part of one DMA segment the card can map: 4 MiB pieces (Polaris' AGP aperture; soc15.hpp's fill_client_table
// takes 2 MiB pages) below 512 GiB. at: its offset in the segment. 0 bytes when nothing is left.
inline uint64_t host_window(uint64_t bus, uint64_t bytes, uint64_t &at) {
    constexpr uint64_t page = kHostPage, most = uint64_t(1) << 39;
    const uint64_t start = (bus + page - 1) & ~(page - 1), end = (bus + bytes) & ~(page - 1);
    if (!bus || end <= start || end > most) return 0;
    at = start - bus;
    return end - start;
}

} // namespace windfall::mac

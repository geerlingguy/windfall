// SPDX-License-Identifier: MIT
// WindfallAccelerator for a stock Mac: the part of the driver extension that needs no DriverKit, so that
// test_accel.cpp runs it against a made-up card. The same interface (windfall_abi.h) and the same ring code as
// kernel/windfall_accel.cpp, for the Navi cards only: no display, and nothing that takes physical addresses.
#pragma once
#include "windfall_abi.h"
#include "windfall_blocks.h"
#include "windfall_gfx10_pm4.h"

namespace windfall::mac {

using Result = int32_t; // IOReturn.h
constexpr Result kSuccess = 0, kNoMemory = Result(0xe00002bd),
                 kBadArgument = Result(0xe00002c2), kUnsupported = Result(0xe00002c7), kBusy = Result(0xe00002d5),
                 kTimeout = Result(0xe00002d6), kNotReady = Result(0xe00002d8), kNotAttached = Result(0xe00002d9);

// How the driver reaches the card. Offsets are in bytes.
struct Io {
    void *ctx;
    uint32_t (*regRead)(void *, uint64_t);
    void (*regWrite)(void *, uint64_t, uint32_t);
    uint32_t (*vramRead)(void *, uint64_t);
    void (*vramWrite)(void *, uint64_t, uint32_t);
    void (*startDma)(void *); // PCI bus mastering, off until the card's page table is there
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
    volatile bool ready, gone;      // gone: the card was unplugged
    uint64_t ringOffset, fenceOffset, fbMc, clientOffset, clientBytes, wptr;
    uint32_t ringMask, seq, rptrReg, wptrReg, hdpFlushReg, hdpInvalidateReg;
    uint32_t blockCount;
    wf_block blocks[WF_MAX_BLOCKS];
};

inline uint32_t rd(Accel &a, uint32_t reg) { return a.io.regRead(a.io.ctx, uint64_t(reg) * 4); }
inline void wr(Accel &a, uint32_t reg, uint32_t v) { a.io.regWrite(a.io.ctx, uint64_t(reg) * 4, v); }

// A card that left the bus reads as all ones, which this register (a place in the ring) never is.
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

constexpr uint64_t kTopReserve = 16u << 20; // as kernel/windfall_accel.cpp: the VBIOS may keep the top for itself
inline Result alloc(Accel &a, const void *client, uint64_t bytes, uint64_t flags, uint64_t *offset) {
    if (!bytes || bytes > uint64_t(1) << 40) return kNoMemory;
    const uint64_t size = (bytes + 0xffff) & ~uint64_t(0xffff);
    const uint64_t vramEnd = uint64_t(a.vramMiB) << 20;
    const bool high = flags & WF_ALLOC_HIGH;
    uint64_t lo = high ? a.vramBytes : a.clientOffset;
    uint64_t hi = high ? (vramEnd > lo + kTopReserve ? vramEnd - kTopReserve : lo) : lo + a.clientBytes;
    if (flags & WF_ALLOC_HOST) lo = WF_HOST_OFFSET, hi = WF_HOST_OFFSET + a.hostBytes;
    const bool top = (flags & (WF_ALLOC_HIGH | WF_ALLOC_HOST | WF_ALLOC_TOP)) == WF_ALLOC_TOP;
    if (top) lo += wf_reserve(a.clientBytes);
    return wf_blocks_alloc(a.blocks, &a.blockCount, client, size, lo, hi, top, offset) ? kSuccess : kNoMemory;
}

inline Result handoff(Accel &a, const uint64_t *in, uint32_t inputs) {
    if (inputs < 14 || in[8] < 10 || in[8] > 12) return kUnsupported; // Polaris needs the AGP aperture's registers
    const uint64_t dwords = in[1];
    for (unsigned i = 9; i <= 12; ++i)
        if (in[i] * 4 + 8 > a.regsBytes || in[i] >= 0xffff) return kBadArgument;
    if (!in[9] || !in[10] || !in[11] || !in[13] || in[13] > (1u << 20)) return kBadArgument;
    if (!dwords || dwords > (1u << 16) || (dwords & (dwords - 1)) || in[2] >= dwords) return kBadArgument;
    const uint64_t vram = in[13] << 20, bar = a.vramBytes < vram ? a.vramBytes : vram; // the BAR is a power of two
    const auto inside = [bar](uint64_t at, uint64_t bytes) { return bytes <= bar && at <= bar - bytes; };
    if (in[0] % 4 || in[3] % 4 || !inside(in[0], dwords * 4) || !inside(in[3], 4) || !inside(in[6], in[7]))
        return kBadArgument;
    a.ready = false;
    a.ringOffset = in[0], a.ringMask = uint32_t(dwords - 1), a.wptr = in[2];
    a.fenceOffset = in[3], a.seq = uint32_t(in[4]), a.fbMc = in[5];
    a.clientOffset = in[6], a.clientBytes = in[7];
    a.rptrReg = uint32_t(in[9]), a.wptrReg = uint32_t(in[10]);
    a.hdpFlushReg = uint32_t(in[11]), a.hdpInvalidateReg = uint32_t(in[12]);
    a.vramMiB = uint32_t(in[13]), a.vramBytes = bar;
    a.blockCount = 0; // a new GPU start: earlier allocations are gone
    a.caps = (a.caps & ~(WF_CAP_GFX10 | WF_CAP_GFX11 | WF_CAP_GFX12)) | WF_CAP_GFX10 |
             (in[8] == 11 ? WF_CAP_GFX11 : in[8] == 12 ? WF_CAP_GFX12 : 0u);
    if (lost(a)) return kNotAttached;
    a.io.startDma(a.io.ctx);
    a.ready = true;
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
    uint32_t packet[WF10_PACKET_DWORDS];
    unsigned n = wf10_acquire(packet, 1); // the CP reads IBs through L2, which may hold what was there before
    for (unsigned i = 0; i < n; ++i) emit(packet[i]);
    emit(3u << 30 | 2u << 16 | 0x3fu << 8); // INDIRECT_BUFFER
    emit(uint32_t(ib));
    emit(uint32_t(ib >> 32) & 0xffff);
    emit(uint32_t(dwords) | uint32_t(WF10_VMID) << 24);
    *seq = ++a.seq;
    n = (a.caps & WF_CAP_GFX12 ? wf12_release : wf10_release)(packet, WF10_CACHE_FLUSH_AND_INV_TS, 1,
                                                              a.fbMc + a.fenceOffset, a.seq);
    for (unsigned i = 0; i < n; ++i) emit(packet[i]);
    while (a.wptr & 7) emit(3u << 30 | 0x3fffu << 16 | 0x10u << 8); // NOP
    // The client wrote the IB, and we the ring, through the BAR: drain the HDP before the CP reads them.
    wr(a, a.hdpFlushReg, 1);
    (void)rd(a, a.hdpFlushReg);
    wr(a, a.wptrReg, uint32_t(a.wptr));
    wr(a, a.wptrReg + 1, uint32_t(a.wptr >> 32));
    return kSuccess;
}

// Without the lock: it only reads, and others submit meanwhile.
inline Result wait(Accel &a, uint32_t seq, uint64_t timeoutUs, uint64_t *last) {
    for (uint64_t waited = 0;;) {
        const uint32_t now = fence_value(a);
        *last = now;
        if (now == 0xffffffffu && lost(a)) return kNotAttached;
        if (int32_t(now - seq) >= 0) return kSuccess;
        if (a.gone || !a.ready) return kNotAttached;
        if (waited >= timeoutUs) return kTimeout;
        const uint64_t step = waited < 2000 ? 50 : 1000;
        a.io.sleepUs(a.io.ctx, step);
        waited += step;
    }
}

// The user client's external methods. outputs: the room in out, then the values written.
inline Result call(Accel &a, const void *client, uint64_t selector, const uint64_t *in, uint32_t inputs, uint64_t *out,
                   uint32_t *outputs) {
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
    default: return kUnsupported;
    }
    const uint32_t room = *outputs;
    if (inputs < shape.in || (shape.in && !in) || room < shape.out || (shape.out && !out)) return kBadArgument;
    *outputs = shape.out;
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
    if (selector == WF_SEL_WAIT) return wait(a, uint32_t(in[0]), in[1], out);
    a.io.lock(a.io.ctx);
    Result r = kSuccess;
    if (selector == WF_SEL_INFO) {
        const uint64_t info[9] = {a.ready, a.vramBytes, a.vramMiB, a.fbMc, a.clientOffset, a.clientBytes,
                                  a.ready ? fence_value(a) : 0, WF_ABI_VERSION, a.caps};
        *outputs = room >= 9 ? 9 : 7;
        for (unsigned i = 0; i < *outputs; ++i) out[i] = info[i];
    } else if (selector == WF_SEL_SUBMIT) {
        r = submit(a, in[0], in[1], out);
    } else if (selector == WF_SEL_ALLOC) {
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
    wf_blocks_free(a.blocks, &a.blockCount, client, 0, 1);
    a.io.unlock(a.io.ctx);
}

// The part of one DMA segment the card's page table can map (soc15.hpp's fill_client_table): whole 2 MiB pages below
// 512 GiB. at: its offset in the segment. 0 bytes when nothing is left.
inline uint64_t host_window(uint64_t bus, uint64_t bytes, uint64_t &at) {
    constexpr uint64_t page = 2u << 20, most = uint64_t(1) << 39;
    const uint64_t start = (bus + page - 1) & ~(page - 1), end = (bus + bytes) & ~(page - 1);
    if (!bus || end <= start || end > most) return 0;
    at = start - bus;
    return end - start;
}

} // namespace windfall::mac

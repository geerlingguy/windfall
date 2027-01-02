// SPDX-License-Identifier: MIT
// WindfallAccelerator for every Windfall host. Merged from pectin's
// kernel/windfall_accel.cpp (Pi 5, d3a6bc8) and macos-on-ampere's
// malum/malum-kext/polaris_accel.cpp (Altra, after PR #59); host-specific
// parts are behind WF_HOST_* (windfall_host.hpp).
#include "windfall_accel.hpp"
#include "windfall_abi.h"
#include "windfall_blocks.h"
#include "windfall_gfx10_pm4.h"
#define WF_NVIDIA (WF_HOST_CAPS & WF_CAP_IDS && WF_HOST_CAPS & WF_CAP_HOST_WINDOW && WF_HOST_CAPS & WF_CAP_TURNS) // what its code uses
#define WF_NVIDIA_SCREEN (WF_NVIDIA && WF_HOST_CAPS & WF_CAP_CURSOR_FLIP)
#if WF_NVIDIA
#include "windfall_channels.hpp"
#endif
#define WF_INTEL WF_NVIDIA // the same
#if WF_INTEL
#include "windfall_intel.h"
#endif
#if WF_HOST_CAPS & WF_CAP_TURNS
#include "windfall_queues.hpp"
#include "windfall_turns.hpp"
#endif

namespace windfall {
namespace {

// GFX8 register offsets (dword index) and packets, from amdgpu's VI headers
// (gfx_8_0_d.h, oss_3_0_d.h, vid.h); windfall-amdgpu's gfx8.cpp uses the same.
constexpr uint32_t kHdpDebug0 = 0xbcc;          // mmHDP_DEBUG0: invalidate the HDP read cache
constexpr uint32_t kHdpFlush = 0x1520;          // mmHDP_MEM_COHERENCY_FLUSH_CNTL
constexpr uint32_t kRb0Rptr = 0x21c0;           // mmCP_RB0_RPTR
constexpr uint32_t kRb0Wptr = 0x3045;           // mmCP_RB0_WPTR
#if WF_HOST_LATE_POST
constexpr uint32_t kConfigMemsize = 0x150a;     // mmCONFIG_MEMSIZE: VRAM MiB once posted
#endif
#if WF_HOST_PROGRAM_AGP
constexpr uint32_t kAgpTop = 0x80a, kAgpBot = 0x80b, kAgpBase = 0x80c; // mmMC_VM_AGP_*, as gfx8.cpp has them
constexpr uint32_t kApertureLow = 0x80d, kApertureHigh = 0x80e; // mmMC_VM_SYSTEM_APERTURE_LOW/HIGH_ADDR
#endif
constexpr uint32_t kIndirectBuffer = 0x3f, kEventWriteEop = 0x47, kNop = 0x10;
constexpr uint32_t packet3(uint32_t op, uint32_t count) { return 3u << 30 | (count & 0x3fffu) << 16 | op << 8; }
// gfx_v8_0_ring_emit_fence_gfx: flush and invalidate TC L1/L2, then write a
// 32-bit value at end of pipe.
constexpr uint32_t kEopFlush = 1u << 15 | 1u << 16 | 1u << 17 | 0x14u | 5u << 8;

#if WF_NVIDIA
constexpr IOReturn kIOReturnNoResources = static_cast<IOReturn>(0xe00002beU);
#endif
constexpr IOReturn kIOReturnTimeout = static_cast<IOReturn>(0xe00002d6U); // IOReturn.h
constexpr unsigned kSvcBytes = 0x400, kClientBytes = 0x200;
constexpr unsigned kClientRoot = 0x1f8; // after the IOUserClient fields
#if WF_HOST_CAPS & WF_CAP_TURNS
constexpr unsigned kClientQueue = 0x1f9; // 0: nothing submitted yet, 1 + its compute queue, or:
constexpr uint8_t kOnRing = 0xff;
#endif

#if WF_HOST_CAPS & WF_CAP_HOSTALLOC
// Host memory a client got with HOSTALLOC: contiguous RAM the GPU reaches at its PCIe bus
// address (on the Pi gfx-init maps the inbound window 1:1 with the AGP aperture).
struct Host {
    host::DmaRegion dma;
    const void *owner; // null: free slot
};
constexpr unsigned kMaxHosts = 16;
constexpr uint64_t kHostMax = 32u << 20;
#endif

struct Accel {
    CustomMetaClass svc, client;
    uint64_t *svcMethods, *clientMethods;
    void (*clientBaseDtor)(void *);
    IOLock *lock;
    MmioRegion regs, ring, fence;
    uint64_t vramCpu, vramBytes, fbMc, clientOffset, clientBytes;
    uint64_t ringOffset, fenceOffset;
    uint64_t wptr; // dwords written; GFX10's register counts on past the ring's end, GFX8's wraps
    uint32_t vramMiB, ringMask, seq;
    bool ready, gfx10;
    uint32_t rptrReg, wptrReg, hdpFlushReg, hdpInvalidateReg; // GFX8's until HANDOFF brings others
    uint32_t blockCount, caps;
    const void *hostCtx;
    void (*startDma)();
    wf_block *blocks; // WF_MAX_BLOCKS, sorted by offset
#if WF_HOST_CAPS & WF_CAP_TURNS
    Turns *turns;
    ComputeQueues *queues; // behind turns
    MmioRegion queueRam;
    uint64_t queueOffset;
#endif
#if WF_HOST_CAPS & WF_CAP_HOSTALLOC
    Host *hosts; // kMaxHosts
#endif
#if WF_HOST_CAPS & WF_CAP_IDS
    uint64_t regsCpu;
    uint32_t regsBytes, romBytes, subsystem;
    uint16_t device;
    uint8_t revision;
    IOMemoryDescriptor *rom;
#endif
#if WF_HOST_CAPS & WF_CAP_HOST_WINDOW
    uint64_t hostPa, hostBytes;
    uint64_t hostKept; // its last bytes, which no client gets
    uint64_t soundCpu; // its memory is kSoundBytes behind the host window
#if WF_HOST_PIECES
    const IOAddressRange *hostPieces;
    uint32_t hostPieceCount;
#endif
#endif
#if WF_NVIDIA
    MmioRegion userd;
    uint64_t userdOffset;
    uint32_t ringMapped, userdMapped; // bytes
    Channels *channels;
    uint64_t hostTaken; // the start of the host window is windfall-nvidia's
    uint32_t doorbell;
    bool stopped; // windfall-nvidia took the card back: nothing that waits will be done
#endif
#if WF_INTEL
    MmioRegion tail, sender; // the ring's in its context, and the queue for the GuC
    uint64_t tailOffset, senderOffset;
    uint32_t context, messages;
    MmioRegion contexts; // those of programs, as `channels`
    uint64_t contextsOffset;
    uint32_t contextsFirst, contextsGgtt, contextsMapped;
#endif
#if WF_HOST_CAPS & WF_CAP_VGA
    const void *vgaClient; // whose frames the host's second screen shows
#endif
#if WF_HOST_LATE_POST
    IOService *service, *nub;
#endif
#if WF_HOST_CAPS & WF_CAP_CURSOR_FLIP
    MmioRegion cursor;
    uint64_t cursorSum; // of the glyph in VRAM, so a move alone writes no pixels
    uint32_t dcnPipe;   // GFX10: 1 + the display pipe that is on, 0 until it is known
    uint32_t dcnScale;  // GFX10: display hub clocks per pixel, 16.16
    uint32_t dcnRate;   // GFX10: the mode's rate in mHz, 0 for 60 Hz
    volatile bool dcnHeld; // GFX10: windfall-amdgpu is changing the mode
#endif
#if WF_NVIDIA_SCREEN
    MmioRegion glyph; // SCREEN: windfall-nvidia drives the display, and asks for these
    uint64_t glyphOffset, glyphSum;
    volatile bool screenOn, pointerOn;
    volatile uint32_t screenSlot; // + 1
    volatile uint64_t pointerAt;  // x | y << 32
#endif
};
// The Pi kext's RW section is full: state lives on the heap, reached through
// the cloned method tables' unused type slot.
Accel *owner(const void *self) { return reinterpret_cast<Accel *>((*static_cast<const uint64_t *const *>(self))[-1]); }
uint8_t &is_root(void *self) { return static_cast<uint8_t *>(self)[kClientRoot]; }
#if WF_HOST_CAPS & WF_CAP_TURNS
uint8_t &queue_of(void *self) { return static_cast<uint8_t *>(self)[kClientQueue]; }
// The client's compute queue, or null, also for frame_done(), which has no client. A new HANDOFF may have brought fewer.
ComputeQueue *compute_queue(Accel *a, void *self) {
    if (!self) return nullptr;
    const uint8_t q = queue_of(self);
    return q && q <= a->queues->count ? &a->queues->queue[q - 1] : nullptr;
}
#endif

#if WF_NVIDIA
bool nvidia(const Accel *a) { return a->caps & WF_CAP_NVIDIA; }
#else
constexpr bool nvidia(const Accel *) { return false; }
#endif
#if WF_INTEL
bool intel(const Accel *a) { return a->caps & WF_CAP_INTEL; }
#else
constexpr bool intel(const Accel *) { return false; }
#endif

uint32_t rd(Accel *a, uint32_t reg) { return a->regs.rd32(reg * 4); }
void wr(Accel *a, uint32_t reg, uint32_t v) { a->regs.wr32(reg * 4, v); }
uint32_t fence_value(Accel *a, uint32_t at = 0) {
    if (a->hdpInvalidateReg) { // GFX11 and Nvidia have none
        wr(a, a->hdpInvalidateReg, 1);
        (void)rd(a, a->hdpInvalidateReg);
    }
    return a->fence.rd32(at);
}

OSObject *no_factory(const OSMetaClass *) { return nullptr; }
void permanent(void *) {}
const OSMetaClass *svc_meta(const void *self) { return owner(self)->svc.as_meta(); }
const OSMetaClass *client_meta(const void *self) { return owner(self)->client.as_meta(); }
void client_dtor_d1(void *self) {
    if (auto *base = owner(self)->clientBaseDtor) base(self);
}
void client_dtor_d0(void *self) {
    client_dtor_d1(self);
    kpi_IOFreeData(self, kClientBytes);
}
// VRAM the VBIOS may keep for itself at the top (ATOM firmware scratch).
constexpr uint64_t kTopReserve = 16u << 20;
// First fit in the client area, with WF_ALLOC_HIGH in the VRAM above the CPU's aperture (GPU-only), or with
// WF_ALLOC_HOST in the host window (offsets from WF_HOST_OFFSET); 64 KiB granules. WF_ALLOC_TOP: last fit in the
// client area, whose start it leaves to those who need 32-bit addresses.
IOReturn alloc(Accel *a, const void *client, uint64_t bytes, uint64_t flags, uint64_t *offset) {
    const uint64_t size = (bytes + 0xffff) & ~uint64_t(0xffff);
    const uint64_t vramEnd = uint64_t(a->vramMiB) << 20;
    const bool high = flags & WF_ALLOC_HIGH;
    uint64_t lo = high ? a->vramBytes : a->clientOffset;
    uint64_t hi = high ? (vramEnd > lo + kTopReserve ? vramEnd - kTopReserve : lo) : lo + a->clientBytes;
#if WF_HOST_CAPS & WF_CAP_HOST_WINDOW
    if (flags & WF_ALLOC_HOST) lo = WF_HOST_OFFSET, hi = WF_HOST_OFFSET + a->hostBytes - a->hostKept;
#endif
#if WF_NVIDIA
    if (flags & WF_ALLOC_HOST) lo += a->hostTaken;
#endif
    const bool top = (flags & (WF_ALLOC_HIGH | WF_ALLOC_HOST | WF_ALLOC_TOP)) == WF_ALLOC_TOP;
    if (top) lo += wf_reserve(a->clientBytes);
    return bytes && wf_blocks_alloc(a->blocks, &a->blockCount, client, size, lo, hi, top, offset) ? kIOReturnSuccess
                                                                                                  : kIOReturnNoMemory;
}
void release(Accel *a, const void *client, uint64_t offset, bool all) {
    wf_blocks_free(a->blocks, &a->blockCount, client, offset, all);
}

#if WF_HOST_CAPS & WF_CAP_HOSTALLOC
// The RAM is never given back: once a client has mapped it uncached, macOS
// reusing those pages hung the Pi (pectin round 26). A freed slot keeps its
// region for the next HOSTALLOC that fits, cleared first (no data between clients).
void host_free(Host &h) { h.owner = nullptr; }
// HOSTALLOC: out[0] GPU (bus) address, out[1] index (clientMemoryForType WF_MAP_HOSTALLOC + index maps it).
IOReturn host_alloc(Accel *a, const void *client, uint64_t bytes, uint64_t *out) {
    if (!a->hosts || !bytes || bytes > kHostMax) return kIOReturnBadArgument;
    const uint64_t size = (bytes + 0xffff) & ~uint64_t(0xffff);
    unsigned fresh = kMaxHosts, kept = kMaxHosts; // an empty slot, and the smallest kept region that fits
    for (unsigned i = 0; i < kMaxHosts; ++i) {
        const Host &h = a->hosts[i];
        if (h.owner) continue;
        if (!h.dma.desc) {
            if (fresh == kMaxHosts) fresh = i;
        } else if (h.dma.size_bytes >= size && (kept == kMaxHosts || h.dma.size_bytes < a->hosts[kept].dma.size_bytes)) {
            kept = i;
        }
    }
    // The 16 MiB one is for the Metal driver: a much smaller request takes it last
    const bool wasteful = kept == kMaxHosts || a->hosts[kept].dma.size_bytes >> 2 >= size;
    unsigned pick = kept;
    if (wasteful && fresh != kMaxHosts && a->hosts[fresh].dma.alloc(size, 0x10000)) pick = fresh; // zeroed
    if (pick == kMaxHosts) return kIOReturnNoMemory;
    Host &h = a->hosts[pick];
    if (pick != fresh) {
        void *p = kpi_IOBufferMemoryDescriptor_getBytesNoCopy(h.dma.desc);
        mem_zero(p, h.dma.size_bytes);
        host::clean_inv(p, h.dma.size_bytes);
    }
    h.owner = client;
    out[0] = host::bus_addr(h.dma.phys);
    out[1] = pick;
    return kIOReturnSuccess;
}
#endif

#if WF_HOST_CAPS & WF_CAP_TURNS
// The ring's own count of finished buffers, beside the fence word that windfall-amdgpu's tests used (a cache line on, in
// the same page): clients see tickets, which other clients' buffers may overtake.
constexpr uint32_t kTurnFence = 64;
constexpr uint32_t kFenceBytes = kTurnFence + 4;
#else
constexpr uint32_t kFenceBytes = 4;
#endif

#if WF_INTEL
uint32_t context_word(Accel *a, const Channel &c, uint32_t at) { return a->contexts.rd32(uint32_t(&c - a->channels->channel) * WF_XE_CONTEXT_BYTES + at); }
#endif
#if WF_NVIDIA
// The firmware took it off the card after a fault. The first channel's loss ends everything instead.
bool channel_lost(Accel *a, const Channel &c) {
    if (intel(a)) return context_word(a, c, WF_XE_CONTEXT_FENCE + WF_XE_LOST) == 1;
    return a->ring.rd32(uint32_t(a->fenceOffset - a->ringOffset) + uint32_t(&c - a->channels->channel) * a->channels->stride + WF_NV_LOST) == 1; // and nothing else: channel_seen()
}
uint32_t channel_word(Accel *a, const Channel &c) {
    if (intel(a)) return context_word(a, c, WF_XE_CONTEXT_FENCE);
    return a->ring.rd32(uint32_t(a->fenceOffset - a->ringOffset) + uint32_t(&c - a->channels->channel) * a->channels->stride);
}
uint32_t channel_fence(Accel *a, Channel &c) {
    if (channel_lost(a, c)) return c.seq; // nothing will come of what is left there
    return channel_seen(c, channel_word(a, c));
}
#endif

#if WF_HOST_CAPS & WF_CAP_TURNS
// Takes note of what the compute queues and an Nvidia card's channels have finished. True while memory of clients that are
// gone waits for that.
bool look_at_queues(Accel *a) {
    bool leftovers = false;
#if WF_NVIDIA
    for (uint32_t i = 1; a->ready && i < a->channels->count; ++i) {
        Channel &c = a->channels->channel[i];
        if (c.client || c.base == c.seq) continue;
        if (channel_fence(a, c) == c.seq) {
            c.base = c.seq;
            release(a, &c, 0, true);
        } else {
            leftovers = true;
        }
    }
#endif
    for (uint32_t i = 0; a->ready && i < a->queues->count; ++i) {
        ComputeQueue &q = a->queues->queue[i];
        if (!q.count) continue;
        if (queue_reached(q, a->queueRam.rd32(i * WF_QUEUE_BYTES + WF_QUEUE_FENCE))) release(a, &q, 0, true);
        leftovers = leftovers || q.leftovers;
    }
    return leftovers;
}
#endif

IOReturn client_close(void *self) {
    Accel *a = owner(self);
#if WF_HOST_CAPS & WF_CAP_SCANOUT_FLIP
    host::scanout_release(a->hostCtx, reinterpret_cast<uintptr_t>(self));
#endif
    kpi_IOLockLock(a->lock);
#if WF_HOST_CAPS & WF_CAP_TURNS
    turn_drop(*a->turns, self);
    if (ComputeQueue *q = compute_queue(a, self)) {
        (void)look_at_queues(a);
        if (queue_leave(*q, self)) { // the card still writes there: the memory is the queue's until that ends
            wf_blocks_give(a->blocks, a->blockCount, self, q);
            host::wake(a->lock, a->turns);
        }
        queue_of(self) = kOnRing;
    }
#endif
#if WF_NVIDIA
    if (Channel *c = channel_of(*a->channels, self)) { // the same with a channel of its own
        c->client = nullptr;
        if (a->ready && c->base != c->seq) {
            wf_blocks_give(a->blocks, a->blockCount, self, c);
            host::wake(a->lock, a->turns);
        }
    }
#endif
    release(a, self, 0, true);
#if WF_HOST_CAPS & WF_CAP_HOSTALLOC
    for (unsigned i = 0; a->hosts && i < kMaxHosts; ++i)
        if (a->hosts[i].owner == self) host_free(a->hosts[i]);
#endif
    kpi_IOLockUnlock(a->lock);
#if WF_HOST_CAPS & WF_CAP_VGA
    if (a->vgaClient == self) { // its frames' memory goes to others now
        uint64_t held;
        a->vgaClient = nullptr;
        host::vga_frame(a->hostPa, a->hostBytes, 0, 0, 0, 0, 0, a, held);
    }
#endif
    kpi_IOService_terminate(static_cast<IOService *>(self), 0);
    return kIOReturnSuccess;
}

constexpr IOOptionBits kMapWriteCombine = 0x400u; // IOTypes.h
#if WF_HOST_CAPS & (WF_CAP_HOST_WINDOW | WF_CAP_HOSTALLOC)
constexpr IOOptionBits kMapDefault = 0;
#endif
#if WF_HOST_CAPS & (WF_CAP_IDS | WF_CAP_HOST_WINDOW)
constexpr IOOptionBits kMapInhibit = 0x100u;
#endif
IOReturn client_memory(void *self, uint32_t type, IOOptionBits *options, IOMemoryDescriptor **memory) {
    Accel *a = owner(self);
    if (!memory) return kIOReturnBadArgument;
    const bool cached = type & WF_MAP_CACHED; // host memory only
    type &= ~WF_MAP_CACHED;
    uint64_t phys = a->vramCpu, bytes = a->vramBytes;
    IOOptionBits cache = kMapWriteCombine;
    if (type == WF_MAP_VRAM) {
        if (cached) return kIOReturnBadArgument;
#if WF_HOST_CAPS & WF_CAP_IDS
    } else if (type == WF_MAP_REGS && !cached) {
        if (!is_root(self)) return kIOReturnNotPrivileged;
        phys = a->regsCpu, bytes = a->regsBytes, cache = kMapInhibit;
    } else if (type == WF_MAP_ROM && !cached) {
        if (!a->rom) return kIOReturnNotReady;
        kpi_OSObject_retain(reinterpret_cast<const OSObject *>(a->rom)); // the caller releases it
        *memory = a->rom;
        return kIOReturnSuccess;
#endif
#if WF_HOST_CAPS & WF_CAP_HOST_WINDOW
    } else if (type == WF_MAP_HOST_WINDOW) {
        if (!a->hostBytes) return kIOReturnNotReady;
#if WF_HOST_PIECES
        *memory = kpi_IOMemoryDescriptor_withAddressRanges(a->hostPieces, a->hostPieceCount, kIODirectionInOut, nullptr);
        if (*memory && options) *options = cached ? kMapDefault : kMapWriteCombine;
        return *memory ? kIOReturnSuccess : kIOReturnNoMemory;
#else
        phys = a->hostPa, bytes = a->hostBytes;
        // Altra: write-back, from pmap-io-ranges; the GPU's DMA snoops (macos-on-ampere boot 23).
        cache = (cached || (WF_HOST_CAPS & WF_CAP_COHERENT)) ? kMapDefault : kMapWriteCombine;
    } else if (type == WF_MAP_SOUND || type == WF_MAP_SOUND_MEMORY) {
        if (!is_root(self)) return kIOReturnNotPrivileged;
        if (!a->soundCpu) return kIOReturnNotReady;
        if (type == WF_MAP_SOUND) {
            if (cached) return kIOReturnBadArgument;
            phys = a->soundCpu, bytes = kSoundRegs, cache = kMapInhibit;
        } else {
            phys = a->hostPa + a->hostBytes, bytes = kSoundBytes;
            cache = (cached || (WF_HOST_CAPS & WF_CAP_COHERENT)) ? kMapDefault : kMapWriteCombine;
        }
#endif
#endif
#if WF_HOST_CAPS & WF_CAP_HOSTALLOC
    } else if (type >= WF_MAP_HOSTALLOC && type < WF_MAP_HOSTALLOC + kMaxHosts) {
        if (!a->hosts || a->hosts[type - WF_MAP_HOSTALLOC].owner != self) return kIOReturnBadArgument;
        const Host &h = a->hosts[type - WF_MAP_HOSTALLOC];
        phys = h.dma.phys, bytes = h.dma.size_bytes;
        cache = cached ? kMapDefault : kMapWriteCombine; // cached: the client cleans and invalidates
#endif
    } else {
        return kIOReturnBadArgument;
    }
    auto *md = kpi_IOMemoryDescriptor_withPhysicalAddress(phys, bytes, kIODirectionInOut);
    if (!md) return kIOReturnNoMemory;
    *memory = md;
    if (options) *options = cache;
    return kIOReturnSuccess;
}

bool map(Accel *a, MmioRegion &r, uint64_t &mapped, uint64_t offset, uint32_t bytes) {
    if (offset + bytes > a->vramBytes || (offset & 3)) return false;
    if (r.valid() && mapped == offset) return true;
    if (!r.map(a->vramCpu + offset, bytes)) return false;
    mapped = offset;
    return true;
}

// What System Information and clients read as the card's memory.
void set_vram_size(Accel *a, uint32_t mib) {
    if (mib == a->vramMiB) return;
    a->vramMiB = mib;
#if WF_HOST_LATE_POST
    kpi_IORegistryEntry_setPropU64(a->nub, "VRAM,totalMB", mib, 32);
    kpi_IORegistryEntry_setPropU64(a->service, "VRAM,totalMB", mib, 32);
#endif
}

#if WF_NVIDIA
bool map_nvidia(Accel *a, const uint64_t *in, uint64_t &ringBytes) {
    const uint64_t bytes = in[13] << 20;
    if (!in[13] || in[13] > (1u << 20) || !in[1] || in[11] > a->hostBytes || a->regsBytes <= WF_NV_DOORBELL) return false;
    if (a->vramBytes > bytes) a->vramBytes = bytes;
    if (in[6] > a->vramBytes || in[7] > a->vramBytes - in[6]) return false;
    const uint32_t count = in[12] ? uint32_t(in[12]) : 1u, stride = uint32_t(in[12] >> 32);
    if (count > WF_NV_MAX_CHANNELS || (count > 1 && (stride < ringBytes || stride > (1u << 20) || (stride & 3) ||
                                                     in[3] < in[0] || in[3] - in[0] > stride - 4)))
        return false;
    const uint32_t more = (count - 1) * stride;
    if (count > 1) ringBytes = uint64_t(count) * stride;
    // map() goes by the offset alone, and what an earlier windfall-nvidia handed over may have been smaller
    if (ringBytes > a->ringMapped) a->ringOffset = ~0ull;
    if (more + 0x200 > a->userdMapped) a->userdOffset = ~0ull;
    if (in[1] != 2 * WF_NV_RING_ENTRIES || !map(a, a->userd, a->userdOffset, in[9], more + 0x200)) return false;
    if (a->userdMapped < more + 0x200) a->userdMapped = more + 0x200;
    mem_zero(a->channels, sizeof(Channels));
    a->channels->count = count, a->channels->stride = stride;
    return true;
}

// Where the channels stand, once their rings are mapped
void begin_channels(Accel *a) {
    for (uint32_t i = 1; i < a->channels->count; ++i) {
        Channel &c = a->channels->channel[i];
        c.put = a->userd.rd32(i * a->channels->stride + WF_NV_GP_PUT) % WF_NV_RING_ENTRIES;
        c.seq = c.base = c.seen = channel_word(a, c);
        c.after[c.seq % WF_NV_RING_ENTRIES] = uint16_t(c.put);
    }
}
#endif

#if WF_INTEL
bool map_intel(Accel *a, const uint64_t *in, uint32_t inputs) {
    const uint64_t bytes = in[13] << 20;
    if (!in[13] || in[13] > (1u << 20) || in[1] != WF_XE_RING_BYTES / 4 || in[2] % WF_XE_JOB_DWORDS || in[11] > a->hostBytes || a->regsBytes <= WF_XE_NOTIFY)
        return false;
    if (a->vramBytes > bytes) a->vramBytes = bytes;
    if (in[6] > a->vramBytes || in[7] > a->vramBytes - in[6]) return false;
    mem_zero(a->channels, sizeof(Channels));
    const uint32_t count = inputs >= 16 ? uint32_t(in[15] & 0xff) : 0, all = count * WF_XE_CONTEXT_BYTES;
    if (count) {
        if (count > WF_XE_MAX_CONTEXTS) return false;
        if (all > a->contextsMapped) a->contextsOffset = ~0ull; // map() goes by the offset alone
        if (!map(a, a->contexts, a->contextsOffset, in[14], all)) return false;
        if (all > a->contextsMapped) a->contextsMapped = all;
        a->contextsFirst = uint32_t(in[15] >> 8 & 0xffff), a->contextsGgtt = uint32_t(in[15] >> 32);
        a->channels->count = count;
        for (uint32_t i = 1; i < count; ++i) {
            Channel &c = a->channels->channel[i];
            c.put = a->contexts.rd32(i * WF_XE_CONTEXT_BYTES + WF_XE_CONTEXT_TAIL) / (WF_XE_JOB_DWORDS * 4) % WF_XE_JOBS;
            c.seq = c.base = c.seen = context_word(a, c, WF_XE_CONTEXT_FENCE);
        }
    }
    return map(a, a->tail, a->tailOffset, in[9], 4) && map(a, a->sender, a->senderOffset, in[10], WF_XE_SEND_QUEUE + WF_XE_SEND_DWORDS * 4);
}
#endif

constexpr uint32_t kNaviCaps = WF_CAP_GFX10 | WF_CAP_GFX10_1 | WF_CAP_GFX11 | WF_CAP_NAVI33 | WF_CAP_GFX12;
IOReturn handoff(Accel *a, const uint64_t *in, uint32_t inputs) {
    const uint64_t dwords = in[1];
    uint64_t ringBytes = dwords * 4;
#if WF_NVIDIA
    const bool nv = inputs >= 14 && (in[8] == WF_NV_CARD || in[8] == WF_NV_CARD_BLACKWELL);
    if (nv && !dwords) { // windfall-nvidia stops the card, or it failed
        a->ready = false;
        a->stopped = true;
        return kIOReturnSuccess;
    }
    if (nv) ringBytes = WF_NV_PUSH + WF_NV_RING_ENTRIES * WF_NV_PUSH_SLOT;
#endif
#if WF_INTEL
    const bool xe = inputs >= 14 && in[8] == WF_XE_CARD;
    if (xe && !dwords) { // windfall-intel stops the card, or it failed
        a->ready = false;
        a->stopped = true;
        return kIOReturnSuccess;
    }
#endif
    const bool gfx10 = inputs >= 14 && ((in[8] >= 10 && in[8] <= 12) || in[8] == WF_HANDOFF_GFX10_1 || in[8] == WF_HANDOFF_NAVI33);
    const uint32_t newer = !gfx10 ? 0u : in[8] == 11 ? WF_CAP_GFX11 : in[8] == 12 ? WF_CAP_GFX12 :
                           in[8] == WF_HANDOFF_GFX10_1 ? WF_CAP_GFX10_1 :
                           in[8] == WF_HANDOFF_NAVI33 ? WF_CAP_GFX11 | WF_CAP_NAVI33 : 0u;
    if (gfx10) {
        for (unsigned i = 9; i <= 12; ++i)
            if (in[i] >= 0xffff) return kIOReturnBadArgument; // 256 KiB: the smallest register BAR of these cards
        if (!in[13] || in[13] > (1u << 20)) return kIOReturnBadArgument;
    }
    if (!dwords || dwords > (1u << 16) || (dwords & (dwords - 1)) || in[2] >= dwords) return kIOReturnBadArgument;
    a->ready = false;
#if WF_NVIDIA
    if (nv && !map_nvidia(a, in, ringBytes)) return kIOReturnBadArgument;
#endif
#if WF_INTEL
    if (xe && !map_intel(a, in, inputs)) return kIOReturnBadArgument;
    if (ringBytes > a->ringMapped) a->ringOffset = ~0ull; // map() goes by the offset alone
#endif
    if (!map(a, a->ring, a->ringOffset, in[0], uint32_t(ringBytes)) || !map(a, a->fence, a->fenceOffset, in[3], kFenceBytes))
        return kIOReturnBadArgument;
#if WF_NVIDIA
    if (a->ringMapped < ringBytes) a->ringMapped = uint32_t(ringBytes);
#endif
    a->ringMask = uint32_t(dwords - 1);
    a->wptr = in[2];
    a->seq = uint32_t(in[4]);
    a->fbMc = in[5];
    a->clientOffset = in[6];
    a->clientBytes = in[7];
    a->blockCount = 0; // a new GPU start: earlier allocations are gone
#if WF_HOST_CAPS & WF_CAP_TURNS
    const bool off = a->turns->off;
    mem_zero(a->turns, sizeof(Turns)); // and so is what waited
    a->turns->off = off;
    a->fence.wr32(kTurnFence, 0);
    (void)a->fence.rd32(kTurnFence);
    ComputeQueues &c = *a->queues;
    mem_zero(&c, sizeof c);
    const uint64_t queues = gfx10 && inputs >= 16 ? in[15] : 0;
    const uint32_t count = queues & 0xff, kick = queues >> 8 & 0xff;
    if (count && count <= WF_QUEUES_MAX && (kick == WF_KICK_POLL || kick == WF_KICK_REGISTER) &&
        (queues >> 16 & 0xffffff) < 0xffff && queues >> 40 < 0xffff &&
        map(a, a->queueRam, a->queueOffset, in[14], count * WF_QUEUE_BYTES)) {
        c.count = count, c.kick = kick, c.a = queues >> 16 & 0xffffff, c.b = uint32_t(queues >> 40);
        for (uint32_t i = 0; i < count; ++i) {
            c.queue[i].wptr = a->queueRam.rd32(i * WF_QUEUE_BYTES + WF_QUEUE_WPTR);
            c.queue[i].position = a->queueRam.rd32(i * WF_QUEUE_BYTES + WF_QUEUE_FENCE);
        }
    }
    a->caps = (a->caps & ~WF_CAP_QUEUES) | (c.count ? WF_CAP_QUEUES : 0u);
#endif
    a->gfx10 = gfx10;
#if WF_NVIDIA
    a->caps = (a->caps & ~(WF_CAP_NVIDIA | WF_CAP_NVIDIA_BLACKWELL | WF_CAP_CHANNELS)) | (nv ? WF_CAP_NVIDIA : 0u);
#if WF_INTEL
    if (!nv && !xe) a->channels->count = 0;
#else
    if (!nv) a->channels->count = 0;
#endif
    a->hostTaken = nv ? in[11] : 0;
    a->stopped = false;
    if (nv) { // the firmware set up everything else
        a->caps &= ~kNaviCaps;
        if (in[8] == WF_NV_CARD_BLACKWELL) a->caps |= WF_CAP_NVIDIA_BLACKWELL;
        a->ringMask = WF_NV_RING_ENTRIES - 1;
        a->doorbell = uint32_t(in[10]);
        a->hdpFlushReg = a->hdpInvalidateReg = 0;
#if WF_NVIDIA_SCREEN
        a->screenOn = false;
#endif
        begin_channels(a);
        if (a->channels->count > 1) a->caps |= WF_CAP_CHANNELS;
        set_vram_size(a, uint32_t(in[13]));
        a->ready = true;
        return kIOReturnSuccess;
    }
#endif
#if WF_INTEL
    a->caps = (a->caps & ~WF_CAP_INTEL) | (xe ? WF_CAP_INTEL : 0u);
    if (xe) {
        a->caps &= ~kNaviCaps;
        a->hostTaken = in[11];
        a->context = uint32_t(in[12]);
        if (a->channels->count > 1) a->caps |= WF_CAP_CHANNELS;
        a->messages = 0;
        a->hdpFlushReg = a->hdpInvalidateReg = 0;
        set_vram_size(a, uint32_t(in[13]));
        a->ready = true;
        return kIOReturnSuccess;
    }
#endif
#if WF_HOST_CAPS & WF_CAP_CURSOR_FLIP
    a->dcnPipe = a->dcnRate = 0;
    a->dcnHeld = false;
#endif
    a->caps = (a->caps & ~kNaviCaps) | (gfx10 ? WF_CAP_GFX10 : 0u) | newer;
    a->rptrReg = gfx10 ? uint32_t(in[9]) : kRb0Rptr;
    a->wptrReg = gfx10 ? uint32_t(in[10]) : kRb0Wptr;
    a->hdpFlushReg = gfx10 ? uint32_t(in[11]) : kHdpFlush;
    a->hdpInvalidateReg = gfx10 ? uint32_t(in[12]) : kHdpDebug0;
    if (gfx10) { // windfall-amdgpu built its page table; none of the registers below exist there
        const uint64_t bytes = in[13] << 20;
        if (a->vramBytes > bytes) a->vramBytes = bytes; // the BAR is the next power of two
        set_vram_size(a, uint32_t(in[13]));
#if WF_HOST_CAPS & WF_CAP_HOST_WINDOW
        if (a->startDma) a->startDma();
#endif
        a->ready = true;
        return kIOReturnSuccess;
    }
#if WF_HOST_PROGRAM_AGP
    if (a->hostBytes) {
        // GPU address = host physical address in the window (address - BOT + BASE, 4 MiB units). The system
        // aperture must cover it as well as VRAM, or the writes go nowhere (macos-on-ampere boot 22).
        wr(a, kAgpBase, uint32_t(a->hostPa >> 22));
        wr(a, kAgpBot, uint32_t(a->hostPa >> 22));
        wr(a, kAgpTop, uint32_t((a->hostPa + a->hostBytes - 1) >> 22));
    }
    // VMID 0 has no page table: an access outside the system aperture goes out as a raw bus address and never
    // completes, hanging the GPU (boots 27-28). Spanning all 40 bits sends every miss of VRAM and the window to
    // the scratch page (MC_VM_SYSTEM_APERTURE_DEFAULT_ADDR) instead (boot 29).
    wr(a, kApertureLow, 0);
    wr(a, kApertureHigh, 0x0fffffffu);
#endif
#if WF_HOST_LATE_POST
    // The card may have been posted after publish(): CONFIG_MEMSIZE is valid now.
    const uint32_t mib = rd(a, kConfigMemsize);
    if (mib && mib != 0xffffffffu) set_vram_size(a, mib);
#endif
    a->ready = true;
    return kIOReturnSuccess;
}

// The client wrote the IB through the BAR: drain the HDP before the CP reads it.
void drain_hdp(Accel *a) {
    if (!a->hdpFlushReg) return;
    wr(a, a->hdpFlushReg, 1);
    (void)rd(a, a->hdpFlushReg);
}

template <class E> void emit_navi(const Accel *a, E &emit, uint64_t ib, uint32_t control, uint64_t fence, uint32_t value) {
    uint32_t p[WF10_PACKET_DWORDS];
    unsigned n = wf10_acquire(p, 1); // the CP reads IBs through L2, which may hold what was at this address before (navi-si-2)
    for (unsigned i = 0; i < n; ++i) emit(p[i]);
    emit(packet3(kIndirectBuffer, 2));
    emit(uint32_t(ib));
    emit(uint32_t(ib >> 32) & 0xffff);
    emit(control | uint32_t(WF10_VMID) << 24);
    n = (a->caps & WF_CAP_GFX12 ? wf12_release : wf10_release)(p, WF10_CACHE_FLUSH_AND_INV_TS, 1, fence, value);
    for (unsigned i = 0; i < n; ++i) emit(p[i]);
}

#if WF_NVIDIA
// An entry of the ring whose own part of VRAM starts `ring` bytes into the mapping
void put_entry(Accel *a, uint32_t ring, uint32_t index, uint64_t v) {
    a->ring.wr32(ring + index * 8, uint32_t(v));
    a->ring.wr32(ring + index * 8 + 4, uint32_t(v >> 32));
}
// The kernel's own commands for that entry: a fence that stores value at the aperture offset `at`
void put_fence(Accel *a, uint32_t ring, uint32_t index, uint64_t at, uint32_t value) {
    const uint32_t slot = ring + WF_NV_PUSH + index * WF_NV_PUSH_SLOT;
    uint32_t fence[WF_NV_FENCE_DWORDS];
    (void)wf_nv_fence(fence, a->fbMc + at, value);
    for (uint32_t i = 0; i < WF_NV_FENCE_DWORDS; ++i) a->ring.wr32(slot + i * 4, fence[i]);
    put_entry(a, ring, index, wf_nv_entry(a->fbMc + a->ringOffset + slot, WF_NV_FENCE_DWORDS));
    (void)a->ring.rd32(slot); // reads push writes ahead of them into VRAM, also the client's
}
void ring_goes_to(Accel *a, uint32_t userd, uint32_t put, uint32_t doorbell) {
    a->userd.wr32(userd + WF_NV_GP_PUT, put);
    (void)a->userd.rd32(userd + WF_NV_GP_PUT);
    wr(a, WF_NV_DOORBELL / 4, doorbell);
}

// Two entries in the ring: the client's commands, and a fence of the kernel's own behind them. Busy: the ring is full.
IOReturn emit_nvidia(Accel *a, uint64_t commands, uint32_t dwords, uint64_t at, uint32_t value) {
    // The channel doesn't report reliably how far it has read; `value` counts the fences.
    if ((value - fence_value(a, uint32_t(at - a->fenceOffset))) * 2 >= WF_NV_RING_ENTRIES) return kIOReturnBusy;
    put_entry(a, 0, uint32_t(a->wptr++ & a->ringMask), wf_nv_entry(commands, dwords));
    put_fence(a, 0, uint32_t(a->wptr++ & a->ringMask), at, value);
    ring_goes_to(a, 0, uint32_t(a->wptr & a->ringMask), a->doorbell);
    return kIOReturnSuccess;
}

// PUSH: a client's entries and a fence behind them, on a channel of its own that it gets here the first time.
IOReturn push(Accel *a, const void *client, const uint64_t *entries, uint32_t count, uint64_t *seq) {
    Channels &all = *a->channels;
    if (!entries || !count || count > WF_PUSH_MAX || !(a->caps & WF_CAP_CHANNELS)) return kIOReturnBadArgument;
    for (uint32_t i = 0; i < count; ++i)
        if (!(entries[i] >> 42 & 0x1fffff) || entries[i] & (3ull << 40 | 3)) return kIOReturnBadArgument; // not plain commands
    Channel *c = channel_of(all, client);
    if (!c) {
        const bool busy = look_at_queues(a); // one may be free once what is left there has run
        for (uint32_t i = 1; !c && i < all.count; ++i)
            if (!all.channel[i].client && all.channel[i].base == all.channel[i].seq && !channel_lost(a, all.channel[i])) c = &all.channel[i];
        if (!c) return busy ? kIOReturnBusy : kIOReturnNoResources;
    }
    if (channel_lost(a, *c)) return kIOReturnNotReady;
    if (!channel_room(*c, channel_fence(a, *c), count + 1)) return kIOReturnBusy;
    c->client = client;
    const uint32_t index = uint32_t(c - all.channel), at = index * all.stride;
    const auto next = [c] { const uint32_t i = c->put; c->put = (i + 1) % WF_NV_RING_ENTRIES; return i; };
    for (uint32_t i = 0; i < count; ++i) put_entry(a, at, next(), entries[i]);
    put_fence(a, at, next(), a->fenceOffset + at, ++c->seq);
    c->after[c->seq % WF_NV_RING_ENTRIES] = uint16_t(c->put);
    ring_goes_to(a, at, c->put, a->doorbell + index);
    *seq = c->seq - c->base;
    return kIOReturnSuccess;
}
#endif

#if WF_INTEL
// Where the next message for the GuC goes, which then has to be told of a longer ring. Busy: it doesn't read what it gets.
IOReturn message_place(Accel *a, uint32_t &place) {
    constexpr uint32_t n = WF_XE_SCHEDULE_DWORDS, room = WF_XE_SEND_DWORDS;
    const uint32_t tail = a->sender.rd32(WF_XE_SEND_TAIL), head = a->sender.rd32(WF_XE_SEND_HEAD);
    if (tail >= room || head >= room || a->sender.rd32(WF_XE_SEND_STATE)) return kIOReturnNotReady;
    const uint32_t skip = tail + n > room ? room - tail : 0; // a message doesn't go around the end
    if ((head + room - tail - 1) % room < n + skip) return kIOReturnBusy;
    for (uint32_t i = 0; i < skip; ++i) a->sender.wr32(WF_XE_SEND_QUEUE + (tail + i) * 4, 0);
    place = skip ? 0 : tail;
    return kIOReturnSuccess;
}
void schedule(Accel *a, uint32_t place, uint32_t context) {
    uint32_t m[WF_XE_SCHEDULE_DWORDS];
    wf_xe_message(m, a->messages++, WF_XE_SCHEDULE, 1);
    m[WF_XE_MESSAGE_DWORDS] = context;
    for (uint32_t i = 0; i < WF_XE_SCHEDULE_DWORDS; ++i) a->sender.wr32(WF_XE_SEND_QUEUE + (place + i) * 4, m[i]);
    (void)a->sender.rd32(WF_XE_SEND_QUEUE + place * 4); // all of it is there before the tail moves
    a->sender.wr32(WF_XE_SEND_TAIL, (place + WF_XE_SCHEDULE_DWORDS) % WF_XE_SEND_DWORDS);
    (void)a->sender.rd32(WF_XE_SEND_TAIL);
    wr(a, WF_XE_NOTIFY / 4, 0);
}

// The client's commands and a fence behind them, in a slot of the ring. Busy: the ring is full.
IOReturn emit_intel(Accel *a, uint64_t batch, uint64_t at, uint32_t value) {
    if (value - fence_value(a, uint32_t(at - a->fenceOffset)) >= WF_XE_JOBS) return kIOReturnBusy; // one slot stays free
    uint32_t place;
    if (const IOReturn r = message_place(a, place)) return r; // before the card can see the job
    const uint32_t slot = uint32_t(a->wptr & a->ringMask);
    uint32_t job[WF_XE_JOB_DWORDS];
    const uint32_t n = wf_xe_job(job, 1, 0, batch, 0, a->fbMc + at, value); // these never draw
    for (uint32_t i = 0; i < WF_XE_JOB_DWORDS; ++i) a->ring.wr32((slot + i) * 4, i < n ? job[i] : 0); // 0 does nothing
    (void)a->ring.rd32(slot * 4); // reads push writes ahead of them into VRAM, also the client's
    a->wptr += WF_XE_JOB_DWORDS;
    a->tail.wr32(0, uint32_t(a->wptr & a->ringMask) * 4);
    (void)a->tail.rd32(0);
    schedule(a, place, a->context);
    return kIOReturnSuccess;
}

// PUSH: a client's commands in a context of its own, which it gets here the first time; or only that context's page table
IOReturn push_context(Accel *a, const void *client, const uint64_t *batch, uint64_t *out) {
    Channels &all = *a->channels;
    if (!(a->caps & WF_CAP_CHANNELS)) return kIOReturnBadArgument;
    Channel *c = channel_of(all, client);
    if (!c) {
        const bool busy = look_at_queues(a); // one may be free once what is left there has run
        for (uint32_t i = 1; !c && i < all.count; ++i)
            if (!all.channel[i].client && all.channel[i].base == all.channel[i].seq && !channel_lost(a, all.channel[i])) c = &all.channel[i];
        if (!c) return busy ? kIOReturnBusy : kIOReturnNoResources;
        const uint32_t root = uint32_t(c - all.channel) * WF_XE_CONTEXT_BYTES + WF_XE_CONTEXT_ROOT;
        for (uint32_t i = 0; i < 4096; i += 4) a->contexts.wr32(root + i, 0); // the last client's memory is out of reach
        c->client = client;
        c->base = c->seq; // it counts its own
    }
    const uint32_t index = uint32_t(c - all.channel), at = index * WF_XE_CONTEXT_BYTES;
    if (!batch) return *out = a->contextsOffset + at + WF_XE_CONTEXT_ROOT, kIOReturnSuccess;
    if (*batch & 3 || *batch >> 48) return kIOReturnBadArgument;
    if (channel_lost(a, *c)) return kIOReturnNotReady;
    if (c->seq - channel_fence(a, *c) >= WF_XE_JOBS - 1) return kIOReturnBusy; // one slot stays free
    uint32_t place;
    if (const IOReturn r = message_place(a, place)) return r;
    uint32_t job[WF_XE_JOB_DWORDS];
    const uint32_t slot = at + c->put * WF_XE_JOB_DWORDS * 4, n = wf_xe_job(job, 0, 1, *batch, 0, a->contextsGgtt + at + WF_XE_CONTEXT_FENCE, ++c->seq);
    for (uint32_t i = 0; i < WF_XE_JOB_DWORDS; ++i) a->contexts.wr32(slot + i * 4, i < n ? job[i] : 0);
    (void)a->contexts.rd32(slot); // reads push writes ahead of them into VRAM, also the client's
    c->put = (c->put + 1) % WF_XE_JOBS;
    a->contexts.wr32(at + WF_XE_CONTEXT_TAIL, c->put * WF_XE_JOB_DWORDS * 4);
    (void)a->contexts.rd32(at + WF_XE_CONTEXT_TAIL);
    schedule(a, place, a->contextsFirst + index);
    *out = c->seq - c->base;
    return kIOReturnSuccess;
}

// PUSH: another context's ring, which windfall-intel wrote to itself
IOReturn push_intel(Accel *a, uint64_t context) {
    uint32_t place;
    if (!context || context == a->context || context > 0xffff) return kIOReturnBadArgument;
    if (const IOReturn r = message_place(a, place)) return r;
    schedule(a, place, uint32_t(context));
    return kIOReturnSuccess;
}
#endif

// One INDIRECT_BUFFER and an end-of-pipe fence, padded to 8 dwords as amdgpu does. The fence stores `value` at the
// aperture offset `at`. Busy: the ring is full.
IOReturn emit_ib(Accel *a, uint64_t ib, uint32_t dwords, uint64_t at, uint32_t value) {
#if WF_NVIDIA
    if (nvidia(a)) return emit_nvidia(a, ib, dwords, at, value);
#endif
#if WF_INTEL
    if (intel(a)) return emit_intel(a, ib, at, value);
#endif
    const uint32_t used = uint32_t(a->wptr - rd(a, a->rptrReg)) & a->ringMask;
    if (a->ringMask - used < 32) return kIOReturnBusy;
    auto emit = [a](uint32_t v) { a->ring.wr32(uint32_t(a->wptr++ & a->ringMask) * 4, v); };
    const uint64_t fence = a->fbMc + at;
    if (a->gfx10) {
        emit_navi(a, emit, ib, dwords, fence, value);
    } else {
        emit(packet3(kIndirectBuffer, 2));
        emit(uint32_t(ib));
        emit(uint32_t(ib >> 32) & 0xffff);
        emit(dwords); // VMID 0
        emit(packet3(kEventWriteEop, 4));
        emit(kEopFlush);
        emit(uint32_t(fence));
        emit((uint32_t(fence >> 32) & 0xffff) | 1u << 29); // DATA_SEL 1: 32-bit value
        emit(value);
        emit(0);
    }
    while (a->wptr & 7) emit(packet3(kNop, 0x3fff));
    drain_hdp(a);
    if (a->gfx10) {
        wr(a, a->wptrReg, uint32_t(a->wptr));
        wr(a, a->wptrReg + 1, uint32_t(a->wptr >> 32));
    } else {
        wr(a, a->wptrReg, uint32_t(a->wptr & a->ringMask));
    }
    return kIOReturnSuccess;
}

#if WF_HOST_CAPS & WF_CAP_TURNS
// Takes note of what the card has finished and gives it what may go next. Holds the lock; true while something is held.
bool take_turns(Accel *a) {
    Turns &t = *a->turns;
    if (!a->ready || (!t.runs && !t.held)) return false;
    const uint64_t now = host::now_us();
    if (t.runs) turn_reached(t, fence_value(a, kTurnFence), now);
    while (TurnQueue *q = turn_next(t, now)) {
        const TurnJob &j = q->held[q->head];
        if (emit_ib(a, j.ib, j.dwords, a->fenceOffset + kTurnFence, t.position + 1)) break;
        turn_started(t, *q, now);
    }
    return t.held != 0;
}

// Nothing interrupts the CPU when a buffer ends, so this thread looks while something is held. A client that waits looks too.
void turns_thread(void *ctx) {
    auto *a = static_cast<Accel *>(ctx);
    host::polling_thread();
    kpi_IOLockLock(a->lock);
    for (;;) {
        const bool leftovers = look_at_queues(a);
        host::sleep(a->lock, a->turns, take_turns(a) ? 100 : leftovers ? 10000 : 0);
    }
}

// Straight into the client's compute queue. Busy: too much of it is there already.
IOReturn emit_compute(Accel *a, ComputeQueue &q, const void *client, uint64_t ib, uint32_t dwords, uint32_t ticket) {
    if (q.count == kQueueJobs) (void)look_at_queues(a);
    if (q.count == kQueueJobs) return kIOReturnBusy;
    constexpr uint32_t kValid = 1u << 23; // INDIRECT_BUFFER_VALID (gfx_v12_0_ring_emit_ib_compute)
    const ComputeQueues &c = *a->queues;
    const uint32_t index = uint32_t(&q - c.queue), at = index * WF_QUEUE_BYTES;
    auto emit = [&](uint32_t v) { a->queueRam.wr32(at + uint32_t(q.wptr++ % WF_QUEUE_DWORDS) * 4, v); };
    queue_add(q, client, ticket);
    emit_navi(a, emit, ib, dwords | kValid, a->fbMc + a->queueOffset + at + WF_QUEUE_FENCE, q.position);
    while (q.wptr & 7) emit(packet3(kNop, 0x3fff));
    a->queueRam.wr32(at + WF_QUEUE_WPTR, uint32_t(q.wptr));
    a->queueRam.wr32(at + WF_QUEUE_WPTR + 4, uint32_t(q.wptr >> 32));
    drain_hdp(a);
    if (c.kick == WF_KICK_POLL) {
        wr(a, c.a, 1u << index);
    } else {
        wr(a, c.b, WF_QUEUE_SELECT(index));
        wr(a, c.a, uint32_t(q.wptr));
        wr(a, c.a + 1, uint32_t(q.wptr >> 32));
        wr(a, c.b, 0);
    }
    return kIOReturnSuccess;
}

// The newest submission up to which all of this client's are done.
uint32_t client_done(Accel *a, void *client) {
#if WF_NVIDIA
    if (Channel *c = channel_of(*a->channels, client)) return channel_fence(a, *c) - c->base;
#endif
    const ComputeQueue *q = compute_queue(a, client);
    return q ? queue_done(*q, client, a->seq) : turn_done(*a->turns, client, a->seq);
}

// A client's ticket is done when its buffer has run. *last: every submission of this client's up to it is done.
bool ticket_done(Accel *a, void *client, uint32_t ticket, uint64_t *last) {
    kpi_IOLockLock(a->lock);
    (void)look_at_queues(a);
#if WF_NVIDIA
#if WF_HOST_CAPS & WF_CAP_VGA
    const void *who = client ? client : a->vgaClient; // frame_done() asks for the client whose frames the second screen shows
#else
    const void *who = client;
#endif
    if (Channel *c = channel_of(*a->channels, who)) { // PUSH counts for itself
        const uint32_t reached = channel_fence(a, *c) - c->base;
        *last = reached;
        kpi_IOLockUnlock(a->lock);
        return !turn_after(ticket, reached);
    }
#endif
    const bool held = take_turns(a);
    const Turns &t = *a->turns;
    const bool done = !turn_after(ticket, a->seq) && !turn_pending(t, ticket) && !queue_pending(*a->queues, ticket);
    uint32_t upTo = client_done(a, client);
    if (done ? turn_after(ticket, upTo) : !turn_after(ticket, upTo)) upTo = done ? ticket : ticket - 1; // another client's
    *last = upTo;
    if (held) host::wake(a->lock, a->turns);
    kpi_IOLockUnlock(a->lock);
    return done;
}
#else
bool ticket_done(Accel *a, void *, uint32_t ticket, uint64_t *last) {
    *last = fence_value(a);
    return int32_t(uint32_t(*last) - ticket) >= 0;
}
#endif

uint32_t next_seq(const Accel *a) { return a->seq + 1 ? a->seq + 1 : 1; } // 0 is no submission to clients

IOReturn submit(Accel *a, [[maybe_unused]] void *client, uint64_t ib, uint64_t dwords, [[maybe_unused]] uint64_t flags,
                uint64_t *seq) {
    if (!dwords || dwords > 0xfffff || (ib & 3)) return kIOReturnBadArgument;
#if WF_NVIDIA
    if (channel_of(*a->channels, client)) return kIOReturnBadArgument;
#endif
#if WF_HOST_CAPS & WF_CAP_TURNS
    uint8_t &where = queue_of(client);
    if (!where || (where != kOnRing && where > a->queues->count)) // for good: a client's submissions run in order
        where = flags & WF_SUBMIT_COMPUTE && a->queues->count ? uint8_t(1 + queue_pick(*a->queues)) : kOnRing;
    if (ComputeQueue *q = compute_queue(a, client)) {
        if (const IOReturn r = emit_compute(a, *q, client, ib, uint32_t(dwords), next_seq(a))) return r;
        *seq = a->seq = next_seq(a);
        return kIOReturnSuccess;
    }
    const bool urgent = flags & WF_SUBMIT_URGENT && is_root(client);
    if (!turn_add(*a->turns, client, {ib, host::now_us(), uint32_t(dwords), next_seq(a)}, urgent)) {
        (void)take_turns(a);
        return kIOReturnBusy;
    }
    *seq = a->seq = next_seq(a);
    if (take_turns(a)) host::wake(a->lock, a->turns);
#else
    if (const IOReturn r = emit_ib(a, ib, uint32_t(dwords), a->fenceOffset, next_seq(a))) return r;
    *seq = a->seq = next_seq(a);
#endif
    return kIOReturnSuccess;
}

// The newest submission that is done, of this client's or, for one without any on the card, of anyone's.
uint64_t last_fence(Accel *a, [[maybe_unused]] void *client) {
#if WF_HOST_CAPS & WF_CAP_TURNS
    (void)look_at_queues(a);
    (void)take_turns(a);
    return client_done(a, client);
#else
    return fence_value(a);
#endif
}

IOReturn wait(Accel *a, void *client, uint32_t seq, uint64_t timeoutUs, uint64_t *last) {
    for (uint64_t waited = 0;; waited += 50) {
#if WF_NVIDIA
        if (a->stopped) return kIOReturnNotReady;
#endif
        if (ticket_done(a, client, seq, last)) return kIOReturnSuccess;
        if (waited >= timeoutUs) return kIOReturnTimeout;
        if (waited < 2000) kpi_IODelay(50);
        else {
            kpi_IOSleep(1);
            waited += 950;
        }
    }
}

#if WF_HOST_CAPS & (WF_CAP_MIRROR | WF_CAP_CURSOR_FLIP)
// Writes through the BAR wait in the HDP until this; the display engine reads VRAM behind it.
void flush_hdp(void *ctx) {
    auto *a = static_cast<Accel *>(ctx);
    drain_hdp(a);
}
// The renderer's three scanout buffers (MALUM_GPU_SCANOUT=16), below the cursor: 8 MiB apart, or 32 for Navi 22's 4K.
constexpr uint64_t kScanoutOffset = 16u << 20;
uint64_t scanout_slot_bytes(const Accel *a) { return a->gfx10 ? 32u << 20 : 8u << 20; }
#endif

// Inputs and outputs per selector (windfall_abi.h); INFO may return 9.
constexpr uint8_t kIn[WF_SEL_COUNT] = {0, 2, 2, 8, 1, 1, 0, 4, 0, 1, 1, 0, 1, 4, 1, 1, 1};
constexpr uint8_t kOut[WF_SEL_COUNT] = {7, 1, 1, 0, 1, 0, 7, 0, 2, 2, 0, 4, 2, 1, 10, 1, 3};
constexpr uint32_t kSelMask = 0x3fu | (WF_HOST_CAPS & WF_CAP_IDS ? 1u << WF_SEL_IDS : 0) |
                              (WF_HOST_CAPS & WF_CAP_MIRROR ? 1u << WF_SEL_MIRROR : 0) |
                              (WF_HOST_CAPS & WF_CAP_HOST_WINDOW ? 1u << WF_SEL_HOST : 0) |
                              (WF_HOST_CAPS & WF_CAP_HOSTALLOC ? 3u << WF_SEL_HOSTALLOC : 0) |
                              (WF_HOST_CAPS & WF_CAP_SCANOUT ? 1u << WF_SEL_SCANOUT : 0) |
                              (WF_HOST_CAPS & WF_CAP_DISPLAY ? 1u << WF_SEL_DISPLAY : 0) |
                              (WF_HOST_CAPS & WF_CAP_VGA ? 1u << WF_SEL_VGA : 0) |
                              (WF_HOST_CAPS & WF_CAP_TURNS ? 1u << WF_SEL_TURNS : 0) |
                              (WF_NVIDIA ? 1u << WF_SEL_PUSH : 0) | (WF_NVIDIA_SCREEN ? 1u << WF_SEL_SCREEN : 0);

IOReturn client_method(void *self, uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *,
                       OSObject *, void *) {
    Accel *a = owner(self);
    if (!args || selector >= WF_SEL_COUNT || !(kSelMask >> selector & 1)) return kIOReturnBadArgument;
    if (args->scalarInputCount < kIn[selector] ||
        (kOut[selector] && (!args->scalarOutput || args->scalarOutputCount < kOut[selector])))
        return kIOReturnBadArgument;
    const uint64_t *in = args->scalarInput;
    uint64_t *out = args->scalarOutput;
    constexpr uint32_t kRootOnly = 1u << WF_SEL_HANDOFF | 1u << WF_SEL_MIRROR | 1u << WF_SEL_SCANOUT | 1u << WF_SEL_DISPLAY |
                                   1u << WF_SEL_VGA | 1u << WF_SEL_TURNS | 1u << WF_SEL_SCREEN;
    if (kRootOnly >> selector & 1 && !is_root(self))
        return kIOReturnNotPrivileged;
    if (selector == WF_SEL_MIRROR && (!(a->caps & WF_CAP_MIRROR) || ((nvidia(a) || intel(a)) && in[1]))) return kIOReturnBadArgument;
#if WF_HOST_CAPS & WF_CAP_SCANOUT
    if (selector == WF_SEL_SCANOUT) { // the host's scanout, for a mirror that reads it over PCIe
        host::ScanoutView v{};
#if WF_HOST_CAPS & WF_CAP_DISPLAYS
        const bool one = args->scalarInputCount > 1 && in[0] == WF_SCANOUT_VIEW; // of several displays
        if (one && (!(a->caps & WF_CAP_DISPLAYS) || in[1] >= host::displays(a->hostCtx))) return kIOReturnBadArgument;
#else
        constexpr bool one = false;
#endif
#if WF_HOST_CAPS & WF_CAP_SCANOUT_FLIP
        if (args->scalarInputCount && !one) { // a mirror that writes back: the host's hidden buffer
            const auto client = reinterpret_cast<uintptr_t>(self);
#if WF_HOST_CAPS & WF_CAP_DISPLAYS
            const uint32_t at = in[0] == WF_SCANOUT_TARGET ? 1 : 2; // the display's number, if there is one
            const uint64_t which = args->scalarInputCount > at && a->caps & WF_CAP_DISPLAYS ? in[at] : 0;
            if (which && which >= host::displays_in_ram(a->hostCtx)) return kIOReturnBadArgument;
            const auto flip = [&](uint32_t index) { return which ? host::display_flip(a->hostCtx, uint32_t(which), client, index) : host::scanout_flip(a->hostCtx, client, index); };
            const auto target = [&] { return which ? host::display_target(a->hostCtx, uint32_t(which), client, v) : host::scanout_target(a->hostCtx, client, v); };
#else
            const auto flip = [&](uint32_t index) { return host::scanout_flip(a->hostCtx, client, index); };
            const auto target = [&] { return host::scanout_target(a->hostCtx, client, v); };
#endif
            if (in[0] == WF_SCANOUT_RELEASE) {
                host::scanout_release(a->hostCtx, client);
            } else if (in[0] == WF_SCANOUT_FLIP && args->scalarInputCount > 1 && in[1] < 2) {
                if (!flip(uint32_t(in[1]))) return kIOReturnError;
            } else if (in[0] == WF_SCANOUT_TARGET) {
                if (const IOReturn r = target()) return r;
            } else {
                return kIOReturnBadArgument;
            }
            out[0] = v.phys ? host::bus_addr(v.phys) : 0, out[1] = v.width | uint64_t(v.height) << 32;
            out[2] = v.pitch, out[3] = v.flip;
#if WF_HOST_CAPS & WF_CAP_DISPLAYS
            if (a->caps & WF_CAP_DISPLAYS && args->scalarOutputCount >= 5) return out[4] = v.swap, args->scalarOutputCount = 5, kIOReturnSuccess;
#endif
            args->scalarOutputCount = 4;
            return kIOReturnSuccess;
        }
#elif WF_HOST_CAPS & WF_CAP_DISPLAYS
#error "WF_CAP_DISPLAYS needs WF_CAP_SCANOUT_FLIP: the card writes to the host's own ports"
#endif
#if WF_HOST_CAPS & WF_CAP_DISPLAYS
        if (one ? !host::display_view(a->hostCtx, uint32_t(in[1]), v) : !host::scanout_view(a->hostCtx, v)) return kIOReturnNotReady;
#else
        if (one || !host::scanout_view(a->hostCtx, v)) return kIOReturnNotReady;
#endif
        out[0] = v.phys ? host::bus_addr(v.phys) : 0, out[1] = v.width | uint64_t(v.height) << 32, out[2] = v.pitch, out[3] = v.flip;
#if WF_HOST_CAPS & WF_CAP_DISPLAYS
        if (one && host::display_off(a->hostCtx, uint32_t(in[1]))) out[3] |= WF_SCANOUT_OFF;
#endif
        if (args->scalarOutputCount >= 7) { // and the hardware cursor
            out[4] = v.cursor ? host::bus_addr(v.cursor) : 0;
            out[5] = uint32_t(v.cursor_x) | uint64_t(uint32_t(v.cursor_y)) << 32;
            out[6] = v.cursor_w | uint64_t(v.cursor_h) << 16 | uint64_t(v.cursor_pitch) << 32;
            if (args->scalarOutputCount >= 8) { // and its newest swap
                out[7] = v.swap;
                args->scalarOutputCount = 8;
            } else {
                args->scalarOutputCount = 7;
            }
        } else {
            args->scalarOutputCount = 4;
        }
        return kIOReturnSuccess;
    }
#endif
    const uint32_t outCapacity = args->scalarOutputCount; // INFO answers 9 values to a caller with room for them
    args->scalarOutputCount = kOut[selector];
#if WF_HOST_CAPS & WF_CAP_MIRROR
    if (selector == WF_SEL_MIRROR) {
        // The display needs no ring: windfall-amdgpu modeset programs it from user space.
        uint64_t offset = in[0];
        const uint64_t width = in[1], height = in[2], pitch = in[3];
        // After GPU direct the CRTC may be on any scanout buffer; mirror() shows the first, so copy there.
        const uint64_t slot = scanout_slot_bytes(a);
        if (offset > kScanoutOffset && offset < kScanoutOffset + 3 * slot && (offset - kScanoutOffset) % slot == 0)
            offset = kScanoutOffset;
        if (width && (offset % 8 || pitch % 8 || width > pitch / 4 || height > 4096 ||
                      offset + pitch * height > a->vramBytes))
            return kIOReturnBadArgument;
        return host::mirror(width ? a->vramCpu + offset : 0, uint32_t(width), uint32_t(height), uint32_t(pitch),
                            flush_hdp, a)
                   ? kIOReturnSuccess
                   : kIOReturnNoMemory;
    }
#endif
#if WF_HOST_CAPS & WF_CAP_DISPLAY
    if (selector == WF_SEL_DISPLAY) {
        if (!(a->caps & WF_CAP_DISPLAY)) return kIOReturnBadArgument;
        out[0] = out[1] = 0;
        if (in[0] == WF_DISPLAY_MODES) {
            const auto *d = static_cast<const wf_display *>(args->structureInput);
            if (!d || args->structureInputSize != sizeof(wf_display) || !d->count || d->count > WF_DISPLAY_MAX_MODES)
                return kIOReturnBadArgument;
            for (uint32_t i = 0; i < d->count; ++i) {
                const wf_mode &m = d->modes[i];
                if (m.clock < 25000u || m.hdisplay < 640u || m.hdisplay > 4096u || m.vdisplay < 480u || m.vdisplay > 4096u ||
                    m.htotal <= m.hsync_end || m.hsync_end <= m.hsync_start || m.hsync_start < m.hdisplay ||
                    m.vtotal <= m.vsync_end || m.vsync_end <= m.vsync_start || m.vsync_start < m.vdisplay)
                    return kIOReturnBadArgument;
            }
#if WF_HOST_CAPS & WF_CAP_CURSOR_FLIP
            a->dcnHeld = false; // of a windfall-amdgpu that ended in a mode change
#endif
#if WF_HOST_CAPS & WF_CAP_DISPLAYS
            if (a->caps & WF_CAP_DISPLAYS) {
                const uint64_t display = args->scalarInputCount > 1 ? in[1] : 0;
                if (display >= host::displays(a->hostCtx)) return kIOReturnBadArgument;
                host::display_monitor(a->hostCtx, uint32_t(display), d);
                return kIOReturnSuccess;
            }
#endif
            host::display_modes(a->hostCtx, *d);
#if WF_HOST_CAPS & WF_CAP_DISPLAYS
        } else if (in[0] == WF_DISPLAY_GONE && a->caps & WF_CAP_DISPLAYS && args->scalarInputCount > 1 && in[1] < host::displays(a->hostCtx)) {
            host::display_monitor(a->hostCtx, uint32_t(in[1]), nullptr);
        } else if (in[0] == WF_DISPLAY_COUNT && a->caps & WF_CAP_DISPLAYS) {
            out[0] = host::displays(a->hostCtx), out[1] = host::displays_in_ram(a->hostCtx);
#endif
#if WF_HOST_CAPS & WF_CAP_CURSOR_FLIP
        } else if (in[0] == WF_DISPLAY_WANTED) {
            uint32_t index = 0, w = 0, h = 0;
            out[0] = host::display_wanted(index, w, h);
            out[1] = (index & 0xffffu) | uint64_t(w & 0xffffu) << 16 | uint64_t(h) << 32;
        } else if (in[0] == WF_DISPLAY_HOLD) {
            a->dcnHeld = true;
        } else if (in[0] == WF_DISPLAY_SHOWN && args->scalarInputCount > 1 && in[1] <= 1000000u) {
            a->dcnRate = uint32_t(in[1]);
            a->dcnPipe = 0;
            a->dcnHeld = false;
            host::display_shown();
#endif
        } else {
            return kIOReturnBadArgument;
        }
        return kIOReturnSuccess;
    }
#endif
#if WF_HOST_CAPS & WF_CAP_HOST_WINDOW
    if (selector == WF_SEL_HOST) {
        uint64_t at = args->scalarInputCount ? in[0] : 0;
        if (at >= a->hostBytes && at) return kIOReturnBadArgument;
        out[0] = host::bus_addr(a->hostPa) + at;
        out[1] = a->hostBytes - at;
#if WF_HOST_PIECES
        for (uint32_t i = 0; args->scalarInputCount && i < a->hostPieceCount; at -= a->hostPieces[i++].length)
            if (at < a->hostPieces[i].length) {
                out[0] = host::bus_addr(a->hostPieces[i].address) + at;
                out[1] = a->hostPieces[i].length - at;
                break;
            }
#endif
        if (outCapacity >= 4) {
            out[2] = a->soundCpu ? host::bus_addr(a->hostPa) + a->hostBytes : 0;
            out[3] = a->soundCpu ? kSoundBytes : 0;
            args->scalarOutputCount = 4;
        }
        return kIOReturnSuccess;
    }
#endif
#if WF_HOST_CAPS & WF_CAP_VGA
    if (selector == WF_SEL_VGA) {
        const uint64_t width = uint32_t(in[1]), height = in[1] >> 32, pitch = in[2];
        uint64_t held = 0;
        out[0] = 0;
        if (!a->hostBytes) return kIOReturnNotReady;
        if (!width) {
            a->vgaClient = nullptr;
            return host::vga_frame(a->hostPa, a->hostBytes, 0, 0, 0, 0, 0, a, held);
        }
        const uint64_t offset = in[0] - WF_HOST_OFFSET;
        if (in[0] < WF_HOST_OFFSET || offset % 8 || pitch % 8 || width > 8192 || height > 8192 || !height ||
            width > pitch / 4 || pitch > 65536 || offset > a->hostBytes || pitch * height > a->hostBytes - offset)
            return kIOReturnBadArgument;
        const void *before = a->vgaClient;
        a->vgaClient = self; // already for frame_done()
        const IOReturn r = host::vga_frame(a->hostPa, a->hostBytes, offset, uint32_t(width), uint32_t(height),
                                           uint32_t(pitch), uint32_t(in[3]), a, held);
        if (r) a->vgaClient = before;
        if (!r && held != ~uint64_t(0)) out[0] = WF_HOST_OFFSET + held;
        return r;
    }
#endif
#if WF_HOST_CAPS & WF_CAP_IDS
    if (selector == WF_SEL_IDS) {
        const uint64_t ids[7] = {a->device, a->revision, a->subsystem & 0xffffu, a->subsystem >> 16, a->romBytes,
                                 a->regsBytes, a->vramBytes};
        for (unsigned i = 0; i < 7; ++i) out[i] = ids[i];
        return kIOReturnSuccess;
    }
#endif
    if (selector && selector != WF_SEL_HANDOFF && !a->ready) return kIOReturnNotReady;
    if (selector == WF_SEL_WAIT) return wait(a, self, uint32_t(in[0]), in[1], out); // takes the lock itself
    kpi_IOLockLock(a->lock);
    IOReturn r = kIOReturnSuccess;
    if (selector == WF_SEL_INFO) {
        // Clients that don't look for the flag speak only AMD's commands: to them an Nvidia card isn't running.
        const uint64_t info[9] = {a->ready && !nvidia(a) && !intel(a), a->vramBytes, a->vramMiB, a->fbMc, a->clientOffset, a->clientBytes,
                                  a->ready ? last_fence(a, self) : 0, WF_ABI_VERSION, a->ready ? a->caps : a->caps & ~(WF_CAP_NVIDIA | WF_CAP_INTEL)};
        const unsigned n = outCapacity >= 9 ? 9 : 7;
        for (unsigned i = 0; i < n; ++i) out[i] = info[i];
        args->scalarOutputCount = n;
    } else if (selector == WF_SEL_SUBMIT) {
        r = submit(a, self, in[0], in[1], args->scalarInputCount > 2 ? in[2] : 0, out);
#if WF_NVIDIA
    } else if (selector == WF_SEL_PUSH) {
        const uint32_t bytes = args->structureInputSize;
#if WF_INTEL
        if (intel(a) && in[0]) out[0] = 0, r = is_root(self) ? push_intel(a, in[0]) : kIOReturnNotPrivileged;
        else if (intel(a)) r = bytes && bytes != 8 ? kIOReturnBadArgument : push_context(a, self, bytes ? static_cast<const uint64_t *>(args->structureInput) : nullptr, out);
        else
#endif
        r = in[0] || bytes % 8 || bytes > WF_PUSH_MAX * 8 ? kIOReturnBadArgument
                                                         : push(a, self, static_cast<const uint64_t *>(args->structureInput), bytes / 8, out);
#endif
#if WF_NVIDIA_SCREEN
    } else if (selector == WF_SEL_SCREEN) {
        if (!nvidia(a) || !in[0]) {
            a->screenOn = false;
            out[0] = out[1] = out[2] = 0;
            r = in[0] ? kIOReturnBadArgument : kIOReturnSuccess;
        } else if (!a->screenOn && !map(a, a->glyph, a->glyphOffset, in[0], WF_GLYPH_SIDE * WF_GLYPH_SIDE * 4u)) {
            r = kIOReturnBadArgument;
        } else {
            if (!a->screenOn) {
                a->glyphSum = 0;
                a->screenSlot = 0;
                a->pointerOn = false;
                __atomic_thread_fence(__ATOMIC_SEQ_CST);
                a->screenOn = true;
            }
            out[0] = a->screenSlot, out[1] = a->pointerAt, out[2] = a->pointerOn;
        }
#endif
    } else if (selector == WF_SEL_ALLOC) {
#if WF_HOST_CAPS & WF_CAP_TURNS
        (void)look_at_queues(a); // may free some
#endif
        r = alloc(a, self, in[0], args->scalarInputCount > 1 ? in[1] : 0, out);
    } else if (selector == WF_SEL_FREE) {
        release(a, self, in[0], false);
#if WF_HOST_CAPS & WF_CAP_TURNS
    } else if (selector == WF_SEL_TURNS) {
        Turns &t = *a->turns;
        if (in[0] > WF_TURNS_OFF) {
            r = kIOReturnBadArgument;
        } else {
            if (in[0]) t.off = in[0] == WF_TURNS_OFF;
            (void)take_turns(a);
            out[0] = !t.off, out[1] = t.held;
            for (unsigned i = 0; i < 2; ++i) { // the urgent ones first
                TurnStats &s = t.stats[1 - i];
                out[2 + 4 * i] = s.jobs, out[3 + 4 * i] = s.queuedUs, out[4 + 4 * i] = s.longestUs, out[5 + 4 * i] = s.gpuUs;
                s = {};
            }
        }
#endif
#if WF_HOST_CAPS & WF_CAP_HOSTALLOC
    } else if (selector == WF_SEL_HOSTALLOC) {
        r = host_alloc(a, self, in[0], out);
    } else if (selector == WF_SEL_HOSTFREE) {
        if (in[0] < kMaxHosts && a->hosts && a->hosts[in[0]].owner == self) host_free(a->hosts[in[0]]);
#endif
    } else {
        r = handoff(a, in, args->scalarInputCount);
    }
    kpi_IOLockUnlock(a->lock);
    return r;
}

IOReturn new_client5(void *self, task_t task, void *security, uint32_t type, OSDictionary *props,
                     IOUserClient **handler) {
    Accel *a = owner(self);
    if (!handler) return kIOReturnBadArgument;
    auto *client = static_cast<IOService *>(kpi_IOMallocData(kClientBytes));
    if (!client) return kIOReturnNoMemory;
    mem_zero(client, kClientBytes);
    kpi_IOUserClient_ctor(client, a->client.as_meta());
    install_vptr(client, a->clientMethods);
    kpi_OSMetaClass_instanceConstructed(a->client.as_meta());
    is_root(client) = kpi_IOUserClient_clientHasPrivilege(security, "root") == kIOReturnSuccess;
    if (kpi_IOUserClient_initWithTask4(client, task, security, type, props) &&
        kpi_IOService_attach(client, static_cast<IOService *>(self)) &&
        kpi_IOService_start(client, static_cast<IOService *>(self))) {
        *handler = reinterpret_cast<IOUserClient *>(client);
        return kIOReturnSuccess;
    }
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(client));
    return kIOReturnError;
}
IOReturn new_client4(void *self, task_t task, void *security, uint32_t type, IOUserClient **handler) {
    return new_client5(self, task, security, type, nullptr, handler);
}

// Marketing name by PCI device and revision, from libdrm's amdgpu.ids (MIT),
// for Polaris 11 (0x67ef, 0x67ff) and Polaris 10/20/30 (0x67df, 0x6fdf):
// the parts this driver brings up. Others get amdgpu's default name.
constexpr const char *kSuffix[] = {"RX Graphics",    "RX 460 Graphics", "Pro Series",     "RX Series",      "RX 560 Series",
                                   "RX 560X",        "550 Series",      "Pro 465",        "RX 550 Series",  "Graphics",
                                   "Pro 580X",       "RX 580 Series",   "RX 570 Series",  "RX 480 Graphics", "RX 470 Graphics",
                                   "RX 470 Series",  "RX 590 Series",   "RX P30PH",       "RX 590 GME",     "RX 580 2048SP"};
constexpr uint16_t kDevice[] = {0x67ef, 0x67ff, 0x67df, 0x6fdf};
constexpr uint8_t kName[][2] = { // revision, device index << 5 | suffix index
    {0xc0, 0},  {0xc1, 1},  {0xc2, 2},  {0xc3, 3},  {0xc5, 1},  {0xc7, 0},  {0xcf, 1},  {0xe0, 4},  {0xe1, 3},
    {0xe2, 5},  {0xe3, 3},  {0xe5, 4},  {0xe7, 4},  {0xef, 6},  {0xff, 1},  {0xc0, 39}, {0xc1, 36}, {0xcf, 36},
    {0xef, 36}, {0xff, 40}, {0xc0, 74}, {0xc1, 75}, {0xc2, 76}, {0xc3, 75}, {0xc4, 77}, {0xc5, 78}, {0xc6, 76},
    {0xc7, 77}, {0xcf, 78}, {0xd7, 78}, {0xe0, 79}, {0xe1, 80}, {0xe3, 67}, {0xe7, 75}, {0xeb, 74}, {0xef, 76},
    {0xf7, 81}, {0xff, 79}, {0xe7, 114}, {0xef, 115}};
void model_name(char *out, uint16_t device, uint8_t revision) {
    const char *suffix = device == 0x73df && revision == 0xc1 ? "RX 6700 XT" : device == 0x7470 ? "PRO W7700" : device == 0x747e && revision == 0xff ? "RX 7700 XT" : device == 0x7480 && revision == 0xcf ? "RX 7600" : device == 0x7480 && revision == 0xc7 ? "RX 7600M XT"
                       : device == 0x7341 ? "Pro W5500"
                       : device == 0x7550 && revision == 0xc0 ? "RX 9070 XT" : device == 0x7550 && revision == 0xc3 ? "RX 9070" : kSuffix[9];
    for (const auto &n : kName)
        if (n[0] == revision && device == kDevice[n[1] >> 5]) suffix = kSuffix[n[1] & 0x1f];
    const char *prefix = "AMD Radeon ";
#if WF_HOST_CAPS & WF_CAP_IDS
    if (device >= 0x2200 && device < 0x2600) { // GA10x, names from pci.ids
        prefix = "NVIDIA ";
        if (device == 0x2503 || device == 0x2504) suffix = "GeForce RTX 3060";
        if (device == 0x2206 || device == 0x2216 || device == 0x220a) suffix = "GeForce RTX 3080";
        if (device == 0x2208) suffix = "GeForce RTX 3080 Ti";
        if (device == 0x2531 || device == 0x2571) suffix = "RTX A2000";
        if (device == 0x24b0) suffix = "RTX A4000";
    }
    if (device == 0xe20b) prefix = "Intel ", suffix = "Arc B580";
    if (device == 0xe20c) prefix = "Intel ", suffix = "Arc B570";
    if (device == 0xe223) prefix = "Intel ", suffix = "Arc Pro B70";
    if (device == 0x2684) prefix = "NVIDIA GeForce ", suffix = "RTX 4090"; // AD10x
    if (device == 0x2702) prefix = "NVIDIA GeForce ", suffix = "RTX 4080 SUPER";
    if (device == 0x2782) prefix = "NVIDIA GeForce ", suffix = "RTX 4070 Ti";
    if (device == 0x2bb4) prefix = "NVIDIA RTX PRO ", suffix = "6000 Blackwell Max-Q";
#endif
    while (*prefix) *out++ = *prefix++;
    while ((*out++ = *suffix++)) {}
}

// A host whose lock comes at run time takes it from Card::hostCtx.
template <class G> G register_guard([[maybe_unused]] const void *ctx) {
    if constexpr (__is_constructible(G, const void *)) return G(ctx);
    else return G();
}

bool prepare(Accel *a, bool gpu) {
    if (!host::before_register()) return false;
    [[maybe_unused]] auto guard = register_guard<host::RegisterGuard>(a->hostCtx);
    auto *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    if (!mod) return false;
    const bool ok = a->svc.init(WF_SERVICE_CLASS, gpu ? &kpi_gMetaClass_IOGPU : &kpi_gMetaClass_IOAccelerator,
                                kSvcBytes, no_factory) &&
                    a->client.init(WF_CLIENT_CLASS, &kpi_gMetaClass_IOUserClient, kClientBytes, no_factory);
    if (kpi_OSMetaClass_postModLoad(mod) || !ok) return false;
    auto *uc = clone_vtable(kpi_vtable_IOUserClient, kpi::kVtableSlotsIOUserClient);
    auto *sm = gpu ? clone_vtable(kpi_vtable_IOGPU, kpi::kVtableSlotsIOGPU)
                   : clone_vtable(kpi_vtable_IOAccelerator, kpi::kVtableSlotsIOAccelerator);
    if (!uc || !sm) return false;
    a->clientBaseDtor = reinterpret_cast<void (*)(void *)>(uc[kpi::kSlotDtorD1]);
    set_vslot(uc, kpi::kSlotDtorD1, client_dtor_d1);
    set_vslot(uc, kpi::kSlotDtorD0, client_dtor_d0);
    set_vslot(uc, kpi::kSlotGetMetaClass, client_meta);
    set_vslot(uc, kpi::kSlotUCClientClose, client_close);
    set_vslot(uc, kpi::kSlotUCClientMemoryForType, client_memory);
    set_vslot(uc, kpi::kSlotUCExternalMethod, client_method);
    set_vslot(sm, kpi::kSlotDtorD1, permanent);
    set_vslot(sm, kpi::kSlotDtorD0, permanent);
    set_vslot(sm, kpi::kSlotGetMetaClass, svc_meta);
    set_vslot(sm, kpi::kSlotNewUserClient4, new_client4);
    set_vslot(sm, kpi::kSlotNewUserClient5, new_client5);
    uc[-1] = sm[-1] = reinterpret_cast<uintptr_t>(a);
    a->clientMethods = uc;
    a->svcMethods = sm;
    return true;
}

#if WF_HOST_CAPS & WF_CAP_CURSOR_FLIP
// CRTC0's cursor (dce_11_2_d.h, dce_11_2_sh_mask.h, dce_11_2_enum.h: AMD, MIT).
constexpr uint32_t kGrphEnable = 0x1a00, kCurControl = 0x1a66, kCurSurfaceAddress = 0x1a67, kCurSize = 0x1a68,
                   kCurSurfaceAddressHigh = 0x1a69, kCurPosition = 0x1a6a, kCurHotSpot = 0x1a6b, kCurUpdate = 0x1a6e;
constexpr uint32_t kCursorEn = 1u, kCursorPremultiplied = 2u << 8, kCursorUpdateLock = 1u << 16;
// Behind the scanout buffers: before the clients (+64 MiB), and on Navi 22 before the PSP's memory (+128 MiB).
uint64_t cursor_offset(const Accel *a) { return a->gfx10 ? 112u << 20 : 60u << 20; }
constexpr uint32_t kCursorSide = 128u; // the largest cursor; always the whole square, so its pitch is never in doubt
// CRTC0's surface: the address latches at the next vertical blank (GRPH_FLIP_CONTROL's H_RETRACE_EN is 0).
constexpr uint32_t kGrphPrimarySurfaceAddress = 0x1a04, kGrphPrimarySurfaceAddressHigh = 0x1a07;

// The Navi cards' display engines, pipe 0 (dcn_2_0_0_offset.h, dcn_3_0_0_offset.h, dcn_3_2_0_offset.h and dcn_4_1_0_offset.h, and _sh_mask.h:
// AMD, MIT; segment 2 of the DMU block in the card's IP discovery table). The next pipe's registers are a stride further.
constexpr uint32_t kDcn = 0x34c0, kHubpStride = 0xdc, kCnvcStride = 0x16b, kOtgStride = 0x80;
constexpr uint32_t kHubpSurface = kDcn + 0x060a, kHubpSurfaceHigh = kDcn + 0x060b, kOtgHTotal = kDcn + 0x1b2a, kOtgVTotal = kDcn + 0x1b2f;
struct Dcn { uint32_t pipes, viewport, cursorSettings, cursor, timer, otgControl, blend; };
constexpr Dcn kDcn20 = {5, kDcn + 0x05ea, kDcn + 0x065e, kDcn + 0x0678, kDcn + 0x051f, kDcn + 0x1b41, kDcn + 0x0ce0},
              kDcn30 = {5, kDcn + 0x05ea, kDcn + 0x065c, kDcn + 0x0678, kDcn + 0x051f, kDcn + 0x1b41, kDcn + 0x0cf1},
              kDcn32 = {4, kDcn + 0x05ea, kDcn + 0x065b, kDcn + 0x0678, kDcn + 0x0525, kDcn + 0x1b41, kDcn + 0x0cf1},
              kDcn41 = {4, kDcn + 0x05eb, kDcn + 0x0653, kDcn + 0x0679, kDcn + 0x0527, kDcn + 0x1b43, kDcn + 0x0cf1};
const Dcn &dcn(const Accel *a) { return a->caps & WF_CAP_GFX12 ? kDcn41 : a->caps & WF_CAP_GFX11 ? kDcn32 :
                                                      a->caps & WF_CAP_GFX10_1 ? kDcn20 : kDcn30; }
enum { kCurControl10, kCurSurface10, kCurSurfaceHigh10, kCurSize10, kCurPosition10, kCurHotSpot10, kCurDst10 = 7 }; // from Dcn::cursor on
constexpr uint32_t kRecoutStart41 = kDcn + 0x0d1e, kRecoutSize41 = kDcn + 0x0d1f; // where the scaler puts the picture
constexpr uint32_t kOtgCurrentMasterEn = 1u << 16;
// Premultiplied, 128 pixels per row in memory, 8 lines per request: dcn20_hubp.c's choice for this size.
constexpr uint32_t kHubpCurOn = 1u | 2u << 8 | 1u << 16 | 3u << 24, kHubpCurChunkAdjust = 3u << 8;
constexpr uint32_t kHubpCurReqMode32 = 1u << 2; // from Navi 32 on, as Linux leaves it
constexpr uint32_t kHubpCurDouble = 1u << 4;
constexpr uint32_t kCnvcCurMode = 7u << 4, kCnvcCurPremultiplied = 2u << 4;

// Finds the pipe windfall-amdgpu's modeset switched on.
bool dcn_ready(Accel *a) {
    if (a->dcnHeld) return false;
    const Dcn &d = dcn(a);
    for (uint32_t p = 0; !a->dcnPipe && p < d.pipes; ++p) {
        if (!(rd(a, d.otgControl + p * kOtgStride) & kOtgCurrentMasterEn) || !rd(a, d.viewport + p * kHubpStride))
            continue;
        // The hub's timer runs on the 100 MHz crystal over REFDIV; UEFI's modes are 60 Hz.
        const uint32_t div = rd(a, d.timer) & 0xfu;
        const uint64_t pixels = uint64_t((rd(a, kOtgHTotal + p * kOtgStride) & 0x7fffu) + 1u) *
                                ((rd(a, kOtgVTotal + p * kOtgStride) & 0x7fffu) + 1u) *
                                (a->dcnRate ? a->dcnRate : 60000u) / 1000u;
        a->dcnScale = uint32_t((100000000ull / (div ? div : 1u) << 16) / pixels);
        a->dcnPipe = p + 1u;
    }
    return a->dcnPipe != 0;
}
#endif

} // namespace

#if WF_HOST_CAPS & WF_CAP_CURSOR_FLIP
#if WF_NVIDIA_SCREEN
namespace {
// Nvidia's display takes commands, not registers: windfall-nvidia sends them, and asks for these (SCREEN).
void nvidia_pointer(Accel *a, const uint8_t *px, uint32_t stride, uint32_t w, uint32_t h, int32_t x, int32_t y) {
    if (!a->screenOn) return;
    if (!px || !w || !h) {
        a->pointerOn = false;
        return;
    }
    const auto pixel = [&](uint32_t r, uint32_t c) { return r < h && c < w ? reinterpret_cast<const uint32_t *>(px + size_t(r) * stride)[c] : 0u; };
    uint64_t sum = 0xcbf29ce484222325ull; // FNV-1a over the glyph
    for (uint32_t r = 0; r < WF_GLYPH_SIDE; ++r)
        for (uint32_t c = 0; c < WF_GLYPH_SIDE; ++c) sum = (sum ^ pixel(r, c)) * 0x100000001b3ull;
    if (sum != a->glyphSum) {
        for (uint32_t r = 0; r < WF_GLYPH_SIDE; ++r)
            for (uint32_t c = 0; c < WF_GLYPH_SIDE; ++c) a->glyph.wr32((r * WF_GLYPH_SIDE + c) * 4u, pixel(r, c));
        (void)a->glyph.rd32(0); // they have arrived
        a->glyphSum = sum;
    }
    a->pointerAt = uint32_t(x) | uint64_t(uint32_t(y)) << 32;
    a->pointerOn = true;
}
} // namespace
#endif

void flip(void *ctx, uint32_t slot) noexcept {
    auto *a = static_cast<Accel *>(ctx);
    if (!a || !a->ready || slot > 2u) return;
#if WF_NVIDIA_SCREEN
    if (nvidia(a) && a->screenOn) a->screenSlot = slot + 1u;
#endif
    if (nvidia(a) || intel(a)) return;
    const uint64_t mc = a->fbMc + kScanoutOffset + slot * scanout_slot_bytes(a);
    if (a->gfx10) {
        if (!dcn_ready(a)) return;
        const uint32_t hub = (a->dcnPipe - 1u) * kHubpStride;
        if (rd(a, kHubpSurface + hub) == uint32_t(mc)) return;
        wr(a, kHubpSurfaceHigh + hub, uint32_t(mc >> 32)); // the low half latches both, for the next vertical blank
        wr(a, kHubpSurface + hub, uint32_t(mc));
        return;
    }
    if (!(rd(a, kGrphEnable) & 1u)) return;
    if (rd(a, kGrphPrimarySurfaceAddress) == uint32_t(mc)) return;
    wr(a, kGrphPrimarySurfaceAddressHigh, uint32_t(mc >> 32));
    wr(a, kGrphPrimarySurfaceAddress, uint32_t(mc));
}

void hw_cursor(void *ctx, const uint8_t *px, uint32_t stride, uint32_t w, uint32_t h, int32_t x, int32_t y) noexcept {
    auto *a = static_cast<Accel *>(ctx);
#if WF_NVIDIA_SCREEN
    if (a && a->ready && nvidia(a)) return nvidia_pointer(a, px, stride, w, h, x, y);
#endif
    if (!a || !a->ready || nvidia(a) || intel(a) || (a->gfx10 ? !dcn_ready(a) : !(rd(a, kGrphEnable) & 1u))) return; // nothing scanned out
    const uint32_t hub = a->gfx10 ? (a->dcnPipe - 1u) * kHubpStride : 0u;
    const uint32_t cnvc = a->gfx10 ? dcn(a).blend + (a->dcnPipe - 1u) * kCnvcStride : 0u;
    const Dcn &d = dcn(a);
    const uint32_t cur = d.cursor + hub;
    uint32_t on = kHubpCurOn | (a->caps & (WF_CAP_GFX11 | WF_CAP_GFX12) ? kHubpCurReqMode32 : 0u);
    if (!a->gfx10) wr(a, kCurUpdate, kCursorUpdateLock); // all of it takes effect at once
    if (!px || !w || !h) {
        if (a->gfx10) {
            wr(a, cur + kCurControl10, on & ~1u);
            wr(a, cnvc, rd(a, cnvc) & ~1u);
            return;
        }
        wr(a, kCurControl, 0);
    } else {
        uint64_t mapped = ~0ull;
        if (!a->cursor.valid() && !map(a, a->cursor, mapped, cursor_offset(a), kCursorSide * kCursorSide * 4u)) {
            if (!a->gfx10) wr(a, kCurUpdate, 0);
            return;
        }
        uint64_t sum = 0xcbf29ce484222325ull ^ (uint64_t(w) << 32 | h); // FNV-1a over the glyph
        for (uint32_t r = 0; r < h; ++r)
            for (uint32_t c = 0; c < w; ++c)
                sum = (sum ^ reinterpret_cast<const uint32_t *>(px + size_t(r) * stride)[c]) * 0x100000001b3ull;
        if (sum != a->cursorSum) {
            for (uint32_t r = 0; r < kCursorSide; ++r)
                for (uint32_t c = 0; c < kCursorSide; ++c)
                    a->cursor.wr32((r * kCursorSide + c) * 4u,
                                   r < h && c < w ? reinterpret_cast<const uint32_t *>(px + size_t(r) * stride)[c] : 0u);
            flush_hdp(a);
            a->cursorSum = sum;
        }
        const uint64_t mc = a->fbMc + cursor_offset(a);
        // The position is unsigned: a cursor past the left or top edge moves its hot spot instead.
        const uint32_t hx = x < 0 ? uint32_t(x < -127 ? 127 : -x) : 0u, hy = y < 0 ? uint32_t(y < -127 ? 127 : -y) : 0u;
        const uint32_t px0 = uint32_t(x < 0 ? 0 : x), py0 = uint32_t(y < 0 ? 0 : y);
        if (a->gfx10) {
            const uint32_t fetch = uint32_t(uint64_t(px0) * a->dcnScale >> 16);
            uint32_t sx = px0, sy = py0, shift = 16;
            if (a->caps & WF_CAP_GFX12) { // it draws the cursor behind the scaler, on the monitor's own pixels
                const uint32_t view = rd(a, d.viewport + hub), scaler = (a->dcnPipe - 1u) * kCnvcStride;
                const uint32_t start = rd(a, kRecoutStart41 + scaler), size = rd(a, kRecoutSize41 + scaler);
                const uint32_t vw = view & 0xffffu, vh = view >> 16, sw = size & 0xffffu, sh = size >> 16;
                if (vw && vh && sw && sh) {
                    sx = px0 * sw / vw + (start & 0xffffu), sy = py0 * sh / vh + (start >> 16);
                    if (2u * sw >= 3u * vw) on |= kHubpCurDouble;
                }
                shift = 15;
            }
            wr(a, cur + kCurSurfaceHigh10, uint32_t(mc >> 32));
            wr(a, cur + kCurSurface10, uint32_t(mc));
            wr(a, cur + kCurSize10, kCursorSide << 16 | kCursorSide);
            wr(a, d.cursorSettings + hub, kHubpCurChunkAdjust);
            wr(a, cur + kCurPosition10, sx << shift | sy);
            wr(a, cur + kCurHotSpot10, hx << 16 | hy);
            wr(a, cur + kCurDst10, fetch);
            wr(a, cnvc, (rd(a, cnvc) & ~kCnvcCurMode) | kCnvcCurPremultiplied | 1u);
            wr(a, cur + kCurControl10, on);
            return;
        }
        wr(a, kCurSurfaceAddressHigh, uint32_t(mc >> 32));
        wr(a, kCurSurfaceAddress, uint32_t(mc));
        wr(a, kCurSize, (kCursorSide - 1u) << 16 | (kCursorSide - 1u));
        wr(a, kCurPosition, px0 << 16 | py0);
        wr(a, kCurHotSpot, hx << 16 | hy);
        wr(a, kCurControl, kCursorEn | kCursorPremultiplied);
    }
    wr(a, kCurUpdate, 0);
}
#endif

void publish(const Card &card) noexcept {
    auto *a = static_cast<Accel *>(kpi_IOMallocData(sizeof(Accel)));
    if (!a) return;
    mem_zero(a, sizeof(Accel));
#if WF_HOST_IOGPU
    // Like PectinV3DAccelerator: an IOGPU when IOGPUFamily is available.
    const bool gpu = !card.acceleratorOnly &&
                     !kpi_OSKextLoadKextWithIdentifier("com.apple.iokit.IOGPUFamily") &&
                     *reinterpret_cast<const volatile uint64_t *>(&kpi_gMetaClass_IOGPU);
#else
    // An IOAccelerator, never an IOGPU: the host's own IOGPU drives WindowServer (Malum).
    const bool gpu = false;
#endif
    a->lock = kpi_IOLockAlloc();
    a->blocks = static_cast<wf_block *>(kpi_IOMallocData(WF_MAX_BLOCKS * sizeof(wf_block)));
#if WF_HOST_CAPS & WF_CAP_HOSTALLOC
    a->hosts = static_cast<Host *>(kpi_IOMallocData(kMaxHosts * sizeof(Host)));
    if (a->hosts) mem_zero(a->hosts, kMaxHosts * sizeof(Host));
#if !(WF_HOST_CAPS & WF_CAP_HOST_WINDOW) // which has that memory
    // One 16 MiB region (the bundle's default) while RAM is still unfragmented:
    // after a desktop login, contiguous blocks that big were gone (pectin round 44).
    if (a->hosts) (void)a->hosts[0].dma.alloc(16u << 20, 0x10000);
#endif
#endif
#if WF_HOST_CAPS & WF_CAP_IDS
    a->regsCpu = card.regsCpu;
    a->regsBytes = card.regsBytes;
    a->device = card.device;
    a->revision = card.revision;
    a->subsystem = card.subsystem;
    a->rom = card.rom;
    a->romBytes = card.romBytes;
#endif
#if WF_HOST_CAPS & WF_CAP_HOST_WINDOW
    a->hostPa = card.hostPa;
    a->hostBytes = card.hostBytes;
    if (card.soundCpu && a->hostBytes > kSoundBytes) a->soundCpu = card.soundCpu, a->hostBytes -= kSoundBytes;
    a->hostKept = card.hostKept < a->hostBytes ? card.hostKept : 0;
#if WF_HOST_PIECES
    a->hostPieces = card.hostPieces;
    a->hostPieceCount = card.hostPieceCount;
#endif
    a->startDma = card.startDma;
#endif
#if WF_HOST_LATE_POST
    a->nub = card.nub;
#endif
    a->hdpFlushReg = kHdpFlush;
    a->hdpInvalidateReg = kHdpDebug0;
    a->hostCtx = card.hostCtx;
    a->caps = WF_HOST_CAPS & ~card.capsOff;
    a->vramCpu = card.vramCpu;
    a->vramBytes = card.vramBytes;
    a->vramMiB = card.vramMiB;
#if WF_HOST_CAPS & WF_CAP_TURNS
    a->turns = static_cast<Turns *>(kpi_IOMallocData(sizeof(Turns) + sizeof(ComputeQueues)));
    if (!a->turns) return;
    mem_zero(a->turns, sizeof(Turns) + sizeof(ComputeQueues));
    a->queues = reinterpret_cast<ComputeQueues *>(a->turns + 1);
#endif
#if WF_NVIDIA
    a->channels = static_cast<Channels *>(kpi_IOMallocData(sizeof(Channels)));
    if (!a->channels) return;
    mem_zero(a->channels, sizeof(Channels));
#endif
    if (!a->lock || !a->blocks || !a->regs.map(card.regsCpu, card.regsBytes) || !prepare(a, gpu)) {
        klog(WF_HOST_LOG "WindfallAccelerator not published\n");
        return;
    }
    auto *svc = static_cast<IOService *>(kpi_IOMallocData(kSvcBytes));
    if (!svc) return;
    mem_zero(svc, kSvcBytes);
    (gpu ? kpi_IOGPU_ctor : kpi_IOAccelerator_ctor)(svc, a->svc.as_meta());
    install_vptr(svc, a->svcMethods);
    kpi_OSMetaClass_instanceConstructed(a->svc.as_meta());
    if (!kpi_IOService_init(svc, nullptr)) return;
    kpi_IORegistryEntry_setName(svc, WF_SERVICE_CLASS, nullptr);
    kpi_IORegistryEntry_setPropStr(svc, "IOClass", WF_SERVICE_CLASS);
    kpi_IORegistryEntry_setPropStr(svc, "IOUserClientClass", WF_CLIENT_CLASS);
    kpi_IORegistryEntry_setPropStr(svc, "IOMatchCategory", "IOAccelerator");
    // Metal loads /Library/GPUBundles/WindfallMetal.bundle for this service.
    // The device it makes is headless and removable, so it is never the
    // system default, and it is nil until windfall-amdgpu gfx-init has run.
    kpi_IORegistryEntry_setPropStr(svc, "MetalPluginName", "WindfallMetal");
    kpi_IORegistryEntry_setPropStr(svc, "MetalPluginClassName", "WindfallDevice");
#if WF_HOST_LATE_POST
    a->service = svc;
#endif
    // System Information: the PCI list shows the nub's model; VRAM,totalMB is
    // what it reads for a discrete GPU's memory.
    char model[40];
    model_name(model, card.device, card.revision);
    kpi_IORegistryEntry_setPropStr(svc, "model", model);
    unsigned length = 0;
    while (model[length++]) {}
    auto *value = reinterpret_cast<OSObject *>(kpi_OSData_withBytes(model, length));
    if (value) {
        kpi_IORegistryEntry_setPropObj(card.nub, "model", value);
        kpi_OSObject_release(value);
    }
    if (card.vramMiB) {
        kpi_IORegistryEntry_setPropU64(card.nub, "VRAM,totalMB", card.vramMiB, 32);
        kpi_IORegistryEntry_setPropU64(svc, "VRAM,totalMB", card.vramMiB, 32);
    }
    if (!kpi_IOService_attach(svc, card.nub)) return;
    (void)kpi_IOService_start(svc, card.nub);
#if WF_HOST_CAPS & WF_CAP_TURNS
    a->turns->off = !host::start_thread(turns_thread, a); // without it, whatever is held waits for the next call
#endif
    kpi_IOService_registerService(svc, 0);
    klog(WF_HOST_LOG "WindfallAccelerator published (%s)\n", gpu ? "IOGPU" : "IOAccelerator");
}

#if WF_HOST_CAPS & WF_CAP_VGA
bool frame_done(void *ctx, uint32_t seq, uint32_t timeoutUs) noexcept {
    uint64_t last;
    return wait(static_cast<Accel *>(ctx), nullptr, seq, timeoutUs, &last) == kIOReturnSuccess;
}
#endif

} // namespace windfall

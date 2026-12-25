// SPDX-License-Identifier: MIT
#pragma once
// A card's video block (navi_video.inc) as the video service sees it.
#include <cstdint>
#include <memory>
#include <vector>

namespace windfall::amdgpu {

// A contiguous piece of this computer's RAM that the card reaches, and where it is mapped here.
struct HostMemory {
    uint64_t bus = 0, bytes = 0;
    volatile uint8_t *cpu = nullptr;
    bool operator==(const HostMemory &) const = default;
};
// Before the CPU reads what the card wrote there: the Pi's PCIe doesn't snoop the caches.
inline void discard_cache(const volatile void *at, uint64_t bytes) {
#ifdef __aarch64__
    const uintptr_t end = uintptr_t(at) + bytes;
    for (uintptr_t a = uintptr_t(at) & ~uintptr_t(63); a < end; a += 64) __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
#else
    (void)at, (void)bytes;
    __sync_synchronize();
#endif
}
// The card's video block, running its firmware until this object goes; for one process at a time.
struct VideoBlock {
    virtual ~VideoBlock() = default;
    // Runs one buffer of commands (vcn_encode.hpp) to its end; false: it did not come to one, and the block is stuck.
    virtual bool run(const std::vector<uint32_t> &ib) = 0;
    virtual uint64_t address(uint64_t offset) const = 0; // the card's for this offset in VRAM
    virtual uint32_t interface() const = 0;              // the minor version of the firmware's encoder
    virtual uint32_t generation() const = 0;             // of VCN: 4 or 5
    // Lets the block reach these pieces, instead of earlier ones, and returns the address where they follow each other; 0:
    // it can't. The last 4 KiB are its own. When run() comes back, what the commands wrote there has arrived.
    virtual uint64_t share(const std::vector<HostMemory> &pieces) = 0;
};

} // namespace windfall::amdgpu

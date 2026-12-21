// SPDX-License-Identifier: MIT
#pragma once
// Windfall's host glue for the Raspberry Pi 5 (windfall/kernel/windfall_host.hpp).
// The BCM2712's PCIe does not snoop CPU caches; host memory comes from
// HOSTALLOC; pectin-amdgpu gfx-init programs the AGP aperture; the kext
// posts the card before publish. Only HOSTALLOC and SCANOUT are built: the
// kext's RX budget is nearly full.

#include "windfall_abi.h"
#include "display_bcm2712.hpp"
#include "pcie.hpp"
#include "platform.hpp"
#include "vma2_kpi.hpp"

#define WF_HOST_CAPS (WF_CAP_HOSTALLOC | WF_CAP_SCANOUT | WF_CAP_SCANOUT_FLIP)
#define WF_HOST_IOGPU 1
#define WF_HOST_PROGRAM_AGP 0
#define WF_HOST_LATE_POST 0
#define WF_HOST_LOG "[pectin:pci] "

namespace windfall {
using namespace ::pectin;

namespace host {
inline uint64_t bus_addr(uint64_t phys) { return platform::phys_to_bcm2712_dma(phys); }
inline bool before_register() { return true; }
struct RegisterGuard {};
using DmaRegion = platform::DeviceDmaRegion;
inline void clean_inv(void *p, size_t n) {
    cpu_cache_clean_inv(p, n);
    __asm__ volatile("dsb sy" ::: "memory");
}
using ScanoutView = display::ScanoutView;
inline bool scanout_view(ScanoutView &v) { return display::scanout_view(v); }
inline IOReturn scanout_target(uintptr_t client, ScanoutView &v) {
    switch (display::scanout_mirror_target(client, v)) {
        case display::ScanoutResult::kOk: return kIOReturnSuccess;
        case display::ScanoutResult::kUnavailable: return kIOReturnNotReady;
        case display::ScanoutResult::kBadState: return kIOReturnBusy;
        default: return kIOReturnError;
    }
}
inline bool scanout_flip(uintptr_t client, uint32_t index) {
    return display::scanout_flip(client, index, nullptr) == display::ScanoutResult::kOk;
}
inline void scanout_release(uintptr_t client) { display::scanout_release(client); }
} // namespace host
} // namespace windfall

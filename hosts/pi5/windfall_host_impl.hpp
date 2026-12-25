// SPDX-License-Identifier: MIT
#pragma once
// Windfall's host glue for the Raspberry Pi 5 (kernel/windfall_host.hpp): one module for Pectin and Malum, run
// through the host's add-on slot (addon_slot.h). The BCM2712's PCIe does not snoop CPU caches; host memory comes
// from HOSTALLOC; windfall-amdgpu gfx-init programs the AGP aperture; pcie1.cpp posts the card before publish.

#include <stddef.h>
#include "addon_slot.h"
#include "vma2_kpi.hpp"
#include "windfall_abi.h"

#define WF_HOST_CAPS (WF_CAP_HOSTALLOC | WF_CAP_SCANOUT | WF_CAP_SCANOUT_FLIP | WF_CAP_DISPLAY)
#define WF_HOST_IOGPU 1
#define WF_HOST_PROGRAM_AGP 0
#define WF_HOST_LATE_POST 1
#define WF_HOST_LOG "[windfall] "

namespace windfall {
using namespace ::windfall;

namespace host {
// The inbound window that reaches all RAM has its bus addresses at 64 GiB.
inline uint64_t bus_addr(uint64_t phys) { return 1ull << 36 | phys; }
inline bool before_register() { return true; }
struct RegisterGuard : KextLock {
    explicit RegisterGuard(const void *ctx)
        : KextLock(static_cast<const addon_host *>(ctx)->kext_lock ? *static_cast<const addon_host *>(ctx)->kext_lock : nullptr) {}
};
using DmaRegion = windfall::DeviceDmaRegion;
inline void clean_inv(void *p, size_t n) { cpu_cache_clean_inv(p, n); }

using ScanoutView = addon_scanout;
// The four display functions come together (addon_slot.h); without them WF_CAP_SCANOUT is off (pcie1.cpp).
inline const addon_host *env(const void *ctx) { return static_cast<const addon_host *>(ctx); }
inline bool has_display(const addon_host *h) {
    return h->bytes >= offsetof(addon_host, monitor) && h->scanout_view && h->scanout_target && h->scanout_flip && h->scanout_release;
}
inline bool scanout_view(const void *ctx, ScanoutView &v) { return has_display(env(ctx)) && env(ctx)->scanout_view(&v); }
inline IOReturn scanout_target(const void *ctx, uintptr_t client, ScanoutView &v) {
    return has_display(env(ctx)) ? env(ctx)->scanout_target(client, &v) : kIOReturnUnsupported;
}
inline bool scanout_flip(const void *ctx, uintptr_t client, uint32_t index) {
    return has_display(env(ctx)) && env(ctx)->scanout_flip(client, index);
}
inline void scanout_release(const void *ctx, uintptr_t client) {
    if (has_display(env(ctx))) env(ctx)->scanout_release(client);
}
inline bool has_monitor(const addon_host *h) { return h->bytes >= sizeof(addon_host) && h->monitor; }
inline void display_modes(const void *ctx, const wf_display &d) { env(ctx)->monitor(d.edid); }
} // namespace host
} // namespace windfall

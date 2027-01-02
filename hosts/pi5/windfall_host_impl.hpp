// SPDX-License-Identifier: MIT
#pragma once
// Windfall's host glue for the Raspberry Pi 5 (kernel/windfall_host.hpp): one module for Pectin and Malum, run
// through the host's add-on slot (addon_slot.h). The BCM2712's PCIe does not snoop CPU caches; host memory comes
// from HOSTALLOC; windfall-amdgpu gfx-init programs the AGP aperture; pcie1.cpp posts the card before publish.
// An Nvidia card gets a build of its own, with one host window that pcie1.cpp allocates.
//
// WF_ALTRA is the module for Malum on the Ampere Altra (../altra/card.cpp), through the same slot. There PCIe snoops the
// caches, RAM has the same address for the card, and the host sets a window of it aside. One build does for every card.

#include <stddef.h>
#include "addon_slot.h"
#include "vma2_kpi.hpp"
#include "windfall_abi.h"

#if defined WF_ALTRA
#define WF_HOST_CAPS (WF_CAP_HOST_WINDOW | WF_CAP_COHERENT | WF_CAP_IDS | WF_CAP_TURNS | WF_CAP_SCANOUT | WF_CAP_SCANOUT_FLIP | WF_CAP_DISPLAY | WF_CAP_DISPLAYS)
#elif defined WF_PI5_NVIDIA // windfall_accel_nvidia.cpp: windfall-nvidia reads the Pi's displays, and writes the card's desktop to them. HOSTALLOC is for sound
#define WF_HOST_CAPS (WF_CAP_HOST_WINDOW | WF_CAP_HOSTALLOC | WF_CAP_IDS | WF_CAP_TURNS | WF_CAP_SCANOUT | WF_CAP_SCANOUT_FLIP | WF_CAP_DISPLAY | WF_CAP_DISPLAYS)
#else
#define WF_HOST_CAPS (WF_CAP_HOSTALLOC | WF_CAP_SCANOUT | WF_CAP_SCANOUT_FLIP | WF_CAP_DISPLAY | WF_CAP_DISPLAYS)
#endif
#ifdef WF_ALTRA
#define WF_HOST_IOGPU 0
#define WF_HOST_PROGRAM_AGP 1
#else
#define WF_HOST_PIECES 1 // of RAM, for an Nvidia card's host window: in both builds, which share struct Card
#define WF_HOST_IOGPU 1
#define WF_HOST_PROGRAM_AGP 0
#endif
#define WF_HOST_LATE_POST 1
#define WF_HOST_LOG "[windfall] "

namespace windfall {
using namespace ::windfall;

namespace host {
#ifdef WF_ALTRA
inline uint64_t bus_addr(uint64_t phys) { return phys; }
#else
// The inbound window that reaches all RAM has its bus addresses at 64 GiB.
inline uint64_t bus_addr(uint64_t phys) { return 1ull << 36 | phys; }
#endif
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
inline bool has_monitor(const addon_host *h) { return h->bytes >= offsetof(addon_host, display_view) && h->monitor; }
inline bool has_displays(const addon_host *h) { return h->bytes >= offsetof(addon_host, display_off) && h->display_view && h->display_monitor && h->display_target && h->display_flip && h->displays; }
// What this host lacks of WF_HOST_CAPS
inline uint32_t caps_off(const addon_host *h) {
    return (has_display(h) ? 0 : WF_CAP_SCANOUT | WF_CAP_SCANOUT_FLIP) | (has_monitor(h) ? 0 : WF_CAP_DISPLAY) | (has_displays(h) ? 0 : WF_CAP_DISPLAYS);
}
inline void display_modes(const void *ctx, const wf_display &d) { env(ctx)->monitor(d.edid); }
inline uint32_t displays(const void *ctx) { return env(ctx)->displays; }
inline uint32_t displays_in_ram(const void *ctx) { return env(ctx)->displays_in_ram; }
inline IOReturn display_target(const void *ctx, uint32_t display, uintptr_t client, ScanoutView &v) { return env(ctx)->display_target(display, client, &v); }
inline bool display_flip(const void *ctx, uint32_t display, uintptr_t client, uint32_t index) { return env(ctx)->display_flip(display, client, index); }
inline bool display_view(const void *ctx, uint32_t display, ScanoutView &v) { return env(ctx)->display_view(display, &v); }
inline bool display_off(const void *ctx, uint32_t display) { return env(ctx)->bytes >= offsetof(addon_host, card) && env(ctx)->display_off && env(ctx)->display_off(display); }
static_assert(sizeof(addon_mode) == sizeof(wf_mode) && offsetof(addon_mode, negative) == offsetof(wf_mode, negative));
inline void display_monitor(const void *ctx, uint32_t display, const wf_display *d) {
    if (d) env(ctx)->display_monitor(display, d->edid, reinterpret_cast<const addon_mode *>(d->modes), d->count);
    else env(ctx)->display_monitor(display, nullptr, nullptr, 0);
}

inline uint64_t now_us() { return now_usec(); }
inline bool start_thread(void (*fn)(void *), void *ctx) { return kpi_IOCreateThread(fn, ctx) != nullptr; }
inline void polling_thread() {}
inline void sleep(IOLock *lock, void *event, uint32_t us) {
    if (!us) {
        (void)kpi_IOLockSleep(lock, event, 0);
        return;
    }
    uint64_t now = 0, wait = 0;
    kpi_clock_get_uptime(&now);
    kpi_nanoseconds_to_absolutetime(uint64_t(us) * 1000, &wait);
    (void)kpi_IOLockSleepDeadline(lock, event, now + wait, 0);
}
inline void wake(IOLock *lock, void *event) { kpi_IOLockWakeup(lock, event, true); }
} // namespace host
} // namespace windfall

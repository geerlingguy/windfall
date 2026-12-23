// SPDX-License-Identifier: MIT
#pragma once
// Windfall's host glue for Malum on the Ampere Altra (kernel/windfall_host.hpp). DRAFT: written from
// macos-on-ampere b8e63fc's malum-kext/polaris_accel.cpp; the Ampere side checks and owns it.
// PCIe snoops CPU caches (coherent); host memory is the loader's 256 MiB window below 4 GiB; the kernel
// programs the AGP aperture at HANDOFF; pectin-amdgpu posts the card after publish.

#include "windfall_abi.h"
#include "kext_lock_altra.hpp"
#include "vma2_kpi.hpp"

#define WF_HOST_CAPS                                                                                              \
    (WF_CAP_HOST_WINDOW | WF_CAP_COHERENT | WF_CAP_IDS | WF_CAP_MIRROR | WF_CAP_CURSOR_FLIP | WF_CAP_DISPLAY)
#define WF_HOST_IOGPU 0
#define WF_HOST_PROGRAM_AGP 1
#define WF_HOST_LATE_POST 1
#define WF_HOST_LOG "[ALTRA-GPU] "

namespace altra::display {
// graphics_altra.cpp: copy the Astra's screen to the card's surface at CPU physical `phys`; phys 0 stops.
bool mirror(uint64_t phys, uint32_t width, uint32_t height, uint32_t pitch, void (*flush)(void *),
            void *ctx) noexcept;
// iomfb_pi5.cpp: a new monitor's modes for macOS; what it picked; the card shows it.
void modes(const wf_display &d) noexcept;
uint32_t wanted(uint32_t &index, uint32_t &w, uint32_t &h) noexcept;
void shown() noexcept;
} // namespace altra::display

// Malum renamed ravyn to malum in Dec 2026; this takes either.
namespace ravyn {}
namespace malum {}

namespace windfall {
using namespace ::ravyn;
using namespace ::malum;

namespace host {
// The Altra's PCIe root complexes map host RAM 1:1.
inline uint64_t bus_addr(uint64_t phys) { return phys; }
// IOAccelerator's metaclass is built when IOGraphicsFamily loads; registering before that panicked in addInstance.
inline bool before_register() { return kpi_OSKextLoadKextWithIdentifier("com.apple.iokit.IOGraphicsFamily") == 0; }
using RegisterGuard = altra::KextLock;
inline bool mirror(uint64_t phys, uint32_t w, uint32_t h, uint32_t pitch, void (*flush)(void *), void *ctx) {
    return altra::display::mirror(phys, w, h, pitch, flush, ctx);
}
inline void display_modes(const void *, const wf_display &d) { altra::display::modes(d); }
inline uint32_t display_wanted(uint32_t &index, uint32_t &w, uint32_t &h) { return altra::display::wanted(index, w, h); }
inline void display_shown() { altra::display::shown(); }
} // namespace host
} // namespace windfall

// SPDX-License-Identifier: MIT
#pragma once
// CI: every optional part on, as on the Altra plus the Pi's HOSTALLOC and SCANOUT.
#include "windfall_abi.h"
#include "kpi_stub.hpp"
#define WF_HOST_CAPS (WF_CAP_HOST_WINDOW | WF_CAP_COHERENT | WF_CAP_IDS | WF_CAP_MIRROR | WF_CAP_CURSOR_FLIP | \
                      WF_CAP_HOSTALLOC | WF_CAP_SCANOUT | WF_CAP_SCANOUT_FLIP | WF_CAP_DISPLAY | \
                      WF_CAP_VGA | WF_CAP_TURNS)
#define WF_HOST_IOGPU 0
#define WF_HOST_PROGRAM_AGP 1
#define WF_HOST_LATE_POST 1
#define WF_HOST_LOG "[windfall] "
namespace windfall::host {
inline uint64_t bus_addr(uint64_t phys) { return phys; }
bool before_register();
struct RegisterGuard {
    RegisterGuard();
    ~RegisterGuard();
};
using DmaRegion = wfci::DmaRegion;
void clean_inv(void *, size_t);
using ScanoutView = wfci::ScanoutView;
bool scanout_view(const void *, ScanoutView &);
wfci::IOReturn scanout_target(const void *, uintptr_t, ScanoutView &);
bool scanout_flip(const void *, uintptr_t, uint32_t);
void scanout_release(const void *, uintptr_t);
void display_modes(const void *, const wf_display &);
uint32_t display_wanted(uint32_t &, uint32_t &, uint32_t &);
void display_shown();
wfci::IOReturn vga_frame(uint64_t, uint64_t, uint64_t, uint32_t, uint32_t, uint32_t, uint32_t, void *, uint64_t &);
uint64_t now_us();
bool start_thread(void (*)(void *), void *);
void polling_thread();
void sleep(wfci::IOLock *, void *, uint32_t);
void wake(wfci::IOLock *, void *);
bool mirror(uint64_t, uint32_t, uint32_t, uint32_t, void (*)(void *), void *);
} // namespace windfall::host

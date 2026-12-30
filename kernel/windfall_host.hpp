// SPDX-License-Identifier: MIT
#pragma once
/* What a host provides to windfall_accel.cpp, in a header named
 * windfall_host_impl.hpp on its include path. This file only documents it.
 *
 * Macros:
 *   WF_HOST_CAPS        WF_CAP_* bits (windfall_abi.h) this host builds and
 *                       reports in INFO. Code for a bit that is off is not
 *                       compiled, so a tight kernel budget pays only for
 *                       what it uses.
 *   WF_HOST_IOGPU       1: publish as an IOGPU when IOGPUFamily is there
 *                       (Pectin: WindowServer may use the card); 0: always an
 *                       IOAccelerator (Malum: its own IOGPU drives
 *                       WindowServer).
 *   WF_HOST_PROGRAM_AGP 1: HANDOFF points the MC's AGP aperture at the host
 *                       window and opens the system aperture to all 40 bits
 *                       (Altra). 0: windfall-amdgpu gfx-init does it (Pi 5).
 *   WF_HOST_LATE_POST   1: the card may be posted after publish, so HANDOFF
 *                       reads CONFIG_MEMSIZE again.
 *   WF_HOST_LOG         klog prefix, e.g. "[windfall:pci] ".
 *
 * In namespace windfall::host:
 *   uint64_t bus_addr(uint64_t phys)      CPU physical -> PCIe bus address
 *   bool before_register()                run before the classes register
 *                                         (load families they depend on)
 *   struct RegisterGuard                  held while the classes register
 *                                         (a lock the host's loader needs;
 *                                         made with Card::hostCtx if it
 *                                         has a constructor for one
 *   With WF_CAP_HOSTALLOC:
 *     struct DmaRegion { IOBufferMemoryDescriptor *desc; uint64_t phys;
 *                        size_t size_bytes; bool alloc(size_t, size_t); }
 *                                         contiguous, zeroed host RAM
 *     void clean_inv(void *p, size_t n)   clean and invalidate CPU caches
 *   With WF_CAP_SCANOUT:
 *     struct ScanoutView, bool scanout_view(const void *ctx, ScanoutView &)
 *                                         members as addon_slot.h's
 *                                         addon_scanout; ctx is
 *                                         Card::hostCtx, here and below
 *   With WF_CAP_SCANOUT_FLIP (needs SCANOUT):
 *     IOReturn scanout_target(ctx, uintptr_t client, ScanoutView &)
 *                                         the hidden buffer, its index in
 *                                         flip; errors as windfall_abi.h
 *     bool scanout_flip(ctx, uintptr_t client, uint32_t index)
 *     void scanout_release(ctx, uintptr_t client)
 *                                         no-op unless this client flips
 *   With WF_CAP_MIRROR:
 *     bool mirror(uint64_t phys, uint32_t w, uint32_t h, uint32_t pitch,
 *                 void (*flush)(void *), void *ctx)
 *                                         copy the host screen to the card
 *   With WF_CAP_DISPLAY:
 *     void display_modes(ctx, const wf_display &)
 *                                         offer a new monitor's modes
 *   With WF_CAP_DISPLAYS (needs SCANOUT and DISPLAY):
 *     uint32_t displays(ctx)              how many there can be
 *     bool display_view(ctx, uint32_t display, ScanoutView &)
 *     bool display_off(ctx, uint32_t display)  macOS has turned it off
 *     IOReturn display_target(ctx, uint32_t display, uintptr_t client, ScanoutView &)
 *     bool display_flip(ctx, uint32_t display, uintptr_t client, uint32_t index)   as scanout_target() and scanout_flip()
 *     uint32_t displays_in_ram(ctx)       of them, the first ones, with a picture in RAM
 *     void display_monitor(ctx, uint32_t display, const wf_display *)
 *                                         the monitor for that display, or
 *                                         null: it was unplugged
 *   With WF_CAP_DISPLAY and CURSOR_FLIP:
 *     uint32_t display_wanted(uint32_t &index, uint32_t &w, uint32_t &h)
 *                                         changes with each mode picked;
 *                                         the size of the host's frames
 *     void display_shown()                a mode change is over: the cursor
 *                                         has to be set again
 *   With WF_CAP_VGA (needs HOST_WINDOW):
 *     IOReturn vga_frame(uint64_t window, uint64_t bytes, uint64_t offset,
 *                        uint32_t w, uint32_t h, uint32_t pitch,
 *                        uint32_t fence, void *ctx, uint64_t &held)
 *                                         a BGRA8 frame at `offset` of the
 *                                         host window (its CPU physical
 *                                         address and size) for the second
 *                                         screen, ready once
 *                                         windfall::frame_done(ctx, fence);
 *                                         w 0: no more frames, and none is
 *                                         read after it returns. held: the
 *                                         offset the host may still read,
 *                                         ~0 for none
 *   With WF_CAP_TURNS:
 *     uint64_t now_us()                   a clock that only goes forward
 *     bool start_thread(void (*)(void *), void *ctx)
 *                                         a kernel thread that never ends
 *     void polling_thread()               called on it first: it must not be
 *                                         woken late when the CPUs are busy
 *     void sleep(IOLock *, void *event, uint32_t us)
 *                                         lets go of the lock until wake() or
 *                                         `us` have passed; 0: only wake()
 *     void wake(IOLock *, void *event)
 *
 * And the KPI layer (vma2_kpi.hpp: kpi_* calls, MmioRegion,
 * CustomMetaClass, clone_vtable, set_vslot, install_vptr, mem_zero, klog),
 * reachable unqualified from namespace windfall.
 */

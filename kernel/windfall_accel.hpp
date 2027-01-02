// SPDX-License-Identifier: MIT
#pragma once
/* The kernel half of Windfall: WindfallAccelerator, which owns an AMD
 * Polaris (GFX8) card's GFX ring for every process on the host.
 *
 * windfall-amdgpu (as root) posts the card, loads its firmware through the SMU,
 * starts the GFX ring in VRAM and hands the ring to this service. From then
 * on any process can open its user client, map the VRAM aperture and submit
 * indirect buffers it wrote there; the kernel owns the ring and the register
 * BAR. Navi 22 (GFX10.3) works the same way, but its clients run in VMID 1, whose
 * page table (windfall-amdgpu's) maps all of VRAM. On Polaris clients run in VMID 0 with physical VRAM access and can reach the host
 * memory mapped into the GPU's MC space, and any client can hang the GPU:
 * treat the service as root-equivalent (the card is only on test setups).
 *
 * The user-client interface is windfall/include/windfall_abi.h.
 *
 * On the Pi 5 it is a loadable module (hosts/pi5). A host that compiles it in provides
 * windfall_host_impl.hpp next to its glue (see windfall_host.hpp for what it
 * must define): the KPI layer, DMA facts, and which optional parts it builds.
 */

#include "windfall_host_impl.hpp"

namespace windfall {

constexpr uint64_t kSoundBytes = 4u << 20; // the unit of Polaris's AGP aperture, which ends where the window does
constexpr uint32_t kSoundRegs = 0x4000;

// What the host knows about the card when it publishes the service.
struct Card {
    IOService *nub;          // the GPU's PCI nub; the service attaches under it
    uint64_t vramCpu;        // CPU physical address of the VRAM aperture (BAR0)
    uint64_t vramBytes;      // and its size
    uint64_t regsCpu;        // CPU physical address of the register BAR (BAR5)
    uint32_t regsBytes;
    uint32_t vramMiB;        // CONFIG_MEMSIZE; 0 for a card not posted yet (HANDOFF reads it again)
    uint16_t device;         // PCI device and revision: they pick the model name
    uint8_t revision;
    uint32_t subsystem;      // subsystem vendor | subsystem << 16 (IDS)
    IOMemoryDescriptor *rom; // a copy of the option ROM the service keeps (WF_MAP_ROM), or null
    uint32_t romBytes;
    uint64_t hostPa;         // host RAM reserved for the GPU (WF_CAP_HOST_WINDOW): CPU physical address
    uint64_t hostBytes;      // and size; 0 when there is none
#if WF_HOST_PIECES
    const IOAddressRange *hostPieces = nullptr; // what the window is made of, kept for good; hostPa is then only where shaders see it
    uint32_t hostPieceCount = 0;
#endif
    const void *hostCtx;     // passed to the host's scanout functions
    uint32_t capsOff;        // WF_CAP_* bits this build has but this machine does not
    bool acceleratorOnly;    // never an IOGPU, whatever WF_HOST_IOGPU says
    void (*startDma)() = nullptr; // called at a GFX10 card's HANDOFF, once its page table is in place: bus mastering on. Or null
    uint64_t soundCpu = 0;   // CPU physical address of the registers of the card's HD Audio function, ready to use, or 0. With
                             // it the host window's last kSoundBytes are that function's (WF_CAP_HOST_WINDOW)
    uint64_t hostKept = 0;   // of the host window, right before those: the host's own, for what the card has to reach
    void (*startDmaFor)(const void *hostCtx) = nullptr; // as startDma, for a host without writable data of its own
};

void publish(const Card &card) noexcept;

#if WF_HOST_CAPS & WF_CAP_CURSOR_FLIP
// CRTC0's hardware cursor (Navi 22: the pipe in use), for a host display that does not copy its screen to the card:
// the w x h premultiplied BGRA pixels at px (stride bytes per row, up to 128 x 128) with their top-left at x, y;
// px nullptr hides it. ctx is the accelerator, as the host's mirror() got it.
void hw_cursor(void *ctx, const uint8_t *px, uint32_t stride, uint32_t w, uint32_t h, int32_t x, int32_t y) noexcept;
// Show scanout buffer SLOT (0 to 2: VRAM +16 MiB + 8 MiB * slot) there from the next vertical blank.
void flip(void *ctx, uint32_t slot) noexcept;
#endif

#if WF_HOST_CAPS & WF_CAP_VGA
// Waits until the GPU has reached fence seq: for the host's thread that copies out what vga_frame() brought.
bool frame_done(void *ctx, uint32_t seq, uint32_t timeoutUs) noexcept;
#endif

} // namespace windfall

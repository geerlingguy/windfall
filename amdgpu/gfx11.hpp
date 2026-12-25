// SPDX-License-Identifier: MIT
#pragma once
// RDNA3 (GFX11) bring-up for windfall-amdgpu: Navi 32 (Radeon PRO W7700) from posted to a compute shader.
// As with Navi 22, everything it touches lives in VRAM: no bus mastering, no interrupts.
#include "gfx10.hpp"

#include <memory>
#include <vector>

namespace windfall::amdgpu {

// Radeon PRO W7700. The RX 7700 XT and 7800 XT (747e) have the same chip, but nobody has tried them.
inline bool is_navi32(uint16_t deviceId) { return deviceId == 0x7470; }

// CONFIG_MEMSIZE in MiB: 0 before the card is posted.
uint32_t gfx11_memsize(const Bus &bus);
// Waits until the card's own boot firmware has finished (needed before posting).
bool gfx11_wait_boot(const Bus &bus);
// Prints the IP discovery table and the state of the PSP and SMU, and of the graphics engine once it is started.
int gfx11_status(const Bus &bus);
// Parses and lists the firmware images in fwDir. No hardware.
int gfx11_firmware_check(const char *fwDir);
// Loads the firmware through the PSP, starts the GFX ring in VRAM and runs the ring, fence and shader tests. Needs a
// posted card whose PSP has not been started since its last reset. Returns 0 when all pass.
int gfx11_ring_test(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const Gfx10Power &power = {});
// Resets the whole card through its SMU if its PSP runs; a bus reset does not stop the PSP on this chip. Afterwards the
// card needs its PCI configuration restored, and posting.
int gfx11_reset(const Bus &bus);
// The same start and tests; then fills in what the kernel needs to take over the ring.
int gfx11_init(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const Gfx10Power &power, Handoff &out);
// These do what their gfx10 counterparts do; the custom profile is Navi 22's alone.
bool gfx11_write_card(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const char *path);
int gfx11_modeset(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const ModeRequest &want = {},
                  wf_display *follow = nullptr); // never UEFI's mode
int gfx11_display_port(const Bus &bus, const Gfx10Vbios &vbios);
bool gfx11_sound_connected(const Bus &bus, bool &dp); // for `windfall-amdgpu audio`: a monitor is on the link in use
bool gfx11_screen(const Bus &bus, const Gfx10Vbios &vbios, Gfx10Screen &out);
extern const ScreenCalls kGfx11ScreenCalls;
int gfx11_display_watch(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const DisplayHost &host, unsigned rounds = 0);
int gfx11_display_status(const Bus &bus);
int gfx11_display_edid(const Bus &bus, const Gfx10Vbios &vbios);
int gfx11_clocks(const Bus &bus, int sclkMHz, int mclkMHz, int profile);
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
    // Lets the block reach these pieces, instead of earlier ones, and returns the address where they follow each other; 0:
    // it can't. The last 4 KiB are its own. When run() comes back, what the commands wrote there has arrived.
    virtual uint64_t share(const std::vector<HostMemory> &pieces) = 0;
};
// Needs a started card. Empty if the block doesn't start.
std::unique_ptr<VideoBlock> gfx11_video(const Bus &bus, const char *fwDir);
int gfx11_run_kernel(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const char *path, const char *check);

} // namespace windfall::amdgpu

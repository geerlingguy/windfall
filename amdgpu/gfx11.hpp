// SPDX-License-Identifier: MIT
#pragma once
// RDNA3 (GFX11) bring-up for pectin-amdgpu: Navi 32 (Radeon PRO W7700) from posted to a compute shader.
// As with Navi 22, everything it touches lives in VRAM: no bus mastering, no interrupts.
#include "gfx10.hpp"

namespace pectin::amdgpu {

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
// Prints clocks, load, temperatures, power and fan of a started card.
int gfx11_clocks(const Bus &bus);

} // namespace pectin::amdgpu

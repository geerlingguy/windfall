// SPDX-License-Identifier: MIT
#pragma once
// RDNA2 (GFX10.3) bring-up for pectin-amdgpu: Navi 22 (RX 6700 XT) from posted to a compute shader.
// Everything the start touches lives in VRAM: no bus mastering, no interrupts. The page table for clients also maps
// Bus::hostBus, which the card can reach once the kernel turns bus mastering on (HANDOFF).
#include "gfx8.hpp"

namespace pectin::amdgpu {

inline bool is_navi22(uint16_t deviceId) { return deviceId == 0x73df; }

// What the start code needs from the VBIOS's firmwareinfo table (atomfirmware.h, atom_firmware_info_v3_x).
struct Gfx10Vbios {
    uint32_t capability = 0; // firmware_capability
    uint32_t reservedKb = 0; // fw_reserved_size_in_kb (v3.4), 0 = unknown
    uint32_t refClock = 0;   // in 10 kHz: smu_info's core_refclk_10khz, then the clocks the card boots with
    uint32_t engineClock = 0, memoryClock = 0;
};

// CONFIG_MEMSIZE in MiB: 0 before the card is posted.
uint32_t gfx10_memsize(const Bus &bus);
// Waits until the card's own boot firmware has finished (needed before posting).
bool gfx10_wait_boot(const Bus &bus);
// Prints the IP discovery table and the PSP, SMU, RLC and CP state. Reads registers and VRAM only.
int gfx10_status(const Bus &bus);
int gfx10_modeset(const Bus &bus);         // UEFI's mode again, with a test pattern 16 MiB into VRAM
int gfx10_display_status(const Bus &bus); // what the display engine shows; read only
// Writes what radeonsi has to know about the card to a text file. Selects shader arrays: only while nothing draws.
bool gfx10_write_card(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const char *path);
// Parses and lists the firmware images in fwDir. No hardware.
int gfx10_firmware_check(const char *fwDir);
// Loads the firmware through the PSP, starts the GFX ring in VRAM and runs the ring, fence and shader
// tests. Needs a posted card whose PSP has not been started since its last reset. Returns 0 when all pass.
int gfx10_ring_test(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios);
// The same start and tests; then fills in what the kernel needs to take over the ring.
int gfx10_init(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, Handoff &out);
// The same start and tests; then runs a kernel compiled by pectin-aco --gfx 10, as gfx_run_kernel does.
int gfx10_run_kernel(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const char *path, const char *check);

} // namespace pectin::amdgpu

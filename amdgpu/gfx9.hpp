// SPDX-License-Identifier: MIT
#pragma once
// GFX9 bring-up for windfall-amdgpu: Vega 10 (RX Vega 56 and 64) from cold to a Metal kernel. Everything the start
// touches lives in VRAM: no bus mastering, no interrupts.
#include "gfx8.hpp"

#include <functional>

struct windfall_pm_host;

namespace windfall::amdgpu {

inline bool is_vega10(uint16_t deviceId) { return deviceId == 0x687f; }

struct Gfx9Vbios {
    uint32_t scratch7 = 0; // register: bios_scratch_reg_startaddr of the firmwareinfo table, plus 7
    uint32_t bytes = 0;    // the VBIOS's size
};

// The firmware files this start was written with, by their checksum: linux-firmware 20261124.
struct Gfx9Sum {
    const char *file, *sha256;
};
extern const Gfx9Sum *gfx9_sums; // ends with a null; the simulator has its own files

// CONFIG_MEMSIZE in MiB. It says nothing about whether the card is posted: it outlives a bus reset.
uint32_t gfx9_memsize(const Bus &bus);
// Runs asicInit unless the VBIOS's scratch register says that it ran, and checks what it left. Returns 0 on success.
int gfx9_post(const Bus &bus, const Gfx9Vbios &vbios, const std::function<int()> &asicInit);
// Prints the memory hubs', PSP, RLC and CP state. Reads registers only.
int gfx9_status(const Bus &bus, const Gfx9Vbios &vbios);
// Parses and lists the firmware images in fwDir and compares the files' checksums. No hardware.
int gfx9_firmware_check(const char *fwDir);
// Loads the firmware through the PSP, starts the GFX ring in VRAM and runs the ring, fence and shader tests. Needs a
// posted card whose PSP has not been started since its last reset. A start that fails ends with the engine halted.
// pm: registers and limits for power management, null: none. Returns 0 when all pass.
int gfx9_ring_test(const Bus &bus, const char *fwDir, const Gfx9Vbios &vbios, const windfall_pm_host *pm);
// Checks the PACO file, starts the card as gfx9_ring_test does and runs the kernel with its checks (gfx_client_run_kernel)
// in VMID 1. A kernel that hangs ends like a failed start. Returns 0 when all pass.
int gfx9_run_kernel(const Bus &bus, const char *fwDir, const Gfx9Vbios &vbios, const windfall_pm_host *pm, const char *path,
                    const char *check);
// Prints clocks, temperatures, fan and power (vega10_pm_clocks), and waits for a start that is still at work.
int gfx9_clocks(const Gfx9Vbios &vbios, const windfall_pm_host *pm, int sclkMHz, int mclkMHz);

} // namespace windfall::amdgpu

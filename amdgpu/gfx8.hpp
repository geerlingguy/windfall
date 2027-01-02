#pragma once
// Graphics-engine (GFX8 / GCN 4) bring-up for windfall-amdgpu: command processor
// firmware, the GFX ring and its tests. Everything the GPU touches lives in the
// VRAM aperture, so none of this needs bus mastering, a GART or interrupts.
#include <cstdint>

#include "pm/windfall_pm.h"
#include "video_block.hpp"

struct windfall_pm_host;

namespace windfall::amdgpu {

struct Bus {
    void *cookie;
    uint32_t (*rd)(void *cookie, uint32_t reg);
    void (*wr)(void *cookie, uint32_t reg, uint32_t value);
    volatile uint8_t *vram; // CPU view of the VRAM BAR, starting at the MC frame-buffer base
    uint64_t vramSize;      // bytes visible through the BAR
    uint16_t deviceId;      // PCI device and revision IDs: pick the SMC firmware variant
    uint8_t revision;
    // Set for a client of the kernel's WindfallAccelerator, which needs
    // no root: rd and wr are null, and work goes through the kernel's ring.
    uint32_t (*submit)(void *cookie, uint64_t ib, uint32_t dwords) = nullptr; // fence value, 0 on failure
    bool (*wait)(void *cookie, uint32_t fence) = nullptr;
    uint64_t fbMc = 0; // MC address of aperture offset 0
    uint64_t area = 0; // aperture offset of the 4 MiB client area
    bool gfx10 = false; // a client on Navi: its packets differ, and kernels must be compiled for it
    bool gfx11 = false; // with gfx10: a client on Navi 32 or 33
    bool navi33 = false; // with gfx11
    bool gfx10_1 = false; // with gfx10: a client on Navi 14
    bool gfx12 = false; // with gfx10: a client on Navi 48
    bool gfx9 = false; // a client on Vega 10
    // gfx_init: when set, power management (Linux SMU7 powerplay, pm/) is
    // enabled right after the SMU loads the microcode, as amdgpu orders it.
    const windfall_pm_host *pm = nullptr;
    // gfx10_init: host memory the kernel lets the card reach (HOST), mapped for clients at its bus address
    uint64_t hostBus = 0, hostBytes = 0;
};

// Polaris 10/20/30 (RX 470/480/570/580/590): 4 shader engines, 256-bit memory.
// Polaris 11 (RX 460/560): 2 shader engines. Polaris 12 (RX 540/550) and other IDs are not supported.
inline bool is_polaris10(uint16_t deviceId, uint8_t rev) { return polaris_chip(deviceId, rev) == 10; }
inline bool is_polaris11(uint16_t deviceId, uint8_t rev) { return polaris_chip(deviceId, rev) == 11; }
inline const char *firmware_chip(uint16_t deviceId, uint8_t rev) {
    const int c = polaris_chip(deviceId, rev);
    return c == 10 ? "polaris10" : c == 12 ? "polaris12" : "polaris11";
}

// What gfx_init hands to WindfallAccelerator (its HANDOFF selector).
struct Handoff {
    uint64_t ringOffset, ringDwords, wptr, fenceOffset, fence, fbMc, clientOffset, clientBytes;
    // Navi only (windfall_abi.h, HANDOFF): registers as dword offsets, and the memory size
    uint64_t gfx = 8, rptrReg = 0, wptrReg = 0, hdpFlushReg = 0, hdpInvalidateReg = 0, vramMiB = 0;
    uint64_t queuesOffset = 0, queues = 0; // compute queues, WF_QUEUES(); 0: none
};

// Prints the GRBM, CP, RLC and memory-controller state. Reads registers only.
void gfx_status(const Bus &bus);
void print_thermal(const Bus &bus);
int gpu_temperature(const Bus &bus); // degrees C, -1 if no valid reading
bool gfx8_load(const Bus &bus, int &percent, int &celsius); // of a card that runs; -1: no reading
bool dpm_running(const Bus &bus);    // the SMC runs power management (gfx-init set it up)
bool dpm_memory_levels(const Bus &bus, uint32_t mask); // which memory clock levels DPM may pick, bit per level
int set_fan_percent(const Bus &bus, uint32_t pct);

// Loads the graphics microcode from `fwDir` (linux-firmware's amdgpu files:
// `<chip>_rlc.bin`, `_pfp`, `_ce`, `_me`, `_mec` and the SMC image), starts
// the GFX ring in VRAM and runs the ring and shader tests. By default the SMC
// is started and the SMU loads the microcode, as Linux does on Polaris;
// `direct` writes it through the CP's own ports instead (amdgpu 4.14's
// fw_load_type=0). Returns 0 when every test passes.
int gfx_ring_test(const Bus &bus, const char *fwDir, const char *chip, bool direct);

// Brings the GFX ring up as gfx_ring_test does, then runs a kernel compiled by
// windfall-aco (`path`, a PACO file) and checks its results. `check` names the
// kernel's checks: "copy-bytes" is for pectin_copy_bytes, "fill-buffer" runs Pectin's pectin_fill_buffer kernel over
// several byte ranges and compares every byte. Returns 0 when all pass.
int gfx_run_kernel(const Bus &bus, const char *fwDir, const char *chip, bool direct, const char *path,
                   const char *check);

// Brings the GPU up as gfx_ring_test does (without the tests) and fills in
// what the kernel needs to take over the ring. Returns 0 on success.
int gfx_init(const Bus &bus, const char *fwDir, const char *chip, bool direct, Handoff &out);

// Runs a PACO kernel's checks through the kernel's ring as an ordinary
// client (bus.submit set). Returns 0 when all pass.
int gfx_client_run_kernel(const Bus &bus, const char *path, const char *check);
// Whether gfx_client_run_kernel would take the file, the check and the size of the BAR; says why not. No hardware.
bool gfx_client_takes_kernel(const Bus &bus, const char *path, const char *check);

// The video encoders and the decoder of a started card (polaris_video.inc). Empty if they don't start.
std::unique_ptr<VideoBlock> gfx8_video(const Bus &bus, const char *fwDir);

} // namespace windfall::amdgpu

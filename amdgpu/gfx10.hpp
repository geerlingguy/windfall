// SPDX-License-Identifier: MIT
#pragma once
// RDNA2 (GFX10.3) bring-up for windfall-amdgpu: Navi 22 (RX 6700 XT) from posted to a compute shader.
// Everything the start touches lives in VRAM: no bus mastering, no interrupts. The page table for clients also maps
// Bus::hostBus, which the card can reach once the kernel turns bus mastering on (HANDOFF).
#include "gfx8.hpp"
#include "windfall_abi.h"

#include <utility>
#include <vector>
#include <functional>

namespace windfall::amdgpu {

inline bool is_navi22(uint16_t deviceId) { return deviceId == 0x73df; }
inline bool is_navi14(uint16_t deviceId) { return deviceId == 0x7341; } // Radeon Pro W5500 (namespace navi14 below)

// What the start code needs from the VBIOS's firmwareinfo table (atomfirmware.h, atom_firmware_info_v3_x).
struct Gfx10Vbios {
    uint32_t capability = 0; // firmware_capability
    uint32_t reservedKb = 0; // fw_reserved_size_in_kb (v3.4), 0 = unknown
    uint32_t refClock = 0;   // in 10 kHz: smu_info's core_refclk_10khz, then the clocks the card boots with
    uint32_t engineClock = 0, memoryClock = 0;
    const uint8_t *powerPlay = nullptr, *board = nullptr; // tables powerplayinfo and smc_dpm_info, for power management
    const uint8_t *connectors = nullptr, *gpioPins = nullptr; // displayobjectinfo v1.4 and gpio_pin_lut v2.1
    const uint8_t *rom = nullptr; // all of it, for the display controller's firmware
    uint32_t romBytes = 0;
    // Runs one of the VBIOS's command tables, with its parameters in dwords: Navi 14's display is set up through them
    std::function<bool(int table, uint32_t *params, int dwords)> command;
    int connector = -1; // the display port to use, as info counts them; -1: the first with a monitor
};
// Power management at the start: on unless off is set.
struct Gfx10Power {
    bool off = false;
    uint32_t limitW = 0;    // 0: the card's own limit
    uint32_t maxMHz = 0;    // engine clock; 0: the card's own
    uint64_t features = 0;  // SMU feature bits instead of ours
    bool highMemory = false; // hold the memory at its highest clock
    bool step = false;       // Navi 14: switch the SMU's features on one by one, to find one that stops it
    bool pll = false;        // Navi 14: the engine clock from its PLL, not the DFLL
    bool softTable = false;  // Navi 14: the power table from the SMU's firmware file, not the VBIOS
    std::vector<std::pair<uint32_t, uint16_t>> patches = {}; // Navi 14: 16-bit words to change in the SMU's part, by byte offset
};

// CONFIG_MEMSIZE in MiB: 0 before the card is posted.
uint32_t gfx10_memsize(const Bus &bus);
// Waits until the card's own boot firmware has finished (needed before posting).
bool gfx10_wait_boot(const Bus &bus);
// Whether the card's security processor runs: a start needs a reset then. Only for a card that is posted.
bool gfx10_started(const Bus &bus);
// Prints the IP discovery table and the PSP, SMU, RLC and CP state. Reads registers and VRAM only.
int gfx10_status(const Bus &bus);
// The requested one of the monitor's modes (hz 0: its fastest rate). Without a request (width 0) UEFI's mode again, or
// 1920x1080 if it set none (own: always). With a test pattern 16 MiB into VRAM.
// follow: for a host whose desktop takes the size (WF_CAP_DISPLAY without CURSOR_FLIP). Without a request the monitor's
// best mode up to 340 MHz, and *follow becomes what to offer the host; its count stays 0 if the mode is unknown.
struct ModeRequest {
    uint32_t width = 0, height = 0, hz = 0;
};
int gfx10_modeset(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, bool own, const ModeRequest &want = {},
                  wf_display *follow = nullptr);
// The mode the host wants: serial changes with each pick, index is among those offered. Its frames may be smaller.
struct DisplayPick {
    uint32_t serial = 0, index = 0, width = 0, height = 0;
};
// What gfx10_display_watch tells the host's display and asks of it.
struct DisplayHost {
    std::function<bool(const wf_display &)> modes;      // a monitor was connected
    std::function<DisplayPick()> wanted;
    std::function<void()> hold;                         // a mode change begins
    std::function<void(uint32_t millihertz)> shown;     // and is over
};
// Offers the connected monitor's modes to the host, each time one is connected, and sets those it picks. The picture is
// the host's: this sets the size, and has the card enlarge smaller frames. Ends after `rounds` looks a tenth of a second apart, 0: never.
int gfx10_display_watch(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const DisplayHost &host, unsigned rounds = 0);
// The port with the monitor, as desk-auto.sh reads it.
int gfx10_display_port(const Bus &bus, const Gfx10Vbios &vbios);
bool gfx10_sound_connected(const Bus &bus, bool &dp); // for `windfall-amdgpu audio`: a monitor is on the link in use
// The picture gfx10_modeset put up, for a mirror that runs outside the kernel (the Pi's).
struct Gfx10Screen {
    uint32_t pipe = 0, hpd = 0;
    uint32_t width = 0, height = 0, pitch = 0; // pixels
    uint32_t modeWidth = 0, modeHeight = 0;    // of the timing: larger if the card enlarges the picture
    uint32_t hubPerPixel = 0;                  // cycles of the hub's timer, 16.16
    uint64_t home = 0, shown = 0;              // GPU addresses: gfx10_modeset's surface, and the one shown now
};
bool gfx10_screen(const Bus &bus, const Gfx10Vbios &vbios, Gfx10Screen &out);
// What a mirror does with it, on either Navi.
struct ScreenCalls {
    // Shows pictures of w x h, enlarged to the mode with their shape kept, rows of whole 64 pixels. False: it can't.
    bool (*frame)(const Bus &bus, Gfx10Screen &s, uint32_t w, uint32_t h);
    void (*flip)(const Bus &bus, const Gfx10Screen &s, uint64_t mc); // at the next vertical blank
    bool (*flip_pending)(const Bus &bus, const Gfx10Screen &s);
    // 128 x 128 premultiplied BGRA pixels at mc, their corner at x, y (may be negative); mc 0: none.
    void (*cursor)(const Bus &bus, const Gfx10Screen &s, uint64_t mc, int32_t x, int32_t y);
    bool (*plugged)(const Bus &bus, const Gfx10Screen &s);
};
extern const ScreenCalls kGfx10ScreenCalls;
constexpr uint32_t kGfx10CursorSide = 128;
int gfx10_display_status(const Bus &bus); // what the display engine shows; read only
int gfx10_display_edid(const Bus &bus, const Gfx10Vbios &vbios); // is a monitor connected, its EDID and modes
// Switches the HDMI link and its pixel clock off, or on again for 1920x1080 at 60 Hz, through the display controller's
// firmware, which it starts if need be. The pipe behind the link stays as it is.
int gfx10_display_link(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, bool on);
// Starts power management on a card gfx10_init started without it.
int gfx10_power(const Bus &bus, const Gfx10Vbios &vbios, const Gfx10Power &power);
// Prints clocks, load, temperatures, power and fan. sclkMHz above 0 holds the engine clock there, 0 frees it.
// mclkMHz: the memory's lowest clock from now on, 0 for the card's own. -1 leaves either clock alone.
int gfx10_clocks(const Bus &bus, int sclkMHz, int mclkMHz, int profile);
// Writes what radeonsi has to know about the card to a text file. Selects shader arrays: only while nothing draws.
bool gfx10_write_card(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const char *path);
// Parses and lists the firmware images in fwDir. No hardware.
int gfx10_firmware_check(const char *fwDir);
// Loads the firmware through the PSP, starts the GFX ring in VRAM and runs the ring, fence and shader
// tests. Needs a posted card whose PSP has not been started since its last reset. Returns 0 when all pass.
int gfx10_ring_test(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const Gfx10Power &power = {});
// The same start and tests; then fills in what the kernel needs to take over the ring.
int gfx10_init(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const Gfx10Power &power, Handoff &out);
// The same start and tests; then runs a kernel compiled by windfall-aco --gfx 10, as gfx_run_kernel does.
int gfx10_run_kernel(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const char *path, const char *check);

// RDNA1 (GFX10.1): Navi 14 (Radeon Pro W5500). gfx10.cpp built for its registers.
namespace navi14 {
int gfx10_status(const Bus &bus);
int gfx10_firmware_check(const char *fwDir);
int gfx10_ring_test(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const Gfx10Power &power = {});
int gfx10_run_kernel(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const char *path, const char *check); // --gfx 10.1
int gfx10_power(const Bus &bus, const Gfx10Vbios &vbios, const Gfx10Power &power);
int gfx10_clocks(const Bus &bus, int sclkMHz, int mclkMHz, int profile);
bool gfx10_runs(const Bus &bus); // started since the last reset
int gfx10_init(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const Gfx10Power &power, Handoff &out);
bool gfx10_write_card(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const char *path);
int gfx10_modeset(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, bool own, const ModeRequest &want = {},
                  wf_display *follow = nullptr);
int gfx10_display_watch(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const DisplayHost &host, unsigned rounds = 0);
int gfx10_display_port(const Bus &bus, const Gfx10Vbios &vbios);
bool gfx10_sound_connected(const Bus &bus, bool &dp);
bool gfx10_screen(const Bus &bus, const Gfx10Vbios &vbios, Gfx10Screen &out);
extern const ScreenCalls kGfx10ScreenCalls;
int gfx10_display_status(const Bus &bus);
int gfx10_display_edid(const Bus &bus, const Gfx10Vbios &vbios);
int gfx10_display_link(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, bool on);
} // namespace navi14

} // namespace windfall::amdgpu

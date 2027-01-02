// SPDX-License-Identifier: MIT
#pragma once
// RDNA3 (GFX11) bring-up for windfall-amdgpu: Navi 32 (Radeon PRO W7700) and Navi 33 (RX 7600) from posted to a compute shader.
// As with Navi 22, everything it touches lives in VRAM: no bus mastering, no interrupts.
#include "gfx10.hpp"
#include "video_block.hpp"
#include "windfall_navi32.hpp"

namespace windfall::amdgpu {

// Radeon RX 7600, 7600 XT, 7600M XT (GPD G1), 7600S, 7700S and PRO W7600: one ID, told apart by revision.
inline bool is_navi33(uint16_t deviceId) { return deviceId == 0x7480; }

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
// restore: gives the card its PCI configuration back. With it, 0 means that the card is as after power-on.
int gfx11_reset(const Bus &bus, const std::function<bool()> &restore = {});
// Whether the card's security processor runs: a start needs a reset then. Only for a card that is posted.
bool gfx11_started(const Bus &bus);
// The same start and tests; then fills in what the kernel needs to take over the ring.
int gfx11_init(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const Gfx10Power &power, Handoff &out);
// These do what their gfx10 counterparts do; the custom profile is Navi 22's alone.
bool gfx11_write_card(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const char *path);
int gfx11_modeset(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const ModeRequest &want = {},
                  wf_display *follow = nullptr); // never UEFI's mode
int gfx11_display_port(const Bus &bus, const Gfx10Vbios &vbios);
bool gfx11_sound_connected(const Bus &bus, bool &dp); // for `windfall-amdgpu audio`: a monitor is on the link in use
bool gfx11_screen(const Bus &bus, const Gfx10Vbios &vbios, Gfx10Screen &out);
uint32_t gfx11_monitor_id(const Bus &bus, const Gfx10Vbios &vbios); // as gfx12_monitor_id
std::unique_ptr<displays::Heads> gfx11_heads(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, Fill fill);
void gfx11_flush(const Bus &bus);
extern const ScreenCalls kGfx11ScreenCalls;
int gfx11_display_watch(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const DisplayHost &host, unsigned rounds = 0);
int gfx11_display_status(const Bus &bus);
int gfx11_display_edid(const Bus &bus, const Gfx10Vbios &vbios);
int gfx11_clocks(const Bus &bus, int sclkMHz, int mclkMHz, int profile);
bool gfx11_load(const Bus &bus, int &percent, int &celsius);
// Needs a started card. Empty if the block doesn't start.
std::unique_ptr<VideoBlock> gfx11_video(const Bus &bus, const char *fwDir);
int gfx11_run_kernel(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const char *path, const char *check);

// Navi 33: gfx11.cpp built for its registers.
namespace navi33 {
uint32_t gfx11_memsize(const Bus &bus);
bool gfx11_wait_boot(const Bus &bus);
int gfx11_status(const Bus &bus);
int gfx11_firmware_check(const char *fwDir);
int gfx11_ring_test(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const Gfx10Power &power = {});
int gfx11_reset(const Bus &bus, const std::function<bool()> &restore = {});
bool gfx11_started(const Bus &bus);
int gfx11_init(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const Gfx10Power &power, Handoff &out);
bool gfx11_write_card(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const char *path);
int gfx11_modeset(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const ModeRequest &want = {},
                  wf_display *follow = nullptr);
int gfx11_display_port(const Bus &bus, const Gfx10Vbios &vbios);
bool gfx11_sound_connected(const Bus &bus, bool &dp);
bool gfx11_screen(const Bus &bus, const Gfx10Vbios &vbios, Gfx10Screen &out);
uint32_t gfx11_monitor_id(const Bus &bus, const Gfx10Vbios &vbios);
std::unique_ptr<displays::Heads> gfx11_heads(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, Fill fill);
void gfx11_flush(const Bus &bus);
extern const ScreenCalls kGfx11ScreenCalls;
int gfx11_display_watch(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const DisplayHost &host, unsigned rounds = 0);
int gfx11_display_status(const Bus &bus);
int gfx11_display_edid(const Bus &bus, const Gfx10Vbios &vbios);
int gfx11_clocks(const Bus &bus, int sclkMHz, int mclkMHz, int profile);
bool gfx11_load(const Bus &bus, int &percent, int &celsius);
std::unique_ptr<VideoBlock> gfx11_video(const Bus &bus, const char *fwDir);
int gfx11_run_kernel(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const char *path, const char *check);
} // namespace navi33

} // namespace windfall::amdgpu

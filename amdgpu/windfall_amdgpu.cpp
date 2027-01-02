/*
 * windfall-amdgpu: bring up a display on an AMD Polaris (DCE 11.2) GPU on the
 * Pi 5's external PCIe port, from user space.
 *
 * The kext posts the card at boot (pectin's drivers/pci/pcie1_devices.cpp) and lets
 * an administrator map its BARs through WindfallPCIUserClient. This tool maps
 * the register and VRAM BARs, runs the VBIOS display command tables through
 * the same AtomBIOS interpreter (kernel/atom_bios.cpp), programs the
 * graphics surface and draws a test pattern.
 *
 * The mode-set sequence and the command table arguments follow Linux amdgpu's
 * non-DC display path at v6.12/v6.18: dce_v11_0.c, atombios_crtc.c,
 * atombios_encoders.c, atombios_dp.c, atombios_i2c.c and amdgpu_atombios.c (MIT, Copyright
 * Advanced Micro Devices, Inc.). Register offsets and fields come from
 * dce_11_2_d.h and dce_11_2_sh_mask.h; table layouts from atombios.h. It sends
 * single-link TMDS (DVI, or HDMI without audio) and DisplayPort.
 *
 * Usage: sudo windfall-amdgpu info | modeset [options] | pattern | off
 *        windfall-amdgpu info --rom FILE    (no hardware: parse a VBIOS dump)
 */

#include "atom_bios.hpp"
#include "dce11_screen.hpp"
#include "desktop_mac.hpp"
#include "displays.hpp"
#include "direct_frames.hpp"
#include "dp_link.hpp"
#include "gfx10.hpp"
#include "gfx11.hpp"
#include "gfx12.hpp"
#ifdef WINDFALL_MAC
#include "stock_mac.hpp"
#endif
#include "modes.hpp"
#include "hda.hpp"
#include "sound_mac.hpp"
#include "windfall_sound_abi.h"
#include "gfx8.hpp"
#include "gfx9.hpp"
#include "navi_rom.hpp"
#include "polaris_rom.hpp"
#include "soc15.hpp"
#include "pm/windfall_pm.h"
#include "video_server.hpp"
#include "windfall_abi.h"
#include "../video/client.hpp"

#include <climits>
#include <cerrno>
#include <csignal>
#include <cstdarg>
#include <ctime>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <cstring>
#include <ctime>
#include <unistd.h>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <fstream>
#include <iterator>
#include <vector>

#ifdef __linux__
#include <fcntl.h>
#include <linux/pci_regs.h>
#include <linux/vfio.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#endif
#if defined(__APPLE__)
#if defined(WINDFALL_MALUM)
#include "malum_iokit.h"
#else
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#endif
#include "windfall_service.h"
#include "kernel_host.hpp"
#include <libkern/OSCacheControl.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/mman.h>
#include "scanout_damage.h"
#include "rx_scanout.h"
#include <mach/mach_time.h>
#include <sys/stat.h>
#include <csignal>
#include <cerrno>
#endif

bool g_atom_trace = false;

namespace {

namespace atom = windfall::pci::atom;

// ---------------------------------------------------------------------------
// AtomBIOS master table indices and constants (atombios.h, ObjectID.h)
// ---------------------------------------------------------------------------
enum Command : int {
    kDIGxEncoderControl = 4,
    kSetPixelClock = 12,
    kEnableDispPowerGating = 13,
    kEnableScaler = 33,
    kBlankCRTC = 34,
    kEnableCRTC = 35,
    kSetCRTC_OverScan = 40,
    kSelectCRTC_Source = 42,
    kUpdateCRTC_DoubleBufferRegisters = 44,
    kSetDCEClock = 46,
    kSetCRTC_UsingDTDTiming = 49,
    kProcessI2cChannelTransaction = 54,
    kDIG1TransmitterControl = 76,
    kProcessAuxChannelTransaction = 78,
};
enum Data : int { kSmcDpmInfo = 2, kFirmwareInfo = 4, kSmuInfo = 8, kGPIO_Pin_LUT = 12, kGfxInfo = 14, kPowerPlayInfo = 15, kObject_Header = 22 };

constexpr uint8_t ATOM_DISABLE = 0, ATOM_ENABLE = 1, ATOM_INIT = 7;
constexpr uint8_t ATOM_ENCODER_MODE_DP = 0;
constexpr uint8_t ATOM_ENCODER_MODE_DVI = 2, ATOM_ENCODER_MODE_HDMI = 3;
constexpr uint8_t ATOM_ENCODER_CMD_SETUP = 0x0f, ATOM_ENCODER_CMD_SETUP_PANEL_MODE = 0x10;
constexpr uint8_t ATOM_ENCODER_CMD_DP_LINK_TRAINING_START = 0x08, ATOM_ENCODER_CMD_DP_LINK_TRAINING_COMPLETE = 0x0b,
                  ATOM_ENCODER_CMD_DP_VIDEO_OFF = 0x0c, ATOM_ENCODER_CMD_DP_VIDEO_ON = 0x0d;
constexpr uint8_t ATOM_TRANSMITTER_ACTION_DISABLE = 0, ATOM_TRANSMITTER_ACTION_ENABLE = 1,
                  ATOM_TRANSMITTER_ACTION_INIT = 7, ATOM_TRANSMITTER_ACTION_SETUP_VSEMPH = 11;
constexpr uint8_t PANEL_8BIT_PER_COLOR = 2;
constexpr uint8_t DCE_CLOCK_TYPE_DISPCLK = 0, DCE_CLOCK_TYPE_DPREFCLK = 1, ATOM_GCK_DFS = 8;
constexpr uint8_t ATOM_COMBOPHY_PLL0 = 20, ATOM_DP_DTO = 11;
constexpr uint16_t ATOM_HSYNC_POLARITY = 2, ATOM_VSYNC_POLARITY = 4;
constexpr uint8_t HW_I2C_WRITE = 1, HW_I2C_READ = 0, HW_ASSISTED_I2C_STATUS_SUCCESS = 1;
constexpr uint8_t kAsicIntDig[7] = {0x03, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e}; // ASIC_INT_DIGn_ENCODER_ID

constexpr uint8_t ENCODER_OBJECT_ID_INTERNAL_UNIPHY = 0x1E, ENCODER_OBJECT_ID_INTERNAL_UNIPHY1 = 0x20,
                  ENCODER_OBJECT_ID_INTERNAL_UNIPHY2 = 0x21, ENCODER_OBJECT_ID_INTERNAL_UNIPHY3 = 0x25;
constexpr uint8_t GRAPH_OBJECT_TYPE_ENCODER = 2;
constexpr uint8_t ATOM_I2C_RECORD_TYPE = 1, ATOM_HPD_INT_RECORD_TYPE = 2, ATOM_MAX_OBJECT_RECORD_NUMBER = 22;
constexpr uint16_t ATOM_DEVICE_TV_CV_SUPPORT = 0x0004 | 0x0100; // TV1 | CV

const char *connector_name(uint8_t id) {
    switch (id) {
    case 0x01: return "DVI-I (single link)";
    case 0x02: return "DVI-I (dual link)";
    case 0x03: return "DVI-D (single link)";
    case 0x04: return "DVI-D (dual link)";
    case 0x05: return "VGA";
    case 0x0C: return "HDMI type A";
    case 0x0D: return "HDMI type B";
    case 0x13: return "DisplayPort";
    case 0x14: return "eDP";
    default: return "other";
    }
}
bool is_dp(uint8_t connector_id) { return connector_id == 0x13 || connector_id == 0x14; }
bool is_hdmi(uint8_t connector_id) { return connector_id == 0x0C || connector_id == 0x0D; }

// ---------------------------------------------------------------------------
// DCE 11.2 registers (dword offsets, dce_11_2_d.h) for CRTC 0. Add
// kCrtcOffset[n] for other CRTCs. dce11_screen.hpp has those of the picture and the cursor.
// ---------------------------------------------------------------------------
using namespace windfall::dce11;
constexpr uint32_t kHpdOffset[6] = {0x0, 0x8, 0x10, 0x18, 0x20, 0x28};
enum : uint32_t {
    mmVGA_RENDER_CONTROL = 0xc0,
    mmVGA_HDP_CONTROL = 0xca,
    mmD1VGA_CONTROL = 0xcc,
    mmPIPE0_DMIF_BUFFER_CONTROL = 0x321,
    mmCONFIG_MEMSIZE = 0x150a,
    mmHDP_MEM_COHERENCY_FLUSH_CNTL = 0x1520,
    mmDC_HPD_INT_STATUS = 0x1898,
    mmDC_HPD_CONTROL = 0x189a,
    mmGRPH_CONTROL = 0x1a01,
    mmGRPH_LUT_10BIT_BYPASS = 0x1a02,
    mmGRPH_SWAP_CNTL = 0x1a03,
    mmGRPH_SECONDARY_SURFACE_ADDRESS = 0x1a05,
    mmGRPH_SECONDARY_SURFACE_ADDRESS_HIGH = 0x1a08,
    mmGRPH_SURFACE_OFFSET_X = 0x1a09,
    mmGRPH_SURFACE_OFFSET_Y = 0x1a0a,
    mmGRPH_X_START = 0x1a0b,
    mmGRPH_Y_START = 0x1a0c,
    mmINPUT_GAMMA_CONTROL = 0x1a10,
    mmGRPH_FLIP_CONTROL = 0x1a12,
    mmPRESCALE_GRPH_CONTROL = 0x1a2d,
    mmINPUT_CSC_CONTROL = 0x1a35,
    mmOUTPUT_CSC_CONTROL = 0x1a3c,
    mmDENORM_CONTROL = 0x1a50,
    mmDEGAMMA_CONTROL = 0x1a58,
    mmGAMUT_REMAP_CONTROL = 0x1a59,
    mmDC_LUT_RW_MODE = 0x1a78,
    mmDC_LUT_RW_INDEX = 0x1a79,
    mmDC_LUT_30_COLOR = 0x1a7c,
    mmDC_LUT_WRITE_EN_MASK = 0x1a7e,
    mmDC_LUT_CONTROL = 0x1a80,
    mmDC_LUT_BLACK_OFFSET_BLUE = 0x1a81,
    mmDC_LUT_BLACK_OFFSET_GREEN = 0x1a82,
    mmDC_LUT_BLACK_OFFSET_RED = 0x1a83,
    mmDC_LUT_WHITE_OFFSET_BLUE = 0x1a84,
    mmDC_LUT_WHITE_OFFSET_GREEN = 0x1a85,
    mmDC_LUT_WHITE_OFFSET_RED = 0x1a86,
    mmREGAMMA_CONTROL = 0x1aa0,
    mmALPHA_CONTROL = 0x1abc,
    mmLB_DATA_FORMAT = 0x1ac0,
    mmLB_MEMORY_CTRL = 0x1ac1,
    // Display urgency (dce_11_2_d.h, per CRTC): two watermark sets, A and B, picked by the mask register
    mmDPG_WATERMARK_MASK_CONTROL = 0x1b32,
    mmDPG_PIPE_URGENCY_CONTROL = 0x1b33,
    mmLB_DESKTOP_HEIGHT = 0x1ac3,
    mmVIEWPORT_START = 0x1b5c,
    mmVIEWPORT_SIZE = 0x1b5d,
    mmCRTC_H_TOTAL = 0x1b80,
    mmCRTC_V_TOTAL = 0x1b87,
    mmCRTC_BLANK_CONTROL = 0x1b9d,
    mmCRTC_STATUS = 0x1ba3,
    mmCRTC_STATUS_POSITION = 0x1ba4,
    mmCRTC_STATUS_FRAME_COUNT = 0x1ba6,
    // DIG 0
    mmHDMI_CONTROL = 0x4a09,
    mmHDMI_VBI_PACKET_CONTROL = 0x4a0d,
    mmHDMI_INFOFRAME_CONTROL0 = 0x4a0e,
    mmHDMI_INFOFRAME_CONTROL1 = 0x4a0f,
    mmHDMI_GC = 0x4a13,
    mmAFMT_AVI_INFO0 = 0x4a1e,
    mmCRTC_MASTER_UPDATE_MODE = 0x1bbe,
    mmDC_GPIO_HPD_A = 0x488d,
};

// ---------------------------------------------------------------------------
// Device access
// ---------------------------------------------------------------------------
struct Device {
    volatile uint32_t *regs = nullptr;
    uint64_t regsSize = 0;
    volatile uint8_t *vram = nullptr;
    uint64_t vramSize = 0;
    std::vector<uint8_t> rom;
    uint16_t deviceId = 0, subsystemVendor = 0, subsystemId = 0;
    uint8_t revision = 0;
    bool unposted = false; // no firmware ran the VBIOS on this host: gfx-init does
    bool offline = false; // --rom: no hardware, registers read as zero
    bool soc15 = false;   // Navi: registers past the BAR go through PCIE_INDEX2 and PCIE_DATA2, not MM_INDEX

    uint32_t rd(uint32_t reg) const {
        if (offline) return 0;
        const uint64_t off = uint64_t(reg) * 4;
        if (off + 4 <= regsSize) return regs[reg];
        if (soc15) { // amdgpu_device_indirect_rreg, nbio_2_3_offset.h
            regs[0xe] = uint32_t(off);
            (void)regs[0xe];
            return regs[0xf];
        }
        regs[0] = uint32_t(off); // mmMM_INDEX
        return regs[1];          // mmMM_DATA
    }
    void wr(uint32_t reg, uint32_t value) const {
        if (offline) return;
        const uint64_t off = uint64_t(reg) * 4;
        if (off + 4 <= regsSize) {
            regs[reg] = value;
            return;
        }
        if (soc15) {
            regs[0xe] = uint32_t(off);
            (void)regs[0xe];
            regs[0xf] = value;
            (void)regs[0xf];
            return;
        }
        regs[0] = uint32_t(off);
        regs[1] = value;
    }
    void mask(uint32_t reg, uint32_t clear, uint32_t set) const { wr(reg, (rd(reg) & ~clear) | set); }
};

// What gfx11.cpp offers for each of the two chips it is built for
struct Navi3 {
    const char *chip;
    const windfall::amdgpu::ScreenCalls &screenCalls;
    decltype(&windfall::amdgpu::gfx11_started) started;
    decltype(&windfall::amdgpu::gfx11_wait_boot) wait_boot;
    decltype(&windfall::amdgpu::gfx11_reset) reset;
    decltype(&windfall::amdgpu::gfx11_load) load;
    decltype(&windfall::amdgpu::gfx11_video) video;
    decltype(&windfall::amdgpu::gfx11_firmware_check) firmware_check;
    decltype(&windfall::amdgpu::gfx11_sound_connected) sound_connected;
    decltype(&windfall::amdgpu::gfx11_display_port) display_port;
    decltype(&windfall::amdgpu::gfx11_status) status;
    decltype(&windfall::amdgpu::gfx11_ring_test) ring_test;
    decltype(&windfall::amdgpu::gfx11_clocks) clocks;
    decltype(&windfall::amdgpu::gfx11_run_kernel) run_kernel;
    decltype(&windfall::amdgpu::gfx11_init) init;
    decltype(&windfall::amdgpu::gfx11_write_card) write_card;
    decltype(&windfall::amdgpu::gfx11_modeset) modeset;
    decltype(&windfall::amdgpu::gfx11_screen) screen;
    decltype(&windfall::amdgpu::gfx11_flush) flush;
    decltype(&windfall::amdgpu::gfx11_monitor_id) monitor_id;
    decltype(&windfall::amdgpu::gfx11_display_watch) display_watch;
    decltype(&windfall::amdgpu::gfx11_heads) heads;
    decltype(&windfall::amdgpu::gfx11_display_status) display_status;
    decltype(&windfall::amdgpu::gfx11_display_edid) display_edid;
};
const Navi3 kNavi32 = {"Navi 32", windfall::amdgpu::kGfx11ScreenCalls,
    &windfall::amdgpu::gfx11_started, &windfall::amdgpu::gfx11_wait_boot, &windfall::amdgpu::gfx11_reset, &windfall::amdgpu::gfx11_load,
    &windfall::amdgpu::gfx11_video, &windfall::amdgpu::gfx11_firmware_check, &windfall::amdgpu::gfx11_sound_connected, &windfall::amdgpu::gfx11_display_port,
    &windfall::amdgpu::gfx11_status, &windfall::amdgpu::gfx11_ring_test, &windfall::amdgpu::gfx11_clocks, &windfall::amdgpu::gfx11_run_kernel,
    &windfall::amdgpu::gfx11_init, &windfall::amdgpu::gfx11_write_card, &windfall::amdgpu::gfx11_modeset, &windfall::amdgpu::gfx11_screen,
    &windfall::amdgpu::gfx11_flush, &windfall::amdgpu::gfx11_monitor_id, &windfall::amdgpu::gfx11_display_watch, &windfall::amdgpu::gfx11_heads,
    &windfall::amdgpu::gfx11_display_status, &windfall::amdgpu::gfx11_display_edid};
const Navi3 kNavi33 = {"Navi 33", windfall::amdgpu::navi33::kGfx11ScreenCalls,
    &windfall::amdgpu::navi33::gfx11_started, &windfall::amdgpu::navi33::gfx11_wait_boot, &windfall::amdgpu::navi33::gfx11_reset, &windfall::amdgpu::navi33::gfx11_load,
    &windfall::amdgpu::navi33::gfx11_video, &windfall::amdgpu::navi33::gfx11_firmware_check, &windfall::amdgpu::navi33::gfx11_sound_connected, &windfall::amdgpu::navi33::gfx11_display_port,
    &windfall::amdgpu::navi33::gfx11_status, &windfall::amdgpu::navi33::gfx11_ring_test, &windfall::amdgpu::navi33::gfx11_clocks, &windfall::amdgpu::navi33::gfx11_run_kernel,
    &windfall::amdgpu::navi33::gfx11_init, &windfall::amdgpu::navi33::gfx11_write_card, &windfall::amdgpu::navi33::gfx11_modeset, &windfall::amdgpu::navi33::gfx11_screen,
    &windfall::amdgpu::navi33::gfx11_flush, &windfall::amdgpu::navi33::gfx11_monitor_id, &windfall::amdgpu::navi33::gfx11_display_watch, &windfall::amdgpu::navi33::gfx11_heads,
    &windfall::amdgpu::navi33::gfx11_display_status, &windfall::amdgpu::navi33::gfx11_display_edid};
template <class Card> const Navi3 *navi3(const Card &c) { // a Device or a Bus; null: another chip
    return windfall::amdgpu::is_navi32(c.deviceId, c.revision) ? &kNavi32 : windfall::amdgpu::is_navi33(c.deviceId) ? &kNavi33 : nullptr;
}

uint32_t card_rd(void *cookie, uint32_t reg) { return static_cast<Device *>(cookie)->rd(reg); }
void card_wr(void *cookie, uint32_t reg, uint32_t value) { static_cast<Device *>(cookie)->wr(reg, value); }

[[noreturn]] void die(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(1);
}

#ifdef __APPLE__
#ifdef WINDFALL_MALUM
io_connect_t open_accelerator();
int g_romLock = -1; // held while this process may use the SMC's index register
void load_rom(Device &dev, const char *path);
bool gpu_running();
// Where a start keeps the VBIOS of a Navi card for later commands (navi_rom.hpp); empty: nowhere
std::string rom_copy_path(const Device &dev) {
    const char *home = getenv("HOME");
    if (!home || !*home) return {};
    std::string path = home;
    for (const char *part : {"/Library", "/Caches", "/Windfall", "/VBIOS"}) mkdir((path += part).c_str(), 0700);
    char name[32];
    snprintf(name, sizeof name, "/%04x-%04x-%04x-%02x.rom", dev.deviceId, dev.subsystemVendor, dev.subsystemId, dev.revision);
    return path + name;
}
std::vector<uint8_t> read_navi_rom(Device &dev) {
    namespace amd = windfall::amdgpu;
    const amd::CardLock lock; // another tool may use the same index registers
    dev.soc15 = true;
    const amd::Bus bus{&dev, card_rd, card_wr, dev.vram, dev.vramSize, dev.deviceId, dev.revision};
    const amd::Card card(bus);
    std::vector<uint8_t> rom;
    if (amd::gfx10_wait_boot(bus)) { // the same register on every Navi
        const uint64_t bytes = uint64_t(amd::gfx10_memsize(bus)) << 20;
        if (bytes) rom = windfall::navi_rom([&](uint32_t reg) { return dev.rd(reg); }, [&](uint32_t reg, uint32_t v) { dev.wr(reg, v); },
                                            windfall::find_navi_rom([&](uint64_t at) { return card.vr(at); }, bytes));
    }
    return rom;
}
// A kernel with WF_CAP_IDS (the Altra): WF_SEL_IDS gives the IDs and sizes, WF_MAP_REGS the register
// BAR (root only), 2 the kext's copy of the option ROM and 0 the VRAM aperture.
enum class Open { Look, Start, NoRom };
void open_hardware(Device &dev, [[maybe_unused]] Open why = Open::Look) {
    const io_connect_t conn = open_accelerator();
    uint64_t ids[7] = {};
    uint32_t n = 7;
    if (IOConnectCallScalarMethod(conn, WF_SEL_IDS, nullptr, 0, ids, &n) != KERN_SUCCESS) die("IDS failed");
    dev.deviceId = uint16_t(ids[0]);
    dev.revision = uint8_t(ids[1]);
    dev.subsystemVendor = uint16_t(ids[2]);
    dev.subsystemId = uint16_t(ids[3]);
    auto map = [&](uint32_t type, const char *what, uint64_t &size) -> void * {
        mach_vm_address_t addr = 0;
        mach_vm_size_t sz = 0;
        if (IOConnectMapMemory64(conn, type, mach_task_self(), &addr, &sz, kIOMapAnywhere) != KERN_SUCCESS)
            die("could not map the %s (the registers need root)", what);
        size = sz;
        return reinterpret_cast<void *>(addr);
    };
    uint64_t romSize = 0;
    dev.regs = static_cast<volatile uint32_t *>(map(WF_MAP_REGS, "register BAR", dev.regsSize));
    dev.vram = static_cast<volatile uint8_t *>(map(WF_MAP_VRAM, "VRAM aperture", dev.vramSize));
#ifdef WINDFALL_MAC
    if (why == Open::Start && dev.regs[0] == 0xffffffffu && dev.regs[0xde3] == 0xffffffffu) { // MM_INDEX and a Navi card's CONFIG_MEMSIZE
        const uint64_t how = WF_RESET_REPLUG;
        if (IOConnectCallScalarMethod(conn, WF_SEL_RESET, &how, 1, nullptr, nullptr) != KERN_SUCCESS) die("the card does not answer");
        printf("The card was silent, so macOS looks for it anew\n");
        exit(WF_EXIT_REPLUGGED);
    }
#endif
    if (ids[4]) {
        const auto *rom = static_cast<const uint8_t *>(map(WF_MAP_ROM, "option ROM copy", romSize));
        dev.rom.assign(rom, rom + std::min<uint64_t>(romSize, ids[4]));
    } else if (why != Open::NoRom) { // a stock Mac (hosts/mac): its driver has no copy, and no firmware posted the card
        const char *path = getenv("WINDFALL_ROM");
        if (path && *path) {
            load_rom(dev, path);
        } else if (polaris_chip(dev.deviceId, dev.revision)) {
            // Another windfall-amdgpu would read through the same index register: one at a time, until this one exits.
            const int lock = g_romLock = ::open("/tmp/windfall-polaris.lock", O_RDONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0644);
            if (lock < 0 || flock(lock, LOCK_EX)) die("/tmp/windfall-polaris.lock: %s", strerror(errno));
            dev.rom = windfall::polaris_rom([&](uint32_t reg) { return dev.rd(reg); }, [&](uint32_t reg, uint32_t v) { dev.wr(reg, v); });
            if (dev.rom.empty()) die("could not read the VBIOS from the card: set WINDFALL_ROM to a file with it");
            printf("Read the VBIOS from the card\n");
        } else if (windfall::amdgpu::is_vega10(dev.deviceId)) {
            die("this host has no copy of the card's VBIOS: set WINDFALL_ROM to a file with it");
        } else {
            const bool running = gpu_running();
            if (running) dev.rom = windfall::load_rom_copy(rom_copy_path(dev));
            if (dev.rom.empty()) {
                if (running && why != Open::Start)
                    die("there is no copy of the running card's VBIOS: './windfall-mac stop' and 'start' once, or set WINDFALL_ROM to a file with it");
                dev.rom = read_navi_rom(dev);
                if (dev.rom.empty()) die("could not read the VBIOS from the card: set WINDFALL_ROM to a file with it");
                printf("Read the VBIOS from the card\n");
            }
        }
        // From a file, too: later commands don't get its name
        if (why == Open::Start && !polaris_chip(dev.deviceId, dev.revision) && dev.deviceId == ids[0]) {
            const std::string copy = rom_copy_path(dev);
            if (!windfall::save_rom_copy(copy, dev.rom)) printf("Could not keep a copy of the VBIOS in %s: later commands need WINDFALL_ROM\n", copy.c_str());
        }
        dev.offline = false;
        if (dev.deviceId != ids[0]) die("%s is the VBIOS of card 0x%04x, not of this one (0x%04x)", path, dev.deviceId, unsigned(ids[0]));
        dev.unposted = true;
    }
    printf("Mapped the register BAR (%llu KiB), VRAM aperture (%llu MiB) and ROM (%zu bytes)\n",
           (unsigned long long)dev.regsSize >> 10, (unsigned long long)dev.vramSize >> 20, dev.rom.size());
}
#else
uint64_t cf_number(CFDictionaryRef dict, const char *key) {
    CFStringRef k = CFStringCreateWithCString(nullptr, key, kCFStringEncodingUTF8);
    auto n = static_cast<CFNumberRef>(CFDictionaryGetValue(dict, k));
    CFRelease(k);
    uint64_t v = 0;
    if (n) CFNumberGetValue(n, kCFNumberSInt64Type, &v);
    return v;
}

void open_hardware(Device &dev) {
    io_iterator_t it = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("WindfallPCIDevice"), &it) !=
        KERN_SUCCESS)
        die("no WindfallPCIDevice services (is the GPU attached and the kernel current?)");
    io_service_t gpu = 0;
    while (io_service_t s = IOIteratorNext(it)) {
        CFTypeRef rom = IORegistryEntryCreateCFProperty(s, CFSTR("WindfallVBIOS"), kCFAllocatorDefault, 0);
        if (rom && CFGetTypeID(rom) == CFDataGetTypeID()) {
            const auto *bytes = CFDataGetBytePtr(static_cast<CFDataRef>(rom));
            dev.rom.assign(bytes, bytes + CFDataGetLength(static_cast<CFDataRef>(rom)));
            gpu = s;
        } else {
            IOObjectRelease(s);
        }
        if (rom) CFRelease(rom);
        if (gpu) break;
    }
    IOObjectRelease(it);
    if (!gpu) die("no PCIe1 display controller with a WindfallVBIOS property");
    dev.unposted = true; // the Pi has no UEFI
    auto pci_id = [&](CFStringRef key) -> uint32_t {
        uint32_t v = 0;
        CFTypeRef d = IORegistryEntryCreateCFProperty(gpu, key, kCFAllocatorDefault, 0);
        if (d && CFGetTypeID(d) == CFDataGetTypeID())
            CFDataGetBytes(static_cast<CFDataRef>(d),
                           CFRangeMake(0, std::min<CFIndex>(4, CFDataGetLength(static_cast<CFDataRef>(d)))),
                           reinterpret_cast<UInt8 *>(&v));
        if (d) CFRelease(d);
        return v;
    };
    dev.deviceId = uint16_t(pci_id(CFSTR("device-id")));
    dev.revision = uint8_t(pci_id(CFSTR("revision-id")));
    dev.subsystemVendor = uint16_t(pci_id(CFSTR("subsystem-vendor-id")));
    dev.subsystemId = uint16_t(pci_id(CFSTR("subsystem-id")));

    int regsBar = -1, vramBar = -1;
    uint64_t vramSize = 0;
    CFTypeRef bars = IORegistryEntryCreateCFProperty(gpu, CFSTR("WindfallBARs"), kCFAllocatorDefault, 0);
    if (bars && CFGetTypeID(bars) == CFArrayGetTypeID()) {
        for (CFIndex i = 0; i < CFArrayGetCount(static_cast<CFArrayRef>(bars)); ++i) {
            auto d = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(static_cast<CFArrayRef>(bars), i));
            const uint64_t index = cf_number(d, "index"), size = cf_number(d, "size"), flags = cf_number(d, "flags");
            if (!(flags & 2) && size >= (256u << 10)) regsBar = int(index);
            if ((flags & 2) && size > vramSize) {
                vramBar = int(index);
                vramSize = size;
            }
        }
    }
    if (bars) CFRelease(bars);
    if (regsBar < 0 || vramBar < 0) die("could not identify the register and VRAM BARs");

    io_connect_t conn = 0;
    const kern_return_t kr = IOServiceOpen(gpu, mach_task_self(), 0, &conn);
    IOObjectRelease(gpu);
    if (kr != KERN_SUCCESS) die("IOServiceOpen failed (0x%x); run with sudo and a kernel with WindfallPCIUserClient", kr);
    mach_vm_address_t addr = 0;
    mach_vm_size_t size = 0;
    if (IOConnectMapMemory64(conn, uint32_t(regsBar), mach_task_self(), &addr, &size, kIOMapAnywhere) != KERN_SUCCESS)
        die("could not map register BAR%d", regsBar);
    dev.regs = reinterpret_cast<volatile uint32_t *>(addr);
    dev.regsSize = size;
    addr = 0;
    size = 0;
    if (IOConnectMapMemory64(conn, uint32_t(vramBar), mach_task_self(), &addr, &size, kIOMapAnywhere) != KERN_SUCCESS)
        die("could not map VRAM BAR%d", vramBar);
    dev.vram = reinterpret_cast<volatile uint8_t *>(addr);
    dev.vramSize = size;
    printf("Mapped BAR%d registers (%llu KiB) and BAR%d VRAM aperture (%llu MiB)\n", regsBar,
           (unsigned long long)dev.regsSize >> 10, vramBar, (unsigned long long)dev.vramSize >> 20);
}
#endif

// WindfallAccelerator (windfall/kernel/windfall_accel.hpp): any user can open it.
io_connect_t open_accelerator() {
    io_service_t svc = wf_find_accelerator();
#ifdef WINDFALL_MAC
    if (!svc) die("no card has Windfall's driver (is the dock on and connected? ./windfall-mac status)");
#else
    if (!svc) die("no WindfallAccelerator (needs a kernel with it, booted with the card posted)");
#endif
    io_connect_t conn = 0;
    const kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) die("could not open WindfallAccelerator (0x%x)", kr);
    return conn;
}
io_connect_t g_accel = 0;
uint32_t accel_submit(void *, uint64_t ib, uint32_t dwords) {
    const uint64_t in[3] = {ib, dwords, WF_SUBMIT_URGENT}; // the desktop's copies; the kernel ignores it without root
    uint64_t fence = 0;
    uint32_t n = 1;
    const kern_return_t kr = IOConnectCallScalarMethod(g_accel, WF_SEL_SUBMIT, in, 3, &fence, &n);
    if (kr != KERN_SUCCESS) fprintf(stderr, "SUBMIT returned 0x%x\n", kr);
    return kr == KERN_SUCCESS ? uint32_t(fence) : 0;
}
bool accel_wait(void *, uint32_t fence) {
    const uint64_t in[2] = {fence, 2000000};
    uint64_t last = 0;
    uint32_t n = 1;
    const kern_return_t kr = IOConnectCallScalarMethod(g_accel, WF_SEL_WAIT, in, 2, &last, &n);
    if (kr != KERN_SUCCESS) fprintf(stderr, "WAIT for fence %u returned 0x%x (last fence %llu)\n", fence, kr,
                                    (unsigned long long)last);
    return kr == KERN_SUCCESS;
}

// The kernel's WF_CAP_* bits (INFO), 0 for a kernel before Windfall ABI 1 or without the accelerator.
uint32_t kernel_caps() {
    io_service_t svc = wf_find_accelerator();
    if (!svc) return 0;
    io_connect_t conn = 0;
    const kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) return 0;
    uint64_t info[9] = {};
    uint32_t n = 9;
    const bool ok = IOConnectCallScalarMethod(conn, WF_SEL_INFO, nullptr, 0, info, &n) == KERN_SUCCESS && n >= 9;
    IOServiceClose(conn);
    return ok ? uint32_t(info[8]) : 0;
}

// Whether clients take turns on the card, and how long their work waited since the last call.
int show_turns(const char *mode) {
    if (!(kernel_caps() & WF_CAP_TURNS)) die("this kernel runs the clients' work in the order it comes");
    const io_connect_t conn = open_accelerator();
    const uint64_t in = !strcmp(mode, "on") ? WF_TURNS_ON : !strcmp(mode, "off") ? WF_TURNS_OFF : 0;
    uint64_t v[10] = {};
    uint32_t n = 10;
    const kern_return_t kr = IOConnectCallScalarMethod(conn, WF_SEL_TURNS, &in, 1, v, &n);
    IOServiceClose(conn);
    if (kr != KERN_SUCCESS) die("TURNS failed (0x%x)%s", kr, geteuid() ? ": it needs sudo" : "");
    printf("Clients %s; %llu submissions held\n", v[0] ? "take turns" : "run first come, first served", (unsigned long long)v[1]);
    for (int i = 0; i < 2; ++i) {
        const uint64_t *s = v + 2 + 4 * i;
        printf("  %-8s %7llu submissions, waited %8.3f ms on average, %8.3f at most, %9.1f ms on the card\n",
               i ? "others" : "desktop", (unsigned long long)s[0], s[0] ? double(s[1]) / double(s[0]) / 1e3 : 0, double(s[2]) / 1e3,
               double(s[3]) / 1e3);
    }
    return 0;
}

// The size offer_monitor last gave the host. It keeps that size when the card goes to a mode too fast to offer.
constexpr const char *kDesktopSize = "/var/run/windfall-desktop-size";

// Tells the kernel which monitor the card has, for a host that takes its size (WF_CAP_DISPLAY).
void offer_monitor(const wf_display &d) {
    if (!(kernel_caps() & WF_CAP_DISPLAY)) return;
    const io_connect_t conn = open_accelerator();
    const uint64_t in[2] = {WF_DISPLAY_MODES, 0};
    uint64_t out[2] = {};
    uint32_t n = 2;
    const kern_return_t kr = IOConnectCallMethod(conn, WF_SEL_DISPLAY, in, 2, &d, sizeof d, out, &n, nullptr, nullptr);
    IOServiceClose(conn);
    if (kr != KERN_SUCCESS) {
        printf("  the kernel did not take the monitor's size: 0x%x\n", kr);
        return;
    }
    printf("  a desktop without a monitor of its own now takes %ux%u\n", d.modes[0].hdisplay, d.modes[0].vdisplay);
    if (FILE *f = fopen(kDesktopSize, "w")) {
        fprintf(f, "%u %u\n", d.modes[0].hdisplay, d.modes[0].vdisplay);
        fclose(f);
    }
}

// True once gfx-init has given the kernel a running GPU (INFO out[0]).
bool gpu_running() {
    io_service_t svc = wf_find_accelerator();
    if (!svc) return false;
    io_connect_t conn = 0;
    const kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) return false;
    uint64_t info[9] = {};
    uint32_t n = 9;
    const bool ok = IOConnectCallScalarMethod(conn, WF_SEL_INFO, nullptr, 0, info, &n) == KERN_SUCCESS && info[0];
    IOServiceClose(conn);
    return ok;
}

#ifdef WINDFALL_MAC
// `gfx-stop`: a card that was started before, back to how it is after power-on (stock_mac.hpp)
int stop_card(const Device &dev) {
    namespace amd = windfall::amdgpu;
    if (!(kernel_caps() & WF_CAP_RESET)) die("the installed driver can't reset a card: ./windfall-mac install");
    const amd::Bus bus{const_cast<Device *>(&dev), card_rd, card_wr, dev.vram, dev.vramSize, dev.deviceId, dev.revision};
    amd::StockMac mac;
    if (amd::is_navi22(dev.deviceId)) mac.started = amd::gfx10_started, mac.wait_boot = amd::gfx10_wait_boot;
    if (const Navi3 *chip = navi3(dev)) mac.started = chip->started, mac.wait_boot = chip->wait_boot, mac.reset = chip->reset;
    if (amd::is_navi48(dev.deviceId)) mac.started = amd::gfx12_started, mac.wait_boot = amd::gfx12_wait_boot, mac.reset = amd::gfx12_reset;
    const uint32_t mib = mac.started ? amd::gfx10_memsize(bus) : dev.rd(mmCONFIG_MEMSIZE);
    if (mib == 0xffffffffu) die("the card does not answer");
    // A Navi card's own boot firmware sets its size before anything else has started, so only the PSP tells
    if (!mib || (mac.started && !gpu_running() && !mac.started(bus))) return printf("The card is not started\n"), 0;
    const io_connect_t conn = open_accelerator();
    mac.ask = [&](uint64_t how) {
        const kern_return_t r = IOConnectCallScalarMethod(conn, WF_SEL_RESET, &how, 1, nullptr, nullptr);
        if (r != KERN_SUCCESS) printf("RESET %llu: 0x%x\n", (unsigned long long)how, r);
        return r == KERN_SUCCESS;
    };
    const bool ok = amd::to_power_on(bus, mac);
    IOServiceClose(conn);
    return ok ? 0 : 1;
}
#endif

// The host window (HOST), or nothing. A GFX10 page table must map it before the kernel lets the card use it.
void host_window(windfall::amdgpu::Bus &bus) {
    const uint32_t caps = kernel_caps();
    if (caps & WF_CAP_HOSTALLOC) { // regions anywhere in RAM: all of it, as gfx8.cpp's AGP aperture has it
        bus.hostBus = uint64_t(1) << 36;
        bus.hostBytes = uint64_t(16) << 30;
        return;
    }
    if (!(caps & WF_CAP_HOST_WINDOW)) return;
    const io_connect_t conn = open_accelerator();
    uint64_t out[2] = {};
    uint32_t n = 2;
    if (IOConnectCallScalarMethod(conn, WF_SEL_HOST, nullptr, 0, out, &n) == KERN_SUCCESS) {
        bus.hostBus = out[0];
        bus.hostBytes = out[1];
        printf("Host window for clients: 0x%llx, %llu MiB\n", (unsigned long long)out[0],
               (unsigned long long)out[1] >> 20);
    }
    IOServiceClose(conn);
}

// Root: gives the GFX ring that gfx_init started to the kernel.
void hand_off(const windfall::amdgpu::Handoff &h) {
    const io_connect_t conn = open_accelerator();
    const uint64_t in[16] = {h.ringOffset, h.ringDwords, h.wptr, h.fenceOffset, h.fence, h.fbMc, h.clientOffset,
                             h.clientBytes, h.gfx, h.rptrReg, h.wptrReg, h.hdpFlushReg, h.hdpInvalidateReg, h.vramMiB,
                             h.queuesOffset, h.queues};
    const kern_return_t kr = IOConnectCallScalarMethod(conn, WF_SEL_HANDOFF, in, h.queues ? 16 : h.gfx >= 10 ? 14 : 8, nullptr, nullptr);
    IOServiceClose(conn);
    if (kr != KERN_SUCCESS) die("HANDOFF failed (0x%x)", kr);
}

// The accelerator's VRAM aperture, without root.
volatile uint8_t *map_accel_vram(io_connect_t conn, uint64_t &bytes) {
    mach_vm_address_t addr = 0;
    mach_vm_size_t size = 0;
    if (IOConnectMapMemory64(conn, WF_MAP_VRAM, mach_task_self(), &addr, &size, kIOMapAnywhere) != KERN_SUCCESS)
        die("could not map the VRAM aperture");
    bytes = size;
    return reinterpret_cast<volatile uint8_t *>(addr);
}

// `video`: serves the card's encoder and decoder. Its VRAM comes from the kernel's allocator, as an app's does.
int video_service(const windfall::amdgpu::Bus &bus, const char *fwDir) {
    g_accel = open_accelerator();
    VideoHost host;
    host.vram = bus.vram;
    const bool navi14 = windfall::amdgpu::is_navi14(bus.deviceId);
    const bool polaris = !navi14 && !navi3(bus) && !windfall::amdgpu::is_navi48(bus.deviceId);
    host.start = [&] {
        if (polaris) return windfall::amdgpu::gfx8_video(bus, fwDir);
        if (navi14) return windfall::amdgpu::navi14::gfx10_video(bus, fwDir);
        return windfall::amdgpu::is_navi48(bus.deviceId) ? windfall::amdgpu::gfx12_video(bus, fwDir) : navi3(bus)->video(bus, fwDir);
    };
    host.allocate = [&](uint64_t bytes, bool high, uint64_t &offset) {
        const auto from = [&](uint64_t flags) {
            const uint64_t in[2] = {bytes, flags};
            uint32_t n = 1;
            return IOConnectCallScalarMethod(g_accel, WF_SEL_ALLOC, in, 2, &offset, &n) == KERN_SUCCESS;
        };
        if (high && from(WF_ALLOC_HIGH)) return true;
        if (!from(0)) return false;
        if (offset % 4096 == 0 && offset + bytes <= bus.vramSize) return true;
        IOConnectCallScalarMethod(g_accel, WF_SEL_FREE, &offset, 1, nullptr, nullptr);
        return false;
    };
    host.release = [](uint64_t offset) { IOConnectCallScalarMethod(g_accel, WF_SEL_FREE, &offset, 1, nullptr, nullptr); };
    uint64_t info[7] = {}, fill = 0;
    uint32_t n = 7;
    if (IOConnectCallScalarMethod(g_accel, WF_SEL_INFO, nullptr, 0, info, &n) != KERN_SUCCESS || !info[0]) die("the GPU is not running");
    if (!host.allocate(4096, false, fill)) die("no VRAM for the video service");
    std::mutex dma; // one list of commands at a time
    // The command processor's DMA_DATA: zeros, or the start of these pieces of RAM; or to them. Polaris: at most 1 MiB at a time, past its L2
    const auto fill_vram = [&bus, &dma, polaris, fbMc = info[3], fill](const std::vector<windfall::amdgpu::HostMemory> *from, uint64_t offset, uint64_t bytes,
                                                                       bool back = false) {
        const std::lock_guard lock(dma);
        auto *ib = reinterpret_cast<volatile uint32_t *>(bus.vram + fill);
        uint32_t dwords = 0;
        const uint32_t vram = polaris ? 0 : 3, most = polaris ? 1u << 20 : 16u << 20;
        const auto submit = [&] {
            if (from || polaris) ib[dwords - 6] = ib[dwords - 6] | 1u << 31; // CP_SYNC, so that all of it is there
            for (; dwords % 8; ++dwords) ib[dwords] = 3u << 30 | 0x3fffu << 16 | 0x10u << 8; // NOP
            __asm__ volatile("dsb sy" ::: "memory");
            (void)ib[0];
            const uint32_t fence = accel_submit(nullptr, fbMc + fill, dwords);
            dwords = 0;
            return fence && accel_wait(nullptr, fence);
        };
        size_t piece = 0;
        for (uint64_t done = 0, before = 0; done < bytes; dwords += 7) {
            uint64_t n = std::min<uint64_t>(bytes - done, most), source = 0;
            const uint64_t to = fbMc + offset + done;
            if (from) {
                if (piece == from->size()) return false;
                const windfall::amdgpu::HostMemory &m = (*from)[piece];
                source = m.bus + (done - before), n = std::min(n, before + m.bytes - done);
                if (done + n == before + m.bytes) before += m.bytes, ++piece;
            }
            if (dwords + 7 + 8 > 1024 && !submit()) return false;
            const uint64_t at = back ? to : source, target = back ? source : to;
            const uint32_t p[7] = {3u << 30 | 5u << 16 | 0x50u << 8, (from ? vram : 2u) << 29 | vram << 20, uint32_t(at), uint32_t(at >> 32),
                                   uint32_t(target), uint32_t(target >> 32), uint32_t(n)};
            for (int i = 0; i < 7; ++i) ib[dwords + i] = p[i];
            done += n;
        }
        return submit();
    };
    host.clear = [&](uint64_t offset, uint64_t bytes) { return fill_vram(nullptr, offset, bytes); };
    host.copy = [&](const std::vector<windfall::amdgpu::HostMemory> &from, uint64_t bytes, uint64_t to) { return fill_vram(&from, to, bytes); };
    std::map<uint64_t, uint64_t> regions; // bus address to index
    if (kernel_caps() & WF_CAP_HOSTALLOC) {
        host.memory = [&regions](uint64_t bytes, windfall::amdgpu::HostMemory &m) {
            uint64_t out[2] = {};
            uint32_t n = 2;
            if (IOConnectCallScalarMethod(g_accel, WF_SEL_HOSTALLOC, &bytes, 1, out, &n) != KERN_SUCCESS) return false;
            mach_vm_address_t at = 0;
            mach_vm_size_t size = 0;
            const bool ok = IOConnectMapMemory64(g_accel, uint32_t(WF_MAP_HOSTALLOC + out[1]) | WF_MAP_CACHED, mach_task_self(), &at, &size,
                                                 kIOMapAnywhere) == KERN_SUCCESS && size >= bytes;
            if (!ok) return IOConnectCallScalarMethod(g_accel, WF_SEL_HOSTFREE, &out[1], 1, nullptr, nullptr), false;
            m = {out[0], bytes, reinterpret_cast<volatile uint8_t *>(at)};
            regions[out[0]] = out[1];
            return true;
        };
        host.forget = [&regions](const windfall::amdgpu::HostMemory &m) {
            const auto r = regions.find(m.bus);
            if (r == regions.end()) return;
            IOConnectUnmapMemory64(g_accel, uint32_t(WF_MAP_HOSTALLOC + r->second) | WF_MAP_CACHED, mach_task_self(), mach_vm_address_t(m.cpu));
            IOConnectCallScalarMethod(g_accel, WF_SEL_HOSTFREE, &r->second, 1, nullptr, nullptr);
            regions.erase(r);
        };
    }
    windfall::amdgpu::Bus window{}; // or a piece of the host window, which PCIe keeps coherent
    if ((kernel_caps() & (WF_CAP_HOST_WINDOW | WF_CAP_COHERENT)) == (WF_CAP_HOST_WINDOW | WF_CAP_COHERENT)) host_window(window);
    mach_vm_address_t windowAt = 0;
    mach_vm_size_t windowBytes = 0;
    if (window.hostBytes && IOConnectMapMemory64(g_accel, WF_MAP_HOST_WINDOW | WF_MAP_CACHED, mach_task_self(), &windowAt, &windowBytes,
                                                 kIOMapAnywhere) == KERN_SUCCESS) {
        host.memory = [&](uint64_t bytes, windfall::amdgpu::HostMemory &m) {
            const uint64_t in[2] = {bytes, WF_ALLOC_HOST};
            uint64_t offset = 0;
            uint32_t n = 1;
            if (IOConnectCallScalarMethod(g_accel, WF_SEL_ALLOC, in, 2, &offset, &n) != KERN_SUCCESS) return false;
            const uint64_t at = offset - WF_HOST_OFFSET;
            if (at % 4096 || at + bytes > windowBytes) return IOConnectCallScalarMethod(g_accel, WF_SEL_FREE, &offset, 1, nullptr, nullptr), false;
            m = {window.hostBus + at, bytes, reinterpret_cast<volatile uint8_t *>(windowAt + at)};
            return true;
        };
        host.forget = [&](const windfall::amdgpu::HostMemory &m) {
            const uint64_t offset = WF_HOST_OFFSET + (m.bus - window.hostBus);
            IOConnectCallScalarMethod(g_accel, WF_SEL_FREE, &offset, 1, nullptr, nullptr);
        };
    }
#ifdef WINDFALL_MAC
    host.everything = true; // the CPU reaches 256 MiB of a card in a dock, and clients get 32 of them
#endif
    if (navi14 && bus.vramSize <= 256u << 20) host.everything = true; // clients get 32 of them
    host.flush = !(kernel_caps() & WF_CAP_COHERENT);
    if (polaris) { // of its 256 MiB the desktop has most
        host.everything = true;
        host.back = [&](uint64_t from, uint64_t bytes, const std::vector<windfall::amdgpu::HostMemory> &to) { return fill_vram(&to, from, bytes, true); };
        host.twoPipes = windfall::amdgpu::is_polaris10(bus.deviceId, bus.revision);
    }
    printf("Serving the video encoder and decoder at %s\n", windfall::video::socket_path());
    fflush(stdout);
    return serve_video(host, windfall::video::socket_path());
}

// `video-door`: lets the service that runs listen at PATH too
int video_door(const char *path) {
    using namespace windfall;
    video::Request q;
    q.what = video::DOOR;
    char door[video::kDoorBytes] = {};
    if (strlen(path) >= sizeof door) die("%s is too long for a socket", path);
    strcpy(door, path);
    video::Reply r;
    const int fd = video::connect_to(video::socket_path());
    if (fd < 0 || !video::send_all(fd, &q, sizeof q) || !video::send_all(fd, door, sizeof door) || !video::receive_all(fd, &r, sizeof r) || !r.ok)
        die("the video service does not listen at %s", path);
    return close(fd), 0;
}

// `encode`: raw NV12 frames through that service, to FILE.h264 and FILE.hevc.
int encode_file(const char *path, uint32_t width, uint32_t height, double fps) {
    using namespace windfall;
    vcn::Format f;
    f.width = width, f.height = height, f.fpsNum = uint32_t(fps * 1000 + 0.5), f.fpsDen = 1000, f.keyInterval = uint32_t(fps * 2);
    f.bitrate = uint32_t(std::min(width * height * fps * 0.1, 100e6)), f.peak = f.bitrate / 2 * 3;
    if (!vcn::usable(f)) die("the encoder does not take %ux%u at %.2f fps", width, height, fps);
    uint64_t bytes = 0;
    volatile uint8_t *vram = map_accel_vram(open_accelerator(), bytes);
    std::vector<uint8_t> frame(size_t(width) * height * 3 / 2), coded;
    for (const uint32_t hevc : {0u, 1u}) {
        f.hevc = hevc;
        const std::string name = std::string(path) + (hevc ? ".hevc" : ".h264");
        FILE *in = fopen(path, "rb"), *out = fopen(name.c_str(), "wb");
        if (!in || !out) die("cannot open %s: %s", in ? name.c_str() : path, strerror(errno));
        video::Client client(vram, bytes);
        if (!client.open(f)) die("the video service did not take the stream (is 'windfall-amdgpu video' running?)");
        const std::vector<uint8_t> &head = client.parameters();
        fwrite(head.data(), 1, head.size(), out);
        uint32_t frames = 0;
        uint64_t total = head.size();
        double put = 0, work = 0;
        const auto now = [] { return double(clock_gettime_nsec_np(CLOCK_UPTIME_RAW)) / 1e6; };
        for (; fread(frame.data(), 1, frame.size(), in) == frame.size(); ++frames) {
            const double t0 = now();
            client.put(0, frame.data(), width, frame.data() + size_t(width) * height, width);
            const double t1 = now();
            bool key = false;
            if (!client.encode(0, false, coded, key)) die("frame %u failed (see /var/log/windfall.log)", frames);
            put += t1 - t0, work += now() - t1, total += coded.size();
            fwrite(coded.data(), 1, coded.size(), out);
        }
        fclose(in), fclose(out);
        if (!frames) die("%s holds no frame of %ux%u", path, width, height);
        printf("%s: %u frames, %llu KiB; per frame %.2f ms to the card, %.2f ms to encode and fetch\n", name.c_str(), frames,
               static_cast<unsigned long long>(total >> 10), put / frames, work / frames);
    }
    return 0;
}

// `decode`: a stream with start codes (.h264, or .hevc or .h265) through that service, to FILE.yuv: NV12, or P010 if it has
// 10 bits, in the order in which it is shown.
int decode_file(const char *path) {
    using namespace windfall;
    const std::string name = path;
    const bool hevc = name.ends_with(".hevc") || name.ends_with(".h265") || name.ends_with(".265");
    FILE *in = fopen(path, "rb"), *out = fopen((name + ".yuv").c_str(), "wb");
    if (!in || !out) die("cannot open %s: %s", path, strerror(errno));
    std::vector<uint8_t> data, slices, part(1 << 20);
    for (size_t n; (n = fread(part.data(), 1, part.size(), in)) > 0;) data.insert(data.end(), part.data(), part.data() + n);
    fclose(in);
    uint64_t bytes = 0;
    volatile uint8_t *vram = map_accel_vram(open_accelerator(), bytes);
    std::unique_ptr<video::Stream> stream;
    if (hevc) stream = std::make_unique<video::HevcStream>();
    else stream = std::make_unique<video::AvcStream>();
    std::unique_ptr<video::DecoderClient> client;
    vcn::CodedFormat format;
    std::map<int32_t, std::vector<uint8_t>> waiting; // for those that come before them
    const auto show = [&](size_t keep) {
        for (; waiting.size() > keep; waiting.erase(waiting.begin())) {
            const std::vector<uint8_t> &p = waiting.begin()->second;
            if (fwrite(p.data(), 1, p.size(), out) != p.size()) die("cannot write: %s", strerror(errno));
        }
    };
    const auto now = [] { return double(clock_gettime_nsec_np(CLOCK_UPTIME_RAW)) / 1e6; };
    uint32_t frames = 0, bad = 0, skipped = 0;
    double work = 0, get = 0;
    for (const auto &units : video::pictures(data, hevc)) {
        vcn::Picture p;
        const auto result = stream->picture(units, p, slices);
        if (result == video::Stream::UNSUPPORTED) die("the card does not decode this kind of stream");
        if (result != video::Stream::READY) {
            ++(result == video::Stream::BAD ? bad : skipped);
            continue;
        }
        vcn::CodedFormat f;
        video::Crop crop;
        stream->format(f, crop);
        if (!client || f != format) {
            client.reset(); // gives its memory back first
            client = std::make_unique<video::DecoderClient>(vram, bytes), format = f;
            if (!client->open(f)) die("the video service did not take the stream (is 'windfall-amdgpu video' running?)");
        }
        const double t0 = now();
        if (!client->put(0, slices) || !client->decode(0, p)) die("frame %u failed (see /var/log/windfall.log)", frames);
        const double t1 = now();
        if (stream->cut()) show(0);
        const size_t row = crop.width * (f.bits > 8 ? 2 : 1), luma = row * crop.height;
        std::vector<uint8_t> &picture = waiting[stream->order()];
        picture.resize(luma + luma / 2);
        client->get(0, crop, picture.data(), row, picture.data() + luma, row);
        work += t1 - t0, get += now() - t1, ++frames;
        show(16);
    }
    show(0);
    if (fclose(out)) die("cannot write: %s", strerror(errno));
    if (!frames) die("%s holds no picture that can be decoded", path);
    printf("%s: %u frames (%u damaged, %u skipped); per frame %.2f ms to decode, %.2f ms to fetch\n", path, frames, bad, skipped,
           work / frames, get / frames);
    return 0;
}

// No root needed: maps the VRAM aperture through the accelerator and runs a
// PACO kernel's checks through the kernel's ring.
int client_run_kernel(const char *path, const char *check) {
    g_accel = open_accelerator();
    uint64_t info[7] = {};
    uint32_t n = 7;
    if (IOConnectCallScalarMethod(g_accel, WF_SEL_INFO, nullptr, 0, info, &n) != KERN_SUCCESS) die("INFO failed");
    if (!info[0]) die("the GPU is not running yet: run 'sudo windfall-amdgpu gfx-init' first");
    mach_vm_address_t addr = 0;
    mach_vm_size_t size = 0;
    if (IOConnectMapMemory64(g_accel, WF_MAP_VRAM, mach_task_self(), &addr, &size, kIOMapAnywhere) != KERN_SUCCESS)
        die("could not map the VRAM aperture");
    printf("Running as uid %u through WindfallAccelerator: %llu MiB VRAM, aperture %llu MiB mapped, "
           "last fence %llu\n", unsigned(getuid()), (unsigned long long)info[2], (unsigned long long)size >> 20,
           (unsigned long long)info[6]);
    if (info[4] + info[5] > size) die("the client area lies outside the aperture");
    windfall::amdgpu::Bus bus{};
    bus.vram = reinterpret_cast<volatile uint8_t *>(addr);
    bus.vramSize = size;
    bus.submit = accel_submit;
    bus.wait = accel_wait;
    bus.fbMc = info[3];
    bus.area = info[4];
    bus.gfx10 = kernel_caps() & WF_CAP_GFX10;
    bus.gfx10_1 = kernel_caps() & WF_CAP_GFX10_1;
    bus.gfx11 = kernel_caps() & WF_CAP_GFX11;
    bus.navi33 = kernel_caps() & WF_CAP_NAVI33;
    bus.gfx12 = kernel_caps() & WF_CAP_GFX12;
    return windfall::amdgpu::gfx_client_run_kernel(bus, path, check);
}

// host-test: the GPU and host memory (HOSTALLOC) one small step at a time, a
// line printed and flushed before each, so when a step hangs the machine the
// last line over ssh shows which. No root needed (after gfx-init).
namespace hosttest {
constexpr uint32_t kCopyData = 0x40, kWriteData = 0x37, kNop = 0x10;
constexpr uint32_t pk3(uint32_t op, uint32_t n) { return 3u << 30 | (n & 0x3fff) << 16 | op << 8; }
volatile uint32_t *g_vram;
uint64_t g_fbMc, g_blk;
uint32_t g_n;
void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void say(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    fflush(stdout);
}
void emit(uint32_t v) { g_vram[(g_blk >> 2) + g_n++] = v; }
// COPY_DATA one dword memory -> memory (SRC_SEL 1 memory, DST_SEL 5 memory, WR_CONFIRM)
void copy_dword(uint64_t src, uint64_t dst) {
    emit(pk3(kCopyData, 4));
    emit(1u << 0 | 5u << 8 | 1u << 20);
    emit(uint32_t(src));
    emit(uint32_t(src >> 32));
    emit(uint32_t(dst));
    emit(uint32_t(dst >> 32));
}
void write_dword(uint64_t dst, uint32_t v) {
    emit(pk3(kWriteData, 3));
    emit(5u << 8 | 1u << 20);
    emit(uint32_t(dst));
    emit(uint32_t(dst >> 32));
    emit(v);
}
bool run(const char *what) {
    while (g_n & 7) emit(pk3(kNop, 0x3fff));
    __asm__ volatile("dsb sy" ::: "memory");
    say("  submitting: %s", what);
    const uint32_t fence = accel_submit(nullptr, g_fbMc + g_blk, g_n);
    g_n = 0;
    const bool ok = fence && accel_wait(nullptr, fence);
    say("  %s: %s", what, ok ? "fence signalled" : "FAILED (no fence)");
    return ok;
}
} // namespace hosttest

int host_test(int steps) {
    using namespace hosttest;
    g_accel = open_accelerator();
    uint64_t info[7] = {};
    uint32_t n = 7;
    if (IOConnectCallScalarMethod(g_accel, WF_SEL_INFO, nullptr, 0, info, &n) != KERN_SUCCESS || !info[0])
        die("the GPU is not running: run 'sudo windfall-amdgpu gfx-init' first");
    mach_vm_address_t addr = 0;
    mach_vm_size_t size = 0;
    if (IOConnectMapMemory64(g_accel, WF_MAP_VRAM, mach_task_self(), &addr, &size, kIOMapAnywhere) != KERN_SUCCESS)
        die("could not map the VRAM aperture");
    g_vram = reinterpret_cast<volatile uint32_t *>(addr);
    g_fbMc = info[3];
    uint64_t in[2] = {64u << 10, 0}, out[2] = {};
    n = 1;
    if (IOConnectCallScalarMethod(g_accel, WF_SEL_ALLOC, in, 2, out, &n) != KERN_SUCCESS) die("ALLOC failed");
    g_blk = out[0];
    const uint64_t data = g_blk + 0x8000; // VRAM words the GPU copies host words into
    volatile uint32_t *vw = g_vram + (data >> 2);
    for (int i = 0; i < 8; ++i) vw[i] = 0xdeadbeef;
    __asm__ volatile("dsb sy" ::: "memory");
    say("step 0: VRAM block at aperture 0x%llx, fbMc 0x%llx", (unsigned long long)g_blk, (unsigned long long)g_fbMc);
    vw[4] = 0x5a5a1234;
    __asm__ volatile("dsb sy" ::: "memory");
    copy_dword(g_fbMc + data + 16, g_fbMc + data + 20);
    if (!run("VRAM -> VRAM COPY_DATA (sanity)")) return 1;
    say("  VRAM copy gave 0x%08x (want 0x5a5a1234)", vw[5]);
    if (vw[5] != 0x5a5a1234) return 1;

    in[0] = 64u << 10;
    n = 2;
    if (IOConnectCallScalarMethod(g_accel, WF_SEL_HOSTALLOC, in, 1, out, &n) != KERN_SUCCESS) die("HOSTALLOC failed (a kernel before Windfall ABI 1, or a host without it?)");
    const uint64_t host = out[0], index = out[1];
    say("step 1: HOSTALLOC 64 KiB -> bus/GPU address 0x%llx, index %llu", (unsigned long long)host,
        (unsigned long long)index);
    if (steps < 2) return 0;

    say("step 2: GPU READS one host dword (COPY_DATA host -> VRAM); want 0 (zeroed by the kernel)");
    copy_dword(host, g_fbMc + data);
    if (!run("read host word 0")) return 1;
    say("  VRAM now 0x%08x (0xdeadbeef: the copy didn't land)", vw[0]);
    if (steps < 3) return 0;

    say("step 3: GPU WRITES one host dword (WRITE_DATA 0x600df00d), then reads it back into VRAM");
    write_dword(host, 0x600df00d);
    copy_dword(host, g_fbMc + data + 4);
    if (!run("write host word 0 + read back")) return 1;
    say("  read back 0x%08x (want 0x600df00d)", vw[1]);
    if (steps < 4) return 0;

    say("step 4: CPU maps the host memory (write-combined) and reads word 0");
    addr = 0;
    size = 0;
    if (IOConnectMapMemory64(g_accel, uint32_t(WF_MAP_HOSTALLOC + index), mach_task_self(), &addr, &size, kIOMapAnywhere) !=
        KERN_SUCCESS)
        die("map failed");
    volatile uint32_t *hw = reinterpret_cast<volatile uint32_t *>(addr);
    say("  mapped %llu KiB; word 0 = 0x%08x (want 0x600df00d)", (unsigned long long)size >> 10, hw[0]);
    if (steps < 5) return 0;

    // values differ per run: a kept (reused) region still holds the last run's
    const uint32_t seed = uint32_t(time(nullptr)) << 8;
    say("step 5: CPU writes word 1 = 0x%08x (dsb only), GPU reads it into VRAM", seed | 1);
    hw[1] = seed | 1;
    __asm__ volatile("dsb sy" ::: "memory");
    copy_dword(host + 4, g_fbMc + data + 8);
    if (!run("read CPU-written host word")) return 1;
    say("  VRAM now 0x%08x (want 0x%08x)", vw[2], seed | 1);
    if (steps < 6) return 0;

    say("step 6: CPU writes +4096 = 0x%08x (dsb only) and +8192 = 0x%08x (dsb + sys_dcache_flush),", seed | 2,
        seed | 3);
    say("        GPU reads both in one submission");
    hw[1024] = seed | 2;
    hw[2048] = seed | 3;
    __asm__ volatile("dsb sy" ::: "memory");
    sys_dcache_flush((void *)(hw + 2048), 64);
    copy_dword(host + 4096, g_fbMc + data + 12);
    copy_dword(host + 8192, g_fbMc + data + 24);
    if (!run("read both")) return 1;
    say("  +4096 (no flush): 0x%08x (want 0x%08x); +8192 (flushed): 0x%08x (want 0x%08x)", vw[3], seed | 2, vw[6],
        seed | 3);
    say("  CPU view: +4096 0x%08x, +8192 0x%08x", hw[1024], hw[2048]);
    if (steps < 7) return 0;

    say("step 7: CPU writes +12288 = 0x%08x, then 'dc civac' on it from user space (SIGILL here = not allowed),",
        seed | 4);
    say("        GPU reads it");
    hw[3072] = seed | 4;
    __asm__ volatile("dc civac, %0\n\tdsb sy" ::"r"(hw + 3072) : "memory");
    say("  dc civac ran");
    copy_dword(host + 12288, g_fbMc + data + 28);
    if (!run("read civac'd word")) return 1;
    say("  +12288 (dc civac): 0x%08x (want 0x%08x)", vw[7], seed | 4);

    say("step 8: GPU writes +16384 = 0x%08x; CPU reads it twice (plain, then after dc civac)", seed | 5);
    (void)hw[4096]; // pull the line into the CPU cache first, if the mapping is cacheable
    write_dword(host + 16384, seed | 5);
    if (!run("GPU write")) return 1;
    const uint32_t plain = hw[4096];
    __asm__ volatile("dc civac, %0\n\tdsb sy" ::"r"(hw + 4096) : "memory");
    say("  plain read 0x%08x, after civac 0x%08x (want 0x%08x)", plain, hw[4096], seed | 5);
    say("RESULT: host memory steps done; exiting (a hang after this line is teardown)");
    return 0;
}
// desktop's GPU copy path: frames go into host memory (HOSTALLOC, contiguous
// Pi RAM the GPU reaches over PCIe), and the GPU's command processor copies the
// changed rows into the scanout surface with DMA_DATA. CPU stores to the VRAM
// BAR run at ~100 MB/s; GPU DMA from Pi RAM at ~490 MB/s on a Gen 3 link (gfx-init
// retrains it). Needs gfx-init (the kernel owns the ring); any user may do this.
namespace dmadesk {
// A Navi card's picture; null on Polaris, whose registers this file has itself.
windfall::amdgpu::Gfx10Screen *g_navi = nullptr;
const windfall::amdgpu::ScreenCalls *g_screen = nullptr;
windfall::amdgpu::Bus g_naviBus{};
constexpr uint32_t kDmaData = 0x50, kNop = 0x10, kIbBytes = 64u << 10, kPiece = 1u << 20;
constexpr uint32_t pk3(uint32_t op, uint32_t n) { return 3u << 30 | (n & 0x3fff) << 16 | op << 8; }
struct State {
    volatile uint32_t *aperture = nullptr;
    uint64_t fbMc = 0, ibOff = 0, hostMc = 0, hostBytes = 0, scanMc = 0;
    uint8_t *host = nullptr;
    uint32_t W = 0, H = 0, pitch = 0;
    uint32_t ib[kIbBytes / 4];
    uint32_t n = 0, packets = 0;
    uint64_t used = 0;
    double gpuMs = 0;
    uint64_t submits = 0;
} g;

void clean(const void *p, uint64_t bytes) {
    const uintptr_t end = uintptr_t(p) + bytes;
    for (uintptr_t a = uintptr_t(p) & ~63ull; a < end; a += 64) __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

// Submits the queued copies and waits for them (the host area is reused next).
uint32_t g_unwaited = 0; // fence of a submit() whose packets may still run; the IB is theirs until then

// true once those packets have run; 'wait' false: just asks
bool submitted_done(bool wait) {
    if (!g_unwaited) return true;
    if (wait) {
        if (!accel_wait(nullptr, g_unwaited)) return false;
    } else {
        const uint64_t in[2] = {g_unwaited, 0};
        uint64_t last = 0;
        uint32_t n = 1;
        if (IOConnectCallScalarMethod(g_accel, WF_SEL_WAIT, in, 2, &last, &n) != KERN_SUCCESS) return false;
    }
    g_unwaited = 0;
    return true;
}

// Starts the packets on the card; 0 when it could not.
uint32_t submit() {
    if (!submitted_done(true)) return 0;
    g.ib[g.n - 6] |= 1u << 31;  // last packet's header word: CP_SYNC
    g.ib[g.n - 1] &= ~(1u << 21); // ...and write confirm
    while (g.n & 7) g.ib[g.n++] = pk3(kNop, 0x3fff);
    clean(g.host, g.used);
    volatile uint32_t *dst = g.aperture + (g.ibOff >> 2);
    for (uint32_t i = 0; i < g.n; ++i) dst[i] = g.ib[i];
    __asm__ volatile("dsb sy" ::: "memory");
    const uint32_t fence = accel_submit(nullptr, g.fbMc + g.ibOff, g.n);
    ++g.submits;
    g.n = g.packets = 0;
    g.used = 0;
    return fence;
}

bool flush() {
    if (!g.n) return true;
    timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    const uint32_t fence = submit();
    const bool ok = fence && accel_wait(nullptr, fence);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    g.gpuMs += (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
    return ok;
}

// One DMA_DATA packet: host bytes [hostOff, +bytes) to scanout byte offset 'to'.
// ENGINE ME, DST_SEL/SRC_SEL 0 (memory), no write confirm until the batch's last.
void packet(uint64_t hostOff, uint64_t to, uint32_t bytes) {
    const uint64_t src = g.hostMc + hostOff, dst = g.scanMc + to;
    uint32_t *o = g.ib + g.n;
    o[0] = pk3(kDmaData, 5);
    o[1] = 0;
    o[2] = uint32_t(src);
    o[3] = uint32_t(src >> 32);
    o[4] = uint32_t(dst);
    o[5] = uint32_t(dst >> 32);
    o[6] = bytes;
    if (g_navi) o[1] = 3u << 20 | 3u << 29; // through L2, which submissions invalidate and write back
    else o[6] |= 1u << 21;                  // GFX10 counts bytes in this bit
    g.n += 7;
    ++g.packets;
}

// Room for 'bytes' more in host memory and one more packet, or flush first.
bool room(uint64_t bytes) {
    if (g.used + bytes <= g.hostBytes && g.n + 7 + 8 <= kIbBytes / 4) return true;
    return flush();
}

// Rows of 'w' pixels with alpha forced opaque (the scanout surface is ARGB).
void put_rows(uint8_t *to, const uint8_t *base, size_t stride, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
              size_t toPitch) {
    for (uint32_t r = 0; r < h; ++r) {
        const uint32_t *s = reinterpret_cast<const uint32_t *>(base + size_t(y + r) * stride) + x;
        uint32_t *d = reinterpret_cast<uint32_t *>(to + size_t(r) * toPitch);
        for (uint32_t i = 0; i < w; ++i) d[i] = s[i] | 0xff000000u;
    }
}

int copy_rects(void *, const uint8_t *base, size_t stride, const uint32_t (*rects)[4], unsigned count) {
    const uint64_t rowBytes = uint64_t(g.pitch) * 4;
    for (unsigned k = 0; k < count; ++k) {
        const uint32_t x = rects[k][0], y = rects[k][1], w = rects[k][2], h = rects[k][3];
        if (!w || !h) continue;
        if (x == 0 && w == g.W) {
            // whole rows: one span in the scanout's layout, cut into pieces
            for (uint32_t r = 0; r < h;) {
                uint32_t rows = uint32_t(std::min<uint64_t>(kPiece / rowBytes, h - r));
                if (!rows) rows = 1;
                if (!room(rows * rowBytes)) return 0;
                rows = uint32_t(std::min<uint64_t>(rows, (g.hostBytes - g.used) / rowBytes));
                put_rows(g.host + g.used, base, stride, 0, y + r, w, rows, rowBytes);
                packet(g.used, uint64_t(y + r) * rowBytes, uint32_t(rows * rowBytes));
                g.used += (rows * rowBytes + 63) & ~63ull;
                r += rows;
            }
        } else {
            const uint64_t bytes = uint64_t(w) * 4;
            for (uint32_t r = 0; r < h; ++r) {
                if (!room(bytes)) return 0;
                put_rows(g.host + g.used, base, stride, x, y + r, w, 1, bytes);
                packet(g.used, uint64_t(y + r) * rowBytes + uint64_t(x) * 4, uint32_t(bytes));
                g.used += (bytes + 63) & ~63ull;
            }
        }
    }
    return flush() ? 1 : 0;
}

void stats(void *, double *gpuMs, uint64_t *submits) {
    *gpuMs = g.gpuMs;
    *submits = g.submits;
}

// Sets up the GPU path for the scanout surface at MC address scanMc; false: use CPU copies.
bool open(uint64_t scanMc, uint32_t W, uint32_t H, uint32_t pitch) {
    io_service_t svc = wf_find_accelerator();
    if (!svc) return false;
    const kern_return_t okOpen = IOServiceOpen(svc, mach_task_self(), 0, &g_accel);
    IOObjectRelease(svc);
    if (okOpen != KERN_SUCCESS) return false;
    uint64_t info[7] = {};
    uint32_t n = 7;
    if (IOConnectCallScalarMethod(g_accel, WF_SEL_INFO, nullptr, 0, info, &n) != KERN_SUCCESS || !info[0]) {
        fprintf(stderr, "the GPU's ring is not running (no gfx-init): copying frames with the CPU\n");
        return false;
    }
    mach_vm_address_t addr = 0;
    mach_vm_size_t size = 0;
    if (IOConnectMapMemory64(g_accel, WF_MAP_VRAM, mach_task_self(), &addr, &size, kIOMapAnywhere) != KERN_SUCCESS) return false;
    g.aperture = reinterpret_cast<volatile uint32_t *>(addr);
    g.fbMc = info[3];
    uint64_t in[2] = {kIbBytes, 0}, out[2] = {};
    n = 1;
    if (IOConnectCallScalarMethod(g_accel, WF_SEL_ALLOC, in, 2, out, &n) != KERN_SUCCESS) return false;
    g.ibOff = out[0];
    uint64_t window[2] = {}; // a piece of the host window, on a host that has it and PCIe keeps it coherent
    n = 2;
    if ((kernel_caps() & (WF_CAP_HOST_WINDOW | WF_CAP_COHERENT)) == (WF_CAP_HOST_WINDOW | WF_CAP_COHERENT) &&
        IOConnectCallScalarMethod(g_accel, WF_SEL_HOST, nullptr, 0, window, &n) == KERN_SUCCESS && window[1]) {
        in[0] = 16u << 20, in[1] = WF_ALLOC_HOST;
        n = 1;
        if (IOConnectCallScalarMethod(g_accel, WF_SEL_ALLOC, in, 2, out, &n) == KERN_SUCCESS &&
            IOConnectMapMemory64(g_accel, WF_MAP_HOST_WINDOW | WF_MAP_CACHED, mach_task_self(), &addr, &size, kIOMapAnywhere) ==
                KERN_SUCCESS && out[0] - WF_HOST_OFFSET + in[0] <= size) {
            const uint64_t at = out[0] - WF_HOST_OFFSET;
            g.hostMc = window[0] + at, g.hostBytes = in[0], g.host = reinterpret_cast<uint8_t *>(addr) + at;
            g.scanMc = scanMc, g.W = W, g.H = H, g.pitch = pitch;
            printf("Copying frames with GPU DMA through %llu MiB of the host window\n", (unsigned long long)(g.hostBytes >> 20));
            return true;
        }
    }
    kern_return_t hk = KERN_FAILURE;
    for (in[0] = 16u << 20; in[0] >= (2u << 20); in[0] >>= 1) {
        n = 2;
        hk = IOConnectCallScalarMethod(g_accel, WF_SEL_HOSTALLOC, in, 1, out, &n);
        if (hk == KERN_SUCCESS) break;
    }
    if (hk != KERN_SUCCESS) {
        fprintf(stderr, "no host memory for the GPU (HOSTALLOC 0x%x): copying frames with the CPU\n", hk);
        return false;
    }
    g.hostMc = out[0];
    g.hostBytes = in[0];
    addr = 0;
    size = 0;
    if (IOConnectMapMemory64(g_accel, uint32_t(WF_MAP_HOSTALLOC + out[1]) | WF_MAP_CACHED, mach_task_self(), &addr, &size, kIOMapAnywhere) !=
            KERN_SUCCESS ||
        size < g.hostBytes)
        return false;
    g.host = reinterpret_cast<uint8_t *>(addr);
    g.scanMc = scanMc;
    g.W = W;
    g.H = H;
    g.pitch = pitch;
    printf("Copying frames with GPU DMA through %llu MiB of host memory\n", (unsigned long long)(g.hostBytes >> 20));
    return true;
}

#ifdef WINDFALL_MAC
// The virtual display's frames: copied to the surface that is not shown, which is then flipped in at the
// next vertical blank.
struct CardDesktop {
    windfall::amdgpu::Bus bus{};
    const windfall::amdgpu::ScreenCalls *calls = nullptr;
    windfall::amdgpu::Gfx10Screen screen{};
    uint64_t home = 0, other = 0;  // the surface `modeset` filled, and a second one (the same if there is no memory for it)
    bool second = false;           // shown: the other one
    unsigned frames = 0;
    uint32_t last[64][4];          // what the frame before changed, which the hidden surface lacks
    unsigned lastCount = 0;
};
constexpr uint64_t kSecondSurface = 32u << 20; // on Navi it is behind the first, as the kernel has it
constexpr uint32_t kNaviPiece = 32u << 10; // GFX11 and later copy less than this in one packet (Mesa's si_cp_dma.c)

bool desk_flip(CardDesktop &d, bool second) {
    d.calls->flip(d.bus, d.screen, second ? d.other : d.home);
    d.second = second;
    return true;
}
void desk_home(void *cookie) { desk_flip(*static_cast<CardDesktop *>(cookie), false); }

bool desk_copy(const uint8_t *base, size_t stride, const uint32_t (&rect)[4]) {
    const uint64_t rowBytes = uint64_t(g.pitch) * 4;
    const auto [x, y, w, h] = rect;
    const bool whole = !x && w == g.W && w == g.pitch;
    const uint32_t step = whole ? std::max<uint32_t>(1, uint32_t(((g_navi ? kNaviPiece : kPiece) - 1) / rowBytes)) : 1;
    for (uint32_t r = 0; r < h; r += step) {
        const uint32_t rows = std::min(step, h - r);
        const uint64_t bytes = uint64_t(w) * 4 * rows;
        if (!room(bytes)) return false;
        put_rows(g.host + g.used, base, stride, x, y + r, w, rows, size_t(w) * 4);
        packet(g.used, uint64_t(y + r) * rowBytes + uint64_t(x) * 4, uint32_t(bytes));
        g.used += (bytes + 63) & ~63ull;
    }
    return true;
}

int desk_copy_rects(void *cookie, const uint8_t *base, size_t stride, const uint32_t (*rects)[4], unsigned count) {
    CardDesktop &d = *static_cast<CardDesktop *>(cookie);
    for (int i = 0; d.calls->flip_pending(d.bus, d.screen) && i < 200; ++i) usleep(250); // still shown until then
    g.scanMc = d.second ? d.home : d.other;
    const uint32_t all[1][4] = {{0, 0, g.W, g.H}};
    bool ok = true;
    if (d.frames < 2) {
        ok = desk_copy(base, stride, all[0]); // each surface needs one whole frame
    } else {
        for (unsigned i = 0; ok && i < d.lastCount; ++i) ok = desk_copy(base, stride, d.last[i]);
        for (unsigned i = 0; ok && i < count; ++i) ok = desk_copy(base, stride, rects[i]);
    }
    if (!ok || !flush()) return desk_home(cookie), 0;
    d.lastCount = std::min(count, 64u);
    memcpy(d.last, rects, sizeof d.last[0] * d.lastCount);
    ++d.frames;
    return desk_flip(d, !d.second);
}

bool desk_direct(void *cookie, bool alone, uint64_t *shown, bool *waiting) {
    static windfall_desktop::DirectFrames direct;
    static windfall_desktop::DirectScreen screen;
    CardDesktop &d = *static_cast<CardDesktop *>(cookie);
    if (!screen.width) {
        screen = {d.screen.width, d.screen.height, d.screen.pitch * 4, 0, [&d] { return !d.calls->flip_pending(d.bus, d.screen); },
                  [&d](uint32_t, uint64_t mc) { d.calls->flip(d.bus, d.screen, mc); }, [&d] { desk_home(&d), d.frames = 0; }};
    }
    const bool on = direct.step(screen, mach_absolute_time(), alone);
    *shown = direct.shown, *waiting = direct.waiting;
    return on;
}
#endif

// Damage published by WindowServer's Metal plug-in (include/scanout_damage.h): which
// 128x64 cells changed since the frame the mirror copied last. false means "copy everything".
struct DamageReader {
    const RvDamageFile *f = nullptr;
    uint64_t gen = 0, used = 0;
    double retryAt = 0;
    unsigned silentFlips = 0; // flips that came with no new record: the writer is not publishing

    // true once the file is mapped and holds this layout (WindowServer publishes damage)
    bool live(double now) {
        if (!f) {
            if (now < retryAt) return false;
            retryAt = now + 1;
            const int fd = ::open(RV_DMG_PATH, O_RDONLY);
            if (fd < 0) return false;
            void *m = mmap(nullptr, RV_DMG_FILE_BYTES, PROT_READ, MAP_SHARED, fd, 0);
            ::close(fd);
            if (m == MAP_FAILED) return false;
            f = static_cast<const RvDamageFile *>(m);
            used = 0;
            gen = 0;
        }
        return f->magic == RV_DMG_MAGIC && f->version == RV_DMG_VERSION;
    }

    bool mask(double now, uint32_t W, uint32_t H, uint32_t rows[RV_DMG_ROWS]) {
        if (!live(now)) return false;
        const uint64_t g0 = __atomic_load_n(&f->generation, __ATOMIC_ACQUIRE);
        const uint64_t head = __atomic_load_n(&f->head, __ATOMIC_ACQUIRE);
        const uint64_t prev = used;
        const bool sameWriter = g0 == gen && head >= used && used;
        gen = g0;
        used = head;
        if (!sameWriter) return false;
        if (head == prev) {
            if (++silentFlips >= 3) return false;
        } else {
            silentFlips = 0;
        }
        // Records are written before their flip: take the last two used ones again.
        const uint64_t lower = prev >= 2 ? prev - 2 : 0;
        if (head - lower >= RV_DMG_RING) return false;
        for (unsigned i = 0; i < RV_DMG_ROWS; ++i) rows[i] = 0;
        for (uint64_t q = lower + 1; q <= head; ++q) {
            const RvDamageRecord *r = &f->ring[q % RV_DMG_RING];
            if (__atomic_load_n(&r->seq, __ATOMIC_ACQUIRE) != q) return false;
            const bool full = r->full || r->width != W || r->height != H;
            uint32_t got[RV_DMG_ROWS];
            memcpy(got, r->row, sizeof got);
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            if (__atomic_load_n(&r->seq, __ATOMIC_ACQUIRE) != q || full) return false;
            for (unsigned i = 0; i < RV_DMG_ROWS; ++i) rows[i] |= got[i];
        }
        return true;
    }
};

// Queues copies of the Pi scanout rows [y0, y1) x [x0, x1) (pixels) into the card's scanout.
bool queue_region(uint64_t src, uint32_t spitch, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1,
                  uint64_t *bytesOut) {
    const uint64_t rowBytes = uint64_t(g.pitch) * 4;
    if (x0 == 0 && x1 == g.W && spitch == rowBytes) {
        for (uint64_t off = uint64_t(y0) * rowBytes, end = uint64_t(y1) * rowBytes; off < end; off += kPiece) {
            if (g.n + 7 + 8 > kIbBytes / 4 && !flush()) return false;
            const uint64_t bytes = std::min<uint64_t>(kPiece, end - off);
            packet(src + off - g.hostMc, off, uint32_t(bytes));
        }
    } else {
        for (uint32_t r = y0; r < y1; ++r) {
            if (g.n + 7 + 8 > kIbBytes / 4 && !flush()) return false;
            packet(src + uint64_t(r) * spitch + uint64_t(x0) * 4 - g.hostMc, uint64_t(r) * rowBytes + uint64_t(x0) * 4,
                   (x1 - x0) * 4);
        }
    }
    *bytesOut += uint64_t(x1 - x0) * 4 * (y1 - y0);
    return true;
}

// Paints the card's scanout black, so nothing old shows around a smaller desktop.
bool clear_scanout() {
    if (!flush()) return false;
    std::fill_n(reinterpret_cast<uint32_t *>(g.host), kPiece / 4, 0xff000000u);
    g.used = kPiece; // submit() cleans that much from the CPU's cache
    for (uint64_t off = 0, total = uint64_t(g.pitch) * 4 * g.H; off < total; off += kPiece)
        packet(0, off, uint32_t(std::min<uint64_t>(kPiece, total - off)));
    return flush(); // before the copies that go on top
}

volatile sig_atomic_t g_quit = 0;
void on_quit(int) { g_quit = 1; }

// The card's scanout is double-buffered so a copy never shows half done: frames go into
// the hidden surface, which is then flipped in at vertical blank (dce11_screen.hpp on Polaris).
void flip_to(const Device &dev, uint64_t mc) {
    if (g_navi) return g_screen->flip(g_naviBus, *g_navi, mc);
    flip(dev, mc);
}
bool flip_pending(const Device &dev) {
    if (g_navi) return g_screen->flip_pending(g_naviBus, *g_navi);
    return windfall::dce11::flip_pending(dev);
}
// Waits up to 50 ms for a flip to be taken; false if it never was.
bool flip_taken(const Device &dev) {
    for (int i = 0; i < 200; ++i) {
        if (!flip_pending(dev)) return true;
        usleep(250);
    }
    return false;
}

// The card's hardware cursor: w x h pixels at mc, 128 to a row, their corner at x, y; mc 0 hides it.
void show_cursor(const Device &dev, uint64_t mc, uint32_t w, uint32_t h, int32_t x, int32_t y) {
    if (g_navi) return g_screen->cursor(g_naviBus, *g_navi, mc, x, y);
    cursor(dev, mc, w, h, x, y);
}

// WindowServer's own scanout buffers in VRAM (include/rx_scanout.h, /private/tmp/windfall_ws_rx_scanout):
// while WindowServer publishes frames, the display shows them directly (a flip per frame, no copy) and the Pi's
// display is not mirrored. Each frame names the Pi display buffer its swap flips to; the display shows the newest
// frame for the buffer the Pi shows now, so it changes when the Pi's display does (a picture QuartzCore commits
// in parts is shown only once whole). The ack file tells WindowServer which frame the display has taken, which
// one it has a flip to, and that this mirror is alive.
struct RxsFollower {
    const volatile RvRxsFile *f = nullptr;
    volatile RvRxsAck *ack = nullptr;
    ino_t inode = 0; // of the file f maps
    uint64_t gen = 0, used = 0, pending = 0; // generation followed, newest frame flipped to, flip not yet latched
    uint64_t shownMc = 0;
    uint32_t dmg[4] = {};                    // x0, y0, x1, y1 changed since take_damage()
    bool on = false;
    double retryAt = 0;
    uint64_t lastHead = 0;
    double headAt = 0;                       // when the newest frame appeared
    uint64_t frames = 0, fenceWaits = 0, matched = 0, untagged = 0, late = 0, raced = 0;

    void open(double now) {
        if (!ack) {
            const int fd = ::open(RV_RXS_ACK_PATH, O_RDWR | O_CREAT, 0644);
            if (fd >= 0 && ftruncate(fd, RV_RXS_FILE_BYTES) == 0) {
                fchmod(fd, 0644);
                void *m = mmap(nullptr, RV_RXS_FILE_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
                if (m != MAP_FAILED) {
                    ack = static_cast<volatile RvRxsAck *>(m);
                    ack->generation = 0;
                    ack->taken = 0;
                    ack->pending = 0;
                    ack->promises = 1;
                    ack->version = RV_RXS_VERSION;
                    ack->magic = RV_RXS_ACK_MAGIC;
                }
            }
            if (fd >= 0) ::close(fd);
        }
        if (now >= retryAt) {
            retryAt = now + 0.5;
            struct stat st {};
            const int fd = ::open(RV_RXS_PATH, O_RDONLY);
            const bool there = fd >= 0 && fstat(fd, &st) == 0 && st.st_size >= RV_RXS_FILE_BYTES;
            if (f && (!there || st.st_ino != inode)) { // deleted, or made again by a new writer
                munmap(const_cast<RvRxsFile *>(f), RV_RXS_FILE_BYTES);
                f = nullptr;
            }
            if (!f && there) {
                void *m = mmap(nullptr, RV_RXS_FILE_BYTES, PROT_READ, MAP_SHARED, fd, 0);
                if (m != MAP_FAILED) {
                    f = static_cast<const volatile RvRxsFile *>(m);
                    inode = st.st_ino;
                }
            }
            if (fd >= 0) ::close(fd);
        }
    }

    // The size of the frames WindowServer publishes, if they are the desktop's
    bool size(uint32_t &W, uint32_t &H) const {
        if (!live(f ? f->width : 0, f ? f->height : 0, f ? f->pitch / 4 : 0)) return false;
        W = f->width, H = f->height;
        return true;
    }
    uint64_t leftGen = 0, leftHead = 0; // buffers let go of, for a desktop of another size
    // WindowServer publishes frames for a display of this size, and its process is alive
    bool live(uint32_t W, uint32_t H, uint32_t pitchPx) const {
        if (f && leftGen && f->generation == leftGen && f->head == leftHead) return false;
        if (!f || f->magic != RV_RXS_MAGIC || f->version != RV_RXS_VERSION || !f->active) return false;
        if (f->width != W || f->height != H || f->pitch != pitchPx * 4 || f->format != 0) return false;
        const int pid = f->pid;
        return pid > 0 && (kill(pid, 0) == 0 || errno == EPERM);
    }

    // Frame k's ring entry, if it still holds k: its buffer, fence and Pi buffer tag
    bool entry(uint64_t k, uint32_t &index, uint32_t &fence, uint32_t &pi) const {
        const volatile RvRxsFrame *r = &f->ring[k % RV_RXS_RING];
        index = r->index;
        fence = r->fence;
        pi = r->pi;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        return __atomic_load_n(&r->seq, __ATOMIC_ACQUIRE) == k && index < RV_RXS_BUFFERS;
    }

    // Frame k's IOSurface (0: gone, or its writer doesn't say)
    uint32_t surface(uint64_t k) const {
        const uint32_t s = f->surface[k % RV_RXS_RING];
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        return __atomic_load_n(&f->ring[k % RV_RXS_RING].seq, __ATOMIC_ACQUIRE) == k ? s : 0;
    }

    // One poll: heartbeat, the frame for the Pi's current buffer flipped in, latched flips acknowledged. piAddr is
    // the Pi's scanout bus address and swap WindowServer's newest swap (WF_SEL_SCANOUT; 0: unknown). true while the display shows WindowServer's buffers (the caller
    // copies nothing then).
    bool atSwap = false;                     // /private/tmp/windfall_rx_scanout_atswap: wait for the Pi's swap
    bool atOnce = false;                     // /private/tmp/windfall_rx_scanout_atonce: ignore WindowServer's swaps
    uint64_t lastSwap = 0, due = 0;          // the newest swap seen, the frame it finished
    double since = 0;                        // when the oldest frame not shown yet appeared
    uint64_t swapped = 0, redrawn = 0;       // frames shown at their swap; pictures replaced before it
    double flagAt = -1;

    bool step(const Device &dev, double now, uint32_t W, uint32_t H, uint32_t pitchPx, uint64_t piAddr, uint64_t swap) {
        if (now - flagAt >= 0.5) {
            flagAt = now;
            const bool want = access("/private/tmp/windfall_rx_scanout_atswap", F_OK) == 0;
            if (want != atSwap) printf("  WindowServer's frames shown %s\n", want ? "at the Pi's swaps" : "at once");
            atSwap = want;
            atOnce = access("/private/tmp/windfall_rx_scanout_atonce", F_OK) == 0;
        }
        open(now);
        if (ack) __atomic_store_n(&ack->beat, mach_absolute_time(), __ATOMIC_RELEASE);
        if (f && gen && swap && f->other && f->other == (swap & 0xffffffff) && !(leftGen == gen && leftHead == f->head)) {
            printf("  WindowServer draws the desktop at another size\n");
            leftGen = gen, leftHead = f->head;
        }
        if (!ack || !live(W, H, pitchPx)) {
            if (!on && gen && !flip_pending(dev)) { // nothing of theirs is on screen any more: they may go
                gen = 0;
                if (ack) __atomic_store_n(&ack->generation, 0ull, __ATOMIC_RELEASE);
            }
            if (on) printf("  WindowServer stopped showing its own frames: mirroring the Pi's display again\n");
            on = false;
            pending = 0;
            if (ack) __atomic_store_n(&ack->pending, 0ull, __ATOMIC_RELEASE);
            return false;
        }
        const uint64_t g0 = __atomic_load_n(&f->generation, __ATOMIC_ACQUIRE);
        if (g0 != gen) {
            gen = g0;
            used = pending = lastHead = due = 0;
            __atomic_store_n(&ack->taken, 0ull, __ATOMIC_RELEASE);
            __atomic_store_n(&ack->pending, 0ull, __ATOMIC_RELEASE);
            __atomic_store_n(&ack->generation, g0, __ATOMIC_RELEASE);
            printf("  WindowServer's scanout buffers: %u from 0x%llx\n", RV_RXS_BUFFERS, (unsigned long long)f->mc[0]);
        }
        const uint64_t head = __atomic_load_n(&f->head, __ATOMIC_ACQUIRE);
        if (head != lastHead) {
            if (lastHead <= used) since = now;
            lastHead = head;
            headAt = now;
        }
        if (swap != lastSwap) { // WindowServer has finished a picture: its surface's newest frame
            lastSwap = swap;
            // one that is promised but not published yet counts: it is shown when it comes
            const uint64_t newest = std::max(head, __atomic_load_n(&f->promised, __ATOMIC_ACQUIRE));
            for (uint64_t k = newest; k > used && newest - k < RV_RXS_RING; --k)
                if ((k > head ? f->surface[k % RV_RXS_RING] : surface(k)) == uint32_t(swap)) { due = k; break; }
        }
        if (pending) { // one flip at a time: a flip replaced before it latched could not be told apart
            if (flip_pending(dev)) return on;
            __atomic_store_n(&ack->taken, pending, __ATOMIC_SEQ_CST);
            __atomic_store_n(&ack->pending, 0ull, __ATOMIC_SEQ_CST);
            pending = 0;
        }
        if (head <= used) return on;
        // the newest frame for the buffer the Pi shows; an untagged newest frame at once; any newest frame
        // after 100 ms (the Pi's swaps stopped, or its buffers are not the direct ones)
        const uint32_t page = uint32_t((piAddr & ((uint64_t(1) << 36) - 1)) >> 12);
        uint64_t pick = 0;
        uint32_t index = 0, fence = 0, pi = 0;
        const bool bySwap = swap && !atOnce && surface(head); // drawn in parts: shown when whole
        if (bySwap) {
            if (due > used && entry(due, index, fence, pi)) pick = due;
        } else for (uint64_t k = head; k > used && head - k < RV_RXS_RING; --k) {
            if (!entry(k, index, fence, pi)) continue;
            if (!atSwap || (pi && pi == page) || (!pi && k == head)) { pick = k; break; }
        }
        bool timed = false;
        if (!pick && now - (bySwap ? since : headAt) > 0.1 && entry(head, index, fence, pi)) { pick = head; timed = true; }
        if (!pick) return on;
        if (fence) { // the conversion has finished on the card (WAIT, no waiting)
            const uint64_t in[2] = {fence, 0};
            uint64_t last = 0;
            uint32_t n = 1;
            if (IOConnectCallScalarMethod(g_accel, WF_SEL_WAIT, in, 2, &last, &n) != KERN_SUCCESS) { ++fenceWaits; return on; }
        }
        // claim it, then check WindowServer has not started writing over it (rx_scanout.h)
        __atomic_store_n(&ack->pending, pick, __ATOMIC_SEQ_CST);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        uint32_t i2, f2, p2;
        if (__atomic_load_n(&f->owner[index], __ATOMIC_SEQ_CST) != pick || !entry(pick, i2, f2, p2) || i2 != index) {
            __atomic_store_n(&ack->pending, 0ull, __ATOMIC_SEQ_CST);
            ++raced;
            return on;
        }
        for (uint64_t k = used + 1; k <= pick; ++k) {
            const volatile RvRxsRect *r = &f->rect[k % RV_RXS_RING];
            const uint32_t x0 = r->x0, y0 = r->y0, x1 = r->x1, y1 = r->y1;
            uint32_t i3, f3, p3;
            const bool known = on && pick - used < RV_RXS_RING && x1 > x0 && y1 > y0 && x1 <= W && y1 <= H &&
                               entry(k, i3, f3, p3);
            add_damage(known ? x0 : 0, known ? y0 : 0, known ? x1 : W, known ? y1 : H);
            if (!known) break;
        }
        if (!on) printf("  showing WindowServer's own frames from VRAM (no copies), at the Pi's swaps\n");
        on = true;
        shownMc = f->mc[index];
        flip_to(dev, shownMc);
        if (bySwap)
            for (uint64_t k = used + 1; k < pick; ++k) redrawn += surface(k) && surface(k) == surface(pick);
        pending = pick;
        used = pick;
        since = now;
        ++frames;
        if (timed) ++late; else if (bySwap) ++swapped; else if (pi && atSwap) ++matched; else ++untagged;
        return on;
    }

    void add_damage(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1) {
        const bool none = dmg[2] <= dmg[0];
        dmg[0] = none ? x0 : std::min(dmg[0], x0);
        dmg[1] = none ? y0 : std::min(dmg[1], y0);
        dmg[2] = none ? x1 : std::max(dmg[2], x1);
        dmg[3] = none ? y1 : std::max(dmg[3], y1);
    }

    // Stop: WindowServer sees no heartbeat and goes back to the Pi's display.
    void close() {
        if (ack) __atomic_store_n(&ack->beat, 0ull, __ATOMIC_RELEASE);
    }
};

// While the card shows WindowServer's frames from VRAM, nothing draws into the Pi's framebuffer: the card's copy
// engine writes the changed area there, at most 30 times a second and in pieces the flips never wait for. It goes into
// the Pi's hidden buffer, shown once whole (WF_CAP_SCANOUT_FLIP); without one, into the shown buffer, which tears.
// Not while WindowServer flips that display itself: the copies would land in its pictures.
struct PiCopy {
    struct Area { // x0, y0, x1, y1
        uint32_t v[4] = {};
        bool empty() const { return v[2] <= v[0] || v[3] <= v[1]; }
        void add(const uint32_t *r) {
            if (r[2] <= r[0] || r[3] <= r[1]) return;
            const bool none = empty();
            for (int i = 0; i < 2; ++i) v[i] = none ? r[i] : std::min(v[i], r[i]);
            for (int i = 2; i < 4; ++i) v[i] = none ? r[i] : std::max(v[i], r[i]);
        }
    };
    Area job;                    // the area being copied
    uint32_t y = 0;              // its next row
    uint64_t to = 0, bytes = 0;  // the buffer it goes to
    uint32_t pitch = 0, piece = 512u << 10;
    int index = -1;              // that buffer's number, to flip to; -1: it is the shown one
    Area stale[2];               // what each of the two buffers misses
    uint64_t addr[2] = {};       // where they were; 0: contents unknown
    uint64_t single = 0;         // the shown buffer written last, without flips
    uint64_t flips = 0, lost = 0;
    bool canFlip = (kernel_caps() & WF_CAP_SCANOUT_FLIP) != 0, owner = false, off = false, idle = false;
    bool refused = false, taken = false; // no hidden buffer; and because someone else flips the display
    uint32_t refusedAt = 0;              // the host's flip count then
    bool redo = false;           // copy again although nothing has changed
    double next = 0, askAt = 0, flagAt = -1;

    static kern_return_t call(uint64_t op, uint64_t arg, uint64_t out[4]) {
        const uint64_t in[2] = {op, arg};
        uint32_t n = 4;
        return IOConnectCallScalarMethod(g_accel, WF_SEL_SCANOUT, in, 2, out, &n);
    }

    // Gives the Pi's buffers back: its display shows the first one again, with the last picture.
    void release() {
        submitted_done(true);
        uint64_t out[4];
        if (owner) call(WF_SCANOUT_RELEASE, 0, out);
        owner = false;
        index = -1;
        job = {};
        y = 0;
        addr[0] = addr[1] = single = 0;
    }

    // 'spare': a hidden surface of the card, as large as its scanout.
    // 'piFlips': the host's flip count.
    bool step(RxsFollower &rxs, double now, uint64_t piAddr, uint32_t pw, uint32_t ph, uint32_t ppitch, uint32_t piFlips,
              uint64_t spare) {
        if (now - flagAt >= 0.5) {
            flagAt = now;
            const bool want = access("/private/tmp/windfall_rx_scanout_nopi", F_OK) == 0;
            if (want && !off) release();
            off = want;
            unsigned kib = 0; // to measure: another size per piece, 16 to 1024 KiB
            if (FILE *f = fopen("/private/tmp/windfall_rx_scanout_pipiece", "r")) {
                if (fscanf(f, "%u", &kib) != 1) kib = 0;
                fclose(f);
            }
            piece = std::clamp(kib ? kib : 512u, 16u, 1024u) << 10;
        }
        if (off || !submitted_done(false)) return true;
        const uint64_t rowBytes = uint64_t(g.pitch) * 4, from = g.scanMc;
        if (y >= job.v[3]) {
            uint64_t t[4] = {};
            if (index >= 0) { // the last piece has landed
                if (call(WF_SCANOUT_FLIP, uint64_t(index), t) == KERN_SUCCESS) ++flips, ++piFlips;
                else addr[0] = addr[1] = 0, redo = true, ++lost; // the display changed meanwhile
                index = -1;
            }
            Area changed;
            changed.add(rxs.dmg);
            const bool quiet = changed.empty() && !redo && !idle;
            if (now < next || (quiet && (canFlip ? now < askAt : piAddr == single))) return true;
            askAt = now + 0.5; // also when nothing changes: the monitor may have gone, or be another one
            const kern_return_t kr = canFlip ? call(WF_SCANOUT_TARGET, 0, t) : KERN_FAILURE;
            if (kr == kIOReturnBusy) return true; // the last flip waits for the Pi's vertical blank
            const bool gone = kr == kIOReturnNotReady, no = canFlip && kr != KERN_SUCCESS && !gone;
            taken = no && (taken || (refused && piFlips != refusedAt));
            refused = no;
            refusedAt = piFlips;
            if ((gone || taken) != idle) {
                idle = !idle;
                printf("  %s\n", !idle  ? "copying to the Pi's display"
                                 : taken ? "WindowServer draws the Pi's display itself: nothing is copied to it"
                                         : "no monitor on the Pi: nothing is copied to its display");
            }
            if (idle) { // rxs.dmg keeps what it misses
                next = now + 0.1;
                addr[0] = addr[1] = single = 0; // a new monitor may bring new buffers
                return true;
            }
            if (quiet && kr == KERN_SUCCESS && addr[t[3] & 1] == t[0]) return true;
            redo = false;
            const uint32_t whole[4] = {0, 0, g.W, g.H};
            if (kr == KERN_SUCCESS) {
                owner = true;
                index = int(t[3] & 1);
                pw = uint32_t(t[1]), ph = uint32_t(t[1] >> 32), pitch = uint32_t(t[2]), to = t[0];
                single = 0;
                stale[0].add(changed.v), stale[1].add(changed.v);
                if (addr[index] != to) stale[index].add(whole);
                addr[index] = to;
                job = stale[index];
                stale[index] = {};
            } else {
                to = piAddr, pitch = ppitch;
                job = changed;
                if (to != single) job.add(whole);
                single = to;
                addr[0] = addr[1] = 0;
            }
            memset(rxs.dmg, 0, sizeof rxs.dmg);
            job.v[2] = std::min(job.v[2], std::min(pw, g.W)), job.v[3] = std::min(job.v[3], std::min(ph, g.H));
            if (job.empty()) job = {};
            next = now + 1.0 / 30;
            y = job.v[1];
            // Its rows are kept aside first (VRAM to VRAM, well under 1 ms): the pieces below all come from one picture,
            // also when WindowServer draws over that buffer meanwhile.
            g.scanMc = spare;
            for (uint64_t off2 = job.v[1] * rowBytes, end = job.v[3] * rowBytes; off2 < end; off2 += kPiece)
                packet(rxs.shownMc + off2 - g.hostMc, off2, uint32_t(std::min<uint64_t>(kPiece, end - off2)));
        } else {
            // Rows go one packet each (the pitches may differ). The renderer's draws share the card's ring and wait behind
            // a piece, ~1 ms of the x1 link for 512 KiB. Measured in drags: 1 MiB costs the card ~6 fps, 256 KiB the Pi 7.
            const uint32_t n = (job.v[2] - job.v[0]) * 4;
            g.scanMc = to; // packet() writes relative to the scanout surface
            for (uint32_t k = 0; y < job.v[3] && (!k || k + n <= piece) && g.n + 7 + 8 <= kIbBytes / 4; ++y, k += n) {
                packet(spare + y * rowBytes + job.v[0] * 4 - g.hostMc, uint64_t(y) * pitch + job.v[0] * 4, n);
                bytes += n;
            }
        }
        g.scanMc = from;
        return !g.n || (g_unwaited = submit());
    }
};

// desktop --scanout: the GPU reads the Pi's own scanout buffer straight out of Pi RAM
// (WF_SEL_SCANOUT names it) and copies it into the card's scanout. No virtual
// display, no ScreenCaptureKit, no CPU copies: WindowServer does no extra work. Each new
// flip is copied once, and only the cells WindowServer reports as changed; a full copy
// at least once a second repairs anything missed. Single-buffered scanout (no flips) is
// refreshed in full at --fps. --full-frames turns the damage tracking off.
// The card shows one of two VRAM surfaces and copies go into the other, flipped in at
// vertical blank, so no copy is seen half done. The hidden surface is two frames old, so
// a partial copy covers this frame's cells and the previous copy's.
// pins: the connectors' hot-plug pins. The mirror ends when one changes, so the
// caller (desk-auto.sh) can set the modes again.
int scanout_mirror(const Device &dev, double fps, double seconds, bool useDamage, const std::vector<uint32_t> &pins) {
    if (!g.aperture) return 1;
    if (!g_navi) find_clones(dev);
    else if (g.W != g_navi->modeWidth || g.H != g_navi->modeHeight) { // left enlarged by the last mirror
        if (g_screen->frame(g_naviBus, *g_navi, g_navi->modeWidth, g_navi->modeHeight))
            g.W = g_navi->width, g.H = g_navi->height, g.pitch = g_navi->pitch;
    }
    const uint32_t cardW = g.W, cardH = g.H, cardPitch = g.pitch; // both surfaces have room for this
    const uint64_t rowBytes = uint64_t(g.pitch) * 4;
    // modeset puts the scanout 16 MiB into VRAM; anything else was left by a mirror that
    // was killed while it showed its second surface (freed when it exited)
    const uint64_t home = g_navi ? g_navi->home : (uint64_t(dev.rd(mmMC_VM_FB_LOCATION) & 0xffff) << 24) + (16u << 20);
    if (g.scanMc != home) {
        printf("  the card showed 0x%llx, not modeset's surface: going back to 0x%llx\n",
               (unsigned long long)g.scanMc, (unsigned long long)home);
        flip_to(dev, home);
        g.scanMc = home;
    }
    uint64_t surf[2] = {home, 0};
    {
        uint64_t in[2] = {rowBytes * g.H, 0}, out[2] = {};
        uint32_t n = 1;
        if (IOConnectCallScalarMethod(g_accel, WF_SEL_ALLOC, in, 2, out, &n) != KERN_SUCCESS) {
            in[1] = 1; // above the CPU's aperture (snapshot cannot read it there)
            n = 1;
            if (IOConnectCallScalarMethod(g_accel, WF_SEL_ALLOC, in, 2, out, &n) != KERN_SUCCESS) out[0] = ~0ull;
        }
        if (out[0] != ~0ull) surf[1] = g.fbMc + out[0];
    }
    if (surf[1]) printf("  double-buffered: second surface at 0x%llx, flips at vertical blank\n",
                        (unsigned long long)surf[1]);
    else printf("  no VRAM for a second surface: copying into the shown one\n");
    unsigned shown = 0;
    bool pendingSeen = false;
    uint32_t seenW = g.W, seenH = g.H; // the Pi's size in the last frame
    uint32_t piW = 0, piH = 0;         // the Pi's display
    uint32_t aloneW = cardW, aloneH = cardH; // and without a monitor of its own
    if (FILE *f = fopen(kDesktopSize, "r")) {
        uint32_t w = 0, h = 0;
        if (fscanf(f, "%u %u", &w, &h) == 2 && w && h) aloneW = w, aloneH = h;
        fclose(f);
    }
    unsigned toClear = 0;              // surfaces with old pixels around a smaller desktop
    uint64_t lateFlips = 0;
    // cells the previous copy wrote (all ones: it was a full copy, or there was none)
    uint32_t prevRows[RV_DMG_ROWS];
    for (uint32_t &r : prevRows) r = ~0u;
    signal(SIGINT, on_quit);
    signal(SIGTERM, on_quit);
    // VRAM for cursor images: 128 x 128 BGRA, rows 512 bytes apart. Eight in turn, so none on screen is written.
    constexpr uint32_t kCurSide = 128, kCurBytes = kCurSide * kCurSide * 4, kCurs = 8;
    uint64_t curMc = 0;
    uint32_t curAt = 0, curSize[kCurs];
    for (uint32_t &size : curSize) size = kCurSide << 16 | kCurSide; // unknown at first
    double lastCurCopy = -1;
    {
        uint64_t in[2] = {kCurBytes * kCurs, 0}, out[2] = {};
        uint32_t n = 1;
        if (IOConnectCallScalarMethod(g_accel, WF_SEL_ALLOC, in, 2, out, &n) == KERN_SUCCESS) curMc = g.fbMc + out[0];
    }
    uint64_t last[2] = {~0ull, ~0ull}, lastCur[3] = {~0ull, ~0ull, ~0ull};
    timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    const double period = 1.0 / (fps > 0 ? fps : 30);
    bool flips = false;
    uint64_t frames = 0, polls = 0, cursorImages = 0;
    // per-report window
    uint64_t wFrames = 0, wFull = 0, wBytes = 0;
    double wGpuMs = 0, lastCopy = -1, lastFull = -1, reportAt = 5, windowStart = 0;
    const auto plugged = [&] {
        if (g_navi) return uint32_t(g_screen->plugged(g_naviBus, *g_navi));
        uint32_t m = 0;
        for (size_t i = 0; i < pins.size(); ++i) m |= (dev.rd(mmDC_HPD_INT_STATUS + pins[i]) >> 1 & 1u) << i;
        return m;
    };
    for (const uint32_t p : pins) dev.mask(mmDC_HPD_CONTROL + p, 0, 0x10000000); // the pins read low without it
    if (!pins.empty()) usleep(20000);
    const uint32_t pluggedAtStart = plugged();
    double pinsAt = 0;
    unsigned pinsChanged = 0;
    DamageReader damage;
    RxsFollower rxs;
    PiCopy pi;
    uint64_t wPi = 0, wPiFlips = 0;
    uint64_t wRxs = 0;
    bool wasRxs = false;
    uint64_t wHead = 0; // WindowServer's record count at the window's start: frames it presented
    // WindowServer publishing damage means the Pi flips between two buffers: no need to
    // refresh at --fps until the first flip shows up (that was ~460 MB/s of copies at idle).
    if (useDamage && damage.live(0)) flips = true;
    printf("Mirroring the Pi's scanout to the card%s%s; Ctrl-C to stop.\n", curMc ? " with its cursor" : "",
           useDamage ? ", changed areas only" : "");
    for (;;) {
        uint64_t v[8] = {};
        uint32_t n = 8;
        const kern_return_t kr = IOConnectCallScalarMethod(g_accel, WF_SEL_SCANOUT, nullptr, 0, v, &n);
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "the kernel does not report the Pi's scanout (0x%x): it needs a kernel with Windfall ABI 1 (SCANOUT)\n", kr);
            return 1;
        }
        ++polls;
        clock_gettime(CLOCK_MONOTONIC, &now);
        const double t = double(now.tv_sec - start.tv_sec) + (now.tv_nsec - start.tv_nsec) / 1e9;
        const bool flipped = v[0] != last[0] || v[3] != last[1];
        if (flipped && frames) flips = true;
        // The Pi's display: v[1] is smaller while it enlarges frames.
        piW = std::max(piW, uint32_t(v[1])), piH = std::max(piH, uint32_t(v[1] >> 32));
        if (pi.idle && !pi.taken) piW = aloneW, piH = aloneH;
        // A size picked in macOS: the Pi's display would enlarge the smaller frames, so the card does. Black in between.
        uint32_t frameW = uint32_t(v[1]), frameH = uint32_t(v[1] >> 32);
        rxs.size(frameW, frameH);
        if (frameW < 320 || frameH < 200 || frameW > cardW || frameH > cardH) frameW = cardW, frameH = cardH;
        if (g_navi && !g_navi->pipe && surf[1] && (frameW != g.W || frameH != g.H)) {
            pi.release();
            show_cursor(dev, 0, 0, 0, 0, 0);
            flip_taken(dev);
            g.W = cardW, g.H = cardH, g.pitch = cardPitch;
            g.scanMc = surf[shown ^= 1];
            if (!clear_scanout()) return 1;
            flip_to(dev, surf[shown]);
            flip_taken(dev);
            if (!g_screen->frame(g_naviBus, *g_navi, frameW, frameH)) return 1;
            g.W = g_navi->width, g.H = g_navi->height, g.pitch = g_navi->pitch;
            seenW = g.W, seenH = g.H, toClear = 0;
            lastCopy = lastFull = -10;
            last[0] = last[1] = lastCur[0] = ~0ull;
        }
        // WindowServer's own frames in VRAM: nothing to copy. Once they stop, a whole copy of the Pi's display.
        const bool rxsOn = surf[1] && rxs.step(dev, t, g.W, g.H, g.pitch, v[0], n >= 8 ? v[7] : 0);
        if (wasRxs && !rxsOn) {
            pi.release();
            flip_taken(dev);
            lastCopy = lastFull = -10;
            seenW = g.W, seenH = g.H; // clear around a smaller desktop again
            last[0] = last[1] = ~0ull;
        }
        wasRxs = rxsOn;
        if (rxsOn && !pi.step(rxs, t, v[0], uint32_t(v[1]), uint32_t(v[1] >> 32), uint32_t(v[2]),
                              uint32_t(v[3]), surf[shown ^ 1])) return 1;
        // A flipping desktop shows each new picture once; a single buffer is redrawn in place.
        if (!rxsOn && (flipped || t - lastCopy >= (flips ? 1.0 : period))) {
            const uint64_t src = v[0];
            const uint32_t sw = uint32_t(v[1]), sh = uint32_t(v[1] >> 32), spitch = uint32_t(v[2]);
            const uint32_t w = std::min(sw, g.W), h = std::min(sh, g.H);
            if (frames == 0)
                printf("  Pi scanout %ux%u pitch %u bytes at bus 0x%llx -> card %ux%u\n", sw, sh, spitch,
                       (unsigned long long)src, g.W, g.H);
            uint32_t rows[RV_DMG_ROWS] = {};
            // Every flip goes through the reader so it stays in step; a partial copy also needs a
            // same-size frame over a complete picture, and a full copy within the last second.
            const bool known = useDamage && flipped && damage.mask(t, sw, sh, rows);
            const bool partial = known && flips && frames && sw == g.W && sh == g.H && t - lastFull < 1.0;
            uint32_t copyRows[RV_DMG_ROWS];
            for (uint32_t i = 0; i < RV_DMG_ROWS; ++i) {
                copyRows[i] = partial && surf[1] ? rows[i] | prevRows[i] : rows[i];
                prevRows[i] = partial ? rows[i] : ~0u;
            }
            if (surf[1]) { // into the hidden surface, once the last flip has been taken
                if (!flip_taken(dev)) ++lateFlips;
                g.scanMc = surf[shown ^ 1];
            }
            if (sw != seenW || sh != seenH) {
                seenW = sw, seenH = sh;
                toClear = sw < g.W || sh < g.H ? (surf[1] ? 2 : 1) : 0;
            }
            if (toClear) { // one surface per frame: the hidden one
                --toClear;
                if (!clear_scanout()) return 1;
            }
            const double ms0 = g.gpuMs;
            uint64_t bytes = 0;
            bool ok = true;
            if (!partial) {
                ok = queue_region(src, spitch, 0, 0, w, h, &bytes);
            } else {
                const uint32_t nrows = (h + RV_DMG_CELL_H - 1) / RV_DMG_CELL_H;
                const uint32_t ncols = (w + RV_DMG_CELL_W - 1) / RV_DMG_CELL_W;
                const uint32_t colMask = ncols >= 32 ? ~0u : (1u << ncols) - 1;
                for (uint32_t r = 0; ok && r < nrows;) {
                    const uint32_t m0 = copyRows[r] & colMask;
                    uint32_t r1 = r + 1;
                    while (r1 < nrows && (copyRows[r1] & colMask) == m0) ++r1; // equal rows: one band
                    for (uint32_t c = 0, m = m0; ok && m && c < 32;) {
                        if (!(m >> c & 1u)) { ++c; continue; }
                        uint32_t c1 = c;
                        while (c1 < 32 && (m >> c1 & 1u)) m &= ~(1u << c1++);
                        ok = queue_region(src, spitch, c * RV_DMG_CELL_W, r * RV_DMG_CELL_H,
                                          std::min(c1 * RV_DMG_CELL_W, w), std::min(r1 * RV_DMG_CELL_H, h), &bytes);
                        c = c1;
                    }
                    r = r1;
                }
            }
            if (!ok || !flush()) return 1;
            if (surf[1]) {
                shown ^= 1;
                flip_to(dev, surf[shown]);
                if (flip_pending(dev)) pendingSeen = true;
            }
            last[0] = v[0];
            last[1] = v[3];
            lastCopy = t;
            if (!partial) {
                lastFull = t;
                ++wFull;
            }
            ++frames;
            ++wFrames;
            wBytes += bytes;
            wGpuMs += g.gpuMs - ms0;
        }
        // The Pi's cursor is its own display plane: show it as the card's hardware cursor.
        // With nothing on the Pi's own HDMI, new images come at the same address, and near the screen's edges WindowServer
        // moves the pointer inside its image: copy it with every move, and now and then without one.
        const bool curChanged = v[4] != lastCur[0] || v[5] != lastCur[1] || v[6] != lastCur[2];
        if (curMc && n >= 7 && (curChanged || (v[4] && t - lastCurCopy >= 0.1))) {
            const uint32_t cw = uint32_t(v[6]) & 0xffff, ch = uint32_t(v[6] >> 16) & 0xffff, cp = uint32_t(v[6] >> 32);
            int32_t cx = int32_t(uint32_t(v[5])), cy = int32_t(uint32_t(v[5] >> 32));
            if (g_navi && (g.W != piW || g.H != piH)) { // it comes in pixels of the Pi's display, after enlarging
                const uint32_t wide = std::min(piW, g.W * piH / g.H), high = std::min(piH, g.H * piW / g.W);
                cx = (cx - int32_t(piW - wide) / 2) * int32_t(g.W) / int32_t(wide);
                cy = (cy - int32_t(piH - high) / 2) * int32_t(g.H) / int32_t(high);
            }
            lastCurCopy = t;
            const bool show = v[4] && cw && ch && cw <= kCurSide && ch <= kCurSide && cx > -int32_t(cw) &&
                              cy > -int32_t(ch);
            if (show) { // its rows into the next 128-pixel-pitched cursor surface
                curAt = (curAt + 1) % kCurs;
                const uint64_t from = g.scanMc; // packet() writes relative to the scanout surface
                g.scanMc = curMc + curAt * kCurBytes;
                if (g_navi && (cw < (curSize[curAt] & 0xffff) || ch < curSize[curAt] >> 16)) { // it shows the whole square: clear what a larger image left
                    packet(0, 0, kCurBytes);
                    g.ib[g.n - 6] = 3u << 20 | 2u << 29; // SRC_SEL: the data below
                    g.ib[g.n - 5] = g.ib[g.n - 4] = 0;
                    if (!flush()) return 1;
                }
                curSize[curAt] = ch << 16 | cw;
                for (uint32_t r = 0; r < ch; ++r) {
                    if (g.n + 7 + 8 > kIbBytes / 4 && !flush()) return 1;
                    packet(v[4] + uint64_t(r) * cp - g.hostMc, uint64_t(r) * kCurSide * 4, cw * 4);
                }
                const bool ok = flush();
                g.scanMc = from;
                if (!ok) return 1;
                if (v[4] != lastCur[0] || v[6] != lastCur[2]) ++cursorImages;
            }
            show_cursor(dev, show ? curMc + curAt * kCurBytes : 0, cw, ch, cx, cy);
            lastCur[0] = v[4];
            lastCur[1] = v[5];
            lastCur[2] = v[6];
        }
        if (!flipped || rxsOn) usleep(rxsOn ? 500 : 1000);
        if (t >= reportAt) {
            const double span = t - windowStart;
            printf("  %.1f fps (%llu full), %.1f MB/s copied, GPU copies %.2f ms each, %llu polls, %llu cursor images",
                   wFrames / span, (unsigned long long)wFull, wBytes / span / 1e6, wFrames ? wGpuMs / wFrames : 0.0,
                   (unsigned long long)polls, (unsigned long long)cursorImages);
            if (surf[1])
                printf(", flips %s, %llu late", pendingSeen ? "wait for vblank" : "show no pending bit",
                       (unsigned long long)lateFlips);
            if (damage.f && wHead && damage.used >= wHead)
                printf(", Pi presented %.1f fps", (damage.used - wHead) / span);
            if (rxs.frames > wRxs || rxsOn)
                printf(", WindowServer's own frames %.1f fps (%llu at the Pi's swap, %llu at once, %llu after 100 ms, "
                       "%llu lost a race, %llu fence waits; %llu at WindowServer's swap, %llu redrawn before it)", (rxs.frames - wRxs) / span,
                       (unsigned long long)rxs.matched, (unsigned long long)rxs.untagged, (unsigned long long)rxs.late,
                       (unsigned long long)rxs.raced, (unsigned long long)rxs.fenceWaits,
                       (unsigned long long)rxs.swapped, (unsigned long long)rxs.redrawn);
            if (pi.bytes > wPi) printf(", %.1f MB/s to the Pi's display", (pi.bytes - wPi) / span / 1e6);
            if (pi.flips > wPiFlips || pi.lost)
                printf(" (%.1f flips a second, %llu lost)", (pi.flips - wPiFlips) / span, (unsigned long long)pi.lost);
            wPi = pi.bytes;
            wPiFlips = pi.flips;
            wRxs = rxs.frames;
            wHead = damage.used;
            printf("\n");
            fflush(stdout);
            wFrames = wFull = wBytes = 0;
            wGpuMs = 0;
            windowStart = t;
            reportAt = t + 5;
        }
        if (t - pinsAt >= 1) { // two reads in a row, so a short pulse does not count
            pinsAt = t;
            pinsChanged = plugged() == pluggedAtStart ? 0 : pinsChanged + 1;
            if (pinsChanged == 2) printf("  a display was plugged in or pulled: stopping\n");
        }
        if (g_quit || pinsChanged >= 2 || (seconds > 0 && t >= seconds)) {
            show_cursor(dev, 0, 0, 0, 0, 0);
            rxs.close();
            pi.release();
            if (rxsOn) { // WindowServer's picture onto modeset's surface: its buffers may go away
                flip_taken(dev);
                g.scanMc = home;
                for (uint64_t off = 0, total = uint64_t(g.H) * g.pitch * 4; off < total; off += kPiece) {
                    if (g.n + 7 + 8 > kIbBytes / 4 && !flush()) break;
                    packet(rxs.shownMc + off - g.hostMc, off, uint32_t(std::min<uint64_t>(kPiece, total - off)));
                }
                flush();
                flip_to(dev, home);
                flip_taken(dev);
                return 0;
            }
            if (shown) { // leave the picture on modeset's surface: the second one is freed at exit
                flip_taken(dev);
                g.scanMc = home; // VRAM to VRAM: the shown surface into modeset's
                for (uint64_t off = 0, total = uint64_t(g.H) * g.pitch * 4; off < total; off += kPiece) {
                    if (g.n + 7 + 8 > kIbBytes / 4 && !flush()) break;
                    packet(surf[1] + off - g.hostMc, off, uint32_t(std::min<uint64_t>(kPiece, total - off)));
                }
                flush();
                flip_to(dev, home);
                flip_taken(dev);
            }
            return 0;
        }
    }
}
} // namespace dmadesk

#else
int host_test(int) { die("needs macOS"); }
#ifdef __linux__
// Linux test backend: the card at WINDFALL_PCI (DDDD:BB:DD.F). With no driver bound (Astra), BARs through sysfs.
void *map_sysfs(const std::string &path, uint64_t &size) {
    const int fd = ::open(path.c_str(), O_RDWR | O_SYNC);
    if (fd < 0) die("open %s: %s", path.c_str(), strerror(errno));
    struct stat st{};
    fstat(fd, &st);
    size = uint64_t(st.st_size);
    void *p = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    ::close(fd);
    if (p == MAP_FAILED) die("mmap %s: %s", path.c_str(), strerror(errno));
    return p;
}
// The same for a card that vfio-pci holds, as for a virtual machine: no root needed, only access to the card's group in
// /dev/vfio, and nobody else can have the card meanwhile. The kernel resets the card before and after if it knows how, and
// then nothing lasts from one command to the next. The card reaches no host memory: none is mapped for it, and bus mastering stays off.
std::string link_name(const std::string &path) {
    char to[256];
    const ssize_t n = readlink(path.c_str(), to, sizeof to);
    const std::string s(to, n > 0 ? size_t(n) : 0);
    return s.substr(s.rfind('/') + 1);
}
void open_vfio(Device &dev, const char *pci, const std::string &base) {
    const std::string node = "/dev/vfio/" + link_name(base + "iommu_group");
    const int container = ::open("/dev/vfio/vfio", O_RDWR), group = ::open(node.c_str(), O_RDWR);
    if (container < 0 || group < 0) die("open %s: %s", container < 0 ? "/dev/vfio/vfio" : node.c_str(), strerror(errno));
    vfio_group_status status{};
    status.argsz = sizeof status;
    if (ioctl(group, VFIO_GROUP_GET_STATUS, &status) || !(status.flags & VFIO_GROUP_FLAGS_VIABLE))
        die("%s: another device of the card's IOMMU group has a driver", node.c_str());
    if (ioctl(group, VFIO_GROUP_SET_CONTAINER, &container) || ioctl(container, VFIO_SET_IOMMU, VFIO_TYPE1v2_IOMMU))
        die("%s: %s", node.c_str(), strerror(errno));
    const int fd = ioctl(group, VFIO_GROUP_GET_DEVICE_FD, pci); // these stay open until the end
    if (fd < 0) die("%s: %s", pci, strerror(errno));
    vfio_device_info info{};
    info.argsz = sizeof info;
    if (ioctl(fd, VFIO_DEVICE_GET_INFO, &info)) die("%s: %s", pci, strerror(errno));
    if (!(info.flags & VFIO_DEVICE_FLAGS_RESET))
        printf("Linux cannot reset this card: once its firmware has started, it has to be power-cycled before the next start\n");
    const auto region = [&](uint32_t index) {
        vfio_region_info r{};
        r.argsz = sizeof r, r.index = index;
        if (ioctl(fd, VFIO_DEVICE_GET_REGION_INFO, &r)) die("VFIO region %u: %s", index, strerror(errno));
        return r;
    };
    const auto map = [&](uint32_t index, uint64_t &size) {
        const vfio_region_info r = region(index);
        size = r.size;
        void *p = r.flags & VFIO_REGION_INFO_FLAG_MMAP ? mmap(nullptr, r.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, off_t(r.offset))
                                                       : MAP_FAILED;
        if (p == MAP_FAILED) die("cannot map BAR%u", index);
        return p;
    };
    const off_t config = off_t(region(VFIO_PCI_CONFIG_REGION_INDEX).offset);
    const auto get = [&](uint32_t at) {
        uint16_t v = 0;
        if (pread(fd, &v, 2, config + at) != 2) die("could not read the card's configuration");
        return v;
    };
    const auto set = [&](uint32_t at, uint32_t value) {
        const uint16_t v = uint16_t(value);
        if (pwrite(fd, &v, 2, config + at) != 2) die("could not write the card's configuration");
    };
    // The reset may leave the card asleep (vendor-reset does, in D3hot), and touching a BAR is then a bus error. Waking
    // it comes first: some cards forget their command register then.
    unsigned steps = 0;
    for (uint32_t cap = get(PCI_CAPABILITY_LIST) & 0xfc; cap && steps++ < 48; cap = get(cap) >> 8 & 0xfc)
        if ((get(cap) & 0xff) == PCI_CAP_ID_PM && get(cap + PCI_PM_CTRL) & PCI_PM_CTRL_STATE_MASK) {
            set(cap + PCI_PM_CTRL, get(cap + PCI_PM_CTRL) & ~PCI_PM_CTRL_STATE_MASK);
            usleep(20000);
            if (get(cap + PCI_PM_CTRL) & PCI_PM_CTRL_STATE_MASK) die("the card does not wake up");
        }
    set(PCI_COMMAND, (get(PCI_COMMAND) | PCI_COMMAND_MEMORY) & ~PCI_COMMAND_MASTER);
    if (dev.rom.empty()) {
        const vfio_region_info r = region(VFIO_PCI_ROM_REGION_INDEX);
        dev.rom.resize(r.size);
        const ssize_t n = pread(fd, dev.rom.data(), r.size, off_t(r.offset));
        dev.rom.resize(n > 0 ? size_t(n) : 0);
    }
    dev.regs = static_cast<volatile uint32_t *>(map(VFIO_PCI_BAR5_REGION_INDEX, dev.regsSize));
    dev.vram = static_cast<volatile uint8_t *>(map(VFIO_PCI_BAR0_REGION_INDEX, dev.vramSize));
}
void open_hardware(Device &dev) {
    const char *pci = getenv("WINDFALL_PCI");
    if (!pci) die("set WINDFALL_PCI to the card's address, e.g. 0004:01:00.0");
    const std::string base = std::string("/sys/bus/pci/devices/") + pci + "/";
    const bool vfio = link_name(base + "driver") == "vfio-pci";
    uint8_t cfg[64] = {};
    FILE *f = fopen((base + "config").c_str(), "rb");
    if (!f || fread(cfg, 1, sizeof cfg, f) != sizeof cfg) die("could not read %sconfig", base.c_str());
    fclose(f);
    dev.deviceId = uint16_t(cfg[2] | cfg[3] << 8);
    dev.revision = cfg[8];
    dev.subsystemVendor = uint16_t(cfg[0x2c] | cfg[0x2d] << 8);
    dev.subsystemId = uint16_t(cfg[0x2e] | cfg[0x2f] << 8);
    const char *romFile = getenv("WINDFALL_ROM");
    f = nullptr;
    if (romFile) {
        f = fopen(romFile, "rb");
        if (!f) die("open WINDFALL_ROM %s: %s", romFile, strerror(errno));
    } else if (!vfio) {
        FILE *en = fopen((base + "rom").c_str(), "w");
        if (en) fputs("1", en), fclose(en);
        f = fopen((base + "rom").c_str(), "rb");
    }
    if (f) {
        uint8_t buf[65536];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, f)) > 0) dev.rom.insert(dev.rom.end(), buf, buf + n);
        fclose(f);
    }
    if (!romFile && !vfio) {
        FILE *en = fopen((base + "rom").c_str(), "w");
        if (en) fputs("0", en), fclose(en);
    }
    if (romFile && dev.rom.empty()) die("WINDFALL_ROM %s: nothing to read", romFile); // never the card's own instead
    if (vfio) open_vfio(dev, pci, base);
    if (dev.rom.size() < 512 || dev.rom[0] != 0x55 || dev.rom[1] != 0xaa) die("no option ROM (set WINDFALL_ROM)");
    if (!vfio) {
        dev.regs = static_cast<volatile uint32_t *>(map_sysfs(base + "resource5", dev.regsSize));
        dev.vram = static_cast<volatile uint8_t *>(map_sysfs(base + "resource0", dev.vramSize));
    }
    printf("Mapped BAR5 registers (%llu KiB) and BAR0 VRAM aperture (%llu MiB), ROM %zu bytes\n",
           (unsigned long long)dev.regsSize >> 10, (unsigned long long)dev.vramSize >> 20, dev.rom.size());
}
#else
void open_hardware(Device &) { die("hardware access needs macOS; use --rom FILE"); }
#endif
void hand_off(const windfall::amdgpu::Handoff &) { die("needs macOS"); }
void host_window(windfall::amdgpu::Bus &) {}
uint32_t kernel_caps() { return 0; }
void offer_monitor(const wf_display &) {}
bool gpu_running() { return false; }
int client_run_kernel(const char *, const char *) { die("needs macOS"); }
int show_turns(const char *) { die("needs macOS"); }
int video_service(const windfall::amdgpu::Bus &, const char *) { die("needs macOS"); }
int encode_file(const char *, uint32_t, uint32_t, double) { die("needs macOS"); }
int decode_file(const char *) { die("needs macOS"); }
int video_door(const char *) { die("needs macOS"); }
#endif

void load_rom(Device &dev, const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) die("cannot open %s: %s", path, strerror(errno));
    uint8_t buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) dev.rom.insert(dev.rom.end(), buf, buf + n);
    fclose(f);
    dev.offline = true;
    const auto u16 = [&](size_t at) { return at + 1 < dev.rom.size() ? uint16_t(dev.rom[at] | dev.rom[at + 1] << 8) : uint16_t(0); };
    const size_t pcir = u16(0x18); // the PCI data structure names the card
    if (u16(pcir) == 0x4350 && u16(pcir + 2) == 0x5249) dev.deviceId = u16(pcir + 6);
}

// ---------------------------------------------------------------------------
// ROM helpers
// ---------------------------------------------------------------------------
struct Rom {
    const std::vector<uint8_t> &b;
    uint8_t u8(uint32_t at) const { return at < b.size() ? b[at] : 0; }
    uint16_t u16(uint32_t at) const { return uint16_t(u8(at) | u8(at + 1) << 8); }
    uint32_t u32(uint32_t at) const { return u16(at) | uint32_t(u16(at + 2)) << 16; }
};

struct Connector {
    uint16_t objectId = 0;    // full connector object id (type | enum | id)
    uint16_t deviceTag = 0;   // ATOM_DEVICE_*_SUPPORT
    uint16_t encoderEnum = 0; // full encoder object id
    uint8_t i2cLine = 0;      // ATOM_I2C_ID_CONFIG_ACCESS byte, 0 = none
    bool hasI2c = false;
    int hpd = -1;             // AMDGPU_HPD_1..6 as 0..5, -1 = none
    uint8_t id() const { return objectId & 0xff; }
    uint8_t encoderId() const { return encoderEnum & 0xff; }
    bool linkb() const { return ((encoderEnum >> 8) & 0xf) == 2; }
};

int hpd_from_gpio(const Device &dev, atom::Context *ctx, uint8_t gpioId) {
    Rom rom{dev.rom};
    uint16_t at = 0, size = 0;
    if (!atom::data_table(ctx, kGPIO_Pin_LUT, &at, &size, nullptr, nullptr)) return -1;
    for (uint32_t p = at + 4u; p + 4 <= uint32_t(at) + size; p += 4) {
        if (rom.u8(p + 3) != gpioId) continue;
        if (rom.u16(p) != mmDC_GPIO_HPD_A) return -1;
        switch (rom.u8(p + 2)) { // ucGpioPinBitShift
        case 0: return 0;
        case 8: return 1;
        case 16: return 2;
        case 24: return 3;
        case 26: return 4;
        case 28: return 5;
        default: return -1;
        }
    }
    return -1;
}

// amdgpu_atombios_get_connector_info_from_object_table(), without routers.
std::vector<Connector> connectors(const Device &dev, atom::Context *ctx) {
    std::vector<Connector> out;
    Rom rom{dev.rom};
    uint16_t base = 0;
    uint8_t frev = 0, crev = 0;
    if (!atom::data_table(ctx, kObject_Header, &base, nullptr, &frev, &crev) || crev < 2) return out;
    const uint16_t deviceSupport = rom.u16(base + 4);
    const uint32_t conTable = base + rom.u16(base + 6);
    const uint32_t encTable = base + rom.u16(base + 10);
    const uint32_t pathTable = base + rom.u16(base + 14);
    const uint8_t paths = rom.u8(pathTable);
    uint32_t path = pathTable + 4;
    for (unsigned i = 0; i < paths; ++i) {
        const uint16_t tag = rom.u16(path), size = rom.u16(path + 2), conObj = rom.u16(path + 4);
        const uint32_t here = path;
        path += size;
        if (!(deviceSupport & tag) || (tag & ATOM_DEVICE_TV_CV_SUPPORT) || size < 8) continue;
        Connector c;
        c.objectId = conObj;
        c.deviceTag = tag;
        for (unsigned j = 0; j < (size - 8u) / 2u; ++j) {
            const uint16_t obj = rom.u16(here + 8 + 2 * j);
            if (((obj >> 12) & 0xf) != GRAPH_OBJECT_TYPE_ENCODER) continue;
            for (unsigned k = 0; k < rom.u8(encTable); ++k)
                if (rom.u16(encTable + 4 + 8 * k) == obj) c.encoderEnum = obj;
        }
        for (unsigned j = 0; j < rom.u8(conTable); ++j) {
            const uint32_t object = conTable + 4 + 8 * j;
            if (rom.u16(object) != conObj) continue;
            uint32_t rec = base + rom.u16(object + 4);
            for (unsigned guard = 0; guard < 64; ++guard) {
                const uint8_t type = rom.u8(rec), len = rom.u8(rec + 1);
                if (!len || !type || type > ATOM_MAX_OBJECT_RECORD_NUMBER) break;
                if (type == ATOM_I2C_RECORD_TYPE) {
                    c.i2cLine = rom.u8(rec + 2);
                    c.hasI2c = true;
                } else if (type == ATOM_HPD_INT_RECORD_TYPE) {
                    c.hpd = hpd_from_gpio(dev, ctx, rom.u8(rec + 2));
                }
                rec += len;
            }
            break;
        }
        out.push_back(c);
    }
    return out;
}

// ---------------------------------------------------------------------------
// Command table helpers
// ---------------------------------------------------------------------------
struct Args {
    uint32_t ps[16] = {};
    uint8_t *bytes() { return reinterpret_cast<uint8_t *>(ps); }
    void u8(unsigned at, uint8_t v) { bytes()[at] = v; }
    void u16(unsigned at, uint16_t v) { memcpy(bytes() + at, &v, 2); }
    void u32(unsigned at, uint32_t v) { memcpy(bytes() + at, &v, 4); }
    uint8_t get8(unsigned at) { return bytes()[at]; }
    uint32_t get32(unsigned at) {
        uint32_t v;
        memcpy(&v, bytes() + at, 4);
        return v;
    }
};

const char *command_name(int index) {
    switch (index) {
    case kDIGxEncoderControl: return "DIGxEncoderControl";
    case kSetPixelClock: return "SetPixelClock";
    case kEnableDispPowerGating: return "EnableDispPowerGating";
    case kEnableScaler: return "EnableScaler";
    case kBlankCRTC: return "BlankCRTC";
    case kEnableCRTC: return "EnableCRTC";
    case kSetCRTC_OverScan: return "SetCRTC_OverScan";
    case kSelectCRTC_Source: return "SelectCRTC_Source";
    case kUpdateCRTC_DoubleBufferRegisters: return "UpdateCRTC_DoubleBufferRegisters";
    case kSetDCEClock: return "SetDCEClock";
    case kSetCRTC_UsingDTDTiming: return "SetCRTC_UsingDTDTiming";
    case kProcessI2cChannelTransaction: return "ProcessI2cChannelTransaction";
    case kDIG1TransmitterControl: return "UNIPHYTransmitterControl";
    case kProcessAuxChannelTransaction: return "ProcessAuxChannelTransaction";
    default: return "?";
    }
}

bool verbose = false;

int run(atom::Context *ctx, int index, Args &a) {
    uint8_t frev = 0, crev = 0;
    if (!atom::command_revision(ctx, index, &frev, &crev)) {
        printf("  %s: not in this VBIOS, skipped\n", command_name(index));
        return -1;
    }
    const int r = atom::execute_table(ctx, index, a.ps, 16);
    if (verbose || r || atom::errors(ctx))
        printf("  %s v%u.%u -> %s (%u tables, %u problems)\n", command_name(index), frev, crev, r ? "FAILED" : "ok",
               atom::tables_run(ctx), atom::errors(ctx));
    return r;
}

uint8_t command_crev(atom::Context *ctx, int index) {
    uint8_t frev = 0, crev = 0;
    return atom::command_revision(ctx, index, &frev, &crev) ? crev : 0;
}

// ---------------------------------------------------------------------------
// EDID over the VBIOS's hardware-assisted I2C (amdgpu_atombios_i2c_xfer)
// ---------------------------------------------------------------------------
bool i2c(atom::Context *ctx, uint8_t line, uint8_t flags, uint8_t reg, uint8_t count) {
    Args a;
    a.u8(0, 50);           // ucI2CSpeed, kHz
    a.u8(1, reg);          // ucRegIndex
    a.u16(2, 0);           // lpI2CDataOut
    a.u8(4, flags);        // ucFlag
    a.u8(5, count);        // ucTransBytes
    a.u8(6, 0x50 << 1);    // ucSlaveAddr
    a.u8(7, line);         // ucLineNumber
    atom::execute_table(ctx, kProcessI2cChannelTransaction, a.ps, 16);
    return a.get8(1) == HW_ASSISTED_I2C_STATUS_SUCCESS; // ucStatus shares the byte with ucRegIndex
}

// The first block, and the second if there is one; returns the bytes read, 0 without a monitor.
size_t read_edid(atom::Context *ctx, const Connector &c, uint8_t edid[256]) {
    if (!c.hasI2c || !command_crev(ctx, kProcessI2cChannelTransaction)) return 0;
    if (!i2c(ctx, c.i2cLine, HW_I2C_WRITE, 0, 0)) return 0;
    if (!i2c(ctx, c.i2cLine, HW_I2C_READ, 0, 128)) return 0;
    uint32_t bytes = 0;
    const uint8_t *scratch = atom::scratch(ctx, &bytes);
    if (bytes < 128) return 0;
    memcpy(edid, scratch, 128);
    static const uint8_t header[8] = {0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0};
    if (memcmp(edid, header, 8) || !windfall::edid_block_ok(edid)) return 0;
    if (!edid[126] || !i2c(ctx, c.i2cLine, HW_I2C_WRITE, 128, 0) || !i2c(ctx, c.i2cLine, HW_I2C_READ, 0, 128)) return 128;
    memcpy(edid + 128, scratch, 128);
    return 256;
}

// ---------------------------------------------------------------------------
// DisplayPort's AUX channel through the VBIOS (amdgpu_atombios_dp_aux_transfer)
// ---------------------------------------------------------------------------
windfall::DpReply aux_transfer(atom::Context *ctx, const Connector &c, uint8_t command, uint32_t address, uint8_t *data, uint32_t count) {
    uint32_t bytes = 0;
    uint8_t *scratch = const_cast<uint8_t *>(atom::scratch(ctx, &bytes));
    if (bytes < 4 + 16 + 16 || count > 16) return {};
    const bool write = !(command & 0x10);
    const uint32_t size = count ? 4 + (write ? count : 0) : 3;
    uint8_t *request = scratch + 4, *reply = scratch + 4 + 16;
    // the request may reach into the reply's place, as in Linux: 16 bytes to write make 20
    request[0] = uint8_t(address), request[1] = uint8_t(address >> 8), request[2] = uint8_t(command | (address >> 16 & 0xf));
    request[3] = uint8_t((count ? count - 1 : 0) | size << 4);
    if (write && count) memcpy(request + 4, data, count);
    Args a; // PROCESS_AUX_CHANNEL_TRANSACTION_PARAMETERS_V2
    a.u16(0, 4);
    a.u16(2, 4 + 16);
    a.u8(4, c.i2cLine);
    a.u8(7, uint8_t(c.hpd));
    if (atom::execute_table(ctx, kProcessAuxChannelTransaction, a.ps, 16)) return {};
    const uint8_t status = a.get8(5); // 1 to 3: a timeout, flags, an error
    if (status >= 1 && status <= 3) return {};
    const uint32_t got = write ? 0 : std::min<uint32_t>(a.get8(6), count);
    if (got) memcpy(data, reply, got);
    return {true, uint8_t(status >> 4), got};
}
windfall::DpChannel aux_channel(atom::Context *ctx, const Connector &c) {
    return {[ctx, c](uint8_t command, uint32_t address, uint8_t *data, uint32_t count) {
                return aux_transfer(ctx, c, command, address, data, count);
            },
            [](uint32_t us) { usleep(us); }};
}
// Whether a DisplayPort monitor (or an active adapter) answers on this connector. A passive adapter does not: it gets TMDS.
bool dp_sink(const Device &d, atom::Context *ctx, const Connector &c, windfall::DpSink &sink) {
    if (!is_dp(c.id()) || !c.hasI2c || c.hpd < 0 || !command_crev(ctx, kProcessAuxChannelTransaction)) return false;
    d.mask(mmDC_HPD_CONTROL + kHpdOffset[c.hpd], 0, 0x10000000); // the pin reads low without it
    usleep(20000);
    if (!(d.rd(mmDC_HPD_INT_STATUS + kHpdOffset[c.hpd]) & 2u) || !windfall::dp_read_sink(aux_channel(ctx, c), sink)) return false;
    sink.pattern = std::min<uint8_t>(sink.pattern, 3); // the last one that Linux uses here
    return true;
}
size_t read_dp_edid(atom::Context *ctx, const Connector &c, uint8_t edid[256]) {
    const windfall::DpChannel aux = aux_channel(ctx, c);
    if (!windfall::dp_read_edid(aux, 0, edid) || !windfall::edid_block_ok(edid) || edid[1] != 0xff) return 0;
    return edid[126] && windfall::dp_read_edid(aux, 1, edid + 128) ? 256 : 128;
}

// ---------------------------------------------------------------------------
// Modes
// ---------------------------------------------------------------------------
using windfall::Mode;
constexpr Mode k1080p = {148500, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, false, false};
constexpr Mode k720p = {74250, 1280, 1390, 1430, 1650, 720, 725, 730, 750, false, false};
constexpr Mode k1024x768 = {65000, 1024, 1048, 1184, 1344, 768, 771, 777, 806, true, true};

bool edid_preferred(const uint8_t *e, Mode &m) { return windfall::detailed_timing(e + 54, m); }

void print_mode(const char *label, const Mode &m) {
    printf("%s %ux%u, %.2f MHz, %.2f Hz, %chsync %cvsync\n", label, m.hdisplay, m.vdisplay, m.clock / 1000.0,
           m.clock * 1000.0 / (double(m.htotal) * m.vtotal), m.nhsync ? '-' : '+', m.nvsync ? '-' : '+');
}

void print_edid(const uint8_t *e) {
    const char vendor[4] = {char('@' + ((e[8] >> 2) & 0x1f)), char('@' + (((e[8] & 3) << 3) | (e[9] >> 5))),
                            char('@' + (e[9] & 0x1f)), 0};
    char name[14] = {};
    for (int b = 54; b <= 108; b += 18)
        if (!e[b] && !e[b + 1] && e[b + 3] == 0xfc)
            for (int i = 0; i < 13 && e[b + 5 + i] != '\n'; ++i) name[i] = char(e[b + 5 + i]);
    printf("    EDID %u.%u, %s %s, product 0x%04x\n", e[18], e[19], vendor, name, e[10] | e[11] << 8);
    Mode m;
    if (edid_preferred(e, m)) print_mode("    preferred:", m);
}

// ---------------------------------------------------------------------------
// Mode set (dce_v11_0.c legacy path, CRTC 0)
// ---------------------------------------------------------------------------
struct Plan {
    Connector con;
    Mode mode;
    uint8_t crtc = 0;
    uint8_t encoderMode = ATOM_ENCODER_MODE_DVI;
    int dig = 0;
    uint8_t pll = 0;
    uint64_t fbOffset = kModesetSurface; // VRAM offset of the scanout surface
    uint32_t width = 0, height = 0;      // of the picture, if it's smaller than the mode: the card enlarges it
    bool quiet = false, others = false;  // for `displays`: no test pattern or report; another CRTC runs, so the clocks stay
    uint32_t w() const { return width ? width : mode.hdisplay; }
    uint32_t h() const { return height ? height : mode.vdisplay; }
    windfall::DpSink sink;         // with ATOM_ENCODER_MODE_DP
    windfall::DpLink link{0x06, 4};
    uint8_t laneCount() const { return encoderMode == ATOM_ENCODER_MODE_DP ? link.lanes : 4; } // single link
    uint32_t symbolClock() const { return encoderMode == ATOM_ENCODER_MODE_DP ? link.rate * 2700u : mode.clock / 10; } // 10 kHz
};

int pick_dig(const Connector &c) { // dce_v11_0_pick_dig_encoder
    switch (c.encoderId()) {
    case ENCODER_OBJECT_ID_INTERNAL_UNIPHY: return c.linkb() ? 1 : 0;
    case ENCODER_OBJECT_ID_INTERNAL_UNIPHY1: return c.linkb() ? 3 : 2;
    case ENCODER_OBJECT_ID_INTERNAL_UNIPHY2: return c.linkb() ? 5 : 4;
    case ENCODER_OBJECT_ID_INTERNAL_UNIPHY3: return 6;
    default: return -1;
    }
}
uint8_t pick_pll(const Connector &c) { // dce_v11_0_pick_pll, Polaris branch
    switch (c.encoderId()) {
    case ENCODER_OBJECT_ID_INTERNAL_UNIPHY: return ATOM_COMBOPHY_PLL0 + (c.linkb() ? 1 : 0);
    case ENCODER_OBJECT_ID_INTERNAL_UNIPHY1: return ATOM_COMBOPHY_PLL0 + (c.linkb() ? 3 : 2);
    case ENCODER_OBJECT_ID_INTERNAL_UNIPHY2: return ATOM_COMBOPHY_PLL0 + (c.linkb() ? 5 : 4);
    default: return 0xff;
    }
}
uint8_t phy_id(const Connector &c) { // ATOM_PHY_ID_UNIPHYA..G
    switch (c.encoderId()) {
    case ENCODER_OBJECT_ID_INTERNAL_UNIPHY: return c.linkb() ? 1 : 0;
    case ENCODER_OBJECT_ID_INTERNAL_UNIPHY1: return c.linkb() ? 3 : 2;
    case ENCODER_OBJECT_ID_INTERNAL_UNIPHY2: return c.linkb() ? 5 : 4;
    case ENCODER_OBJECT_ID_INTERNAL_UNIPHY3: return 6;
    default: return 0;
    }
}

int transmitter(atom::Context *ctx, const Plan &p, uint8_t action, uint8_t drive = 0) { // DIG_TRANSMITTER_CONTROL_PARAMETERS_V1_6
    if (command_crev(ctx, kDIG1TransmitterControl) != 6) {
        printf("  UNIPHYTransmitterControl revision %u is not supported (need 1.6)\n",
               command_crev(ctx, kDIG1TransmitterControl));
        return -1;
    }
    Args a;
    a.u8(0, phy_id(p.con));
    a.u8(1, action);
    a.u8(2, action == ATOM_TRANSMITTER_ACTION_SETUP_VSEMPH ? drive : p.encoderMode); // ucDPLaneSet, ucDigMode
    a.u8(3, p.laneCount());
    a.u32(4, p.symbolClock());
    a.u8(8, p.con.hpd >= 0 ? uint8_t(p.con.hpd + 1) : 0);           // ucHPDSel
    a.u8(9, uint8_t(1u << (action == ATOM_TRANSMITTER_ACTION_INIT ? 0 : p.dig))); // ucDigEncoderSel
    a.u8(10, p.con.id());                                           // ucConnObjId
    return run(ctx, kDIG1TransmitterControl, a);
}

int dig_encoder(atom::Context *ctx, const Plan &p, uint8_t action) { // DIG_ENCODER_CONTROL_PARAMETERS_V5
    if (command_crev(ctx, kDIGxEncoderControl) != 5) {
        printf("  DIGxEncoderControl revision %u is not supported (need 1.5)\n", command_crev(ctx, kDIGxEncoderControl));
        return -1;
    }
    Args a;
    a.u8(0, uint8_t(p.dig));
    a.u8(1, action);
    if (action == ATOM_ENCODER_CMD_SETUP) { // ENCODER_STREAM_SETUP_PARAMETERS_V5
        a.u8(2, p.encoderMode);
        a.u8(3, p.laneCount());
        a.u32(4, p.mode.clock / 10);
        a.u8(8, PANEL_8BIT_PER_COLOR);
        a.u8(9, p.encoderMode == ATOM_ENCODER_MODE_DP ? p.link.rate : 0); // ucLinkRateIn270Mhz
    } else if (action == ATOM_ENCODER_CMD_SETUP_PANEL_MODE) {
        a.u8(2, 0); // DP_PANEL_MODE_EXTERNAL_DP_MODE
    }
    return run(ctx, kDIGxEncoderControl, a);
}

// HDMI mode's own packets (dce_v10_0_afmt_setmode, without audio): the AVI info frame says RGB with the full range.
void hdmi_packets(const Device &d, const Plan &p) {
    const uint32_t o = p.dig == 6 ? 0xa00 : 0x100u * uint32_t(p.dig);
    d.mask(mmHDMI_CONTROL + o, 0x31000000, 0);      // no deep color
    d.mask(mmHDMI_VBI_PACKET_CONTROL + o, 0, 0x31); // NULL_SEND, GC_SEND, GC_CONT
    d.wr(mmHDMI_GC + o, 0);                         // AVMUTE off
    uint8_t f[14] = {0, 0x02, 0x08, 0x08};          // checksum, then CTA-861's bytes 1 to 13
    for (const windfall::CtaMode &c : windfall::kCta)
        if (c.mode.clock == p.mode.clock && c.mode.hdisplay == p.mode.hdisplay && c.mode.vdisplay == p.mode.vdisplay &&
            c.mode.htotal == p.mode.htotal && p.mode.vdisplay != 2160) // up to 30 Hz, HDMI wants 0 for 4K
            f[4] = c.vic;
    uint8_t sum = 0x82 + 2 + 13;
    for (const uint8_t v : f) sum = uint8_t(sum + v);
    f[0] = uint8_t(-sum);
    for (uint32_t i = 0; i < 4; ++i) {
        uint32_t v = i == 3 ? 2u << 24 : 0; // the frame's version
        memcpy(&v, f + 4 * i, i == 3 ? 2 : 4);
        d.wr(mmAFMT_AVI_INFO0 + o + i, v);
    }
    d.mask(mmHDMI_INFOFRAME_CONTROL1 + o, 0x3f, 2); // AVI_INFO_LINE
    d.mask(mmHDMI_INFOFRAME_CONTROL0 + o, 0, 0x3);  // AVI_INFO_SEND, AVI_INFO_CONT
}

int crtc_cmd(atom::Context *ctx, int index, uint8_t crtc, uint8_t value) {
    Args a;
    a.u8(0, crtc);
    a.u8(1, value);
    return run(ctx, index, a);
}

int set_dce_clock(atom::Context *ctx, uint32_t freq10k, uint8_t type, uint8_t src, uint32_t *actual) {
    Args a;
    a.u32(0, freq10k);
    a.u8(4, type);
    a.u8(5, src);
    const int r = run(ctx, kSetDCEClock, a);
    if (actual) *actual = a.get32(0);
    return r;
}

void load_lut(const Device &d, uint32_t o) { // dce_v11_0_crtc_load_lut with an identity ramp
    d.mask(mmINPUT_CSC_CONTROL + o, 0x3, 0);
    d.mask(mmPRESCALE_GRPH_CONTROL + o, 0, 0x10);
    d.mask(mmINPUT_GAMMA_CONTROL + o, 0x1, 0);
    d.wr(mmDC_LUT_CONTROL + o, 0);
    d.wr(mmDC_LUT_BLACK_OFFSET_BLUE + o, 0);
    d.wr(mmDC_LUT_BLACK_OFFSET_GREEN + o, 0);
    d.wr(mmDC_LUT_BLACK_OFFSET_RED + o, 0);
    d.wr(mmDC_LUT_WHITE_OFFSET_BLUE + o, 0xffff);
    d.wr(mmDC_LUT_WHITE_OFFSET_GREEN + o, 0xffff);
    d.wr(mmDC_LUT_WHITE_OFFSET_RED + o, 0xffff);
    d.wr(mmDC_LUT_RW_MODE + o, 0);
    d.wr(mmDC_LUT_WRITE_EN_MASK + o, 0x7);
    d.wr(mmDC_LUT_RW_INDEX + o, 0);
    for (uint32_t i = 0; i < 256; ++i) {
        const uint32_t v = (i << 8 | i) & 0xffc0; // 16-bit gamma entry, as drm's linear table
        d.wr(mmDC_LUT_30_COLOR + o, (v << 14) | (v << 4) | (v >> 6));
    }
    d.mask(mmDEGAMMA_CONTROL + o, 0x3 | 0x300 | 0x3000, 0);
    d.mask(mmGAMUT_REMAP_CONTROL + o, 0x3, 0);
    d.mask(mmREGAMMA_CONTROL + o, 0x7, 0);
    d.mask(mmOUTPUT_CSC_CONTROL + o, 0x7, 0);
    d.wr(mmDENORM_CONTROL + o, 0);
    d.mask(mmALPHA_CONTROL + o, 0, 0x2);
}

// Linear surfaces need a 256-byte-aligned pitch (amdgpu_align_pitch: 64 px at 4 bytes per pixel).
// The hardware ignores the low bits of GRPH_PITCH, so an unaligned width such as 1366 slants the image.
uint32_t pitch_px(const Plan &p) { return (p.w() + 63u) & ~63u; }

void vga_enable(const Device &d, uint8_t crtc, bool on) {
    const uint32_t reg = mmD1VGA_CONTROL + 2u * crtc;
    d.wr(reg, (d.rd(reg) & ~1u) | (on ? 1u : 0u));
}

void set_base(const Device &d, const Plan &p) { // dce_v11_0_crtc_do_set_base, linear XRGB8888
    const uint32_t o = kCrtcOffset[p.crtc];
    const uint64_t surface = fb_base(d) + p.fbOffset;
    const uint32_t format = (2u << 0) | (0u << 8); // GRPH_DEPTH 32 bpp, GRPH_FORMAT ARGB8888, linear
    vga_enable(d, p.crtc, false);
    d.mask(mmGRPH_FLIP_CONTROL + o, 0x1, 0);
    d.wr(mmGRPH_PRIMARY_SURFACE_ADDRESS_HIGH + o, uint32_t(surface >> 32));
    d.wr(mmGRPH_SECONDARY_SURFACE_ADDRESS_HIGH + o, uint32_t(surface >> 32));
    d.wr(mmGRPH_PRIMARY_SURFACE_ADDRESS + o, uint32_t(surface) & 0xffffff00u);
    d.wr(mmGRPH_SECONDARY_SURFACE_ADDRESS + o, uint32_t(surface) & 0xffffff00u);
    d.wr(mmGRPH_CONTROL + o, format);
    d.wr(mmGRPH_SWAP_CNTL + o, 0);
    d.mask(mmGRPH_LUT_10BIT_BYPASS + o, 0x100, 0);
    d.wr(mmGRPH_SURFACE_OFFSET_X + o, 0);
    d.wr(mmGRPH_SURFACE_OFFSET_Y + o, 0);
    d.wr(mmGRPH_X_START + o, 0);
    d.wr(mmGRPH_Y_START + o, 0);
    d.wr(mmGRPH_X_END + o, p.w());
    d.wr(mmGRPH_Y_END + o, p.h());
    d.wr(mmGRPH_PITCH + o, pitch_px(p));
    d.wr(mmGRPH_ENABLE + o, 1);
    d.wr(mmLB_DESKTOP_HEIGHT + o, p.h());
    d.wr(mmVIEWPORT_START + o, 0);
    d.wr(mmVIEWPORT_SIZE + o, p.w() << 16 | ((p.h() + 1u) & ~1u));
    d.wr(mmCRTC_MASTER_UPDATE_MODE + o, 0);
    printf("  surface at MC 0x%llx (VRAM +%llu MiB), pitch %u px\n", (unsigned long long)surface,
           (unsigned long long)(p.fbOffset >> 20), pitch_px(p));
}

void line_buffer(const Device &d, const Plan &p) { // dce_v11_0_line_buffer_adjust
    const uint32_t o = kCrtcOffset[p.crtc];
    const uint32_t memCfg = p.mode.hdisplay < 1920 ? 1 : p.mode.hdisplay < 2560 ? 2 : 0;
    const uint32_t alloc = p.mode.hdisplay < 2560 ? 2 : 4;
    d.mask(mmLB_MEMORY_CTRL + o, 0x300000, memCfg << 20);
    d.mask(mmPIPE0_DMIF_BUFFER_CONTROL + p.crtc, 0x7, alloc);
    for (int i = 0; i < 100000; ++i)
        if (d.rd(mmPIPE0_DMIF_BUFFER_CONTROL + p.crtc) & 0x10) return;
    printf("  warning: DMIF buffer allocation did not complete\n");
}

// Urgency watermarks, as amdgpu's DCE 11 code sets them: when less than "low" ns of pixels are left in the display
// buffer, its memory requests go first. Nothing set them, and the card's HDMI picture tore under heavy drawing at
// 300 MHz memory (REN-2). Linux's estimate is MC latency 2 us + pipe latency + two 4 KiB chunks and a cursor line at
// the slowest memory clock; 8 GB/s stands in for that (an RX 460 at 300 MHz has ~13), erring early.
void watermarks(const Device &d, const Plan &p) {
    const uint32_t o = kCrtcOffset[p.crtc];
    const uint32_t lineNs = std::min<uint32_t>(uint64_t(p.mode.htotal) * 1000000 / p.mode.clock, 65535);
    const uint32_t bwMBs = 8000;
    const uint32_t lowNs = std::min<uint32_t>(2000 + 40000000 / p.mode.clock + 2 * 4096 * 1000 / bwMBs +
                                                  512 * 1000 / bwMBs, 65535);
    const uint32_t mask = d.rd(mmDPG_WATERMARK_MASK_CONTROL + o);
    for (uint32_t set = 1; set <= 2; ++set) {
        d.wr(mmDPG_WATERMARK_MASK_CONTROL + o, (mask & ~0x700u) | set << 8);
        d.wr(mmDPG_PIPE_URGENCY_CONTROL + o, lineNs << 16 | lowNs);
    }
    d.wr(mmDPG_WATERMARK_MASK_CONTROL + o, mask);
    printf("  display urgency: %u ns before the buffer runs dry (line %u ns)\n", lowNs, lineNs);
}

void flush_hdp(const Device &d) {
    d.wr(mmHDP_MEM_COHERENCY_FLUSH_CNTL, 1);
    (void)d.rd(mmHDP_MEM_COHERENCY_FLUSH_CNTL);
}

void draw_pattern(const Device &d, const Plan &p) {
    const uint32_t w = p.mode.hdisplay, h = p.mode.vdisplay, pitch = pitch_px(p);
    if (p.fbOffset + uint64_t(pitch) * h * 4 > d.vramSize) die("framebuffer does not fit in the VRAM aperture");
    auto *fb = reinterpret_cast<volatile uint32_t *>(d.vram + p.fbOffset);
    static const uint32_t bars[8] = {0xffffff, 0xffff00, 0x00ffff, 0x00ff00, 0xff00ff, 0xff0000, 0x0000ff, 0x000000};
    std::vector<uint32_t> row(w);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            uint32_t c;
            if (x < 4 || y < 4 || x >= w - 4 || y >= h - 4) c = 0xffffff;              // border
            else if (y < h * 2 / 3) c = bars[x * 8 / w];                              // colour bars
            else if (y < h * 5 / 6) { const uint32_t v = x * 255 / (w - 1); c = v << 16 | v << 8 | v; } // ramp
            else c = ((x / 32 + y / 32) & 1) ? 0xffffff : 0x000000;                  // checkerboard
            row[x] = 0xff000000u | c;
        }
        for (uint32_t x = 0; x < w; ++x) fb[uint64_t(y) * pitch + x] = row[x];
    }
    flush_hdp(d);
    printf("  drew a %ux%u test pattern\n", w, h);
}

void report_crtc(const Device &d, uint8_t crtc) {
    const uint32_t o = kCrtcOffset[crtc];
    const uint32_t f0 = d.rd(mmCRTC_STATUS_FRAME_COUNT + o);
    usleep(100000);
    const uint32_t f1 = d.rd(mmCRTC_STATUS_FRAME_COUNT + o);
    printf("  CRTC%u: CONTROL=0x%08x BLANK=0x%08x H_TOTAL=%u V_TOTAL=%u GRPH_ENABLE=%u frames +%u in 100 ms\n", crtc,
           d.rd(mmCRTC_CONTROL + o), d.rd(mmCRTC_BLANK_CONTROL + o), d.rd(mmCRTC_H_TOTAL + o) + 1,
           d.rd(mmCRTC_V_TOTAL + o) + 1, d.rd(mmGRPH_ENABLE + o) & 1, f1 - f0);
}

// The link of a DisplayPort monitor (amdgpu_atombios_encoder_setup_dig, amdgpu_atombios_dp_link_train).
bool train_dp(atom::Context *ctx, Plan &p) {
    windfall::DpPhy phy;
    phy.on = [&](uint8_t rate, uint8_t lanes) {
        p.link = {rate, lanes};
        dig_encoder(ctx, p, ATOM_ENCODER_CMD_SETUP);
        dig_encoder(ctx, p, ATOM_ENCODER_CMD_SETUP_PANEL_MODE);
        return !transmitter(ctx, p, ATOM_TRANSMITTER_ACTION_ENABLE) && !dig_encoder(ctx, p, ATOM_ENCODER_CMD_DP_LINK_TRAINING_START);
    };
    phy.off = [&] { transmitter(ctx, p, ATOM_TRANSMITTER_ACTION_DISABLE); };
    phy.send = [&](uint8_t pattern) { // ATOM_ENCODER_CMD_DP_LINK_TRAINING_PATTERN1 to 3
        static constexpr uint8_t kCommand[] = {ATOM_ENCODER_CMD_DP_LINK_TRAINING_COMPLETE, 0x09, 0x0a, 0x13};
        dig_encoder(ctx, p, kCommand[pattern]);
    };
    phy.drive = [&](uint8_t set) { return !transmitter(ctx, p, ATOM_TRANSMITTER_ACTION_SETUP_VSEMPH, set); };
    const windfall::DpChannel aux = aux_channel(ctx, p.con);
    if (p.sink.hdmi && p.sink.revision >= 0x13) windfall::dp_write(aux, 0x3050, uint8_t(1)); // an adapter: HDMI, not DVI
    return windfall::dp_train(aux, p.sink, phy, p.mode.clock, p.link);
}

int modeset(const Device &d, atom::Context *ctx, Plan &p) {
    const bool dp = p.encoderMode == ATOM_ENCODER_MODE_DP;
    const uint8_t pixCrev = command_crev(ctx, kSetPixelClock);
    if (pixCrev != 7) {
        printf("SetPixelClock revision 1.%u is not supported yet (this path needs 1.7)\n", pixCrev);
        return 1;
    }
    p.dig = pick_dig(p.con);
    p.pll = dp ? ATOM_DP_DTO : pick_pll(p.con); // DisplayPort's pixel clock is a fraction of DPREFCLK
    if (p.dig < 0 || p.pll == 0xff) {
        printf("connector's encoder 0x%02x is not a UNIPHY\n", p.con.encoderId());
        return 1;
    }
    const uint32_t o = kCrtcOffset[p.crtc];
    printf("Mode set on CRTC%u: DIG%d, PHY %u, PLL %u, %s\n", p.crtc, p.dig, phy_id(p.con), p.pll,
           dp ? "DisplayPort" : p.encoderMode == ATOM_ENCODER_MODE_HDMI ? "HDMI" : "DVI (TMDS)");
    print_mode("  mode", p.mode);

    // hw_init: disable VGA rendering, init the PHYs, set the display engine clocks.
    if (!p.others) {
        d.mask(mmVGA_HDP_CONTROL, 0, 0x10);
        d.mask(mmVGA_RENDER_CONTROL, 0x30000, 0);
        Args a;
        a.u8(1, ATOM_INIT);
        run(ctx, kEnableDispPowerGating, a);
    }
    transmitter(ctx, p, ATOM_TRANSMITTER_ACTION_INIT);
    if (!p.others) {
        Rom rom{d.rom};
        uint16_t fwi = 0;
        uint32_t dispclk = 0;
        if (atom::data_table(ctx, kFirmwareInfo, &fwi, nullptr, nullptr, nullptr)) dispclk = rom.u32(fwi + 40u);
        if (!dispclk) dispclk = 60000;
        uint32_t actual = 0;
        set_dce_clock(ctx, dispclk, DCE_CLOCK_TYPE_DISPCLK, ATOM_GCK_DFS, &actual);
        printf("  DISPCLK %u MHz requested, %u MHz set\n", dispclk / 100, actual / 100);
        set_dce_clock(ctx, 0, DCE_CLOCK_TYPE_DPREFCLK, ATOM_GCK_DFS, nullptr);
    }
    if (p.con.hpd >= 0) d.mask(mmDC_HPD_CONTROL + kHpdOffset[p.con.hpd], 0, 0x10000000);

    // encoder prepare: route the DIG to the CRTC.
    Args src;
    src.u8(0, p.crtc);
    src.u8(1, kAsicIntDig[p.dig]);
    src.u8(2, p.encoderMode);
    src.u8(3, PANEL_8BIT_PER_COLOR); // v1.3 ucDstBpc; ignored by v1.2
    run(ctx, kSelectCRTC_Source, src);

    // crtc prepare: ungate, lock double-buffered registers, CRTC off.
    crtc_cmd(ctx, kEnableDispPowerGating, p.crtc, ATOM_DISABLE);
    crtc_cmd(ctx, kUpdateCRTC_DoubleBufferRegisters, p.crtc, ATOM_ENABLE);
    crtc_cmd(ctx, kEnableCRTC, p.crtc, ATOM_DISABLE);

    // crtc mode_set: pixel clock, timing, surface, no overscan or scaling.
    Args pix; // PIXEL_CLOCK_PARAMETERS_V7
    pix.u32(0, p.mode.clock * 10);
    pix.u8(4, p.pll);
    pix.u8(5, p.con.encoderId());
    pix.u8(6, p.encoderMode);
    pix.u8(7, 0);
    pix.u8(8, p.crtc);
    pix.u8(9, 0);
    run(ctx, kSetPixelClock, pix);
    Args t; // SET_CRTC_USING_DTD_TIMING_PARAMETERS
    t.u16(0, p.mode.hdisplay);
    t.u16(2, uint16_t(p.mode.htotal - p.mode.hdisplay));
    t.u16(4, p.mode.vdisplay);
    t.u16(6, uint16_t(p.mode.vtotal - p.mode.vdisplay));
    t.u16(8, uint16_t(p.mode.hsync_start - p.mode.hdisplay));
    t.u16(10, uint16_t(p.mode.hsync_end - p.mode.hsync_start));
    t.u16(12, uint16_t(p.mode.vsync_start - p.mode.vdisplay));
    t.u16(14, uint16_t(p.mode.vsync_end - p.mode.vsync_start));
    t.u16(16, uint16_t((p.mode.nvsync ? ATOM_VSYNC_POLARITY : 0) | (p.mode.nhsync ? ATOM_HSYNC_POLARITY : 0)));
    t.u8(20, p.crtc);
    run(ctx, kSetCRTC_UsingDTDTiming, t);
    set_base(d, p);
    line_buffer(d, p);
    watermarks(d, p);
    const bool enlarge = p.w() != p.mode.hdisplay || p.h() != p.mode.vdisplay; // as amdgpu's RMX_ASPECT: black borders keep its shape
    const uint32_t shownW = std::min<uint32_t>(p.mode.hdisplay, p.mode.vdisplay * p.w() / p.h()), shownH = std::min<uint32_t>(p.mode.vdisplay, p.mode.hdisplay * p.h() / p.w());
    Args os; // SET_CRTC_OVERSCAN_PARAMETERS: right, left, bottom, top
    if (enlarge) {
        const uint16_t x = uint16_t((p.mode.hdisplay - shownW) / 2), y = uint16_t((p.mode.vdisplay - shownH) / 2);
        os.u16(0, x), os.u16(2, x), os.u16(4, y), os.u16(6, y);
    }
    os.u8(8, p.crtc);
    run(ctx, kSetCRTC_OverScan, os);
    crtc_cmd(ctx, kEnableScaler, p.crtc, enlarge ? 2 : 0); // ATOM_SCALER_EXPANSION, ATOM_SCALER_DISABLE
    d.mask(mmCUR_CONTROL + o, 0x1, 0);        // hide the cursor

    // encoder mode_set: transmitter off, progressive line buffer.
    if (dp) dig_encoder(ctx, p, ATOM_ENCODER_CMD_DP_VIDEO_OFF);
    transmitter(ctx, p, ATOM_TRANSMITTER_ACTION_DISABLE);
    d.mask(mmLB_DATA_FORMAT + o, 0x8, 0);

    if (p.crtc == 0 && !p.quiet) draw_pattern(d, p); // a clone CRTC shares CRTC 0's surface: leave its picture

    // crtc commit: CRTC on, unblank, LUT, unlock.
    crtc_cmd(ctx, kEnableCRTC, p.crtc, ATOM_ENABLE);
    vga_enable(d, p.crtc, true);
    crtc_cmd(ctx, kBlankCRTC, p.crtc, ATOM_DISABLE);
    vga_enable(d, p.crtc, false);
    load_lut(d, o);
    crtc_cmd(ctx, kUpdateCRTC_DoubleBufferRegisters, p.crtc, ATOM_DISABLE);

    // encoder commit: DIG stream setup, panel mode, transmitter on.
    bool shown = true;
    if (dp) {
        shown = train_dp(ctx, p);
        if (shown) dig_encoder(ctx, p, ATOM_ENCODER_CMD_DP_VIDEO_ON);
    } else {
        dig_encoder(ctx, p, ATOM_ENCODER_CMD_SETUP);
        dig_encoder(ctx, p, ATOM_ENCODER_CMD_SETUP_PANEL_MODE);
        if (p.encoderMode == ATOM_ENCODER_MODE_HDMI) hdmi_packets(d, p);
        transmitter(ctx, p, ATOM_TRANSMITTER_ACTION_ENABLE);
    }

    if (!p.quiet) report_crtc(d, p.crtc);
    return shown ? 0 : 1;
}

void stop_crtc(const Device &d, atom::Context *ctx, uint8_t crtc) {
    vga_enable(d, crtc, true);
    crtc_cmd(ctx, kBlankCRTC, crtc, ATOM_ENABLE);
    vga_enable(d, crtc, false);
    crtc_cmd(ctx, kEnableCRTC, crtc, ATOM_DISABLE);
    d.wr(mmGRPH_ENABLE + kCrtcOffset[crtc], 0);
}
int disable(const Device &d, atom::Context *ctx, Plan &p) {
    p.dig = pick_dig(p.con);
    if (p.encoderMode == ATOM_ENCODER_MODE_DP) dig_encoder(ctx, p, ATOM_ENCODER_CMD_DP_VIDEO_OFF);
    transmitter(ctx, p, ATOM_TRANSMITTER_ACTION_DISABLE);
    stop_crtc(d, ctx, p.crtc);
    if (!p.quiet) report_crtc(d, p.crtc);
    return 0;
}

// A monitor's modes that this display path sends; returns the fastest pixel clock, 0 if the EDID says nothing
uint32_t sendable(const Connector &c, const windfall::DpSink &link, const uint8_t *edid, size_t bytes, windfall::Monitor &sink) {
    // DisplayPort stops at 340 MHz as well: nothing faster has run on this display path yet
    uint32_t carried = link.lanes ? std::min<uint32_t>(windfall::dp_capacity(link.rate, link.lanes), 340000) : 0;
    if (link.adapterClock) carried = std::min(carried, link.adapterClock);
    if (!windfall::read_monitor(edid, bytes, sink, carried)) return 0;
    // Above 165 MHz a link needs HDMI, and above 340 MHz scrambling, which this path does not set up.
    const uint32_t most = carried ? carried : std::min<uint32_t>(is_hdmi(c.id()) && sink.hdmi ? 340000 : 165000, sink.maxClock);
    std::erase_if(sink.modes, [most](const Mode &k) { return k.clock > most; });
    return most;
}

// ---------------------------------------------------------------------------
// Video playback into the live scanout surface
// ---------------------------------------------------------------------------
struct Video {
    const char *path = nullptr;
    uint32_t w = 480, h = 360;
    double fps = 30;
    bool mono = true; // 1 bit per pixel, MSB first (ffmpeg -pix_fmt monob); else 8-bit gray
    double seconds = 0; // desktop: stop after this long (0: until Ctrl-C)
    bool only = false;  // desktop: the Mac's other displays are off meanwhile
};

volatile sig_atomic_t g_stop = 0;
void on_sigint(int) { g_stop = 1; }

void fill_black(const Device &d, volatile uint32_t *fb, uint32_t W, uint32_t H, uint32_t pitch) {
    for (uint32_t y = 0; y < H; ++y)
        for (uint32_t x = 0; x < W; ++x) fb[uint64_t(y) * pitch + x] = 0xff000000u;
    flush_hdp(d);
}

uint64_t now_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
}

// Plays raw frames into whatever CRTC 0 is scanning out now (set up by 'modeset').
// Each source row is scaled by an integer factor, centred, and written only when it changed.
struct Scanout {
    uint32_t W, H, pitch;
    volatile uint32_t *fb;
};

// The surface CRTC 0 scans out now (set up by 'modeset').
Scanout current_scanout(const Device &d) {
    const uint32_t W = d.rd(mmGRPH_X_END), H = d.rd(mmGRPH_Y_END), pitch = d.rd(mmGRPH_PITCH);
    const uint64_t surface = (uint64_t(d.rd(mmGRPH_PRIMARY_SURFACE_ADDRESS_HIGH)) << 32 |
                              d.rd(mmGRPH_PRIMARY_SURFACE_ADDRESS)) - fb_base(d);
    if (!(d.rd(mmGRPH_ENABLE) & 1) || !W || !H || pitch < W) die("CRTC 0 is not scanning out; run 'modeset' first");
    if (surface + uint64_t(pitch) * H * 4 > d.vramSize) die("scanout surface is outside the VRAM aperture");
    return {W, H, pitch, reinterpret_cast<volatile uint32_t *>(d.vram + surface)};
}

#ifdef WINDFALL_MALUM
// The Astra: the kernel copies its screen into the surface CRTC 0 scans out, next to the VGA (the accelerator's MIRROR).
int mirror(const Device &d, bool on) {
    uint64_t in[4] = {0, 0, 0, 0};
    if (on) {
        const Scanout so = current_scanout(d);
        in[0] = uint64_t(reinterpret_cast<uintptr_t>(so.fb) - reinterpret_cast<uintptr_t>(d.vram));
        in[1] = so.W;
        in[2] = so.H;
        in[3] = uint64_t(so.pitch) * 4;
    }
    const io_connect_t conn = open_accelerator();
    const kern_return_t kr = IOConnectCallScalarMethod(conn, WF_SEL_MIRROR, in, 4, nullptr, nullptr);
    IOServiceClose(conn);
    if (kr != KERN_SUCCESS) die("MIRROR failed: 0x%x (a kernel without it?)", kr);
    if (on) printf("The kernel now copies the screen to %llux%llu at VRAM +%llu MiB\n", (unsigned long long)in[1],
                   (unsigned long long)in[2], (unsigned long long)(in[0] >> 20));
    else printf("The kernel no longer copies the screen to the card\n");
    // Which kernel this is, for the renderer's MALUM_GPU_SCANOUT_STEP
    const uint32_t caps = kernel_caps();
    printf("Its scanout buffers are %u MiB apart\n", caps & WF_CAP_GFX10 && caps & WF_CAP_DISPLAY ? 32 : 8);
    return 0;
}
// The Astra: macOS's display takes its modes from the monitor on the card, and picks one through the accelerator's DISPLAY.
int display_watch(const windfall::amdgpu::Bus &bus, const char *fwDir, const windfall::amdgpu::Gfx10Vbios &vbios,
                  decltype(windfall::amdgpu::gfx10_display_watch) *watch) {
    const io_connect_t conn = open_accelerator();
    const auto call = [conn](uint64_t what, uint64_t arg, const wf_display *d, uint64_t *out) {
        const uint64_t in[2] = {what, arg};
        uint32_t n = 2;
        return IOConnectCallMethod(conn, WF_SEL_DISPLAY, in, 2, d, d ? sizeof *d : 0, out, &n, nullptr, nullptr);
    };
    windfall::amdgpu::DisplayHost host;
    uint64_t out[2] = {};
    if (call(WF_DISPLAY_WANTED, 0, nullptr, out) != KERN_SUCCESS) die("this kernel has no display modes (DISPLAY)");
    host.modes = [&](const wf_display &d) { return call(WF_DISPLAY_MODES, 0, &d, out) == KERN_SUCCESS; };
    host.wanted = [&] {
        if (call(WF_DISPLAY_WANTED, 0, nullptr, out) != KERN_SUCCESS) die("the accelerator is gone");
        return windfall::amdgpu::DisplayPick{uint32_t(out[0]), uint32_t(out[1] & 0xffff), uint32_t(out[1] >> 16 & 0xffff),
                                           uint32_t(out[1] >> 32)};
    };
    host.hold = [&] { (void)call(WF_DISPLAY_HOLD, 0, nullptr, out); };
    host.shown = [&](uint32_t millihertz) { (void)call(WF_DISPLAY_SHOWN, millihertz, nullptr, out); };
    const int r = watch(bus, fwDir, vbios, host, 0);
    IOServiceClose(conn);
    return r;
}
#endif

int play(const Device &d, const Video &v) {
    const Scanout so = current_scanout(d);
    const uint32_t W = so.W, H = so.H, pitch = so.pitch;
    const uint32_t scale = std::min(W / v.w, H / v.h);
    if (!scale) die("video %ux%u is larger than the %ux%u screen", v.w, v.h, W, H);
    const uint32_t ox = (W - v.w * scale) / 2, oy = (H - v.h * scale) / 2;
    FILE *f = strcmp(v.path, "-") ? fopen(v.path, "rb") : stdin;
    if (!f) die("cannot open %s: %s", v.path, strerror(errno));
    const size_t frameBytes = v.mono ? size_t(v.w + 7) / 8 * v.h : size_t(v.w) * v.h;
    const size_t rowBytes = frameBytes / v.h;
    std::vector<uint8_t> frame(frameBytes), prev(frameBytes, 0xa5);
    std::vector<uint32_t> line(size_t(v.w) * scale);
    volatile uint32_t *fb = so.fb;

    fill_black(d, fb, W, H, pitch);
    signal(SIGINT, on_sigint); // Ctrl-C: stop after this frame and leave the screen black
    signal(SIGTERM, on_sigint);
    printf("Playing %ux%u %s video at %gx scale (%ux%u screen), %g fps\n", v.w, v.h, v.mono ? "1-bit" : "gray", double(scale),
           W, H, v.fps);

    const uint64_t period = uint64_t(1e9 / v.fps), start = now_ns();
    uint64_t frames = 0, dropped = 0, rowsWritten = 0;
    while (!g_stop && fread(frame.data(), 1, frameBytes, f) == frameBytes) {
        const uint64_t due = start + frames * period;
        ++frames;
        if (now_ns() > due + period) { // more than a frame late: skip drawing this one
            ++dropped;
            continue;
        }
        for (uint32_t sy = 0; sy < v.h; ++sy) {
            const uint8_t *src = frame.data() + size_t(sy) * rowBytes;
            if (!memcmp(src, prev.data() + size_t(sy) * rowBytes, rowBytes)) continue;
            for (uint32_t sx = 0; sx < v.w; ++sx) {
                uint32_t g = v.mono ? ((src[sx >> 3] >> (7 - (sx & 7))) & 1) * 255u : src[sx];
                const uint32_t px = 0xff000000u | g << 16 | g << 8 | g;
                for (uint32_t k = 0; k < scale; ++k) line[size_t(sx) * scale + k] = px;
            }
            for (uint32_t k = 0; k < scale; ++k) {
                volatile uint32_t *dst = fb + uint64_t(oy + sy * scale + k) * pitch + ox;
                // Device memory: plain aligned 32-bit stores only. memcpy may issue unaligned
                // vector stores, which fault (SIGBUS) on a BAR mapping.
                for (size_t x = 0; x < line.size(); ++x) dst[x] = line[x];
            }
            memcpy(prev.data() + size_t(sy) * rowBytes, src, rowBytes);
            ++rowsWritten;
        }
        flush_hdp(d);
        const uint64_t t = now_ns();
        if (t < due + period) usleep(useconds_t((due + period - t) / 1000));
        if (frames % 300 == 0) {
            printf("\r  frame %llu, %llu dropped", (unsigned long long)frames, (unsigned long long)dropped);
            fflush(stdout);
        }
    }
    const double secs = double(now_ns() - start) / 1e9;
    printf("\nPlayed %llu frames in %.1f s (%llu dropped, %.1f rows rewritten per frame)\n", (unsigned long long)frames,
           secs, (unsigned long long)dropped, frames ? double(rowsWritten) / double(frames - dropped ? frames - dropped : 1) : 0.0);
    if (f != stdin) fclose(f);
    fill_black(d, fb, W, H, pitch);
    if (g_stop) {
        printf("Stopped; screen cleared to black\n");
        return 130; // like a shell after Ctrl-C, so loops around play end too
    }
    return 0;
}

// Engine and memory clocks through the VBIOS's own command tables, as
// radeon_atom_set_engine_clock / radeon_atom_set_memory_clock (and ASIC_Init
// itself) do. This is not power management: the voltage stays at the boot
// level and nothing lowers the clocks again; the SMC's dynamic power
// management (smu7_hwmgr) is not set up.
constexpr int kSetEngineClock = 10, kSetMemoryClock = 11, kGetMemoryClock = 47, kGetEngineClock = 48;

void show_clocks(atom::Context *ctx, const windfall::amdgpu::Bus &bus, const char *when) {
    Args e, m;
    const int re = atom::execute_table(ctx, kGetEngineClock, e.ps, 16);
    const int rm = atom::execute_table(ctx, kGetMemoryClock, m.ps, 16);
    printf("%s: VBIOS reports engine %s%u MHz, memory %s%u MHz\n", when, re ? "(failed) " : "",
           (e.ps[0] & 0xffffff) / 100, rm ? "(failed) " : "", (m.ps[0] & 0xffffff) / 100);
    windfall::amdgpu::print_thermal(bus);
}

constexpr int kMaxTempForRaise = 80;
constexpr int kMclkLevelMax = 100, kMclkLevelAuto = 101; // --mclk-level max, auto // C; Polaris throttles near 90 and shuts down near 104

// With DPM running: only the highest memory level that the SMC takes (it refuses those the card lacks), or all of them again
bool memory_levels(const windfall::amdgpu::Bus &bus, bool highest) {
    static int top = 7; // found by the first call
    int l = top;
    while (l >= 0 && !windfall::amdgpu::dpm_memory_levels(bus, highest ? 1u << l : (2u << l) - 1)) l--;
    if (l >= 0) top = l;
    return l >= 0;
}

int set_clocks(atom::Context *ctx, const windfall::amdgpu::Bus &bus, uint32_t sclkMHz, uint32_t mclkMHz, int fanPct,
               int mclkLevel) {
    uint32_t ds = 0, dm = 0;
    atom::default_clocks(ctx, &ds, &dm);
    printf("VBIOS defaults (FirmwareInfo): engine %u MHz, memory %u MHz\n", ds / 100, dm / 100);
    show_clocks(ctx, bus, "Before");
    int r = 0;
    if (fanPct >= 0) r |= windfall::amdgpu::set_fan_percent(bus, uint32_t(fanPct));
    if (mclkLevel >= 0) {
        // With DPM running, restrict its memory levels instead: the display starves at the lowest under GPU load.
        const int temp = windfall::amdgpu::gpu_temperature(bus);
        bool ok = windfall::amdgpu::dpm_running(bus) && temp >= 0 && temp < kMaxTempForRaise;
        if (mclkLevel == kMclkLevelMax || mclkLevel == kMclkLevelAuto) {
            ok = ok && memory_levels(bus, mclkLevel == kMclkLevelMax);
        } else {
            ok = ok && mclkLevel < 8 && windfall::amdgpu::dpm_memory_levels(bus, 1u << mclkLevel);
        }
        usleep(100000);
        show_clocks(ctx, bus, "After");
        printf("\n===== Results =====\nRESULT: %s\n", ok ? "done" : "refused (DPM off, too hot, or the SMC said no)");
        return ok ? 0 : 1;
    }
    if ((sclkMHz || mclkMHz) && windfall::amdgpu::dpm_running(bus)) {
        printf("Not changing clocks: power management is running and picks the clocks itself\n");
        printf("\n===== Results =====\nRESULT: refused, DPM is on\n");
        return 1;
    }
    const int temp = windfall::amdgpu::gpu_temperature(bus);
    if ((sclkMHz || mclkMHz) && (temp < 0 || temp >= kMaxTempForRaise)) {
        printf("Not changing clocks: GPU temperature %d C (need a valid reading below %d C)\n", temp, kMaxTempForRaise);
        printf("\n===== Results =====\nRESULT: refused, too hot or no temperature reading\n");
        return 1;
    }
    if (sclkMHz) {
        Args a;
        a.ps[0] = sclkMHz * 100; /* 10 kHz units; flags in the top byte stay 0 */
        printf("SetEngineClock %u MHz\n", sclkMHz);
        r |= run(ctx, kSetEngineClock, a);
    }
    if (mclkMHz) {
        Args a;
        a.ps[0] = mclkMHz * 100;
        printf("SetMemoryClock %u MHz\n", mclkMHz);
        r |= run(ctx, kSetMemoryClock, a);
    }
    if (sclkMHz || mclkMHz || fanPct >= 0) show_clocks(ctx, bus, "After");
    printf("\n===== Results =====\nRESULT: %s\n", r ? "a clock table failed" : "done");
    return r ? 1 : 0;
}

// Bridges for pm/windfall_pm.c (Linux SMU7 powerplay): register access and the
// AtomBIOS interpreter, as amdgpu's CGS and atom.c give them to powerplay.
int pm_atom_exec(void *a, int index, uint32_t *p, int n) {
    return atom::execute_table(static_cast<atom::Context *>(a), index, p, n);
}
int pm_atom_data(void *a, int index, uint16_t *o, uint16_t *sz, uint8_t *f, uint8_t *c) {
    return atom::data_table(static_cast<atom::Context *>(a), index, o, sz, f, c) ? 1 : 0;
}
int pm_atom_cmd(void *a, int index, uint8_t *f, uint8_t *c) {
    return atom::command_revision(static_cast<atom::Context *>(a), index, f, c) ? 1 : 0;
}

// Without a recording: what amdgpu computes for Polaris 10 and Polaris 11/12 (gfx_v8_0_tiling_mode_table_init, v6.18, MIT). Textures name
// GB_TILE_MODE8, linear aligned, which holds something else after ASIC_Init.
void default_tiling(const Device &dev) {
    static const uint32_t tile10[32] = {
        0x00800310, 0x00800b10, 0x00801310, 0x00801b10, 0x00802b10, 0x00802b08, 0x00802b14, 0x00802954,
        0x00000304, 0x02000308, 0x02000310, 0x06000314, 0x06000154, 0x02400308, 0x02400310, 0x02400330,
        0x06400314, 0x06400154, 0x0040030c, 0x0100030c, 0x0100031c, 0x01000334, 0x01000324, 0x01000164,
        0x0040031c, 0x01000320, 0x01000338, 0x02c00308, 0x02c00310, 0x06c00314, 0x06c00154, 0x00000000,
    };
    static const uint32_t macro10[16] = {
        0x000000e8, 0x000000e8, 0x000000e8, 0x000000e8, 0x000000d4, 0x000000c0, 0x000000c0, 0x00000000,
        0x000000ec, 0x000000e8, 0x000000d4, 0x000000d0, 0x00000080, 0x00000040, 0x00000040, 0x00000000,
    };
    static const uint32_t tile11[32] = {
        0x00800150, 0x00800950, 0x00801150, 0x00801950, 0x00802950, 0x00802948, 0x00802954, 0x00802954,
        0x00000144, 0x02000148, 0x02000150, 0x06000154, 0x06000154, 0x02400148, 0x02400150, 0x02400170,
        0x06400154, 0x06400154, 0x0040014c, 0x0100014c, 0x0100015c, 0x01000174, 0x01000164, 0x01000164,
        0x0040015c, 0x01000160, 0x01000178, 0x02c00148, 0x02c00150, 0x06c00154, 0x06c00154, 0x00000000,
    };
    static const uint32_t macro11[16] = {
        0x000000e8, 0x000000e8, 0x000000e8, 0x000000e4, 0x000000d0, 0x000000d0, 0x000000d0, 0x00000000,
        0x000000ed, 0x000000e9, 0x000000e8, 0x000000e4, 0x000000d0, 0x00000090, 0x00000040, 0x00000000,
    };
    const bool big = windfall::amdgpu::is_polaris10(dev.deviceId, dev.revision);
    const uint32_t *tile = big ? tile10 : tile11, *macro = big ? macro10 : macro11;
    unsigned changed = 0;
    for (unsigned i = 0; i < 32; ++i) changed += dev.rd(0x2644 + i) != tile[i], dev.wr(0x2644 + i, tile[i]);
    for (unsigned i = 0; i < 16; ++i)
        if (i != 7) changed += dev.rd(0x2664 + i) != macro[i], dev.wr(0x2664 + i, macro[i]);
    printf("Tiling tables: amdgpu's for %s, %u registers changed\n", big ? "Polaris 10" : "Polaris 11/12", changed);
}

// gfx-init --tiling FILE: the tiling tables amdgpu programs (GB_TILE_MODE0-31, GB_MACROTILE_MODE0-15), from a
// recording of its answers (radeonsi/test/si_probe.c's AC_DRM_RECORD): the query_gpu_info line holds libdrm's
// struct amdgpu_gpu_info, with gb_addr_cfg at byte 96, gb_tile_mode[32] at 100 and gb_macro_tile_mode[16] at 228.
// Nothing else sets them on the Pi, and radeonsi lays out every texture by them.
bool program_tiling(Device &dev, const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) {
        fprintf(stderr, "cannot read %s: %s\n", path, strerror(errno));
        return false;
    }
    std::vector<uint8_t> info;
    static char line[1 << 16];
    while (fgets(line, sizeof(line), f) && info.empty()) {
        char fn[32], hex[sizeof(line)];
        unsigned long long a, b, c;
        int r;
        if (sscanf(line, "%31s %llu %llu %llu %d %s", fn, &a, &b, &c, &r, hex) != 6 || strcmp(fn, "query_gpu_info") || r)
            continue;
        for (size_t i = 0; hex[2 * i] && hex[2 * i + 1]; ++i) {
            unsigned v;
            sscanf(hex + 2 * i, "%2x", &v);
            info.push_back(uint8_t(v));
        }
    }
    fclose(f);
    if (info.size() < 292) {
        fprintf(stderr, "%s has no query_gpu_info reply\n", path);
        return false;
    }
    auto at = [&](size_t o) { uint32_t v; memcpy(&v, &info[o], 4); return v; };
    constexpr uint32_t kAddrConfig = 0x263e, kTileMode0 = 0x2644, kMacroTileMode0 = 0x2664;
    if (at(96) != dev.rd(kAddrConfig)) {
        fprintf(stderr, "%s is from another card: GB_ADDR_CONFIG 0x%08x, this card 0x%08x\n", path, at(96),
                dev.rd(kAddrConfig));
        return false;
    }
    unsigned changed = 0;
    for (unsigned i = 0; i < 32; ++i) changed += dev.rd(kTileMode0 + i) != at(100 + 4 * i), dev.wr(kTileMode0 + i, at(100 + 4 * i));
    for (unsigned i = 0; i < 16; ++i)
        changed += dev.rd(kMacroTileMode0 + i) != at(228 + 4 * i), dev.wr(kMacroTileMode0 + i, at(228 + 4 * i));
    printf("Tiling tables: 48 registers written from %s, %u changed\n", path, changed);
    return true;
}

void usage() {
    fprintf(stderr,
            "usage: sudo windfall-amdgpu [options] info|modeset|pattern|off\n"
            "       sudo windfall-amdgpu play FILE|- [--size WxH] [--fps N] [--gray]\n"
            "       sudo windfall-amdgpu desktop [--fps N] [--left] [--only] [--seconds S] [--cpu-copy] [--capture-main | --scanout [--full-frames]]\n"
            "       sudo windfall-amdgpu [--fw DIR] displays [--connector N] [--mode WxH] [--desktop card] [--seconds S]\n"
            "                                         (the Pi, Navi cards, after gfx-init: a macOS display on each monitor, plugged in at any time;\n"
            "                                          --desktop card: the card draws them; exit 3: the kernel has only one)\n"
            "       sudo windfall-amdgpu snapshot FILE.ppm   (what CRTC 0 shows)\n"
            "                                         (macOS: extend the desktop onto the card; frames go by GPU DMA\n"
            "                                          after gfx-init, else or with --cpu-copy by CPU stores)\n"
            "       sudo windfall-amdgpu mirror | mirror-off   (the Astra, after modeset: show its screen on the card)\n"
            "       sudo windfall-amdgpu [--fw DIR] display-watch   (the Astra, Navi cards: macOS offers the monitor's modes and sets them)\n"
            "       sudo windfall-amdgpu audio   (Navi cards on the Pi, started by launchd: sound for the Core Audio plug-in)\n"
            "       sudo windfall-amdgpu regs [--write OFFSET=VALUE,...] --reg OFFSET[:COUNT],... [--se N]   (dwords)\n"
            "       sudo windfall-amdgpu display-edid | display-status (read only; the second on Navi cards)\n"
            "       sudo windfall-amdgpu [--fw DIR] [--own-mode | --mode WxH[@HZ]] modeset (Navi cards; Navi 22 without options: UEFI's mode; 1920x1080 without one or\n"
            "           with --own-mode; or one that display-edid lists)\n"
            "       sudo windfall-amdgpu [--fw DIR] display-link-off | display-link-on (Navi 22, HDMI at 1920x1080)\n"
            "       sudo windfall-amdgpu gfx-status | gfx-test [--fw DIR] [--chip NAME]\n"
            "                                         (Navi 32, 33 and 48: --power-limit, --sclk-max)\n"
            "       sudo windfall-amdgpu gfx-reset   (Navi 32, 33 and 48: stop everything on the card; then scan its PCI bus again and post it)\n"
            "       windfall-amdgpu gfx-stop   (a stock Mac: the card as after power-on, for the next gfx-init; needs no VBIOS)\n"
            "       windfall-amdgpu load       (a stock Mac: how busy the running card is, and its temperature; needs no VBIOS)\n"
            "       sudo windfall-amdgpu run-kernel FILE.paco [--check fill-buffer|copy-bytes] [--fw DIR] [--chip NAME]\n"
            "       sudo windfall-amdgpu gfx-init [--fw DIR] [--chip NAME] [--no-pm] [--power-limit W] [--sclk-max MHZ] [--mclk-max MHZ] [--pp-feature MASK] [--mclk-high]\n"
            "                                         (--mclk-high: as clocks --mclk-level max, at every start)\n"
            "                                         [--tiling FILE]  (radeonsi: amdgpu's tiling tables from a recording)\n"
            "                                         (Navi 14: also --pp-step, the SMU's features one by one, --pp-pll, the engine clock from its PLL, and --pp-soft-table, the firmware's power table; --pp-patch OFFSET:HEX changes a word of the table)\n"
            "                                         (Navi 14 and 22: --no-pm, --power-limit, --sclk-max; --pp-feature takes SMU feature bits)\n"
            "                                         [--card FILE]    (Navi cards: writes the card's description, for radeonsi)\n"
            "                                         [--pcie-gen N | --no-pcie-retrain]  (default: the fastest PCIe speed)\n"
            "                                         (start the GPU with power management, give the ring to the kernel)\n"
            "       windfall-amdgpu gfx-ready   (no sudo; exit 0 once gfx-init has run since boot)\n"
            "       sudo windfall-amdgpu turns [on|off]   (how long the desktop's and other programs' work waited since the last call;\n"
            "                                         on, the default: programs take turns, the desktop first; off: in the order it comes)\n"
            "       windfall-amdgpu client-run FILE.paco [--check fill-buffer|copy-bytes]   (no sudo; after gfx-init)\n"
            "       sudo windfall-amdgpu [--fw DIR] video   (Navi 14, 32 and 48, Polaris: share the video block; launchd runs it)\n"
            "       windfall-amdgpu encode FILE.nv12 --size WxH [--fps N]   (no sudo; raw frames to FILE.nv12.h264 and .hevc)\n"
            "       windfall-amdgpu decode FILE.h264|FILE.hevc   (no sudo; to FILE.h264.yuv: NV12, or P010 with 10 bits)\n"
            "       windfall-amdgpu host-test [STEPS]   (no sudo; GPU access to host memory, step by step)\n"
            "       sudo windfall-amdgpu clocks [--sclk MHZ] [--mclk MHZ] [--fan PCT]   (show clocks/temp/fan, or set)\n"
            "       sudo windfall-amdgpu pcie [--gen N]   (the card's side of the PCIe link; --gen: retrain at Gen N)\n"
            "       sudo windfall-amdgpu power [--power-limit W] [--sclk-max MHZ]   (Navi 22: start power management after gfx-init --no-pm)\n"
            "       sudo windfall-amdgpu power-tables [--fw DIR]   (Navi 14: how the VBIOS's power table and the firmware's differ)\n"
            "       sudo windfall-amdgpu clocks [--sclk MHZ|0] [--profile burst|default|3d|compute|list]   (Navi cards: show them; hold the engine clock, or 0: free it; how eagerly it rises)\n"
            "                                         (Navi cards: --mclk MHZ keeps the memory clock at least so high)\n"
            "       sudo windfall-amdgpu clocks --mclk-level max|auto|N   (max: memory at its highest clock, for benchmarks, until\n"
            "                                         the next boot; auto: the card chooses, for less power; N: Polaris level N only)\n"
            "       windfall-amdgpu --rom FILE info\n"
            "       windfall-amdgpu fw-check --fw DIR [--chip navi14|navi32|navi33|navi48|vega10]   (no card; list a card's firmware images; Navi 22 without --chip)\n"
            "options:\n"
            "  --connector N   connector index from 'info' (default: first with a monitor, else 0)\n"
            "  --crtc N        display controller 0-5 (default 0); another CRTC at CRTC 0's size shows the same surface\n"
            "  --mode M        edid (default), 1080p, 720p, 1024x768, or WxH[@HZ] as display-edid lists it\n"
            "  --hdmi          HDMI encoder mode instead of DVI (Polaris; no audio either way)\n"
            "  --rom FILE      parse a VBIOS dump instead of the attached card (info only)\n"
            "  -v              trace every AtomBIOS command table\n"
            "  --fw DIR        linux-firmware amdgpu files for gfx-test (default ./firmware)\n"
            "  --chip NAME     firmware name prefix (default from the PCI ID: polaris10, 11 or 12)\n"
            "  --direct        gfx-test: write microcode through the CP ports instead of the SMU\n"
            "  --check NAME    run-kernel: which kernel's results to check (default fill-buffer)\n"
            "play (after modeset) shows raw frames, 1 bit per pixel MSB first by default:\n"
            "  ffmpeg -i in.mp4 -vf scale=480:360 -pix_fmt monob -f rawvideo out.raw\n"
            "  --size WxH      frame size (default 480x360)\n"
            "  --fps N         frame rate (default 30)\n"
            "  --gray          8-bit grayscale frames (-pix_fmt gray) instead of 1 bit\n");
    exit(2);
}

// The card's side of the PCIe link, through the BIF's indirect port
// registers (vi.c vi_pcie_rreg: mmPCIE_INDEX 0xe, mmPCIE_DATA 0xf; bif_5_0
// ixPCIE_LC_LINK_WIDTH_CNTL 0x100100a2, ixPCIE_LC_SPEED_CNTL 0x100100a4,
// fields from bif_5_0_sh_mask.h).
//
// Found Dec 19 on the RX 580 behind the DEG-I dock: the link had trained at
// Gen 3 (the root port says so), but the card's LC_TARGET_LINK_SPEED_OVERRIDE
// held it at Gen 1 (PCIE_LC_SPEED_CNTL 0x047d0d27) and DMA to Pi RAM ran at
// ~160 MB/s. amdgpu raises the link through PCIe DPM, which gfx-init leaves
// off (the SMC must not retrain the link on its own), so gfx-init retrains it
// once here: Gen 2 then 256/332 MB/s, Gen 3 491/569 MB/s (host->VRAM/back).
constexpr uint32_t kPcieLcSpeed = 0x100100a4, kPcieLcWidth = 0x100100a2;
uint32_t pcie_port(const Device &dev, uint32_t reg) {
    dev.wr(0xe, reg);
    (void)dev.rd(0xe);
    return dev.rd(0xf);
}
void pcie_port_wr(const Device &dev, uint32_t reg, uint32_t v) {
    dev.wr(0xe, reg);
    (void)dev.rd(0xe);
    dev.wr(0xf, v);
    (void)dev.rd(0xf);
}
uint32_t pcie_show(const Device &dev, const char *when) {
    const uint32_t width = pcie_port(dev, kPcieLcWidth), speed = pcie_port(dev, kPcieLcSpeed);
    static const char *const kWidthName[8] = {"x0", "x1", "x2", "x4", "x8", "x12", "x16", "?"};
    printf("PCIe %s: PCIE_LC_SPEED_CNTL 0x%08x: current Gen%u, override %s Gen%u, other side supports Gen2 %u Gen3 %u, "
           "last change failed %u; width %s\n",
           when, speed, ((speed >> 13) & 3u) + 1u, speed & 0x4u ? "on" : "off", ((speed >> 3) & 3u) + 1u,
           (speed >> 19) & 1u, (speed >> 21) & 1u, (speed >> 12) & 1u, kWidthName[(width >> 4) & 7u]);
    return speed;
}
// Retrains at Gen 'gen' (1-3; 0: the fastest the other side supports):
// target speed override, software speed change allowed, then
// LC_INITIATE_LINK_SPEED_CHANGE, which the hardware clears when done. A link
// that can't hold the speed falls back (LC_SPEED_CHANGE_ATTEMPT_FAILED).
void pcie_retrain(const Device &dev, int gen) {
    uint32_t speed = pcie_port(dev, kPcieLcSpeed);
    if (!gen) gen = speed & 0x200000u ? 3 : speed & 0x80000u ? 2 : 1;
    if ((int)((speed >> 13) & 3u) + 1 == gen) {
        printf("PCIe link already at Gen%d\n", gen);
        return;
    }
    speed = (speed & ~(0x18u | 0x40u | 0x200u | 0x1000u)) | 0x4u | 0x20u | uint32_t(gen - 1) << 3;
    pcie_port_wr(dev, kPcieLcSpeed, speed);
    pcie_port_wr(dev, kPcieLcSpeed, speed | 0x200u);
    int ms = 0;
    for (; ms < 1000 && (pcie_port(dev, kPcieLcSpeed) & 0x200u); ++ms) usleep(1000);
    printf("PCIe speed change to Gen%d %s after %d ms\n", gen, ms < 1000 ? "finished" : "still pending", ms);
    pcie_show(dev, "after");
}

// Memory bus width in bits as gmc_v8_0_mc_init falls back to it: channels
// (MC_SHARED_CHMAP.NOOFCHAN) times 32 or 64 bits (MC_ARB_RAMCFG.CHANSIZE).
// RX 460: 4 x 32 = 128; RX 580: 8 x 32 = 256.
uint32_t vram_width(const Device &dev) {
    static const uint8_t kChannels[16] = {1, 2, 4, 8, 3, 6, 10, 12, 16, 1, 1, 1, 1, 1, 1, 1};
    const uint32_t chansize = dev.rd(0x9d8 /* mmMC_ARB_RAMCFG */) & 0x100 ? 64 : 32;
    const uint32_t numchan = kChannels[(dev.rd(0x801 /* mmMC_SHARED_CHMAP */) >> 12) & 0xf];
    return numchan * chansize;
}

windfall::amdgpu::Bus navi_bus(const Device &dev) {
    return {const_cast<Device *>(&dev), card_rd, card_wr, dev.vram, dev.vramSize, dev.deviceId, dev.revision};
}
// ASIC_Init for the Navi cards: CONFIG_MEMSIZE and the PSP's boot status are in the same place on all of them.
int post_navi(const Device &dev, atom::Context *ctx, uint32_t scratch7) {
    const windfall::amdgpu::Bus bus = navi_bus(dev);
    // Navi's own boot firmware sizes the memory, so only the VBIOS's scratch register tells whether ASIC_Init ran
    // (amdgpu_atomfirmware_scratch_regs_init, ATOM_ASIC_INIT_COMPLETE).
    uint32_t posted = dev.rd(scratch7);
    printf("CONFIG_MEMSIZE before 0x%x, VBIOS scratch 7 0x%x\n", windfall::amdgpu::gfx10_memsize(bus), posted);
    if (posted == 0xffffffffu) die("the card does not answer");
#ifdef WINDFALL_MAC
    // Left over from a start that failed, or from before the Mac slept: a card that is only posted keeps that
    if (posted & 0x200 && (kernel_caps() & WF_CAP_RESET) && !gpu_running() && !stop_card(dev)) posted = dev.rd(scratch7);
#endif
    if (posted & 0x200) {
        printf("The card is already posted\n");
        return 0;
    }
    if (!windfall::amdgpu::gfx10_wait_boot(bus)) die("the card's own boot firmware did not finish");
    const int r = atom::asic_init(ctx);
    printf("ASIC_Init %s (%d): %u tables, %u problems; CONFIG_MEMSIZE 0x%x, VBIOS scratch 7 0x%x\n",
           r ? "failed" : "finished", r, atom::tables_run(ctx), atom::errors(ctx), windfall::amdgpu::gfx10_memsize(bus),
           dev.rd(scratch7));
    return r;
}

// What power management needs from this tool; the caller adds the user's limits.
windfall_pm_host pm_host(Device &dev, atom::Context *ctx, uint32_t vramWidth) {
    windfall_pm_host pm{};
    pm.cookie = &dev;
    pm.rd = card_rd;
    pm.wr = card_wr;
    pm.atom = ctx;
    pm.atom_exec = pm_atom_exec;
    pm.atom_data = pm_atom_data;
    pm.atom_cmd_rev = pm_atom_cmd;
    pm.bios = dev.rom.data();
    pm.device = dev.deviceId;
    pm.revision = dev.revision;
    pm.subsystem_vendor = dev.subsystemVendor;
    pm.subsystem_device = dev.subsystemId;
    pm.vram_width = vramWidth;
    return pm;
}

int start_done(const windfall::amdgpu::Handoff &h, bool described) {
    hand_off(h);
    printf("\n===== Results =====\nRESULT: the GPU is running and the kernel owns its ring. Without sudo, run:\n"
           "  ./windfall-amdgpu client-run fill%s.paco\n", h.gfx == WF_HANDOFF_GFX10_1 ? "10.1" : std::to_string(h.gfx).c_str());
    return described ? 0 : 1;
}

// What the display code needs from the VBIOS: its connectors, their pins, and all of it for the display firmware.
void display_tables(const Device &dev, atom::Context *ctx, windfall::amdgpu::Gfx10Vbios &vbios) {
    uint16_t table = 0, size = 0;
    uint8_t tf = 0, tc = 0;
    const auto whole = [&] { return size_t(table) + size <= dev.rom.size() && size > 8; };
    if (atom::data_table(ctx, kObject_Header, &table, &size, &tf, &tc) && whole() && tf == 1 && (tc == 4 || tc == 5))
        vbios.connectors = dev.rom.data() + table;
    if (atom::data_table(ctx, kGPIO_Pin_LUT, &table, &size, &tf, &tc) && whole() && tf == 2 && tc == 1)
        vbios.gpioPins = dev.rom.data() + table;
    vbios.rom = dev.rom.data(), vbios.romBytes = uint32_t(dev.rom.size());
}
windfall::amdgpu::ModeRequest wanted_mode(const char *name) {
    windfall::amdgpu::ModeRequest want;
    if (!strcmp(name, "1080p")) want = {1920, 1080, 60};
    else if (!strcmp(name, "720p")) want = {1280, 720, 60};
    else if (strcmp(name, "edid") && sscanf(name, "%ux%u@%u", &want.width, &want.height, &want.hz) < 2)
        die("--mode takes WIDTHxHEIGHT[@HZ], one that display-edid lists");
    return want;
}

// A host whose desktop takes the size of the card's monitor hears of the mode.
template <class F> int set_navi_mode(F set) {
#ifdef WINDFALL_MALUM
    return set(nullptr);
#else
    wf_display follow{};
    const int r = set(&follow);
    if (!r && follow.count) offer_monitor(follow);
    return r;
#endif
}
// desktop --scanout
int mirror_navi(const Device &dev, const windfall::amdgpu::Bus &bus, windfall::amdgpu::Gfx10Screen &screen,
                const windfall::amdgpu::ScreenCalls &calls, const Video &video, bool scanout, bool fullFrames) {
    if (!scanout) die("Navi cards mirror the desktop with --scanout only");
#ifdef __APPLE__
    if (!dmadesk::open(screen.shown, screen.width, screen.height, screen.pitch)) return 1;
    dmadesk::g_navi = &screen;
    dmadesk::g_screen = &calls;
    dmadesk::g_naviBus = bus;
    return dmadesk::scanout_mirror(dev, video.fps, video.seconds, !fullFrames, {});
#else
    (void)dev, (void)bus, (void)screen, (void)calls, (void)video, (void)fullFrames;
    die("desktop needs macOS");
#endif
}

#include "polaris_heads.inc"

// `displays`: macOS's displays on all the card's monitors (displays/desktop.hpp). 3: this host can't, so its one display is for
// `modeset` and `desktop --scanout`.
constexpr int kNoDisplays = 3;
bool g_cardDraws = false; // --desktop card: its renderer draws the desktop, for `displays`
template <class F> int show_displays([[maybe_unused]] const windfall::amdgpu::Bus &bus, [[maybe_unused]] F openHeads, [[maybe_unused]] const char *modeName,
                                     [[maybe_unused]] double seconds) {
#if defined(__APPLE__) && !defined(WINDFALL_MAC)
    namespace displays = windfall::displays;
    namespace amd = windfall::amdgpu;
    const uint32_t caps = kernel_caps();
    if ((caps & (WF_CAP_DISPLAYS | WF_CAP_SCANOUT)) != (WF_CAP_DISPLAYS | WF_CAP_SCANOUT)) return printf("this kernel has no display for each of several monitors\n"), kNoDisplays;
    g_accel = open_accelerator();
    uint64_t info[9] = {};
    uint32_t n = 9;
    if (IOConnectCallScalarMethod(g_accel, WF_SEL_INFO, nullptr, 0, info, &n) != KERN_SUCCESS || !info[0]) die("the GPU is not running");
    mach_vm_address_t aperture = 0;
    mach_vm_size_t apertureBytes = 0;
    if (IOConnectMapMemory64(g_accel, WF_MAP_VRAM, mach_task_self(), &aperture, &apertureBytes, kIOMapAnywhere) != KERN_SUCCESS) die("could not map VRAM");
    // One command buffer for each user of the ring: the displays, the host's own ports, and fill()
    constexpr uint32_t kPlaces = WF_DISPLAYS + displays::Frames::kHostPorts + 1, kBytes = amd::kCopyDwords * 4;
    uint64_t in[2] = {uint64_t(kPlaces) * kBytes, 0}, commands = 0;
    n = 1;
    if (IOConnectCallScalarMethod(g_accel, WF_SEL_ALLOC, in, 2, &commands, &n) != KERN_SUCCESS || commands + in[0] > apertureBytes) die("no VRAM for the copies' commands");
    amd::CopyRing ring;
    ring.fbMc = info[3], ring.most = amd::most_copy(caps & (WF_CAP_GFX11 | WF_CAP_GFX12)), ring.l2 = !polaris_chip(bus.deviceId, bus.revision);
    ring.submit = [&](const uint32_t *from, uint32_t dwords, uint32_t place) {
        const uint64_t at = commands + uint64_t(place) * kBytes;
        volatile uint32_t *const to = reinterpret_cast<volatile uint32_t *>(aperture + at);
        for (uint32_t i = 0; i < dwords; ++i) to[i] = from[i];
        __asm__ volatile("dsb sy" ::: "memory");
        return accel_submit(nullptr, ring.fbMc + at, dwords);
    };
    ring.done = [](uint32_t fence) {
        const uint64_t what[2] = {fence, 0};
        uint64_t last = 0;
        uint32_t count = 1;
        return IOConnectCallScalarMethod(g_accel, WF_SEL_WAIT, what, 2, &last, &count) == KERN_SUCCESS;
    };
    ring.now_us = [] { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000; };
    const auto fill = [&](uint32_t value, uint64_t vram, uint64_t bytes) {
        amd::CopyCommands c(ring);
        c.fill(value, ring.fbMc + vram, bytes);
        if (!accel_wait(nullptr, c.submit(kPlaces - 1))) displays::fail("the card doesn't fill its memory");
    };
    const auto allocate = [&](uint64_t pictures, uint64_t glyphs) { // at a whole MiB, which the renderer counts in
        constexpr uint64_t mib = 1 << 20;
        uint64_t want[2] = {pictures + glyphs + mib, WF_ALLOC_HIGH}, at = 0;
        uint32_t count = 1;
        if (IOConnectCallScalarMethod(g_accel, WF_SEL_ALLOC, want, 2, &at, &count) != KERN_SUCCESS) {
            want[1] = WF_ALLOC_TOP, count = 1;
            if (IOConnectCallScalarMethod(g_accel, WF_SEL_ALLOC, want, 2, &at, &count) != KERN_SUCCESS)
                displays::fail("no %llu MiB of VRAM for the monitors' pictures", (unsigned long long)(want[0] >> 20));
        }
        at = (at + mib - 1) & ~(mib - 1);
        fill(0, at + pictures, glyphs);
        return displays::Area{at, at + pictures};
    };
    struct sigaction action {};
    action.sa_handler = dmadesk::on_quit;
    for (const int s : {SIGINT, SIGTERM, SIGHUP}) sigaction(s, &action, nullptr);
    try {
        const windfall::amdgpu::ModeRequest want = wanted_mode(modeName);
        windfall::Mode size{};
        size.hdisplay = uint16_t(want.width), size.vdisplay = uint16_t(want.height);
        const std::unique_ptr<displays::Heads> heads = openHeads(amd::Fill([&](uint64_t vram, uint64_t bytes) { fill(0xff000000, vram, bytes); }));
        if (!heads) return printf("the display engine does not start\n"), 1;
        displays::KernelHost kernel(g_accel);
        displays::Desktop desktop(*heads, allocate, kernel, caps, g_cardDraws, size);
        uint32_t place = 0;
        displays::SecondScreen::Host second; // through the host window, which the card reaches at window[0]
        uint64_t window[4] = {};
        n = 4;
        const bool vga = caps & WF_CAP_VGA && caps & WF_CAP_HOST_WINDOW && IOConnectCallScalarMethod(g_accel, WF_SEL_HOST, nullptr, 0, window, &n) == KERN_SUCCESS && window[1];
        if (caps & WF_CAP_VGA) ring.hostFrom = vga ? window[0] : 0, ring.hostTo = vga ? window[0] + window[1] : 0; // the Altra: only this window
        second.allocate = [&](uint64_t bytes, uint64_t &handle, uint64_t &address) {
            const uint64_t want[2] = {bytes, WF_ALLOC_HOST};
            uint32_t count = 1;
            if (IOConnectCallScalarMethod(g_accel, WF_SEL_ALLOC, want, 2, &handle, &count) != KERN_SUCCESS) return false;
            address = window[0] + (handle - WF_HOST_OFFSET);
            return true;
        };
        second.release = [](uint64_t handle) { IOConnectCallScalarMethod(g_accel, WF_SEL_FREE, &handle, 1, nullptr, nullptr); };
        second.show = [](uint64_t handle, uint32_t width, uint32_t height, uint32_t pitch, uint64_t &held) {
            const uint64_t frame[4] = {handle, width | uint64_t(height) << 32, pitch, 0};
            uint32_t count = 1;
            return IOConnectCallScalarMethod(g_accel, WF_SEL_VGA, frame, 4, &held, &count) == KERN_SUCCESS;
        };
        desktop.open([&](bool) { return std::make_unique<amd::Copier>(ring, place++); }, vga ? &second : nullptr);
        printf("%s draws macOS's displays\n", g_cardDraws ? "the card" : "the host's GPU"), fflush(stdout);
        const uint64_t begin = ring.now_us();
        while (!dmadesk::g_quit && (seconds <= 0 || double(ring.now_us() - begin) < seconds * 1e6)) desktop.tick(), usleep(1000);
        desktop.end();
        for (uint32_t i = 0; i < displays::Heads::kMost; ++i) heads->hide(i);
        usleep(100000); // a frame that the renderer had begun
    } catch (const std::runtime_error &e) {
        return printf("FAILED: %s\n", e.what()), 1;
    }
    return 0;
#else
    return printf("displays is for a Pi 5 or an Altra\n"), kNoDisplays;
#endif
}

#ifdef WINDFALL_MAC
// desktop on a stock Mac: a virtual display of macOS's, copied into the picture `modeset` put up
int desktop_card(const Device &dev, const windfall::amdgpu::Bus &bus, const windfall::amdgpu::Gfx10Screen &screen,
                 const windfall::amdgpu::ScreenCalls &calls, void (*flushCard)(const windfall::amdgpu::Bus &), const char *name,
                 uint32_t monitorId, const Video &video, bool left, bool cpuCopy) {
    static dmadesk::CardDesktop desk;
    static void (*flushVram)(const windfall::amdgpu::Bus &);
    flushVram = flushCard;
    const bool polaris = polaris_chip(dev.deviceId, dev.revision);
    desk.bus = bus, desk.calls = &calls, desk.screen = screen, desk.home = screen.home;
    desk.other = polaris ? screen.home : screen.home + dmadesk::kSecondSurface;
    dmadesk::desk_home(&desk); // an earlier desktop may have ended on the other surface
    windfall_desktop::Target target{reinterpret_cast<volatile uint32_t *>(dev.vram + (16u << 20)), screen.width, screen.height,
                                    screen.pitch, [](void *c) { flushVram(static_cast<dmadesk::CardDesktop *>(c)->bus); }, &desk};
    if (!cpuCopy && dmadesk::open(screen.home, screen.width, screen.height, screen.pitch)) {
        if (!polaris) {
            dmadesk::g_navi = &desk.screen; // the packets differ
        } else { // programs' memory begins 64 MiB into VRAM there, too early for two large surfaces
            uint64_t in[2] = {uint64_t(screen.pitch) * screen.height * 4, 0}, at = 0;
            uint32_t n = 1;
            bool got = IOConnectCallScalarMethod(g_accel, WF_SEL_ALLOC, in, 2, &at, &n) == KERN_SUCCESS;
            if (!got) in[1] = WF_ALLOC_HIGH, n = 1, got = IOConnectCallScalarMethod(g_accel, WF_SEL_ALLOC, in, 2, &at, &n) == KERN_SUCCESS;
            if (got) desk.other = dmadesk::g.fbMc + at;
            else printf("No VRAM for a second surface: the picture may tear\n");
        }
        target.copy_rects = dmadesk::desk_copy_rects;
        target.ready = [](void *c) {
            auto &d = *static_cast<dmadesk::CardDesktop *>(c);
            return !d.calls->flip_pending(d.bus, d.screen);
        };
        target.gpu_stats = dmadesk::stats;
    }
    target.home = dmadesk::desk_home;
    target.direct = dmadesk::desk_direct;
    // The pointer over a program's own frames, if the CPU reaches the memory that its picture gets
    constexpr uint32_t kSide = windfall_desktop::Target::kPointerSide;
    static_assert(kSide == windfall::amdgpu::kGfx10CursorSide);
    uint64_t in[2] = {kSide * kSide * 4 + 4096, 0}, at = 0;
    uint32_t n = 1;
    if (target.copy_rects && IOConnectCallScalarMethod(g_accel, WF_SEL_ALLOC, in, 2, &at, &n) == KERN_SUCCESS && at + in[0] <= dev.vramSize) {
        static uint64_t mc;
        static volatile uint32_t *pixels;
        at = (at + 4095) & ~4095ull;
        mc = screen.home - (16u << 20) + at; // `home` is 16 MiB into VRAM, as above
        pixels = reinterpret_cast<volatile uint32_t *>(dev.vram + at);
        target.pointer = [](void *c, bool on, int32_t x, int32_t y, const uint32_t *image) {
            auto &d = *static_cast<dmadesk::CardDesktop *>(c);
            for (uint32_t i = 0; image && i < kSide * kSide; ++i) pixels[i] = image[i];
            if (image) flushVram(d.bus);
            d.calls->cursor(d.bus, d.screen, on ? mc : 0, x, y);
        };
    }
    target.name = name, target.product = dev.deviceId;
    if (monitorId) target.serial = monitorId;
    target.seconds = video.seconds, target.only = video.only;
    return windfall_desktop::run(target, video.fps, left);
}

// A Polaris card's. connector: as for modeset, -1 for the first with a monitor
int desktop_polaris(const Device &dev, atom::Context *ctx, int connector, const Video &video, bool left, bool cpuCopy) {
    const windfall::amdgpu::Bus bus{const_cast<Device *>(&dev), card_rd, card_wr, dev.vram, dev.vramSize, dev.deviceId, dev.revision};
    windfall::amdgpu::Gfx10Screen screen;
    if (!windfall::dce11::screen(dev, dev.vramSize, screen)) return 1;
    find_clones(dev);
    uint32_t id = 0;
    const auto cons = connectors(dev, ctx);
    for (size_t i = 0; i < cons.size() && !id; ++i) {
        uint8_t edid[256];
        windfall::DpSink link;
        if (connector >= 0 && size_t(connector) != i) continue;
        if (dp_sink(dev, ctx, cons[i], link) ? link.monitor && read_dp_edid(ctx, cons[i], edid) : read_edid(ctx, cons[i], edid))
            id = windfall::edid_hash(edid);
    }
    close(g_romLock); // from here on only the display's own registers: `clocks` and others can run beside this
    const bool polaris11 = windfall::amdgpu::is_polaris11(dev.deviceId, dev.revision);
    return desktop_card(dev, bus, screen, windfall::dce11::kScreenCalls,
                        [](const windfall::amdgpu::Bus &b) { flush_hdp(*static_cast<const Device *>(b.cookie)); },
                        dev.deviceId == 0x67df && dev.revision == 0xe7 ? "Radeon RX 580"
                        : polaris11 && dev.revision == 0xcf            ? "Radeon RX 460"
                                                                       : "Radeon RX 400/500 Series",
                        id, video, left, cpuCopy);
}
#endif

int g_naviConnector = -1; // --connector
// Navi 22: posting, the state of its blocks, and the graphics engine's first tests (gfx10.cpp).
int run_navi22(const Device &dev, atom::Context *ctx, const std::string &cmd, const char *fwDir, const char *path,
               const char *check, const char *card, const windfall::amdgpu::Gfx10Power &power, int sclkMHz, int mclkMHz,
               int profile, bool ownMode, const char *modeName, const Video &video, [[maybe_unused]] bool left,
               [[maybe_unused]] bool cpuCopy, [[maybe_unused]] bool scanout, [[maybe_unused]] bool fullFrames) {
    windfall::amdgpu::Bus bus{const_cast<Device *>(&dev), card_rd, card_wr, dev.vram, dev.vramSize, dev.deviceId,
                            dev.revision};
    const Rom rom{dev.rom};
    windfall::amdgpu::Gfx10Vbios vbios{};
    vbios.connector = g_naviConnector;
    uint16_t at = 0;
    uint8_t frev = 0, crev = 0;
    if (!atom::data_table(ctx, kFirmwareInfo, &at, nullptr, &frev, &crev) || frev != 3)
        die("the VBIOS has no firmware information table of version 3");
    vbios.capability = rom.u32(at + 16u);                 // atomfirmware.h atom_firmware_info_v3_1 and later
    if (crev >= 4) vbios.reservedKb = rom.u32(at + 84u);  // v3_4 fw_reserved_size_in_kb
    vbios.engineClock = rom.u32(at + 8u);
    vbios.memoryClock = rom.u32(at + 12u);
    const uint32_t scratch7 = rom.u32(at + 24u) + 7;
    uint16_t smu = 0;
    if (atom::data_table(ctx, kSmuInfo, &smu, nullptr, &frev, nullptr) && frev == 3)
        vbios.refClock = rom.u32(smu + 16u); // atom_smu_info_v3_1 and later: core_refclk_10khz
    display_tables(dev, ctx, vbios);
    uint16_t table = 0, size = 0;
    uint8_t tf = 0, tc = 0;
    const auto whole = [&] { return size_t(table) + size <= dev.rom.size() && size > 8; };
    if (atom::data_table(ctx, kPowerPlayInfo, &table, &size, nullptr, nullptr) && whole()) vbios.powerPlay = dev.rom.data() + table;
    if (atom::data_table(ctx, kSmcDpmInfo, &table, &size, &tf, &tc) && whole() && tf == 4 && tc == 9)
        vbios.board = dev.rom.data() + table; // atom_smc_dpm_info_v4_9
    if (cmd == "info") {
        uint8_t f = 0, c = 0;
        atom::command_revision(ctx, 0, &f, &c);
        printf("Navi 22 VBIOS: firmware information %u.%u, engine %u MHz, memory %u MHz, capabilities 0x%x, "
               "%u KiB reserved; ASIC_Init %u.%u\n",
               frev, crev, rom.u32(at + 8u) / 100, rom.u32(at + 12u) / 100, vbios.capability, vbios.reservedKb, f, c);
        return dev.offline ? 0 : windfall::amdgpu::gfx10_display_port(bus, vbios);
    }
    if (cmd == "gfx-status") return windfall::amdgpu::gfx10_status(bus);
    if (cmd == "modeset") {
        const windfall::amdgpu::ModeRequest want = wanted_mode(modeName);
        return set_navi_mode([&](wf_display *follow) { return windfall::amdgpu::gfx10_modeset(bus, fwDir, vbios, ownMode, want, follow); });
    }
#ifdef WINDFALL_MALUM
    if (cmd == "mirror-off") return mirror(dev, false);
    if (cmd == "display-watch") return display_watch(bus, fwDir, vbios, windfall::amdgpu::gfx10_display_watch);
#endif
#ifdef WINDFALL_MAC
    if (cmd == "desktop") {
        windfall::amdgpu::Gfx10Screen screen;
        return windfall::amdgpu::gfx10_screen(bus, vbios, screen)
                   ? desktop_card(dev, bus, screen, windfall::amdgpu::kGfx10ScreenCalls, windfall::amdgpu::gfx10_flush, "Radeon RX 6700 XT",
                                  windfall::amdgpu::gfx10_monitor_id(bus, vbios), video, left, cpuCopy)
                   : 1;
    }
#else
    if (cmd == "desktop") {
        windfall::amdgpu::Gfx10Screen screen;
        return windfall::amdgpu::gfx10_screen(bus, vbios, screen) ? mirror_navi(dev, bus, screen, windfall::amdgpu::kGfx10ScreenCalls, video, scanout, fullFrames) : 1;
    }
#endif
    if (cmd == "displays") return show_displays(bus, [&](windfall::amdgpu::Fill fill) { return windfall::amdgpu::gfx10_heads(bus, fwDir, vbios, std::move(fill)); }, modeName, video.seconds);
    if (cmd == "display-status") return windfall::amdgpu::gfx10_display_status(bus);
    if (cmd == "display-edid") return windfall::amdgpu::gfx10_display_edid(bus, vbios);
    if (cmd == "display-link-on" || cmd == "display-link-off")
        return windfall::amdgpu::gfx10_display_link(bus, fwDir, vbios, cmd == "display-link-on");
    if (cmd == "gfx-test") return windfall::amdgpu::gfx10_ring_test(bus, fwDir, vbios, power);
    if (cmd == "clocks") return windfall::amdgpu::gfx10_clocks(bus, sclkMHz, mclkMHz, profile);
    if (cmd == "power") return windfall::amdgpu::gfx10_power(bus, vbios, power);
    if (cmd == "run-kernel") return windfall::amdgpu::gfx10_run_kernel(bus, fwDir, vbios, path, check);
    if (cmd == "gfx-init") {
        if (const int r = post_navi(dev, ctx, scratch7)) return r; // nothing else does it on the Pi
        host_window(bus);
        windfall::amdgpu::Handoff h{};
        if (const int r = windfall::amdgpu::gfx10_init(bus, fwDir, vbios, power, h)) return r;
        // Without it only radeonsi is missing: Metal still works
        return start_done(h, !card || windfall::amdgpu::gfx10_write_card(bus, fwDir, vbios, card));
    }
    if (cmd != "post")
        die("'%s' does not support Navi 22 yet (only info, regs, post, modeset, desktop --scanout, or desktop on a stock Mac, mirror-off, display-status, display-edid, display-watch, display-link-on, display-link-off, clocks, power, gfx-status, gfx-test, run-kernel and gfx-init)", cmd.c_str());
    return post_navi(dev, ctx, scratch7);
}

// Vega 10: posting, the state of its blocks, and the graphics engine's first tests (gfx9.cpp).
int run_vega10(const Device &dev, atom::Context *ctx, const std::string &cmd, const char *fwDir, const windfall_pm_host &pm, bool noPm,
               int sclkMHz, int mclkMHz, const char *path, const char *check) {
    const windfall::amdgpu::Bus bus = navi_bus(dev);
    const Rom rom{dev.rom};
    uint16_t at = 0;
    uint8_t frev = 0, crev = 0;
    if (!atom::data_table(ctx, kFirmwareInfo, &at, nullptr, &frev, &crev) || frev != 3)
        die("the VBIOS has no firmware information table of version 3");
    const windfall::amdgpu::Gfx9Vbios vbios{rom.u32(at + 24u) + 7, uint32_t(dev.rom.size())};
    if (cmd == "info") {
        uint8_t f = 0, c = 0;
        atom::command_revision(ctx, 0, &f, &c);
        printf("Vega 10 VBIOS: firmware information %u.%u, engine %u MHz, memory %u MHz; ASIC_Init %u.%u\n", frev, crev,
               rom.u32(at + 8u) / 100, rom.u32(at + 12u) / 100, f, c);
        return 0;
    }
    if (cmd == "gfx-status") return windfall::amdgpu::gfx9_status(bus, vbios);
    if (cmd == "gfx-test") return windfall::amdgpu::gfx9_ring_test(bus, fwDir, vbios, noPm ? nullptr : &pm);
    if (cmd == "run-kernel") return windfall::amdgpu::gfx9_run_kernel(bus, fwDir, vbios, noPm ? nullptr : &pm, path, check);
    if (cmd == "clocks") return windfall::amdgpu::gfx9_clocks(vbios, &pm, sclkMHz, mclkMHz);
    if (cmd != "post") die("'%s' does not support Vega 10 yet (only info, regs, post, gfx-status, gfx-test, run-kernel and clocks)", cmd.c_str());
    return windfall::amdgpu::gfx9_post(bus, vbios, [&] {
        const int r = atom::asic_init(ctx);
        printf("ASIC_Init %s (%d): %u tables, %u problems; CONFIG_MEMSIZE 0x%x\n", r ? "failed" : "finished", r, atom::tables_run(ctx),
               atom::errors(ctx), windfall::amdgpu::gfx9_memsize(bus));
        return r;
    });
}

// Navi 32 and 33: posting, the state of its blocks, and the graphics engine's first tests (gfx11.cpp).
// `audio`: the background program behind the Core Audio plug-in. It waits for the card to run, and leaves for good (launchd
// starts it again only after a failure) on a card whose display code has no sound.
int play_sound() {
#if defined(__APPLE__)
    const auto nvidia_runs = [] { return bool(kernel_caps() & WF_CAP_NVIDIA); };
#ifdef WINDFALL_MAC // the driver extension has the function of an Nvidia card; no sound from AMD's here yet
    while (!nvidia_runs()) sleep(2);
    const io_service_t function = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceNameMatching(WF_SOUND_FUNCTION));
    if (!function) return printf("Sound: the driver has no HD Audio function of the card\n"), sleep(10), 1; // launchd tries again
    static io_connect_t sound = 0;
    const kern_return_t kr = IOServiceOpen(function, mach_task_self(), 0, &sound);
    IOObjectRelease(function);
    if (kr != KERN_SUCCESS) die("could not open the card's HD Audio function (0x%x)", kr);
    const auto memory = [](uint32_t type, const char *what) {
        mach_vm_address_t at = 0;
        mach_vm_size_t size = 0;
        if (IOConnectMapMemory64(sound, type, mach_task_self(), &at, &size, kIOMapAnywhere) != KERN_SUCCESS) die("could not map %s", what);
        return reinterpret_cast<volatile uint8_t *>(at);
    };
    static_assert(WF_SOUND_RAM_BYTES >= windfall::Hda::kRamBytes);
    static const auto where = [] {
        uint64_t bus = 0;
        uint32_t n = 1;
        return IOConnectCallScalarMethod(sound, WF_SOUND_WHERE, nullptr, 0, &bus, &n) == KERN_SUCCESS ? bus : 0;
    };
    SoundCard docked{};
    docked.bus = where();
    if (!docked.bus) die("no memory for the sound");
    docked.regs = memory(WF_SOUND_REGS, "the HD Audio registers");
    docked.ram = memory(WF_SOUND_RAM, "the sound's memory");
    docked.dock = true;
    docked.connected = [](void *, bool &) {
        if (!where()) printf("Sound: the card is gone\n"), exit(1); // launchd starts a new one, for the next card
        return bool(kernel_caps() & WF_CAP_NVIDIA);
    };
    setvbuf(stdout, nullptr, _IOLBF, 0);
    run_sound(docked);
#else
    while (!gpu_running() && !nvidia_runs()) sleep(2); // before the first look at the card: gfx-init may be posting it
    const bool nvidia = nvidia_runs();
    static Device dev;
    if (!nvidia) open_hardware(dev);
    const bool navi22 = windfall::amdgpu::is_navi22(dev.deviceId), navi48 = windfall::amdgpu::is_navi48(dev.deviceId);
    const bool navi14 = windfall::amdgpu::is_navi14(dev.deviceId);
    if (!nvidia && !navi14 && !navi22 && !navi48 && !navi3(dev)) return printf("Sound: not on this card yet\n"), 0;
    dev.soc15 = true;
    const auto map = [](io_connect_t from, uint32_t type, const char *what) {
        mach_vm_address_t at = 0;
        mach_vm_size_t size = 0;
        if (IOConnectMapMemory64(from, type, mach_task_self(), &at, &size, kIOMapAnywhere) != KERN_SUCCESS) die("could not map %s", what);
        return reinterpret_cast<volatile uint8_t *>(at);
    };
    const io_connect_t accel = open_accelerator(); // stays open: the memory belongs to it
    SoundCard card{};
#ifdef WINDFALL_MALUM
    uint64_t host[4] = {};
    uint32_t n = 4;
    if (IOConnectCallScalarMethod(accel, WF_SEL_HOST, nullptr, 0, host, &n) != KERN_SUCCESS || n < 4 || host[3] < windfall::Hda::kRamBytes)
        return printf("Sound: the kernel has no HD Audio function of the card\n"), 0;
    card.regs = map(accel, WF_MAP_SOUND, "the HD Audio registers");
    card.ram = map(accel, WF_MAP_SOUND_MEMORY, "the sound's memory");
    card.bus = host[2];
#else
    io_iterator_t it = 0;
    io_connect_t conn = 0;
    IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("WindfallPCIDevice"), &it);
    while (io_service_t s = IOIteratorNext(it)) {
        uint32_t code = 0;
        CFTypeRef d = IORegistryEntryCreateCFProperty(s, CFSTR("class-code"), kCFAllocatorDefault, 0);
        if (d && CFGetTypeID(d) == CFDataGetTypeID() && CFDataGetLength(static_cast<CFDataRef>(d)) >= 4)
            CFDataGetBytes(static_cast<CFDataRef>(d), CFRangeMake(0, 4), reinterpret_cast<UInt8 *>(&code));
        if (d) CFRelease(d);
        if (code >> 8 == 0x0403 && !conn) IOServiceOpen(s, mach_task_self(), 0, &conn);
        IOObjectRelease(s);
    }
    IOObjectRelease(it);
    if (!conn) die("the card has no HD Audio function");
    const uint64_t bytes = windfall::Hda::kRamBytes;
    uint64_t ram[2] = {};
    uint32_t n = 2;
    if (IOConnectCallScalarMethod(accel, WF_SEL_HOSTALLOC, &bytes, 1, ram, &n) != KERN_SUCCESS) die("no memory for the sound (HOSTALLOC)");
    card.regs = map(conn, 0, "the HD Audio registers");
    card.ram = map(accel, uint32_t(WF_MAP_HOSTALLOC + ram[1]), "the sound's memory");
    card.bus = ram[0];
#endif
    if (nvidia) { // windfall-nvidia tells the codec which monitor there is
        card.connected = [](void *, bool &) { return bool(kernel_caps() & WF_CAP_NVIDIA); };
        run_sound(card);
    }
    static windfall::amdgpu::Bus bus = navi_bus(dev);
    card.connected = navi22   ? +[](void *, bool &dp) { return windfall::amdgpu::gfx10_sound_connected(bus, dp); }
                     : navi14 ? +[](void *, bool &dp) { return windfall::amdgpu::navi14::gfx10_sound_connected(bus, dp); }
                     : navi48 ? +[](void *, bool &dp) { return windfall::amdgpu::gfx12_sound_connected(bus, dp); }
                              : +[](void *, bool &dp) { return navi3(bus)->sound_connected(bus, dp); };
    run_sound(card);
#endif
#else
    die("sound needs macOS");
#endif
}

[[maybe_unused]] const char *navi3_name(const Device &dev) { // amdgpu.ids
    if (!windfall::amdgpu::is_navi33(dev.deviceId)) return dev.deviceId == 0x747e ? "Radeon RX 7700 XT" : "Radeon PRO W7700";
    switch (dev.revision) {
    case 0x00: return "Radeon PRO W7600";
    case 0xc0: return "Radeon RX 7600 XT";
    case 0xc1: return "Radeon RX 7700S";
    case 0xc3: return "Radeon RX 7600S";
    case 0xc7: return "Radeon RX 7600M XT";
    case 0xcf: return "Radeon RX 7600";
    default: return "Radeon Graphics";
    }
}

int run_navi3(const Navi3 &chip, const Device &dev, atom::Context *ctx, const std::string &cmd, const char *fwDir, const char *path,
               const char *check, const char *card, const windfall::amdgpu::Gfx10Power &power, int sclkMHz, int mclkMHz,
               int profile, const char *modeName, const Video &video, [[maybe_unused]] bool left, [[maybe_unused]] bool cpuCopy,
               [[maybe_unused]] bool scanout, [[maybe_unused]] bool fullFrames) {
    windfall::amdgpu::Bus bus = navi_bus(dev);
    const Rom rom{dev.rom};
    windfall::amdgpu::Gfx10Vbios vbios{};
    vbios.connector = g_naviConnector;
    uint16_t at = 0;
    uint8_t frev = 0, crev = 0;
    if (!atom::data_table(ctx, kFirmwareInfo, &at, nullptr, &frev, &crev) || frev != 3 || crev < 4)
        die("the VBIOS has no firmware information table of version 3.4 or later");
    vbios.capability = rom.u32(at + 16u); // the same places in atom_firmware_info_v3_4 and v3_5
    vbios.reservedKb = rom.u32(at + 84u);
    vbios.engineClock = rom.u32(at + 8u);
    vbios.memoryClock = rom.u32(at + 12u);
    const uint32_t scratch7 = rom.u32(at + 24u) + 7;
    uint16_t smu = 0;
    uint8_t smuRev = 0;
    if (atom::data_table(ctx, kSmuInfo, &smu, nullptr, &smuRev, nullptr) && (smuRev == 3 || smuRev == 4))
        vbios.refClock = rom.u32(smu + 16u); // core_refclk_10khz, in the same place in both
    display_tables(dev, ctx, vbios);
    if (cmd == "info") {
        uint8_t f = 0, c = 0;
        atom::command_revision(ctx, 0, &f, &c);
        printf("%s VBIOS: firmware information %u.%u, engine %u MHz, memory %u MHz, capabilities 0x%x, "
               "%u KiB reserved; ASIC_Init %u.%u\n",
               chip.chip, frev, crev, vbios.engineClock / 100, vbios.memoryClock / 100, vbios.capability, vbios.reservedKb, f, c);
        return dev.offline ? 0 : chip.display_port(bus, vbios); // desk-auto.sh asks every few seconds
    }
    if (cmd == "gfx-status") return chip.status(bus);
    if (cmd == "gfx-test") return chip.ring_test(bus, fwDir, vbios, power);
    if (cmd == "video") return video_service(bus, fwDir);
    if (cmd == "clocks") return chip.clocks(bus, sclkMHz, mclkMHz, profile);
    if (cmd == "run-kernel") return chip.run_kernel(bus, fwDir, vbios, path, check);
    if (cmd == "gfx-init") {
        if (const int r = post_navi(dev, ctx, scratch7)) return r; // nothing else does it on the Pi
        host_window(bus);
        windfall::amdgpu::Handoff h{};
        if (const int r = chip.init(bus, fwDir, vbios, power, h)) return r;
        return start_done(h, !card || chip.write_card(bus, fwDir, vbios, card));
    }
    if (cmd == "modeset") {
        const windfall::amdgpu::ModeRequest want = wanted_mode(modeName);
        return set_navi_mode([&](wf_display *follow) { return chip.modeset(bus, fwDir, vbios, want, follow); });
    }
#ifdef WINDFALL_MAC
    if (cmd == "desktop") {
        windfall::amdgpu::Gfx10Screen screen;
        return chip.screen(bus, vbios, screen)
                   ? desktop_card(dev, bus, screen, chip.screenCalls, chip.flush, navi3_name(dev),
                                  chip.monitor_id(bus, vbios), video, left, cpuCopy)
                   : 1;
    }
#else
    if (cmd == "desktop") {
        windfall::amdgpu::Gfx10Screen screen;
        return chip.screen(bus, vbios, screen) ? mirror_navi(dev, bus, screen, chip.screenCalls, video, scanout, fullFrames) : 1;
    }
#endif
#ifdef WINDFALL_MALUM
    if (cmd == "mirror-off") return mirror(dev, false);
    if (cmd == "display-watch") return display_watch(bus, fwDir, vbios, chip.display_watch);
#endif
    if (cmd == "displays") return show_displays(bus, [&](windfall::amdgpu::Fill fill) { return chip.heads(bus, fwDir, vbios, std::move(fill)); }, modeName, video.seconds);
    if (cmd == "display-status") return chip.display_status(bus);
    if (cmd == "display-edid") return chip.display_edid(bus, vbios);
    if (cmd == "describe") { // what gfx-init --card writes, for a card that runs already; nothing may draw meanwhile
        if (!card) die("describe needs --card FILE");
        return chip.write_card(bus, fwDir, vbios, card) ? 0 : 1;
    }
    if (cmd == "gfx-reset") return chip.reset(bus, {});
    if (cmd != "post") die("'%s' does not support %s yet (only info, regs, post, modeset, desktop --scanout, or desktop on a stock Mac, mirror-off, display-status, display-edid, display-watch, clocks, gfx-status, gfx-test, run-kernel, gfx-init, describe and gfx-reset)", cmd.c_str(), chip.chip);
    return post_navi(dev, ctx, scratch7);
}

// Navi 14 (gfx10.cpp built for GFX10.1). Its display is set up through the VBIOS's command tables.
// The power table in the SMU's firmware file (smc_firmware_header_v2_0): for cards whose VBIOS says to take the driver's
// (smu_v11_0_setup_pptable). Empty if there is none.
std::vector<uint8_t> firmware_power_table(const char *fwDir) {
    std::ifstream in(std::string(fwDir) + "/navi14_smc.bin", std::ios::binary);
    const std::vector<uint8_t> f((std::istreambuf_iterator<char>(in)), {});
    if (f.size() < 44) return {};
    const Rom b{f};
    const uint32_t at = b.u32(36), bytes = b.u32(40);
    if (b.u16(8) != 2 || b.u16(10) != 0 || bytes < 8 || at > f.size() || bytes > f.size() - at) return {};
    return {f.begin() + at, f.begin() + at + bytes};
}
int run_navi14(const Device &dev, atom::Context *ctx, const std::string &cmd, const char *fwDir, const char *path,
               const char *check, const char *card, const windfall::amdgpu::Gfx10Power &power, int sclkMHz, int mclkMHz,
               int profile, bool ownMode, const char *modeName, const Video &video, bool scanout, bool fullFrames) {
    namespace navi14 = windfall::amdgpu::navi14;
    windfall::amdgpu::Bus bus = navi_bus(dev);
    const Rom rom{dev.rom};
    windfall::amdgpu::Gfx10Vbios vbios{};
    vbios.connector = g_naviConnector;
    uint16_t at = 0;
    uint8_t frev = 0, crev = 0;
    if (!atom::data_table(ctx, kFirmwareInfo, &at, nullptr, &frev, &crev) || frev != 3)
        die("the VBIOS has no firmware information table of version 3");
    vbios.engineClock = rom.u32(at + 8u);
    vbios.memoryClock = rom.u32(at + 12u);
    vbios.capability = rom.u32(at + 16u);                // the same places as in run_navi22
    if (crev >= 4) vbios.reservedKb = rom.u32(at + 84u);
    const uint32_t scratch7 = rom.u32(at + 24u) + 7;
    uint16_t smu = 0;
    uint8_t smuRev = 0;
    if (atom::data_table(ctx, kSmuInfo, &smu, nullptr, &smuRev, nullptr) && smuRev == 3) vbios.refClock = rom.u32(smu + 16u);
    display_tables(dev, ctx, vbios);
    vbios.command = [ctx](int table, uint32_t *params, int dwords) {
        // The revisions whose parameters navi_display.inc writes: the encoder's 1.5, the transmitter's 1.6, the pixel
        // clock's 1.7 and power gating's 2.1
        const uint8_t want = table == kDIGxEncoderControl ? 5 : table == kDIG1TransmitterControl ? 6 : table == kSetPixelClock ? 7 : 1;
        const uint8_t have = command_crev(ctx, table);
        if (have != want) return printf("  %s has revision %u, not %u\n", command_name(table), have, want), false;
        const int r = atom::execute_table(ctx, table, params, dwords);
        if (r || atom::errors(ctx)) printf("  %s: %d, %u problems\n", command_name(table), r, atom::errors(ctx));
        return !r && !atom::errors(ctx);
    };
    if (cmd == "info") {
        uint8_t f = 0, c = 0;
        atom::command_revision(ctx, 0, &f, &c);
        printf("Navi 14 VBIOS: firmware information %u.%u, engine %u MHz, memory %u MHz, capabilities 0x%x, %u KiB reserved; "
               "ASIC_Init %u.%u\n",
               frev, crev, vbios.engineClock / 100, vbios.memoryClock / 100, vbios.capability, vbios.reservedKb, f, c);
        printf("Display tables: encoder %u, transmitter %u, pixel clock %u, power gating %u\n", command_crev(ctx, kDIGxEncoderControl),
               command_crev(ctx, kDIG1TransmitterControl), command_crev(ctx, kSetPixelClock), command_crev(ctx, kEnableDispPowerGating));
        return dev.offline ? 0 : navi14::gfx10_display_port(bus, vbios); // desk-auto.sh asks every few seconds
    }
    if (cmd == "video") return video_service(bus, fwDir);
    uint16_t table = 0, size = 0;
    uint8_t tf = 0, tc = 0;
    const auto whole = [&] { return size_t(table) + size <= dev.rom.size() && size > 8; };
    if (atom::data_table(ctx, kPowerPlayInfo, &table, &size, nullptr, nullptr) && whole()) vbios.powerPlay = dev.rom.data() + table;
    if (atom::data_table(ctx, kSmcDpmInfo, &table, &size, &tf, &tc) && whole() && tf == 4 && tc == 5)
        vbios.board = dev.rom.data() + table; // atom_smc_dpm_info_v4_5
    const uint32_t tableId = crev >= 3 ? rom.u32(at + 60u) : 0; // pplib_pptable_id
    static std::vector<uint8_t> soft;
    if (cmd == "power-tables" || tableId || power.softTable) soft = firmware_power_table(fwDir);
    if (cmd == "power-tables") { // offline too: what the VBIOS's power table and the firmware's differ in
        const auto u16 = [](const uint8_t *p) { return uint32_t(p[0] | p[1] << 8); };
        printf("The VBIOS asks for power table %u (0: its own); its table has %u bytes, the firmware's %zu\n", tableId,
               vbios.powerPlay ? u16(vbios.powerPlay) : 0, soft.size());
        if (!vbios.powerPlay || soft.empty() || u16(vbios.powerPlay) != soft.size()) return 1;
        for (size_t i = 0; i + 1 < soft.size(); i += 2)
            if (u16(vbios.powerPlay + i) != u16(&soft[i]))
                printf("  %4zu: VBIOS 0x%04x, firmware 0x%04x\n", i, u16(vbios.powerPlay + i), u16(&soft[i]));
        for (const uint8_t *p : {vbios.powerPlay, vbios.board})
            for (uint32_t i = 0; p && i < u16(p); ++i) printf("%02x%s", p[i], i % 64 == 63 || i + 1 == u16(p) ? "\n" : "");
        return 0;
    }
    if (tableId || power.softTable) {
        if (soft.empty()) printf("The SMU's firmware file has no power table (--fw DIR)\n");
        else printf("Power table: the firmware's (the VBIOS asks for %u)\n", tableId);
        vbios.powerPlay = soft.empty() ? nullptr : soft.data(); // without one power management stays off
    }
    if (cmd == "modeset") {
        const windfall::amdgpu::ModeRequest want = wanted_mode(modeName);
        return set_navi_mode([&](wf_display *follow) { return navi14::gfx10_modeset(bus, fwDir, vbios, ownMode, want, follow); });
    }
#ifdef WINDFALL_MALUM
    if (cmd == "mirror-off") return mirror(dev, false);
    if (cmd == "display-watch") return display_watch(bus, fwDir, vbios, navi14::gfx10_display_watch);
#endif
    if (cmd == "desktop") {
        windfall::amdgpu::Gfx10Screen screen;
        return navi14::gfx10_screen(bus, vbios, screen) ? mirror_navi(dev, bus, screen, navi14::kGfx10ScreenCalls, video, scanout, fullFrames) : 1;
    }
    if (cmd == "displays") return show_displays(bus, [&](windfall::amdgpu::Fill fill) { return navi14::gfx10_heads(bus, fwDir, vbios, std::move(fill)); }, modeName, video.seconds);
    if (cmd == "display-status") return navi14::gfx10_display_status(bus);
    if (cmd == "display-edid") return navi14::gfx10_display_edid(bus, vbios);
    if (cmd == "display-link-on" || cmd == "display-link-off")
        return navi14::gfx10_display_link(bus, fwDir, vbios, cmd == "display-link-on");
    if (cmd != "post" && cmd != "gfx-init" && cmd != "gfx-status" && cmd != "gfx-test" && cmd != "run-kernel" && cmd != "clocks" && cmd != "power")
        die("'%s' does not support Navi 14 yet (only info, regs, post, modeset, desktop --scanout, mirror-off, display-status, display-edid, display-watch, display-link-on, display-link-off, clocks, power, gfx-status, gfx-test, run-kernel and gfx-init)", cmd.c_str());
    if (const int r = post_navi(dev, ctx, scratch7)) return r; // through VFIO the card has usually just been reset
    if (cmd == "gfx-init") {
        host_window(bus);
        windfall::amdgpu::Handoff h{};
        if (const int r = navi14::gfx10_init(bus, fwDir, vbios, power, h)) return r;
        return start_done(h, !card || navi14::gfx10_write_card(bus, fwDir, vbios, card));
    }
    if (cmd == "gfx-status") return navi14::gfx10_status(bus);
    if (cmd == "run-kernel") return navi14::gfx10_run_kernel(bus, fwDir, vbios, path, check);
    if (cmd == "power") return navi14::gfx10_power(bus, vbios, power);
    if (cmd == "clocks") { // after a reset, through VFIO before every command, there is nothing to ask yet
        if (!navi14::gfx10_runs(bus))
            if (const int r = navi14::gfx10_ring_test(bus, fwDir, vbios, power)) return r;
        return navi14::gfx10_clocks(bus, sclkMHz, mclkMHz, profile);
    }
    return cmd == "post" ? 0 : navi14::gfx10_ring_test(bus, fwDir, vbios, power);
}

// Navi 48: posting, the state of its blocks, and the graphics engine's first tests (gfx12.cpp).
int run_navi48(const Device &dev, atom::Context *ctx, const std::string &cmd, const char *fwDir,
               const windfall::amdgpu::Gfx10Power &power, int sclkMHz, int mclkMHz, int profile, const char *path, const char *check,
               const char *card, const char *modeName, const Video &video, [[maybe_unused]] bool left,
               [[maybe_unused]] bool cpuCopy, bool scanout, bool fullFrames) {
    windfall::amdgpu::Bus bus = navi_bus(dev);
    const Rom rom{dev.rom};
    windfall::amdgpu::Gfx10Vbios vbios{};
    vbios.connector = g_naviConnector;
    uint16_t at = 0;
    uint8_t frev = 0, crev = 0;
    if (!atom::data_table(ctx, kFirmwareInfo, &at, nullptr, &frev, &crev) || frev != 3 || crev < 4)
        die("the VBIOS has no firmware information table of version 3.4 or later");
    vbios.capability = rom.u32(at + 16u); // the same places in atom_firmware_info_v3_4 and v3_5
    vbios.reservedKb = rom.u32(at + 84u);
    vbios.engineClock = rom.u32(at + 8u);
    vbios.memoryClock = rom.u32(at + 12u);
    const uint32_t scratch7 = rom.u32(at + 24u) + 7;
    uint16_t gfx = 0;
    uint8_t gfxRev = 0;
    if (atom::data_table(ctx, kGfxInfo, &gfx, nullptr, &gfxRev, nullptr) && gfxRev == 3)
        vbios.refClock = rom.u32(gfx + 40u); // atom_gfx_info_v3_0: golden_tsc_count_lower_refclk; smu_info's is 0 here
    display_tables(dev, ctx, vbios);
    if (cmd == "info") {
        uint8_t f = 0, c = 0;
        atom::command_revision(ctx, 0, &f, &c);
        printf("Navi 48 VBIOS: firmware information %u.%u, capabilities 0x%x, %u KiB reserved, timer %u kHz; ASIC_Init %u.%u\n",
               frev, crev, vbios.capability, vbios.reservedKb, vbios.refClock * 10, f, c);
        return dev.offline ? 0 : windfall::amdgpu::gfx12_display_port(bus, vbios); // desk-auto.sh asks every few seconds
    }
    if (cmd == "gfx-status") return windfall::amdgpu::gfx12_status(bus);
    if (cmd == "gfx-test") return windfall::amdgpu::gfx12_ring_test(bus, fwDir, vbios, power);
    if (cmd == "clocks") return windfall::amdgpu::gfx12_clocks(bus, sclkMHz, mclkMHz, profile);
    if (cmd == "video") return video_service(bus, fwDir);
    if (cmd == "run-kernel") return windfall::amdgpu::gfx12_run_kernel(bus, fwDir, vbios, path, check);
    if (cmd == "gfx-init") {
        if (dev.unposted)
            if (const int r = post_navi(dev, ctx, scratch7)) return r;
        host_window(bus);
        windfall::amdgpu::Handoff h{};
        if (const int r = windfall::amdgpu::gfx12_init(bus, fwDir, vbios, power, h)) return r;
        return start_done(h, !card || windfall::amdgpu::gfx12_write_card(bus, fwDir, vbios, card));
    }
    if (cmd == "modeset") {
        const windfall::amdgpu::ModeRequest want = wanted_mode(modeName);
        return set_navi_mode([&](wf_display *follow) { return windfall::amdgpu::gfx12_modeset(bus, fwDir, vbios, want, follow); });
    }
#ifdef WINDFALL_MALUM
    if (cmd == "mirror-off") return mirror(dev, false);
    if (cmd == "display-watch") return display_watch(bus, fwDir, vbios, windfall::amdgpu::gfx12_display_watch);
#endif
#ifdef WINDFALL_MAC
    if (cmd == "desktop") {
        windfall::amdgpu::Gfx10Screen screen;
        return windfall::amdgpu::gfx12_screen(bus, vbios, screen)
                   ? desktop_card(dev, bus, screen, windfall::amdgpu::kGfx12ScreenCalls, windfall::amdgpu::gfx12_flush, "Radeon RX 9070 XT",
                                  windfall::amdgpu::gfx12_monitor_id(bus, vbios), video, left, cpuCopy)
                   : 1;
    }
#else
    if (cmd == "desktop") {
        windfall::amdgpu::Gfx10Screen screen;
        return windfall::amdgpu::gfx12_screen(bus, vbios, screen) ? mirror_navi(dev, bus, screen, windfall::amdgpu::kGfx12ScreenCalls, video, scanout, fullFrames) : 1;
    }
#endif
    if (cmd == "displays") return show_displays(bus, [&](windfall::amdgpu::Fill fill) { return windfall::amdgpu::gfx12_heads(bus, fwDir, vbios, std::move(fill)); }, modeName, video.seconds);
    if (cmd == "display-status") return windfall::amdgpu::gfx12_display_status(bus);
    if (cmd == "display-edid") return windfall::amdgpu::gfx12_display_edid(bus, vbios);
    if (cmd == "describe") { // what gfx-init --card writes, for a card that runs already; nothing may draw meanwhile
        if (!card) die("describe needs --card FILE");
        return windfall::amdgpu::gfx12_write_card(bus, fwDir, vbios, card) ? 0 : 1;
    }
    if (cmd == "gfx-reset") return windfall::amdgpu::gfx12_reset(bus);
    if (cmd != "post") die("'%s' does not support Navi 48 yet (only info, regs, post, modeset, desktop --scanout, or desktop on a stock Mac, mirror-off, display-status, display-edid, display-watch, clocks, gfx-status, gfx-test, run-kernel, gfx-init, describe and gfx-reset)", cmd.c_str());
    return post_navi(dev, ctx, scratch7);
}

// `load`, for the menu bar icon (hosts/mac/app/menu.mm), which reads the last line. -1: no reading
int show_load(const Device &dev, bool navi14, bool navi22, const Navi3 *navi32, bool navi48) {
    namespace amd = windfall::amdgpu;
    int percent = -1, celsius = -1;
    const auto read = navi14 ? amd::navi14::gfx10_load : navi22 ? amd::gfx10_load : navi32 ? navi32->load : navi48 ? amd::gfx12_load : amd::gfx8_load;
    if (!read(navi_bus(dev), percent, celsius)) return 1;
    printf("load %d%%, %d C\n", percent, celsius);
    return 0;
}

} // namespace

int main(int argc, char **argv) {
    setvbuf(stdout, nullptr, _IOLBF, 0); // a card that dies mid-step still leaves the lines before it in a log file
    const char *romPath = nullptr, *modeName = "edid", *command = nullptr;
    const char *fwDir = "firmware", *chip = nullptr, *check = "fill-buffer";
    bool directLoad = false;
    int connectorIndex = -1;
    int crtcIndex = 0;
    bool hdmi = false, left = false, cpuCopy = false, captureMain = false, scanout = false, fullFrames = false, ownMode = false;
    uint32_t sclkMHz = 0, mclkMHz = 0;
    bool sclkSet = false, mclkSet = false;
    int profile = -1;
    int pcieGen = 0;
    int fanPct = -1;
    bool noPm = false, mclkHigh = false, ppStep = false, ppPll = false, ppSoft = false;
    std::vector<std::pair<uint32_t, uint16_t>> ppPatches;
    uint32_t powerLimitW = 0, sclkMaxMHz = 0, mclkMaxMHz = 0;
    uint64_t ppFeature = 0; // Polaris: amdgpu's PP_FEATURE_MASK; Navi 22: SMU feature bits
    int mclkLevel = -1;
    const char *regList = nullptr, *regWrites = nullptr, *tilingRec = nullptr, *cardFile = nullptr;
    int regSe = -1;
    Video video;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--rom" && i + 1 < argc) romPath = argv[++i];
        else if (a == "--connector" && i + 1 < argc) connectorIndex = g_naviConnector = atoi(argv[++i]);
        else if (a == "--crtc" && i + 1 < argc) crtcIndex = atoi(argv[++i]);
        else if (a == "--mode" && i + 1 < argc) modeName = argv[++i];
        else if (a == "--hdmi") hdmi = true;
        else if (a == "--fw" && i + 1 < argc) fwDir = argv[++i];
        else if (a == "--chip" && i + 1 < argc) chip = argv[++i];
        else if (a == "--direct") directLoad = true;
        else if (a == "--check" && i + 1 < argc) check = argv[++i];
        else if (a == "--reg" && i + 1 < argc) regList = argv[++i];
        else if (a == "--write" && i + 1 < argc) regWrites = argv[++i];
        else if (a == "--se" && i + 1 < argc) regSe = int(strtol(argv[++i], nullptr, 0));
        else if (a == "--card" && i + 1 < argc) cardFile = argv[++i];
        else if (a == "--tiling" && i + 1 < argc) tilingRec = argv[++i];
        else if (a == "--left") left = true;
        else if (a == "--only") video.only = true;
        else if (a == "--gen" && i + 1 < argc) pcieGen = atoi(argv[++i]);
        else if (a == "--pcie-gen" && i + 1 < argc) pcieGen = atoi(argv[++i]);
        else if (a == "--no-pcie-retrain") pcieGen = -1;
        else if (a == "--profile" && i + 1 < argc) {
            const std::string name = argv[++i];
            profile = name == "default" ? 0 : name == "3d" ? 1 : name == "compute" ? 5 : name == "burst" ? 6 : name == "list" ? -2 : -1;
            if (profile == -1) die("--profile takes burst, default, 3d, compute or list");
        } else if (a == "--sclk" && i + 1 < argc) sclkSet = true, sclkMHz = uint32_t(strtoul(argv[++i], nullptr, 10));
        else if (a == "--mclk" && i + 1 < argc) mclkSet = true, mclkMHz = uint32_t(strtoul(argv[++i], nullptr, 10));
        else if (a == "--mclk-level" && i + 1 < argc) {
            const std::string v = argv[++i];
            mclkLevel = v == "max" ? kMclkLevelMax : v == "auto" ? kMclkLevelAuto : int(strtol(v.c_str(), nullptr, 10));
        }
        else if (a == "--no-pm") noPm = true;
        else if (a == "--pm") continue; // the default; Navi 14 once needed it, and an installed gfx-init.args may still have it
        else if (a == "--mclk-high") mclkHigh = true;
        else if (a == "--pp-step") ppStep = true;
        else if (a == "--pp-pll") ppPll = true;
        else if (a == "--pp-soft-table") ppSoft = true;
        else if (a == "--pp-patch" && i + 1 < argc) {
            uint32_t at = 0, value = 0;
            if (sscanf(argv[++i], "%u:%x", &at, &value) != 2 || value > 0xffff) die("--pp-patch takes OFFSET:HEX, a 16-bit word");
            ppPatches.push_back({at, uint16_t(value)});
        }
        else if (a == "--no-mclk-high") {} // the default now; Malum's scripts still pass it
        else if (a == "--power-limit" && i + 1 < argc) powerLimitW = uint32_t(strtoul(argv[++i], nullptr, 10));
        else if (a == "--sclk-max" && i + 1 < argc) sclkMaxMHz = uint32_t(strtoul(argv[++i], nullptr, 10));
        else if (a == "--mclk-max" && i + 1 < argc) mclkMaxMHz = uint32_t(strtoul(argv[++i], nullptr, 10));
        else if (a == "--pp-feature" && i + 1 < argc) ppFeature = strtoull(argv[++i], nullptr, 0);
        else if (a == "--fan" && i + 1 < argc) fanPct = int(strtol(argv[++i], nullptr, 10));
        else if (a == "-v") verbose = g_atom_trace = true;
        else if (a == "--size" && i + 1 < argc) {
            if (sscanf(argv[++i], "%ux%u", &video.w, &video.h) != 2 || !video.w || !video.h) usage();
        } else if (a == "--fps" && i + 1 < argc) {
            video.fps = atof(argv[++i]);
            if (!(video.fps > 0)) usage();
        } else if (a == "--gray") video.mono = false;
        else if (a == "--seconds" && i + 1 < argc) video.seconds = atof(argv[++i]);
        else if (a == "--cpu-copy") cpuCopy = true;
        else if (a == "--capture-main") captureMain = true;
        else if (a == "--scanout") scanout = true;
        else if (a == "--full-frames") fullFrames = true;
        else if (a == "--desktop" && i + 1 < argc && !strcmp(argv[i + 1], "card")) ++i, g_cardDraws = true;
        else if (a == "--own-mode") ownMode = true;
        else if ((a[0] != '-' || a == "-") && command && !video.path) video.path = argv[i];
        else if (a[0] != '-' && !command) command = argv[i];
        else usage();
    }
    if (!command) usage();
    const std::string cmd = command;
    if (cmd != "info" && cmd != "modeset" && cmd != "pattern" && cmd != "off" && cmd != "play" &&
        cmd != "desktop" && cmd != "gfx-status" && cmd != "gfx-test" && cmd != "gfx-reset" && cmd != "gfx-stop" && cmd != "run-kernel" && cmd != "gfx-init" &&
        cmd != "client-run" && cmd != "clocks" && cmd != "load" && cmd != "host-test" && cmd != "pcie" && cmd != "snapshot" &&
        cmd != "post" && cmd != "fw-check" && cmd != "mirror" && cmd != "mirror-off" && cmd != "regs" && cmd != "gfx-ready" &&
        cmd != "display-status" && cmd != "display-edid" && cmd != "display-watch" && cmd != "display-link-on" && cmd != "display-link-off" &&
        cmd != "power" && cmd != "displays" && cmd != "power-tables" && cmd != "audio" && cmd != "video" && cmd != "video-door" && cmd != "encode" && cmd != "decode" && cmd != "turns" && cmd != "describe")
        usage();
    if (cmd == "audio") return play_sound();
    if (cmd == "gfx-ready") return gpu_running() ? 0 : 1;
    if (cmd == "load" && !gpu_running()) return printf("The card is not started\n"), 1;
    if (cmd == "host-test") return host_test(video.path ? atoi(video.path) : 99);
    if (cmd == "turns" && (!video.path || !strcmp(video.path, "on") || !strcmp(video.path, "off")))
        return show_turns(video.path ? video.path : "");
    if ((cmd == "play" || cmd == "run-kernel" || cmd == "client-run" || cmd == "snapshot" || cmd == "encode" || cmd == "decode" || cmd == "video-door") !=
        (video.path != nullptr))
        usage();
    if (cmd == "fw-check" && chip && !strcmp(chip, "navi14")) return windfall::amdgpu::navi14::gfx10_firmware_check(fwDir);
    if (cmd == "fw-check")
        return chip && !strcmp(chip, "navi48")   ? windfall::amdgpu::gfx12_firmware_check(fwDir)
               : chip && !strcmp(chip, "navi32") ? kNavi32.firmware_check(fwDir)
               : chip && !strcmp(chip, "navi33") ? kNavi33.firmware_check(fwDir)
               : chip && !strcmp(chip, "vega10") ? windfall::amdgpu::gfx9_firmware_check(fwDir)
                                                 : windfall::amdgpu::gfx10_firmware_check(fwDir);
    if (cmd == "client-run") return client_run_kernel(video.path, check);
    if (cmd == "encode") return encode_file(video.path, video.w, video.h, video.fps);
    if (cmd == "decode") return decode_file(video.path);
    if (cmd == "video-door") return video_door(video.path);
    if (cmd == "video")
        while (!gpu_running()) sleep(2); // launchd starts both at once

    Device dev;
    if (romPath) {
        if (cmd != "info") die("--rom only supports 'info'");
        load_rom(dev, romPath);
    } else {
#ifdef WINDFALL_MAC
        open_hardware(dev, cmd == "gfx-init" ? Open::Start : cmd == "gfx-stop" || cmd == "load" || cmd == "video" ? Open::NoRom : Open::Look);
#else
        open_hardware(dev);
#endif
    }
    const bool navi22 = windfall::amdgpu::is_navi22(dev.deviceId);
    const Navi3 *const navi32 = navi3(dev); // or Navi 33
    const bool navi14 = windfall::amdgpu::is_navi14(dev.deviceId);
    const bool navi48 = windfall::amdgpu::is_navi48(dev.deviceId);
    const bool vega10 = windfall::amdgpu::is_vega10(dev.deviceId);
    dev.soc15 = navi14 || navi22 || navi32 || navi48 || vega10;
#ifdef WINDFALL_MAC
    if (cmd == "gfx-stop") return vega10 ? (printf("gfx-stop does not support Vega 10 yet\n"), 1) : stop_card(dev);
#endif
    if (cmd == "load") return vega10 ? (printf("No load reading for Vega 10 yet\n"), 1) : show_load(dev, navi14, navi22, navi32, navi48);
    if (cmd == "displays" && vega10) return printf("No display on a Vega 10 yet\n"), kNoDisplays;
    const int polaris = polaris_chip(dev.deviceId, dev.revision);
    if (cmd == "video" && !navi14 && !navi32 && !navi48 && !polaris) return printf("No video encoder for this card yet\n"), 0; // launchd leaves it at that
    if (cmd == "video" && polaris) return video_service(navi_bus(dev), fwDir);
#ifdef WINDFALL_MAC
    if (cmd == "video") return video_service(navi_bus(dev), fwDir); // without the VBIOS
#endif
    if (cmd == "regs") {
        // Reads only: --reg OFFSET[:COUNT],... in dwords. GRBM_GFX_INDEX (0xc200, as gfx8.cpp has it) picks one
        // shader engine for per-SE registers, then goes back to broadcast.
        constexpr uint32_t kGrbmGfxIndex = 0xc200, kBroadcast = 0xe0000000u;
        if (regSe >= 0) dev.wr(kGrbmGfxIndex, uint32_t(regSe) << 16 | 0x60000000u);
        // --write OFFSET=VALUE,...: for experiments, before the reads
        for (const char *p = regWrites; p && *p;) {
            char *end;
            const uint32_t reg = uint32_t(strtoul(p, &end, 0));
            if (*end != '=') die("--write wants OFFSET=VALUE,...");
            const uint32_t value = uint32_t(strtoul(end + 1, &end, 0));
            printf("0x%04x: 0x%08x -> 0x%08x\n", reg, dev.rd(reg), value);
            dev.wr(reg, value);
            p = *end == ',' ? end + 1 : nullptr;
        }
        for (const char *p = regList; p && *p;) {
            char *end;
            const uint32_t first = uint32_t(strtoul(p, &end, 0));
            const uint32_t count = *end == ':' ? uint32_t(strtoul(end + 1, &end, 0)) : 1;
            for (uint32_t i = 0; i < count; ++i) printf("0x%04x: 0x%08x\n", first + i, dev.rd(first + i));
            p = *end == ',' ? end + 1 : nullptr;
        }
        if (regSe >= 0) dev.wr(kGrbmGfxIndex, kBroadcast);
        return 0;
    }
    atom::Card card{&dev, card_rd, card_wr};
    atom::Context *ctx = atom::parse(card, dev.rom.data(), uint32_t(dev.rom.size()));
    if (!ctx) die("the VBIOS is not a usable AtomBIOS image");
    if (dev.soc15 && mclkLevel >= 0 && mclkLevel < kMclkLevelMax) die("--mclk-level takes only max or auto on this card");
    const int naviMclk = mclkLevel == kMclkLevelMax ? INT_MAX : mclkLevel == kMclkLevelAuto ? 0 : mclkSet ? int(mclkMHz) : -1;
    if (navi22) {
        const int r = run_navi22(dev, ctx, cmd, fwDir, video.path, check, cardFile, {noPm, powerLimitW, sclkMaxMHz, ppFeature, mclkHigh},
                                 sclkSet ? int(sclkMHz) : -1, naviMclk, profile, ownMode, modeName, video, left, cpuCopy, scanout, fullFrames);
        atom::destroy(ctx);
        return r;
    }

    if (navi14) {
        const int r = run_navi14(dev, ctx, cmd, fwDir, video.path, check, cardFile, {noPm, powerLimitW, sclkMaxMHz, ppFeature, mclkHigh, ppStep, ppPll, ppSoft, ppPatches},
                                 sclkSet ? int(sclkMHz) : -1, naviMclk, profile, ownMode, modeName, video, scanout, fullFrames);
        atom::destroy(ctx);
        return r;
    }

    if (navi32) {
        const int r = run_navi3(*navi32, dev, ctx, cmd, fwDir, video.path, check, cardFile, {noPm, powerLimitW, sclkMaxMHz, ppFeature, mclkHigh},
                                 sclkSet ? int(sclkMHz) : -1, naviMclk, profile, modeName, video, left, cpuCopy, scanout, fullFrames);
        atom::destroy(ctx);
        return r;
    }

    if (navi48) {
        const int r = run_navi48(dev, ctx, cmd, fwDir, {noPm, powerLimitW, sclkMaxMHz, ppFeature, mclkHigh},
                                 sclkSet ? int(sclkMHz) : -1, naviMclk, profile, video.path, check, cardFile, modeName, video, left, cpuCopy, scanout, fullFrames);
        atom::destroy(ctx);
        return r;
    }

    const auto limit = [&](windfall_pm_host &pm) {
        pm.power_limit_w = powerLimitW;
        pm.sclk_max_mhz = sclkMaxMHz;
        pm.mclk_max_mhz = mclkMaxMHz;
        pm.pp_feature = uint32_t(ppFeature);
        pm.mclk_high = mclkHigh;
    };
    if (vega10) {
        windfall_pm_host pm = pm_host(dev, ctx, 2048); // two stacks of HBM2
        limit(pm);
        const int r = run_vega10(dev, ctx, cmd, fwDir, pm, noPm, sclkSet ? int(sclkMHz) : -1, naviMclk, video.path, check);
        atom::destroy(ctx);
        return r;
    }

    if (cmd == "post") { // ASIC_Init, for a card the firmware left unposted (the Astra's UEFI does)
        printf("CONFIG_MEMSIZE before 0x%x\n", dev.rd(0x150a));
        const int r = atom::asic_init(ctx);
        printf("ASIC_Init %s (%d): %u tables, %u problems; CONFIG_MEMSIZE 0x%x\n", r ? "failed" : "finished", r,
               atom::tables_run(ctx), atom::errors(ctx), dev.rd(0x150a));
        atom::destroy(ctx);
        return r;
    }
    if (!dev.offline) {
        uint32_t memsize = dev.rd(mmCONFIG_MEMSIZE);
#ifdef WINDFALL_MAC
        if (memsize && memsize != 0xffffffffu && cmd == "gfx-init" && (kernel_caps() & WF_CAP_RESET) && !gpu_running()) {
            stop_card(dev); // started before, and not stopped. If this doesn't work, the start tries it as it is
            memsize = dev.rd(mmCONFIG_MEMSIZE);
        }
#endif
        if (!memsize && dev.unposted && cmd == "gfx-init") { // hosts/mac: nothing else does it there
            const int r = atom::asic_init(ctx);
            printf("ASIC_Init %s (%d): %u tables, %u problems\n", r ? "failed" : "finished", r, atom::tables_run(ctx), atom::errors(ctx));
            if (r) return 1;
            memsize = dev.rd(mmCONFIG_MEMSIZE);
        }
        printf("CONFIG_MEMSIZE %u MiB, FB at MC 0x%llx\n", memsize, (unsigned long long)fb_base(dev));
        if (!memsize || memsize == 0xffffffffu) die("the GPU is not posted; boot a kernel with AtomBIOS post support");
    }

    if (cmd == "pcie") {
        printf("\n===== Results =====\n");
        pcie_show(dev, "before");
        if (pcieGen >= 1 && pcieGen <= 3) pcie_retrain(dev, pcieGen);
        atom::destroy(ctx);
        return 0;
    }
    if (!chip && !polaris_chip(dev.deviceId, dev.revision))
        die("PCI device 0x%04x is not a Polaris 10, 11 or 12 this tool knows; --chip polaris10|polaris11|polaris12 tries anyway",
            dev.deviceId);
    if (!chip) chip = windfall::amdgpu::firmware_chip(dev.deviceId, dev.revision);
    if (cmd == "gfx-init") {
        windfall::amdgpu::Bus bus{&dev, card_rd, card_wr, dev.vram, dev.vramSize, dev.deviceId, dev.revision};
        windfall_pm_host pm = pm_host(dev, ctx, vram_width(dev));
        limit(pm);
        if (!noPm && !directLoad) bus.pm = &pm;
        windfall::amdgpu::Handoff h{};
        const int r = windfall::amdgpu::gfx_init(bus, fwDir, chip, directLoad, h);
        atom::destroy(ctx);
        if (r) return r;
        if (!tilingRec) default_tiling(dev);
        hand_off(h);
        if (tilingRec && !program_tiling(dev, tilingRec)) return 1;
        if (pcieGen >= 0) pcie_retrain(dev, pcieGen);
        printf("\n===== Results =====\nRESULT: the GPU is running and the kernel owns its ring. Without sudo, run:\n"
               "  ./windfall-amdgpu client-run fill.paco\n");
        return 0;
    }
    if (cmd == "clocks") {
        const windfall::amdgpu::Bus bus{&dev, card_rd, card_wr, dev.vram, dev.vramSize, dev.deviceId, dev.revision};
        const int r = set_clocks(ctx, bus, sclkMHz, mclkMHz, fanPct, mclkLevel);
        atom::destroy(ctx);
        return r;
    }
    if (cmd == "gfx-status" || cmd == "gfx-test" || cmd == "run-kernel") {
        const windfall::amdgpu::Bus bus{&dev, card_rd, card_wr, dev.vram, dev.vramSize, dev.deviceId, dev.revision};
        int r = 0;
        if (cmd == "gfx-status") windfall::amdgpu::gfx_status(bus);
        else if (cmd == "gfx-test") r = windfall::amdgpu::gfx_ring_test(bus, fwDir, chip, directLoad);
        else r = windfall::amdgpu::gfx_run_kernel(bus, fwDir, chip, directLoad, video.path, check);
        atom::destroy(ctx);
        return r;
    }
    if (cmd == "desktop") {
#if defined(__APPLE__) && !defined(WINDFALL_MALUM)
        const Scanout so = current_scanout(dev);
        windfall_desktop::Target target{so.fb, so.W, so.H, so.pitch,
                                      [](void *c) { flush_hdp(*static_cast<const Device *>(c)); }, &dev};
        const uint64_t scanMc = uint64_t(dev.rd(mmGRPH_PRIMARY_SURFACE_ADDRESS_HIGH)) << 32 |
                                dev.rd(mmGRPH_PRIMARY_SURFACE_ADDRESS);
        if (scanout) {
            const bool ok = dmadesk::open(scanMc, so.W, so.H, so.pitch);
            std::vector<uint32_t> pins;
            for (const auto &c : connectors(dev, ctx))
                if (c.hpd >= 0) pins.push_back(kHpdOffset[c.hpd]);
            const int r = ok ? dmadesk::scanout_mirror(dev, video.fps, video.seconds, !fullFrames, pins) : 1;
            atom::destroy(ctx);
            return r;
        }
        if (!cpuCopy && dmadesk::open(scanMc, so.W, so.H, so.pitch)) {
            target.copy_rects = dmadesk::copy_rects;
            target.gpu_stats = dmadesk::stats;
        }
        target.seconds = video.seconds, target.only = video.only;
        target.capture_main = captureMain;
        const int r = windfall_desktop::run(target, video.fps, left);
        atom::destroy(ctx);
        return r;
#elif defined(WINDFALL_MAC)
        return desktop_polaris(dev, ctx, connectorIndex, video, left, cpuCopy);
#else
        (void)left;
        die("desktop needs macOS");
#endif
    }
    if (cmd == "snapshot") { // what CRTC 0 shows, as a binary PPM (read through the VRAM BAR)
        const Scanout so = current_scanout(dev);
        FILE *f = fopen(video.path, "wb");
        if (!f) die("cannot write %s: %s", video.path, strerror(errno));
        fprintf(f, "P6\n%u %u\n255\n", so.W, so.H);
        std::vector<uint8_t> row(size_t(so.W) * 3);
        // the hardware cursor too, blended as the display does (premultiplied alpha)
        const bool cur = dev.rd(mmCUR_CONTROL) & 1;
        const uint32_t cpos = dev.rd(mmCUR_POSITION), csz = dev.rd(mmCUR_SIZE), chot = dev.rd(mmCUR_HOT_SPOT);
        const int32_t cx = int32_t(cpos >> 16 & 0x3fff) - int32_t(chot >> 16 & 0x7f),
                      cy = int32_t(cpos & 0x3fff) - int32_t(chot & 0x7f);
        const int32_t cw = int32_t(csz >> 16 & 0x7f) + 1, chh = int32_t(csz & 0x7f) + 1;
        const uint64_t cmc = uint64_t(dev.rd(mmCUR_SURFACE_ADDRESS_HIGH)) << 32 | dev.rd(mmCUR_SURFACE_ADDRESS);
        const bool curOk = cur && cmc >= fb_base(dev) && cmc - fb_base(dev) + 128 * 128 * 4 <= dev.vramSize;
        const volatile uint32_t *cimg =
            curOk ? reinterpret_cast<const volatile uint32_t *>(dev.vram + (cmc - fb_base(dev))) : nullptr;
        if (cur) printf("hardware cursor %dx%d at %d,%d%s\n", cw, chh, cx, cy, curOk ? "" : " (image outside the BAR)");
        for (uint32_t y = 0; y < so.H; ++y) {
            for (uint32_t x = 0; x < so.W; ++x) {
                uint32_t p = so.fb[size_t(y) * so.pitch + x];
                const int32_t ux = int32_t(x) - cx, uy = int32_t(y) - cy;
                if (cimg && ux >= 0 && uy >= 0 && ux < cw && uy < chh) {
                    const uint32_t c = cimg[uy * 128 + ux], a = c >> 24;
                    uint32_t o = 0;
                    for (int k = 0; k < 24; k += 8)
                        o |= std::min<uint32_t>(255, (c >> k & 255) + (p >> k & 255) * (255 - a) / 255) << k;
                    p = o;
                }
                row[x * 3] = uint8_t(p >> 16), row[x * 3 + 1] = uint8_t(p >> 8), row[x * 3 + 2] = uint8_t(p);
            }
            fwrite(row.data(), 1, row.size(), f);
        }
        fclose(f);
        printf("wrote %ux%u snapshot of CRTC 0 to %s\n", so.W, so.H, video.path);
        atom::destroy(ctx);
        return 0;
    }
    if (cmd == "mirror" || cmd == "mirror-off") {
#ifdef WINDFALL_MALUM
        const int r = mirror(dev, cmd == "mirror");
        atom::destroy(ctx);
        return r;
#else
        die("mirror needs the Astra's kernel");
#endif
    }
    if (cmd == "play") {
        const int r = play(dev, video);
        atom::destroy(ctx);
        return r;
    }

    if (cmd == "displays") {
        const windfall::amdgpu::Bus bus{&dev, card_rd, card_wr, dev.vram, dev.vramSize, dev.deviceId, dev.revision};
        const int r = show_displays(bus, [&](windfall::amdgpu::Fill fill) -> std::unique_ptr<windfall::displays::Heads> {
            return std::make_unique<PolarisHeads>(dev, bus, ctx, connectorIndex, std::move(fill));
        }, modeName, video.seconds);
        atom::destroy(ctx);
        return r;
    }

    const auto cons = connectors(dev, ctx);
    std::vector<bool> monitor(cons.size());
    std::vector<std::vector<uint8_t>> edids(cons.size());
    std::vector<windfall::Monitor> sinks; // the monitors, for one size that suits them all
    std::vector<windfall::DpSink> links(cons.size()); // `lanes` is 0 where nothing takes DisplayPort
    std::vector<int> sinkOf(cons.size(), -1);

    if (cmd == "info") {
        static const int tables[] = {kSetPixelClock, kSetDCEClock, kDIGxEncoderControl, kDIG1TransmitterControl,
                                     kSelectCRTC_Source, kSetCRTC_UsingDTDTiming, kEnableCRTC, kBlankCRTC,
                                     kEnableDispPowerGating, kUpdateCRTC_DoubleBufferRegisters,
                                     kProcessI2cChannelTransaction, kProcessAuxChannelTransaction};
        printf("Command tables:");
        for (int t : tables) {
            uint8_t f = 0, c = 0;
            if (atom::command_revision(ctx, t, &f, &c)) printf(" %s %u.%u,", command_name(t), f, c);
            else printf(" %s absent,", command_name(t));
        }
        printf("\n");
    }
    for (size_t i = 0; i < cons.size(); ++i) {
        const auto &c = cons[i];
        uint8_t edid[256];
        windfall::DpSink &link = links[i];
        if (dev.offline || !dp_sink(dev, ctx, c, link)) link = {};
        const size_t got = dev.offline ? 0 : link.lanes ? link.monitor ? read_dp_edid(ctx, c, edid) : 0 : read_edid(ctx, c, edid);
        monitor[i] = got != 0;
        edids[i].assign(edid, edid + got);
        windfall::Monitor sink;
        if (const uint32_t most = got ? sendable(c, link, edid, got, sink) : 0) {
            sinkOf[i] = int(sinks.size());
            sinks.push_back(sink);
            if (cmd == "display-edid") {
                printf("Connector %zu, %s: %s, up to %u MHz\nModes:\n", i, connector_name(c.id()), sink.name[0] ? sink.name : "Unnamed", most / 1000);
                for (const Mode &k : sink.modes)
                    printf("  %ux%u@%u  (%.2f MHz, %.2f Hz)\n", k.hdisplay, k.vdisplay, (k.millihertz() + 500) / 1000, k.clock / 1000.0,
                           k.millihertz() / 1000.0);
            }
        }
        if (cmd == "modeset" && !dev.offline && !got && !is_dp(c.id()) && c.hpd >= 0) { // DisplayPort answers or is not there
            dev.mask(mmDC_HPD_CONTROL + kHpdOffset[c.hpd], 0, 0x10000000); // the pin reads low without it
            usleep(20000);
            if (dev.rd(mmDC_HPD_INT_STATUS + kHpdOffset[c.hpd]) & 2u) { // a monitor without an EDID gets 1080p
                sink.modes = {k1080p};
                sinkOf[i] = int(sinks.size());
                sinks.push_back(sink);
            }
        }
        if (cmd == "info") {
            printf("Connector %zu: %s (object 0x%04x), encoder 0x%02x link %c, DDC line 0x%02x, HPD %d%s\n", i,
                   connector_name(c.id()), c.objectId, c.encoderId(), c.linkb() ? 'B' : 'A', c.i2cLine, c.hpd + 1,
                   dev.offline ? "" : monitor[i] ? ", monitor present" : ", no monitor answered on DDC");
            if (link.lanes) {
                bool answered;
                printf("    DisplayPort %u.%u%s, %u lanes at %.2f Gbit/s, link %s\n", link.revision >> 4, link.revision & 15,
                       link.adapter ? " adapter" : "", link.lanes, link.rate * 0.27,
                       windfall::dp_link_ok(aux_channel(ctx, c), answered) ? "trained" : "not trained");
            }
            if (monitor[i]) print_edid(edid);
            if (!dev.offline && c.hpd >= 0) {
                // HPD sense needs the pin's block enabled; a sink that drives HPD high is plugged in.
                dev.mask(mmDC_HPD_CONTROL + kHpdOffset[c.hpd], 0, 0x10000000);
                usleep(20000);
                printf("  HPD pin %s\n", dev.rd(mmDC_HPD_INT_STATUS + kHpdOffset[c.hpd]) & 2u ? "HIGH (sink connected)" : "low");
            }
        }
    }
    if (cmd == "info") {
        if (!dev.offline)
            for (uint8_t crtc = 0; crtc < 6; ++crtc) report_crtc(dev, crtc);
        atom::destroy(ctx);
        return 0;
    }

    if (cmd == "display-edid") {
        atom::destroy(ctx);
        return sinks.empty() ? printf("No monitor answered\n"), 1 : 0;
    }

    if (cons.empty()) die("no connectors found in the VBIOS object table");
    if (connectorIndex < 0) {
        connectorIndex = 0;
        for (size_t i = 0; i < cons.size(); ++i)
            if (monitor[i]) {
                connectorIndex = int(i);
                break;
            }
    }
    if (connectorIndex >= int(cons.size())) die("no connector %d", connectorIndex);
    Plan p;
    p.con = cons[size_t(connectorIndex)];
    if (crtcIndex < 0 || crtcIndex > 5) die("no CRTC %d (0-5)", crtcIndex);
    p.crtc = uint8_t(crtcIndex);
    p.sink = links[size_t(connectorIndex)];
    p.encoderMode = p.sink.lanes ? ATOM_ENCODER_MODE_DP : hdmi && is_hdmi(p.con.id()) ? ATOM_ENCODER_MODE_HDMI : ATOM_ENCODER_MODE_DVI;
    const int sink = sinkOf[size_t(connectorIndex)];
    const std::string m = modeName;
    if (m == "1080p") p.mode = k1080p;
    else if (m == "720p") p.mode = k720p;
    else if (m == "1024x768") p.mode = k1024x768;
    else if (m == "edid") {
        p.mode = k1080p;
        if (sink >= 0 && !windfall::shared_mode(sinks, size_t(sink), p.mode))
            printf("No size suits every monitor on the card; using 1080p60\n");
    } else {
        const windfall::amdgpu::ModeRequest want = wanted_mode(modeName);
        if (sink < 0) die("no monitor to take a mode from");
        if (!windfall::find_mode(sinks[size_t(sink)].modes, want.width, want.height, want.hz, p.mode))
            die("the monitor does not list %s, or it needs more than this connector carries", modeName);
    }
    if (cmd == "modeset" && p.crtc != 0 && !dev.offline && (dev.rd(mmCRTC_CONTROL) & 1)) {
        // a clone shows CRTC 0's surface, so it needs CRTC 0's size
        const uint32_t w = dev.rd(mmGRPH_X_END), h = dev.rd(mmGRPH_Y_END);
        if (p.mode.hdisplay != w || p.mode.vdisplay != h) {
            const Mode *same = nullptr;
            if (sink >= 0)
                for (const Mode &k : sinks[size_t(sink)].modes)
                    if (!same && k.hdisplay == w && k.vdisplay == h) same = &k;
            for (const Mode *k : {&k1080p, &k720p, &k1024x768})
                if (!same && k->hdisplay == w && k->vdisplay == h) same = k;
            if (same) {
                printf("CRTC 0 shows %ux%u: using that size here too, so both show the same surface\n", w, h);
                p.mode = *same;
            } else printf("CRTC 0 shows %ux%u, which this CRTC cannot match: it will not get the mirror\n", w, h);
        }
    }

    if (p.mode.clock > 165000 && is_hdmi(p.con.id())) p.encoderMode = ATOM_ENCODER_MODE_HDMI;

    int r = 0;
    if (cmd == "modeset") {
        r = modeset(dev, ctx, p);
        if (!r && p.crtc == 0) {
            wf_display d{};
            const std::vector<uint8_t> &e = edids[size_t(connectorIndex)];
            windfall::one_mode_edid(e.empty() ? nullptr : e.data(), p.mode, d.edid);
            d.count = 1;
            d.modes[0] = {p.mode.clock, p.mode.hdisplay, p.mode.hsync_start, p.mode.hsync_end, p.mode.htotal,
                          p.mode.vdisplay, p.mode.vsync_start, p.mode.vsync_end, p.mode.vtotal,
                          uint32_t(p.mode.nhsync) | uint32_t(p.mode.nvsync) << 1};
            offer_monitor(d);
        }
    }
    else if (cmd == "pattern") draw_pattern(dev, p);
    else if (cmd == "off") r = disable(dev, ctx, p);
    atom::destroy(ctx);
    return r;
}

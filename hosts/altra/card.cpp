// SPDX-License-Identifier: MIT
// The Ampere Altra module's entry, for Malum's add-on slot: takes the AMD or Nvidia card that Malum found and checked
// (addon_host.card), publishes it as a PCI device and starts Windfall's service on it. windfall-amdgpu and
// windfall-nvidia start the card itself, later.
#include "addon_slot.h"
#include "windfall_accel.hpp"

namespace windfall {
namespace {
uint64_t cpu_address(uint64_t pci) { return pci; }
} // namespace
} // namespace windfall

#include "pci_nub.hpp"

namespace windfall {
namespace {
constexpr uint32_t kAmd = 0x1002, kNvidia = 0x10de;
constexpr uint32_t kFunctionBytes = 0x1000;
// PCI configuration space (PCI 3.0 section 6.1, PCI Express 5.0 section 7.5.3)
constexpr uint32_t kCommand = 0x04, kClass = 0x08, kHeaderType = 0x0c, kBar0 = 0x10, kSubsystem = 0x2c, kRom = 0x30, kCaps = 0x34;
constexpr uint32_t kMemory = 2, kMaster = 4, kNoIntx = 0x400;
constexpr uint32_t kCapPower = 0x01, kCapExpress = 0x10;
constexpr uint64_t kRomMax = 1u << 20, kNvidiaRegs = 16u << 20;

// Only the low half: the upper one is the status register, whose bits a 1 clears.
void command(const MmioRegion &cfg, uint32_t set) { cfg.wr32(kCommand, (cfg.rd32(kCommand) & 0xffffu) | set); }

uint32_t capability(const MmioRegion &cfg, uint32_t id) {
    uint32_t at = cfg.rd32(kCaps) & 0xfc;
    for (unsigned hops = 0; hops < 48 && at >= 0x40; ++hops) {
        const uint32_t head = cfg.rd32(at);
        if ((head & 0xff) == id) return at;
        at = head >> 8 & 0xfc;
    }
    return 0;
}

// At a Navi card's HANDOFF: until its page table is there, it may not reach RAM.
void start_dma(const void *ctx) {
    MmioRegion cfg;
    if (cfg.map(static_cast<const addon_host *>(ctx)->card->config, kFunctionBytes)) command(cfg, kMaster);
}

// The whole option ROM, for the tools (WF_MAP_ROM).
IOMemoryDescriptor *copy_rom(const MmioRegion &cfg, const addon_range &rom) {
    if (!rom.address || !rom.bytes || rom.bytes > kRomMax) return nullptr;
    auto *buffer = kpi_IOBufferMemoryDescriptor_withOptions(kIODirectionInOut, rom.bytes, 4096);
    if (!buffer) return nullptr;
    auto *to = static_cast<uint32_t *>(kpi_IOBufferMemoryDescriptor_getBytesNoCopy(buffer));
    MmioRegion from;
    const uint32_t off = cfg.rd32(kRom) & ~1u;
    bool good = to && from.map(rom.address, rom.bytes);
    if (good) {
        cfg.wr32(kRom, off | 1u);
        for (uint32_t i = 0; i < rom.bytes; i += 4) to[i / 4] = from.rd32(i);
        cfg.wr32(kRom, off);
        good = (to[0] & 0xffff) == 0xaa55;
    }
    if (good) return reinterpret_cast<IOMemoryDescriptor *>(buffer);
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(buffer));
    return nullptr;
}

// The card's HD Audio function, which reads its samples from the end of the host window. Returns its registers' address, or 0.
uint64_t start_sound(const MmioRegion &cfg) {
    const uint32_t low = cfg.rd32(kBar0);
    const uint64_t regs = (low & ~0xfull) | ((low & 6) == 4 ? uint64_t(cfg.rd32(kBar0 + 4)) << 32 : 0);
    if ((low & 1) || !regs || (regs & 0x3fff)) return 0;
    if (const uint32_t power = capability(cfg, kCapPower); power && cfg.rd32(power + 4) & 3) {
        cfg.wr32(power + 4, cfg.rd32(power + 4) & 0xffffu & ~3u);
        kpi_IOSleep(20); // Nvidia's needs more than the specification's 10 ms (macos-on-ampere's gpu_pci_altra.cpp)
    }
    command(cfg, kMemory | kMaster | kNoIntx);
    return regs;
}

Function read_function(const MmioRegion &cfg, uint8_t fn) {
    return {fn, cfg.rd32(0), cfg.rd32(kClass), cfg.rd32(kSubsystem), nullptr};
}

void add_bar(State *state, uint8_t fn, uint8_t index, const addon_range &at, uint32_t low) {
    if (at.bytes) state->bars[state->barCount++] = {fn, index, (low & 6) == 4, (low & 8) != 0, at.bytes, at.address};
}
} // namespace

void start(const addon_host *host) noexcept {
    uint32_t wanted = 1;
    kpi_PE_parse_boot_argn("windfall", &wanted, sizeof wanted);
    if (!wanted) return klog("[windfall] off (windfall=0)\n");
    const addon_card *card = host->bytes >= offsetof(addon_host, card) + sizeof host->card ? host->card : nullptr;
    if (!card || card->bytes < sizeof(addon_card)) return klog("[windfall] the host has no card for us\n");
    MmioRegion cfg, second;
    if (!cfg.map(card->config, kFunctionBytes)) return;
    const Function gpu = read_function(cfg, 0);
    const bool nvidia = (gpu.id & 0xffff) == kNvidia;
    if ((!nvidia && (gpu.id & 0xffff) != kAmd) || gpu.classRevision >> 24 != 0x03)
        return klog("[windfall] device 0x%08x is not an AMD or Nvidia GPU\n", gpu.id);
    const addon_range &vram = card->bars[nvidia ? 1 : 0];
    addon_range regs = card->bars[nvidia ? 0 : 5];
    if (!vram.bytes || regs.bytes < (nvidia ? kNvidiaRegs : 256u << 10))
        return klog("[windfall] not the BARs of a GPU for Windfall\n");
    // Workstation cards have 64 MiB of registers. Windfall uses the first 16.
    if (nvidia) regs.bytes = kNvidiaRegs;

    // Published nubs keep the state alive.
    auto *state = static_cast<State *>(kpi_IOMallocData(sizeof(State)));
    if (!state) return;
    mem_zero(state, sizeof(State));
    state->host = host;
    for (uint8_t i = 0; i < 6; ++i) add_bar(state, 0, i, card->bars[i], cfg.rd32(kBar0 + 4u * i));
    state->functions[state->count++] = gpu;

    uint64_t sound = 0;
    if (card->ram.bytes > kSoundBytes && cfg.rd32(kHeaderType) >> 16 & 0x80 && second.map(card->config + kFunctionBytes, kFunctionBytes)) {
        const Function f = read_function(second, 1);
        if ((f.id & 0xffff) == (gpu.id & 0xffff) && f.classRevision >> 16 == 0x0403) sound = start_sound(second);
        if (sound) {
            add_bar(state, 1, 0, {sound, kSoundRegs}, second.rd32(kBar0));
            state->functions[state->count++] = f;
        }
    }
    const uint32_t express = capability(cfg, kCapExpress), link = express ? cfg.rd32(express + 0x10) >> 16 : 0;
    for (unsigned i = 0; i < state->count; ++i) {
        auto &f = state->functions[i];
        f.service = publish(state, f, link & 15, link >> 4 & 63);
        klog("[windfall] function %u id=0x%08x class=0x%06x Gen%u x%u %s\n", f.fn, f.id, f.classRevision >> 8, link & 15,
             link >> 4 & 63, f.service ? "published" : "not published");
    }
    IOService *nub = state->functions[0].service;
    if (!nub || kpi_OSKextLoadKextWithIdentifier("com.apple.iokit.IOGraphicsFamily")) return klog("[windfall] no service\n");

    IOMemoryDescriptor *rom = copy_rom(cfg, card->rom);
    const bool late = navi(gpu);
    if (card->ram.bytes && !late) command(cfg, kMaster);
    klog("[windfall] VRAM window %llu MiB, host window %llu MiB at 0x%llx, option ROM %s, sound %s\n",
         (unsigned long long)(vram.bytes >> 20), (unsigned long long)(card->ram.bytes >> 20),
         (unsigned long long)card->ram.address, rom ? "copied" : "not readable", sound ? "on" : "off");
    windfall::publish({.nub = nub,
                       .vramCpu = vram.address,
                       .vramBytes = vram.bytes,
                       .regsCpu = regs.address,
                       .regsBytes = uint32_t(regs.bytes),
                       .vramMiB = 0,
                       .device = uint16_t(gpu.id >> 16),
                       .revision = uint8_t(gpu.classRevision),
                       .subsystem = gpu.subsystem,
                       .rom = rom,
                       .romBytes = rom ? uint32_t(card->rom.bytes) : 0,
                       .hostPa = card->ram.address,
                       .hostBytes = card->ram.bytes,
                       .hostCtx = host,
                       .capsOff = host::caps_off(host) | (card->ram.bytes ? 0 : WF_CAP_HOST_WINDOW),
                       .acceleratorOnly = true,
                       .soundCpu = sound,
                       .startDmaFor = late && card->ram.bytes ? start_dma : nullptr});
}
} // namespace windfall

// The slot's entry (addon_slot.h).
extern "C" __attribute__((visibility("default"))) void windfall_start(const addon_host *host) { windfall::start(host); }

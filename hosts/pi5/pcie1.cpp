// SPDX-License-Identifier: MIT
// The Pi 5 module's entry: finds an AMD or Nvidia card behind PCIe1, assigns its BARs, publishes it as a PCI
// device, runs an AMD card's VBIOS and starts Windfall's service on it. From pectin's drivers/pci/pcie1_devices.cpp (geerlingguy/pectin a01e5ce).
#include "addon_slot.h"
#include "atom_bios.hpp"
#include "pcie_bars.hpp"
#include "windfall_accel.hpp"

namespace windfall {
void publish_nvidia(const Card &card) noexcept; // windfall_accel_nvidia.cpp
namespace {
namespace atom = windfall::pci::atom;
// The BCM2712's external root complex. The host has trained its link and opened the inbound windows.
constexpr uint64_t kRcBase = 0x1000110000;
constexpr uint32_t kLinkStatus = 0xbc; // of the root port's PCI Express capability
constexpr uint32_t kMiscStatus = 0x4068, kLinkUp = 0x30;
constexpr uint32_t kExtCfgData = 0x8000, kExtCfgIndex = 0x9000;
constexpr uint32_t kWin0PciLo = 0x400c, kWin0PciHi = 0x4010, kWin0BaseLimit = 0x4070, kWin0BaseHi = 0x4080,
                   kWin0LimitHi = 0x4084;
inline void dsb_sy() { asm volatile("dsb sy" ::: "memory"); }

// Outbound window 0: CPU 0x1B_8000_0000 -> PCI 0x8000_0000, 2 GiB.
constexpr uint64_t kWinCpu = 0x1B80000000ULL;
constexpr uint64_t kWinPci = 0x0080000000ULL;
constexpr uint64_t kWinLimit = 0x00FFFFFFFFULL;
constexpr unsigned kMaxFunctions = 8;
constexpr unsigned kMaxBars = kMaxFunctions * 6;

struct Function {
    uint8_t fn;
    uint32_t id, classRevision, subsystem;
    IOService *service;
};

struct State {
    const addon_host *host;
    CustomMetaClass pci;
    uint64_t *methods;
    CustomMetaClass client;
    uint64_t *clientMethods;
    void (*clientBaseDtor)(void *);
    unsigned count;
    Function functions[kMaxFunctions];
    pcie1::Bar bars[kMaxBars];
    unsigned barCount;
};
// The kext's RW section is full, so the state lives on the heap and the
// cloned method table's unused type slot points back to it.
State *owner(const void *self) {
    const auto *methods = *static_cast<const uint64_t *const *>(self);
    return reinterpret_cast<State *>(methods[-1]);
}

// The root complex, and the bus the card is on: 1, or 3 behind the switch that Navi cards carry.
struct Pci {
    MmioRegion rc;
    uint8_t bus = 1;
};
uint32_t cfg_rd(Pci &pci, uint8_t fn, uint16_t off) noexcept {
    MmioRegion &rc = pci.rc;
    rc.wr32(kExtCfgIndex, (uint32_t(pci.bus) << 20) | (uint32_t(fn) << 12));
    dsb_sy();
    return rc.rd32(kExtCfgData + (off & 0xFFCu));
}
void cfg_wr(Pci &pci, uint8_t fn, uint16_t off, uint32_t v) noexcept {
    MmioRegion &rc = pci.rc;
    rc.wr32(kExtCfgIndex, (uint32_t(pci.bus) << 20) | (uint32_t(fn) << 12));
    dsb_sy();
    rc.wr32(kExtCfgData + (off & 0xFFCu), v);
    dsb_sy();
}
bool present(uint32_t id) noexcept { return id && (id & 0xFFFFu) != 0xFFFFu; }

// Navi cards have a PCIe switch of their own: an upstream port (bus 1), a downstream port (bus 2), then the GPU.
constexpr uint8_t kSwitchPorts = 2;
constexpr uint32_t kBridgeCommand = 0x04, kBridgeBar0 = 0x10, kBridgeBuses = 0x18;
constexpr uint32_t kSwitchTop = 1u << 20; // the end of window 0, for the ports' own registers
bool amd_bridge(Pci &pci) {
    return (cfg_rd(pci, 0, 0x00) & 0xffff) == 0x1002 && cfg_rd(pci, 0, 0x08) >> 16 == 0x0604;
}
// Numbers the buses and leaves pci on the GPU's. False: not a switch with one device behind it.
bool cross_switch(Pci &pci) {
    if (!amd_bridge(pci)) return true;
    constexpr uint32_t last = 1 + kSwitchPorts;
    pci.rc.wr32(kBridgeBuses, (pci.rc.rd32(kBridgeBuses) & 0xff000000u) | last << 16 | 1u << 8);
    dsb_sy();
    for (uint8_t bus = 1; bus < last; ++bus) {
        pci.bus = bus;
        if (!amd_bridge(pci)) return false;
        cfg_wr(pci, 0, kBridgeBuses, last << 16 | uint32_t(bus + 1) << 8 | bus);
        pci.bus = uint8_t(bus + 1);
        for (unsigned ms = 0; ms < 500 && !present(cfg_rd(pci, 0, 0x00)); ++ms) kpi_IODelay(1000);
    }
    return present(cfg_rd(pci, 0, 0x00));
}
// Lets memory requests through both ports, up to limit. Their own registers go behind it: at 0 they would sit in
// the way of the card's DMA.
void open_switch(Pci &pci, uint64_t limit) {
    for (uint8_t bus = 1; bus <= kSwitchPorts; ++bus) {
        Pci port{pci.rc, bus};
        const uint32_t bar = cfg_rd(port, 0, kBridgeBar0);
        cfg_wr(port, 0, kBridgeBar0, uint32_t(limit) + 1 + (uint32_t(bus) << 16));
        if ((bar & 6) == 4) cfg_wr(port, 0, kBridgeBar0 + 4, 0);
        cfg_wr(port, 0, 0x20, pcie1::bridge_memory_window(kWinPci, limit));
        cfg_wr(port, 0, 0x24, 0x0000FFF0u); // no prefetchable window: those BARs use the other one too
        cfg_wr(port, 0, 0x28, 0);
        cfg_wr(port, 0, 0x2C, 0);
        cfg_wr(port, 0, kBridgeCommand, (cfg_rd(port, 0, kBridgeCommand) & 0xffffu) | 6u);
    }
}
constexpr uint32_t kAmd = 0x1002, kNvidia = 0x10de;
// Resizable BAR (PCI Express 7.8.6): the biggest VRAM window up to 1 GiB, as window 0 has 2 GiB.
void grow_vram_bar(Pci &pci, uint32_t index) {
    for (uint32_t at = 0x100, hops = 0; at >= 0x100 && hops < 48; ++hops) {
        const uint32_t head = cfg_rd(pci, 0, uint16_t(at));
        if (!present(head)) return;
        if ((head & 0xffff) == 0x15) {
            const uint32_t sizes = cfg_rd(pci, 0, uint16_t(at + 4)) >> 4, control = cfg_rd(pci, 0, uint16_t(at + 8));
            if ((control & 7) != index) return;
            for (uint32_t size = 10; size > (control >> 8 & 0x3f); --size) // 2^size MiB
                if (sizes >> size & 1) return cfg_wr(pci, 0, uint16_t(at + 8), (control & ~0x3f00u) | size << 8);
            return;
        }
        at = head >> 20;
    }
}

const OSMetaClass *meta(const void *self) { return owner(self)->pci.as_meta(); }
OSObject *noFactory(const OSMetaClass *) { return nullptr; }
void permanent(void *) {}
// No personality may claim these nubs yet: an unprepared driver touching
// an unconfigured device can hang the bus.
bool matches(const void *, OSDictionary *table) {
    return !table || (!kpi_OSDictionary_getObject(table, "IOClass") &&
                      !kpi_OSDictionary_getObject(table, "CFBundleIdentifier"));
}
bool scored(const void *self, OSDictionary *table, int32_t *) { return matches(self, table); }

void data(IOService *s, const char *key, const void *bytes, unsigned size) {
    auto *value = reinterpret_cast<OSObject *>(kpi_OSData_withBytes(bytes, size));
    if (!value) return;
    kpi_IORegistryEntry_setPropObj(s, key, value);
    kpi_OSObject_release(value);
}

char hex(unsigned v) { return "0123456789abcdef"[v & 15]; }
// "pci1002,67ef" without printf.
void pci_name(char *out, uint32_t id) {
    const char prefix[] = "pci";
    unsigned n = 0;
    for (char c : prefix) if (c) out[n++] = c;
    auto put16 = [&](uint16_t v) {
        bool lead = true;
        for (int s = 12; s >= 0; s -= 4) {
            const unsigned d = (v >> s) & 15;
            if (lead && !d && s) continue;
            lead = false;
            out[n++] = hex(d);
        }
    };
    put16(uint16_t(id));
    out[n++] = ',';
    put16(uint16_t(id >> 16));
    out[n] = 0;
}

// WindfallPCIUserClient: lets an administrator map a function's memory BARs
// (clientMemoryForType(type = BAR index)) for user-space bring-up tools.
constexpr unsigned kClientBytes = 0x200;
constexpr unsigned kClientFunction = 0x1f8; // function number, after the IOUserClient fields

uint8_t &client_function(void *self) { return static_cast<uint8_t *>(self)[kClientFunction]; }
const OSMetaClass *client_meta(const void *self) { return owner(self)->client.as_meta(); }
void client_dtor_d1(void *self) {
    if (auto *base = owner(self)->clientBaseDtor) base(self);
}
void client_dtor_d0(void *self) {
    client_dtor_d1(self);
    kpi_IOFreeData(self, kClientBytes);
}
IOReturn client_close(void *self) {
    kpi_IOService_terminate(static_cast<IOService *>(self), 0);
    return kIOReturnSuccess;
}
IOReturn client_memory(void *self, uint32_t type, IOOptionBits *options, IOMemoryDescriptor **memory) {
    if (!memory) return kIOReturnBadArgument;
    State *state = owner(self);
    for (unsigned i = 0; i < state->barCount; ++i) {
        const auto &bar = state->bars[i];
        if (bar.function != client_function(self) || bar.index != type || !bar.address) continue;
        auto *md = kpi_IOMemoryDescriptor_withPhysicalAddress(kWinCpu + (bar.address - kWinPci), bar.size,
                                                              kIODirectionInOut);
        if (!md) return kIOReturnNoMemory;
        *memory = md;
        // kIOMapWriteCombineCache for prefetchable BARs (VRAM), else kIOMapInhibitCache.
        if (options) *options = bar.prefetch ? 0x400u : 0x100u;
        return kIOReturnSuccess;
    }
    return kIOReturnNotFound;
}

IOReturn new_client5(void *self, task_t task, void *security, uint32_t type, OSDictionary *props,
                     IOUserClient **handler) {
    State *state = owner(self);
    if (!handler || !state->clientMethods) return kIOReturnBadArgument;
    if (kpi_IOUserClient_clientHasPrivilege(security, "root") != kIOReturnSuccess) return kIOReturnNotPrivileged;
    const Function *f = nullptr;
    for (unsigned i = 0; i < state->count; ++i)
        if (state->functions[i].service == self) f = &state->functions[i];
    if (!f) return kIOReturnNotFound;
    auto *client = static_cast<IOService *>(kpi_IOMallocData(kClientBytes));
    if (!client) return kIOReturnNoMemory;
    mem_zero(client, kClientBytes);
    kpi_IOUserClient_ctor(client, state->client.as_meta());
    install_vptr(client, state->clientMethods);
    kpi_OSMetaClass_instanceConstructed(state->client.as_meta());
    client_function(client) = f->fn;
    if (kpi_IOUserClient_initWithTask4(client, task, security, type, props) &&
        kpi_IOService_attach(client, static_cast<IOService *>(self)) &&
        kpi_IOService_start(client, static_cast<IOService *>(self))) {
        *handler = reinterpret_cast<IOUserClient *>(client);
        return kIOReturnSuccess;
    }
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(client));
    return kIOReturnError;
}
IOReturn new_client4(void *self, task_t task, void *security, uint32_t type, IOUserClient **handler) {
    return new_client5(self, task, security, type, nullptr, handler);
}

bool prepare_class(State *state) {
    if (state->methods) return true;
    if (kpi_OSKextLoadKextWithIdentifier("com.apple.iokit.IOPCIFamily") ||
        !*reinterpret_cast<const volatile uint64_t *>(&kpi_gMetaClass_IOPCIDevice)) return false;
    constexpr unsigned bytes = 0x180;
    host::RegisterGuard guard(state->host);
    auto *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    if (!mod) return false;
    const bool ready = state->pci.init("WindfallPCIDevice", &kpi_gMetaClass_IOPCIDevice, bytes, noFactory);
    const bool clients =
        ready && state->client.init("WindfallPCIUserClient", &kpi_gMetaClass_IOUserClient, kClientBytes, noFactory);
    if (kpi_OSMetaClass_postModLoad(mod) || !ready) return false;
    if (clients) {
        if (auto *uc = clone_vtable(kpi_vtable_IOUserClient, kpi::kVtableSlotsIOUserClient)) {
            state->clientBaseDtor = reinterpret_cast<void (*)(void *)>(uc[kpi::kSlotDtorD1]);
            set_vslot(uc, kpi::kSlotDtorD1, client_dtor_d1);
            set_vslot(uc, kpi::kSlotDtorD0, client_dtor_d0);
            set_vslot(uc, kpi::kSlotGetMetaClass, client_meta);
            set_vslot(uc, kpi::kSlotUCClientClose, client_close);
            set_vslot(uc, kpi::kSlotUCClientMemoryForType, client_memory);
            uc[-1] = reinterpret_cast<uintptr_t>(state);
            state->clientMethods = uc;
        }
    }
    auto *methods = clone_vtable(kpi_vtable_IOService, kpi::kVtableSlotsIOService);
    if (!methods) return false;
    set_vslot(methods, kpi::kSlotDtorD1, permanent);
    set_vslot(methods, kpi::kSlotDtorD0, permanent);
    set_vslot(methods, kpi::kSlotGetMetaClass, meta);
    set_vslot(methods, kpi::kSlotMatchPropertyTableScore, scored);
    set_vslot(methods, kpi::kSlotMatchPropertyTable, matches);
    set_vslot(methods, kpi::kSlotNewUserClient5, new_client5);
    set_vslot(methods, kpi::kSlotNewUserClient4, new_client4);
    methods[-1] = reinterpret_cast<uintptr_t>(state);
    state->methods = methods;
    return true;
}

OSArray *bar_array(State *state, uint8_t fn) {
    auto *list = kpi_OSArray_withCapacity(6);
    if (!list) return nullptr;
    for (unsigned i = 0; i < state->barCount; ++i) {
        const auto &bar = state->bars[i];
        if (bar.function != fn || !bar.size || !bar.address) continue;
        auto *entry = kpi_OSDictionary_withCapacity(5);
        if (!entry) continue;
        auto num = [entry](const char *key, uint64_t v) {
            auto *n = kpi_OSNumber_withNumber(v, 64);
            if (!n) return;
            kpi_OSDictionary_setObject(entry, key, n);
            kpi_OSObject_release(n);
        };
        num("index", bar.index);
        num("pci-address", bar.address);
        num("cpu-address", kWinCpu + (bar.address - kWinPci));
        num("size", bar.size);
        num("flags", (bar.wide ? 1u : 0u) | (bar.prefetch ? 2u : 0u));
        kpi_OSArray_setObject(list, reinterpret_cast<OSObject *>(entry));
        kpi_OSObject_release(reinterpret_cast<OSObject *>(entry));
    }
    return list;
}

IOService *publish(State *state, const Function &f, uint8_t gen, uint8_t width) {
    auto *resources = kpi_IOService_getResourceService();
    if (!resources || !prepare_class(state)) return nullptr;
    constexpr unsigned bytes = 0x180;
    auto *dev = static_cast<IOService *>(kpi_IOMallocData(bytes));
    if (!dev) return nullptr;
    mem_zero(dev, bytes);
    kpi_IOService_ctor(dev, state->pci.as_meta());
    install_vptr(dev, state->methods);
    kpi_OSMetaClass_instanceConstructed(state->pci.as_meta());
    if (!kpi_IOService_init(dev, nullptr)) return nullptr;
    char name[16];
    pci_name(name, f.id);
    kpi_IORegistryEntry_setName(dev, name, nullptr);
    kpi_IORegistryEntry_setPropStr(dev, "IOClass", "WindfallPCIDevice");
    kpi_IORegistryEntry_setPropStr(dev, "IOUserClientClass", "WindfallPCIUserClient");
    kpi_IORegistryEntry_setPropStr(dev, "name", name);
    const uint32_t code = f.classRevision >> 8;
    data(dev, "class-code", &code, sizeof code);
    auto id = [dev](const char *key, uint64_t value) { data(dev, key, &value, sizeof value); };
    id("vendor-id", f.id & 0xffff);
    id("device-id", f.id >> 16);
    id("revision-id", f.classRevision & 255);
    if (present(f.subsystem)) {
        id("subsystem-vendor-id", f.subsystem & 0xffff);
        id("subsystem-id", f.subsystem >> 16);
    }
    // Same layout as PCIe Link Status: speed in bits 3:0, width in 9:4.
    kpi_IORegistryEntry_setPropU64(dev, "IOPCIExpressLinkStatus", uint64_t(gen) | (uint64_t(width) << 4), 32);
    data(dev, "AAPL,slot-name", "Slot-1", sizeof("Slot-1"));
    if (auto *bars = bar_array(state, f.fn)) {
        kpi_IORegistryEntry_setPropObj(dev, "WindfallBARs", reinterpret_cast<OSObject *>(bars));
        kpi_OSObject_release(reinterpret_cast<OSObject *>(bars));
    }
    if (!kpi_IOService_attach(dev, resources) || !kpi_IOService_start(dev, resources)) return nullptr;
    kpi_IOService_registerService(dev, 0);
    return dev;
}

void size_bars(State *state, Pci &pci, uint8_t fn) {
    for (uint8_t i = 0; i < 6 && state->barCount < kMaxBars; ++i) {
        const uint16_t off = uint16_t(0x10 + i * 4);
        const uint32_t original = cfg_rd(pci, fn, off);
        cfg_wr(pci, fn, off, 0xFFFFFFFFu);
        const uint32_t low = cfg_rd(pci, fn, off);
        cfg_wr(pci, fn, off, original);
        uint32_t high = 0;
        const bool wide = !(original & 1) && ((original >> 1) & 3) == 2 && i < 5;
        if (wide) {
            const uint32_t upper = cfg_rd(pci, fn, off + 4);
            cfg_wr(pci, fn, off + 4, 0xFFFFFFFFu);
            high = cfg_rd(pci, fn, off + 4);
            cfg_wr(pci, fn, off + 4, upper);
        }
        const auto bar = pcie1::decode_bar(fn, i, original, low, high);
        if (bar.size) state->bars[state->barCount++] = bar;
        if (wide) ++i;
    }
}

// The hosts leave window 0 where their NVMe driver wants it; Malum's differs from Pectin's.
void open_window(MmioRegion &rc) {
    const uint32_t base = uint32_t(kWinCpu >> 20), limit = uint32_t((kWinCpu + (kWinLimit - kWinPci)) >> 20);
    rc.wr32(kWin0PciLo, uint32_t(kWinPci));
    rc.wr32(kWin0PciHi, uint32_t(kWinPci >> 32));
    rc.wr32(kWin0BaseLimit, (limit & 0xfff) << 20 | (base & 0xfff) << 4);
    rc.wr32(kWin0BaseHi, base >> 12);
    rc.wr32(kWin0LimitHi, limit >> 12);
    dsb_sy();
}

void write_bars(State *state, Pci &pci) {
    for (unsigned i = 0; i < state->barCount; ++i) {
        const auto &bar = state->bars[i];
        if (!bar.address) continue;
        const uint16_t off = uint16_t(0x10 + bar.index * 4);
        const uint32_t flags = cfg_rd(pci, bar.function, off) & 0xFu;
        cfg_wr(pci, bar.function, off, uint32_t(bar.address) | flags);
        if (bar.wide) cfg_wr(pci, bar.function, off + 4, uint32_t(bar.address >> 32));
    }
}

// Display controllers: prove the CPU can reach the device by reading a few
// registers and copying the option ROM into the registry. An AMD GPU that
// the firmware left unposted is then initialized by running its VBIOS
// ASIC_Init table, as amdgpu does on hosts without an x86 option ROM.
constexpr unsigned kRomMax = 256u << 10;

// AMD GCN register offsets (dword index), from amdgpu's VI headers.
constexpr uint32_t kMmIndex = 0x0;          // mmMM_INDEX
constexpr uint32_t kMmData = 0x1;           // mmMM_DATA
constexpr uint32_t kConfigMemsize = 0x150a; // mmCONFIG_MEMSIZE, MiB
constexpr uint32_t kGrbmStatus = 0x2004;    // mmGRBM_STATUS
constexpr uint32_t kBiosScratch0 = 0x5c9;   // mmBIOS_SCRATCH_0
constexpr uint32_t kAsicInitComplete = 0x200; // ATOM_S7_ASIC_INIT_COMPLETE_MASK in BIOS_SCRATCH_7

struct Regs {
    MmioRegion mmio;
    uint32_t size;
};
// amdgpu_device_rreg/wreg: direct inside the BAR, else through MM_INDEX/MM_DATA.
uint32_t gpu_rd(void *cookie, uint32_t reg) {
    auto *r = static_cast<Regs *>(cookie);
    const uint64_t off = uint64_t(reg) * 4;
    if (off + 4 <= r->size) return r->mmio.rd32(uint32_t(off));
    r->mmio.wr32(kMmIndex * 4, uint32_t(off));
    return r->mmio.rd32(kMmData * 4);
}
void gpu_wr(void *cookie, uint32_t reg, uint32_t value) {
    auto *r = static_cast<Regs *>(cookie);
    const uint64_t off = uint64_t(reg) * 4;
    if (off + 4 <= r->size) return r->mmio.wr32(uint32_t(off), value);
    r->mmio.wr32(kMmIndex * 4, uint32_t(off));
    r->mmio.wr32(kMmData * 4, value);
}

// Copies the option ROM image to the heap and publishes it as WindfallVBIOS.
// Returns the copy (caller frees `*length` bytes) or nullptr.
uint32_t *read_rom(Pci &pci, const Function &f, IOService *dev, uint64_t next, uint32_t *length) {
    *length = 0;
    // Expansion ROM BAR (PCI 3.0 section 6.2.5.2).
    const uint32_t original = cfg_rd(pci, f.fn, 0x30);
    cfg_wr(pci, f.fn, 0x30, 0xFFFFF800u);
    const uint32_t mask = cfg_rd(pci, f.fn, 0x30) & 0xFFFFF800u;
    cfg_wr(pci, f.fn, 0x30, original);
    if (!mask || !next) {
        klog("[windfall] function %u has no option ROM BAR\n", f.fn);
        return nullptr;
    }
    const uint64_t size = uint64_t(~mask) + 1;
    const uint64_t base = (next + size - 1) & ~(size - 1);
    if (base + size - 1 > kWinLimit) return nullptr;
    cfg_wr(pci, f.fn, 0x30, uint32_t(base) | 1u);
    MmioRegion rom;
    uint32_t *bytes = nullptr;
    const uint32_t window = size < kRomMax ? uint32_t(size) : kRomMax;
    if (rom.map(kWinCpu + (base - kWinPci), window)) {
        const uint32_t head = rom.rd32(0);
        const uint32_t image = (head & 0xffff) == 0xaa55 ? ((head >> 16) & 0xff) * 512u : 0;
        char sig[11] = {};
        for (unsigned i = 0; i < 12 && image; i += 4) {
            const uint32_t w = rom.rd32(0x30 + i);
            for (unsigned b = 0; b < 4 && i + b < 10; ++b) sig[i + b] = char(w >> (8 * b));
        }
        // Device memory faults on unaligned loads, so assemble words from aligned reads.
        auto byte = [&rom](uint32_t off) { return (rom.rd32(off & ~3u) >> (8 * (off & 3))) & 0xffu; };
        auto word = [&byte](uint32_t off) {
            return byte(off) | byte(off + 1) << 8 | byte(off + 2) << 16 | byte(off + 3) << 24;
        };
        const uint32_t header = image ? (byte(0x48) | byte(0x49) << 8) : 0;
        const uint32_t magic = header && header + 8 <= window ? word(header + 4) : 0;
        klog("[windfall] function %u ROM pci=0x%llx size=0x%llx signature=0x%04x image=%u bytes id='%s' "
             "atom=%s\n", f.fn, (unsigned long long)base, (unsigned long long)size, head & 0xffff, image, sig,
             magic == 0x4d4f5441u ? "yes" : "no");
        const uint32_t copy = image && image <= window ? image : 0;
        bytes = copy ? static_cast<uint32_t *>(kpi_IOMallocData(copy)) : nullptr;
        if (bytes) {
            for (uint32_t i = 0; i < copy; i += 4) bytes[i / 4] = rom.rd32(i);
            data(dev, "WindfallVBIOS", bytes, copy);
            *length = copy;
        }
    }
    cfg_wr(pci, f.fn, 0x30, original & ~1u);
    return bytes;
}

// Writes and reads back a pattern 1 MiB into the VRAM aperture (BAR0),
// restoring the original contents. Returns the number of mismatched words.
unsigned vram_check(const pcie1::Bar &aperture) {
    constexpr uint32_t kOffset = 1u << 20, kWords = 1024;
    if (aperture.size < kOffset + kWords * 4) return kWords;
    MmioRegion vram;
    if (!vram.map(kWinCpu + (aperture.address - kWinPci) + kOffset, kWords * 4)) return kWords;
    auto pattern = [](uint32_t i) { return (i * 0x9E3779B1u) ^ 0xA5A55A5Au; };
    unsigned bad = 0;
    for (uint32_t i = 0; i < kWords; i += 256) {
        uint32_t saved[256];
        for (uint32_t j = 0; j < 256; ++j) saved[j] = vram.rd32((i + j) * 4);
        for (uint32_t j = 0; j < 256; ++j) vram.wr32((i + j) * 4, pattern(i + j));
        for (uint32_t j = 0; j < 256; ++j) bad += vram.rd32((i + j) * 4) != pattern(i + j);
        for (uint32_t j = 0; j < 256; ++j) vram.wr32((i + j) * 4, saved[j]);
    }
    return bad;
}

void post_amd(State *state, const Function &f, IOService *dev, Regs &regs, const uint8_t *rom, uint32_t length) {
    const atom::Card card{&regs, gpu_rd, gpu_wr};
    atom::Context *ctx = atom::parse(card, rom, length);
    if (!ctx) {
        klog("[windfall] function %u VBIOS is not a usable AtomBIOS image\n", f.fn);
        return;
    }
    uint32_t sclk = 0, mclk = 0;
    atom::default_clocks(ctx, &sclk, &mclk);
    klog("[windfall] function %u running ASIC_Init: default sclk %u MHz, mclk %u MHz\n", f.fn, sclk / 100,
         mclk / 100);
    const uint64_t started = now_usec();
    const int result = atom::asic_init(ctx);
    const uint64_t elapsed = now_usec() - started;
    const uint32_t memsize = gpu_rd(&regs, kConfigMemsize);
    const uint32_t scratch7 = gpu_rd(&regs, kBiosScratch0 + 7);
    klog("[windfall] function %u ASIC_Init %s (result %d) in %llu ms: %u tables, %u problems; "
         "CONFIG_MEMSIZE=0x%08x (%u MiB) GRBM_STATUS=0x%08x BIOS_SCRATCH_7=0x%08x%s\n", f.fn,
         result ? "failed" : "finished", result, (unsigned long long)(elapsed / 1000), atom::tables_run(ctx),
         atom::errors(ctx), memsize, memsize, gpu_rd(&regs, kGrbmStatus), scratch7,
         scratch7 & kAsicInitComplete ? " init-complete" : "");
    atom::destroy(ctx);
    kpi_IORegistryEntry_setPropU64(dev, "WindfallVRAMMiB", memsize, 32);
    kpi_IORegistryEntry_setPropU64(dev, "WindfallAsicInitResult", uint64_t(uint32_t(result)), 32);
    if (result || !memsize || memsize == 0xffffffffu) return;

    const pcie1::Bar *aperture = nullptr;
    for (unsigned i = 0; i < state->barCount; ++i) {
        const auto &bar = state->bars[i];
        if (bar.function == f.fn && bar.address && bar.prefetch && (!aperture || bar.size > aperture->size))
            aperture = &bar;
    }
    if (!aperture) return;
    const unsigned bad = vram_check(*aperture);
    klog("[windfall] function %u VRAM check through BAR%u: %s (%u of 1024 words wrong)\n", f.fn, aperture->index,
         bad ? "FAILED" : "ok", bad);
    kpi_IORegistryEntry_setPropU64(dev, "WindfallVRAMCheckErrors", bad, 32);
}

// Windfall's own tool posts a Navi card and starts it (windfall-amdgpu gfx-init): its registers are elsewhere, and its
// firmware takes seconds. Until then the service has no VRAM size.
bool navi(const Function &f) { // Pro W5500, RX 6700 XT, PRO W7700, RX 7600, RX 9070 and 9070 XT
    return f.id == 0x73411002u || f.id == 0x73df1002u || f.id == 0x74701002u || f.id == 0x74801002u || f.id == 0x75501002u;
}

// On Pectin the card is an IOGPU, as its V3D is, and WindowServer may use it. On Malum its own IOGPU drives
// WindowServer, so the card is an IOAccelerator; that class exists once IOGraphicsFamily is loaded.
bool host_has_iogpu(const State *state) { return state->host->name[0] == 'p'; }
bool accelerator_family(bool acceleratorOnly) {
    return !acceleratorOnly || !kpi_OSKextLoadKextWithIdentifier("com.apple.iokit.IOGraphicsFamily");
}

// An Nvidia card posts itself. windfall-nvidia starts its firmware, which takes about 90 MiB of the host window; the rest
// is for clients. RAM in pieces that large is there only this early, and it is never given back.
void probe_nvidia(State *state, Pci &pci, const Function &f, IOService *dev) {
    const pcie1::Bar *regs = nullptr, *vram = nullptr;
    for (unsigned i = 0; i < state->barCount; ++i) {
        const auto &bar = state->bars[i];
        if (bar.function != f.fn || !bar.address) continue;
        if (bar.index == 0) regs = &bar;
        if (bar.index == 1) vram = &bar;
    }
    // What became of the card, for ioreg: the kernel's log needs root and soon loses its first lines.
    const auto state_is = [&](const char *s) {
        kpi_IORegistryEntry_setPropStr(dev, "WindfallState", s);
        klog("[windfall] function %u: %s\n", f.fn, s);
    };
    if (!regs || !vram || regs->size != 16u << 20) return state_is("not the BARs of an Nvidia GPU");
    // One piece of 128 MiB isn't always there, even at boot (RTX A2000's first start, December 28, 2026).
    constexpr uint32_t kMostPieces = 64, kWantMiB = 256, kLeastMiB = 128;
    auto *pieces = static_cast<IOAddressRange *>(kpi_IOMallocData(kMostPieces * sizeof(IOAddressRange)));
    if (!pieces) return state_is("no memory");
    uint32_t mib = 0, count = 0, largest = 0;
    for (uint32_t size = 128; size >= 4 && count < kMostPieces;) {
        DeviceDmaRegion piece;
        if (mib + size > kWantMiB || !piece.alloc(size_t(size) << 20, 1u << 16)) {
            size /= 2;
            continue;
        }
        if (size > largest) largest = size;
        pieces[count++] = {piece.phys, piece.size_bytes};
        mib += size;
    }
    kpi_IORegistryEntry_setPropU64(dev, "WindfallHostMiB", mib, 32);
    kpi_IORegistryEntry_setPropU64(dev, "WindfallHostPieceMiB", largest, 32);
    if (mib < kLeastMiB) return state_is("less than 128 MiB of RAM for the card in pieces of 4 MiB or more");
    // Memory and bus mastering on, INTx off: nobody would answer an interrupt.
    cfg_wr(pci, f.fn, 0x04, (cfg_rd(pci, f.fn, 0x04) & 0xffffu) | 0x406u);
    const bool acceleratorOnly = !host_has_iogpu(state);
    klog("[windfall] function %u Nvidia GPU, VRAM window %llu MiB, host window %u MiB in %u pieces\n", f.fn,
         (unsigned long long)(vram->size >> 20), mib, count);
    if (!accelerator_family(acceleratorOnly)) return state_is("no IOGraphicsFamily");
    state_is("the service is next"); // without a service, making it failed
    publish_nvidia({.nub = dev,
                    .vramCpu = kWinCpu + (vram->address - kWinPci),
                    .vramBytes = vram->size,
                    .regsCpu = kWinCpu + (regs->address - kWinPci),
                    .regsBytes = uint32_t(regs->size),
                    .vramMiB = 0,
                    .device = uint16_t(f.id >> 16),
                    .revision = uint8_t(f.classRevision),
                    .subsystem = f.subsystem,
                    .rom = nullptr,
                    .romBytes = 0,
                    .hostPa = 0,
                    .hostBytes = uint64_t(mib) << 20,
                    .hostPieces = pieces,
                    .hostPieceCount = count,
                    .hostCtx = state->host,
                    .capsOff = host::caps_off(state->host),
                    .acceleratorOnly = acceleratorOnly});
}

void probe_display(State *state, Pci &pci, const Function &f, IOService *dev, uint64_t next) {
    uint32_t length = 0;
    uint32_t *rom = read_rom(pci, f, dev, next, &length);

    const pcie1::Bar *bar5 = nullptr;
    for (unsigned i = 0; i < state->barCount; ++i) {
        const auto &bar = state->bars[i];
        // AMD GCN: registers are the 256 KiB non-prefetchable BAR5.
        if (bar.function == f.fn && bar.address && !bar.prefetch && bar.size >= (256u << 10)) bar5 = &bar;
    }
    Regs regs;
    regs.size = bar5 ? uint32_t(bar5->size) : 0;
    if (bar5 && (f.id & 0xffff) == 0x1002 && regs.mmio.map(kWinCpu + (bar5->address - kWinPci), regs.size)) {
        const bool late = navi(f);
        const uint32_t memsize = late ? 0 : gpu_rd(&regs, kConfigMemsize);
        const uint32_t grbm = late ? 0 : gpu_rd(&regs, kGrbmStatus);
        const uint32_t scratch = late ? 0 : gpu_rd(&regs, kBiosScratch0);
        klog("[windfall] function %u MMIO BAR%u: CONFIG_MEMSIZE=0x%08x (%u MiB) GRBM_STATUS=0x%08x "
             "BIOS_SCRATCH_0=0x%08x\n", f.fn, bar5->index, memsize, memsize, grbm, scratch);
        kpi_IORegistryEntry_setPropU64(dev, "WindfallVRAMMiB", memsize, 32);
        kpi_IORegistryEntry_setPropU64(dev, "WindfallGRBMStatus", grbm, 32);
        // amdgpu_device_need_post(): a posted ASIC reports its memory size.
        uint32_t post = !late;
        if (post) kpi_PE_parse_boot_argn("windfall_post", &post, sizeof post);
        if ((!memsize || memsize == 0xffffffffu) && rom && post)
            post_amd(state, f, dev, regs, reinterpret_cast<const uint8_t *>(rom), length);
        else if (!post && !late)
            klog("[windfall] function %u ASIC_Init skipped (windfall_post=0)\n", f.fn);
        // A posted card gets the compute service (windfall_accel.cpp).
        const uint32_t posted = late ? 0 : gpu_rd(&regs, kConfigMemsize);
        const pcie1::Bar *vram = nullptr;
        for (unsigned i = 0; i < state->barCount; ++i) {
            const auto &bar = state->bars[i];
            if (bar.function == f.fn && bar.address && bar.prefetch && (!vram || bar.size > vram->size)) vram = &bar;
        }
        const bool acceleratorOnly = !host_has_iogpu(state);
        if (accelerator_family(acceleratorOnly) && vram && (late || (posted && posted != 0xffffffffu)))
            windfall::publish({.nub = dev,
                               .vramCpu = kWinCpu + (vram->address - kWinPci),
                               .vramBytes = vram->size,
                               .regsCpu = kWinCpu + (bar5->address - kWinPci),
                               .regsBytes = regs.size,
                               .vramMiB = posted,
                               .device = uint16_t(f.id >> 16),
                               .revision = uint8_t(f.classRevision),
                               .subsystem = f.subsystem,
                               .rom = nullptr,
                               .romBytes = 0,
                               .hostPa = 0,
                               .hostBytes = 0,
                               .hostCtx = state->host,
                               .capsOff = host::caps_off(state->host),
                               .acceleratorOnly = acceleratorOnly});
    }
    if (rom) kpi_IOFreeData(rom, length);
}
} // namespace

void start(const addon_host *host) noexcept {
    uint32_t wanted = 1;
    kpi_PE_parse_boot_argn("windfall", &wanted, sizeof wanted);
    if (!wanted) return klog("[windfall] off (windfall=0)\n");
    Pci pci;
    MmioRegion &rc = pci.rc;
    if (!rc.map(kRcBase, 0x10000)) return;
    if ((rc.rd32(kMiscStatus) & kLinkUp) != kLinkUp) return klog("[windfall] no PCIe1 link: no card\n");
    const uint32_t port = cfg_rd(pci, 0, 0x00);
    if (!cross_switch(pci)) return klog("[windfall] nothing answers behind the switch 0x%08x\n", port);
    const bool behind = pci.bus != 1;
    if (behind) klog("[windfall] PCIe1 switch 0x%08x, the card is on bus %u\n", port, pci.bus);
    const uint32_t id0 = cfg_rd(pci, 0, 0x00);
    // The host's own NVMe drive, and anything else that is not a GPU for us, stays as it is.
    const bool nvidia = (id0 & 0xffff) == kNvidia;
    if ((!nvidia && (id0 & 0xffff) != kAmd) || cfg_rd(pci, 0, 0x08) >> 24 != 0x03)
        return klog("[windfall] PCIe1 device 0x%08x is not an AMD or Nvidia GPU\n", id0);
    const uint32_t status = rc.rd32(kLinkStatus) >> 16;
    const uint8_t link_gen = status & 15, link_width = (status >> 4) & 63;

    // Published nubs keep the state alive.
    auto *state = static_cast<State *>(kpi_IOMallocData(sizeof(State)));
    if (!state) return;
    mem_zero(state, sizeof(State));
    state->host = host;

    const bool multi = (cfg_rd(pci, 0, 0x0C) >> 16) & 0x80u;
    for (uint8_t fn = 0; fn < (multi ? kMaxFunctions : 1u); ++fn) {
        const uint32_t id = cfg_rd(pci, fn, 0x00);
        if (!present(id)) continue;
        // Header type 0 only; a switch or bridge behind the port is not handled yet.
        if (((cfg_rd(pci, fn, 0x0C) >> 16) & 0x7Fu) != 0) {
            klog("[windfall] PCIe1 function %u id=0x%08x is a bridge; skipped\n", fn, id);
            continue;
        }
        // Decode off while sizing.
        cfg_wr(pci, fn, 0x04, cfg_rd(pci, fn, 0x04) & ~0x7u & 0xFFFFu);
        auto &f = state->functions[state->count++];
        f = {fn, id, cfg_rd(pci, fn, 0x08), cfg_rd(pci, fn, 0x2C), nullptr};
        if (!fn && (navi(f) || (id & 0xffff) == kNvidia)) grow_vram_bar(pci, (id & 0xffff) == kNvidia ? 1 : 0);
        size_bars(state, pci, fn);
    }
    if (!state->count) return;

    open_window(rc);
    // Open the root port's non-prefetchable window over all of window 0 and
    // leave its prefetchable window closed; prefetchable BARs use it too.
    rc.wr32(0x20, pcie1::bridge_memory_window(kWinPci, kWinLimit));
    rc.wr32(0x24, 0x0000FFF0u);
    rc.wr32(0x28, 0);
    rc.wr32(0x2C, 0);

    const uint64_t limit = behind ? kWinLimit - kSwitchTop : kWinLimit;
    if (behind) open_switch(pci, limit);
    const uint64_t end = pcie1::assign_bars(state->bars, state->barCount, kWinPci, limit);
    if (!end && state->barCount) klog("[windfall] PCIe1 BARs do not fit in the 2 GiB window\n");
    write_bars(state, pci);

    for (unsigned i = 0; i < state->count; ++i) {
        auto &f = state->functions[i];
        // Memory decode. Bus mastering only for an AMD GPU, whose accelerator gives it host
        // memory through its GART (WindfallAccelerator HOSTALLOC), and for the card's HD Audio
        // function, which reads the samples from there. probe_nvidia() turns it on for an Nvidia GPU.
        const uint32_t classCode = f.classRevision >> 16;
        const bool master = classCode == 0x0403 || ((f.id & 0xFFFFu) == 0x1002u && classCode >> 8 == 0x03);
        if (end) cfg_wr(pci, f.fn, 0x04, (cfg_rd(pci, f.fn, 0x04) & 0xFFFFu & ~0x7u) | (master ? 0x6u : 0x2u));
        for (unsigned b = 0; b < state->barCount; ++b) {
            const auto &bar = state->bars[b];
            if (bar.function == f.fn && bar.address)
                klog("[windfall] PCIe1 function %u BAR%u pci=0x%llx cpu=0x%llx size=0x%llx%s%s\n", f.fn, bar.index,
                     (unsigned long long)bar.address, (unsigned long long)(kWinCpu + bar.address - kWinPci),
                     (unsigned long long)bar.size, bar.wide ? " 64-bit" : "", bar.prefetch ? " prefetch" : "");
        }
        f.service = publish(state, f, link_gen, link_width);
        if (f.service && end && (f.classRevision >> 24) == 0x03) {
            if (nvidia) probe_nvidia(state, pci, f, f.service);
            else probe_display(state, pci, f, f.service, end);
        }
        klog("[windfall] PCIe1 function %u id=0x%08x class=0x%06x Gen%u x%u %s\n", f.fn, f.id, f.classRevision >> 8,
             link_gen, link_width, f.service ? "published" : "not published");
    }
}

} // namespace windfall

// The slot's entry (addon_slot.h).
extern "C" __attribute__((visibility("default"))) void windfall_start(const addon_host *host) { windfall::start(host); }

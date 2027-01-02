// SPDX-License-Identifier: MIT
#pragma once
// The card as a PCI device in the registry, for the hosts whose card IOPCIFamily doesn't know: the Pi 5 (pcie1.cpp) and
// the Ampere Altra (../altra/card.cpp). Each includes this once, after its own cpu_address().
#include "addon_slot.h"
#include "pcie_bars.hpp"
#include "windfall_accel.hpp"

namespace windfall {
namespace {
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
// A module has no writable data, so the state lives on the heap and the
// cloned method table's unused type slot points back to it.
State *owner(const void *self) {
    const auto *methods = *static_cast<const uint64_t *const *>(self);
    return reinterpret_cast<State *>(methods[-1]);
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
        auto *md = kpi_IOMemoryDescriptor_withPhysicalAddress(cpu_address(bar.address), bar.size,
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
        num("cpu-address", cpu_address(bar.address));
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

// Windfall's own tool posts a Navi card and starts it (windfall-amdgpu gfx-init): its registers are elsewhere, and its
// firmware takes seconds. Until then the service has no VRAM size.
bool navi(const Function &f) { // Pro W5500, RX 6700 XT, PRO W7700, RX 7600, RX 9070 and 9070 XT
    return f.id == 0x73411002u || f.id == 0x73df1002u || f.id == 0x74701002u || f.id == 0x74801002u || f.id == 0x75501002u;
}
} // namespace
} // namespace windfall

// SPDX-License-Identifier: MIT
// How windfall-nvidia opens a card that is silent since the Mac slept: nvidia/kext_bus.hpp against a made-up IOKit.
// The mock defines the IOKit entry points itself. Keep the client wrappers from renaming them on macOS.
#define WF_HELPER_SERVER
#include "malum_iokit.h"
#include "kext_bus.hpp"

#include <vector>

namespace {
constexpr uint64_t kRegs = 16 << 20;
std::vector<uint32_t> registers(kRegs / 4, 0xffffffff);
bool refuses;
std::vector<uint64_t> resets;
int failures;

void check(bool good, const char *what) {
    printf("%s: %s\n", good ? "PASS" : "FAILED", what);
    failures += !good;
}
}

extern "C" {
CFMutableDictionaryRef IOServiceMatching(const char *) { return nullptr; }
CFMutableDictionaryRef IOServiceNameMatching(const char *) { return nullptr; }
io_service_t IOServiceGetMatchingService(mach_port_t, CFDictionaryRef) { return 1; }
kern_return_t IOServiceOpen(io_service_t, task_port_t, uint32_t, io_connect_t *connect) { return *connect = 2, KERN_SUCCESS; }
kern_return_t IOServiceClose(io_connect_t) { return KERN_SUCCESS; }
kern_return_t IOObjectRelease(io_object_t) { return KERN_SUCCESS; }
kern_return_t IOConnectCallScalarMethod(io_connect_t, uint32_t selector, const uint64_t *in, uint32_t, uint64_t *out, uint32_t *) {
    if (selector == WF_SEL_RESET) return resets.push_back(in[0]), refuses ? kIOReturnNotReady : KERN_SUCCESS;
    if (selector != WF_SEL_IDS) return kIOReturnNotReady;
    const uint64_t ids[7] = {0x2571, 0xa1, 0x10de, 0x1611, 0, kRegs, 256 << 20}; // the driver remembers them
    for (int i = 0; i < 7; i++) out[i] = ids[i];
    return KERN_SUCCESS;
}
kern_return_t IOConnectCallMethod(io_connect_t, uint32_t, const uint64_t *, uint32_t, const void *, size_t, uint64_t *, uint32_t *, void *, size_t *) { return kIOReturnNotReady; }
kern_return_t IOConnectMapMemory64(io_connect_t, uint32_t, task_port_t, mach_vm_address_t *address, mach_vm_size_t *size, uint32_t) {
    *address = mach_vm_address_t(reinterpret_cast<uintptr_t>(registers.data())), *size = kRegs;
    return KERN_SUCCESS;
}
}

int main() {
    using namespace windfall::nvidia;
    const auto opens = [](bool starts, bool &replugged) {
        try {
            KextBus bus(starts);
            replugged = bus.replugged;
            return true;
        } catch (const Error &) {
            return false;
        }
    };
    bool replugged = false;
    check(opens(true, replugged) && replugged && resets == std::vector<uint64_t>{WF_RESET_REPLUG}, "a start has macOS look for a silent card anew");
    resets.clear();
    check(!opens(false, replugged) && resets.empty(), "other commands only say that it is silent");
    refuses = true;
    check(!opens(true, replugged) && resets.size() == 1, "a start fails if macOS can't look for it");
    return failures != 0;
}

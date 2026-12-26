// SPDX-License-Identifier: MIT
// The card on macOS, through the kernel's WindfallAccelerator (include/windfall_abi.h): it maps the registers for root, and
// its host window is memory that belongs to the card alone, so a firmware that is still running can't hurt anything else.
// The kernel turned the card's DMA on at boot. The includer declares IOKit (amdgpu/malum_iokit.h).
#pragma once
#include "gsp.hpp"
#include "windfall_abi.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <time.h>

namespace windfall::nvidia {

class KextBus final : public Bus {
public:
    KextBus() {
        const io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(WF_SERVICE_CLASS));
        if (!service) fail("the kernel has no " WF_SERVICE_CLASS ": was it made for this card?");
        const kern_return_t error = IOServiceOpen(service, mach_task_self(), 0, &connection_);
        IOObjectRelease(service);
        if (error != KERN_SUCCESS) fail("could not open " WF_SERVICE_CLASS " (0x%x)", unsigned(error));
        uint64_t ids[7] = {};
        uint32_t n = 7;
        if (IOConnectCallScalarMethod(connection_, WF_SEL_IDS, nullptr, 0, ids, &n) != KERN_SUCCESS) fail("the kernel doesn't tell which card it has");
        if (ids[5] < kRegisters) fail("the kernel has 0x%llx bytes of registers, not an Nvidia card's 16 MiB", (unsigned long long)ids[5]);
        regs_ = reinterpret_cast<volatile uint32_t *>(map(WF_MAP_REGS, kRegisters, "registers (as root?)"));
        // The card shows its PCI configuration among its registers.
        info.id = config(0);
        if ((info.id & 0xffff) != 0x10de || info.id >> 16 != ids[0]) fail("not an Nvidia card (ID %08x, the kernel has %04llx)", info.id, (unsigned long long)ids[0]);
        info.revision = uint8_t(config(8));
        info.subsystem = config(0x2c);
        info.bar0 = config(0x10) & ~15u;
        info.bar1 = uint64_t(config(0x18)) << 32 | (config(0x14) & ~15u);
        info.bar3 = uint64_t(config(0x20)) << 32 | (config(0x1c) & ~15u);
        // The bus number isn't there. The firmware only prints it.
        unsigned domain, bus = 1, device = 0, function = 0;
        if (const char *pci = getenv("WINDFALL_PCI"); pci && sscanf(pci, "%4x:%2x:%2x.%1u", &domain, &bus, &device, &function) != 4)
            fail("WINDFALL_PCI is not an address such as 0004:01:00.0");
        info.busDevFn = uint16_t(bus << 8 | device << 3 | function);
    }
    ~KextBus() override {
        if (connection_) IOServiceClose(connection_);
    }
    KextBus(const KextBus &) = delete;
    KextBus &operator=(const KextBus &) = delete;

    void allow_dma() {
        uint64_t window[2] = {};
        uint32_t n = 2;
        if (IOConnectCallScalarMethod(connection_, WF_SEL_HOST, nullptr, 0, window, &n) != KERN_SUCCESS || !window[1])
            fail("the kernel has no host memory for the card");
        if (!(config(4) & 4)) fail("the kernel left the card's DMA off");
        window_ = reinterpret_cast<uint8_t *>(map(WF_MAP_HOST_WINDOW, window[1], "host memory"));
        address_ = window[0];
        size_ = window[1];
    }
    uint32_t rd32(uint32_t reg) override { return regs_[check(reg) / 4]; }
    void wr32(uint32_t reg, uint32_t value) override { regs_[check(reg) / 4] = value; }
    uint64_t now_us() override {
        timespec t;
        clock_gettime(CLOCK_MONOTONIC, &t);
        return uint64_t(t.tv_sec) * 1000000 + uint64_t(t.tv_nsec) / 1000;
    }
    void delay_us(uint32_t us) override {
        const timespec t{time_t(us / 1000000), long(us % 1000000) * 1000};
        nanosleep(&t, nullptr);
    }
    void barrier() override {
#ifdef __aarch64__
        __asm__ volatile("dsb sy" ::: "memory");
#else
        __sync_synchronize();
#endif
    }
    Memory alloc(size_t size) override {
        if (!window_) fail("no memory for the card yet");
        size = (size + 4095) & ~size_t(4095);
        if (size > size_ - used_) fail("the kernel's host memory for the card is full (0x%llx bytes)", (unsigned long long)size_);
        Memory m;
        m.cpu = window_ + used_;
        m.size = size;
        for (size_t i = 0; i < size; i += 4096) m.pages.push_back(address_ + used_ + i);
        used_ += size;
        memset(m.cpu, 0, size);
        return m;
    }
    void log(const std::string &line) override {
        printf("%s\n", line.c_str());
        fflush(stdout);
    }
    PciInfo info{};

private:
    static constexpr uint64_t kRegisters = 16 << 20;
    static uint32_t check(uint32_t reg) {
        if (reg & 3 || reg >= kRegisters) fail("register 0x%x is outside of BAR0", reg);
        return reg;
    }
    uint32_t config(uint32_t at) { return rd32(0x88000 + at); }
    mach_vm_address_t map(uint32_t type, uint64_t want, const char *what) {
        mach_vm_address_t address = 0;
        mach_vm_size_t size = 0;
        const kern_return_t error = IOConnectMapMemory64(connection_, type, mach_task_self(), &address, &size, kIOMapAnywhere);
        if (error != KERN_SUCCESS || size < want) fail("could not map the %s (0x%x)", what, unsigned(error));
        return address;
    }

    io_connect_t connection_ = 0;
    volatile uint32_t *regs_ = nullptr;
    uint8_t *window_ = nullptr;
    uint64_t address_ = 0, size_ = 0, used_ = 0;
};

} // namespace windfall::nvidia

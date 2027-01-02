// SPDX-License-Identifier: MIT
// The card on macOS, through the kernel's WindfallAccelerator (include/windfall_abi.h), which maps its registers for root and its
// VRAM for everybody. The includer declares IOKit (amdgpu/malum_iokit.h).
#pragma once
#include "share.hpp"
#include "../include/windfall_intel.h"
#include "../include/windfall_service.h"

#include <time.h>

namespace windfall::intel {

class KextBus : public Bus {
public:
    KextBus() {
        const io_service_t service = wf_find_accelerator();
        if (!service) fail("the kernel has no " WF_SERVICE_CLASS ": was it made for this card?");
        const kern_return_t error = IOServiceOpen(service, mach_task_self(), 0, &connection_);
        IOObjectRelease(service);
        if (error != KERN_SUCCESS) fail("could not open " WF_SERVICE_CLASS " (0x%x)", unsigned(error));
        uint64_t ids[7] = {};
        uint32_t n = 7;
        if (IOConnectCallScalarMethod(connection_, WF_SEL_IDS, nullptr, 0, ids, &n) != KERN_SUCCESS) fail("the kernel doesn't tell which card it has");
        id = uint16_t(ids[0]), revision = uint8_t(ids[1]);
        if (!is_battlemage(id)) fail("the kernel's card is not a Battlemage (%04x)", id);
        if (ids[5] < kRegisters) fail("the kernel has 0x%llx bytes of registers, not a Battlemage's 16 MiB", (unsigned long long)ids[5]);
        vramSize_ = ids[6];
        regs_ = reinterpret_cast<volatile uint32_t *>(map(WF_MAP_REGS, kRegisters, "registers (as root?)"));
        vram_ = reinterpret_cast<volatile uint32_t *>(map(WF_MAP_VRAM, vramSize_, "window into VRAM"));
    }
    ~KextBus() override {
        if (connection_) IOServiceClose(connection_);
    }
    KextBus(const KextBus &) = delete;

    uint32_t rd32(uint32_t reg) override { return regs_[check(reg) / 4]; }
    void wr32(uint32_t reg, uint32_t value) override {
        barrier(); // what went to VRAM before, which is write-combined
        regs_[check(reg) / 4] = value;
    }
    void wr64(uint32_t reg, uint64_t value) override {
        if (reg & 7) fail("register 0x%x isn't aligned", reg);
        *reinterpret_cast<volatile uint64_t *>(regs_ + check(reg) / 4) = value;
    }
    uint32_t vram32(uint64_t at) override {
        barrier();
        return vram_[check_vram(at) / 4];
    }
    void set_vram32(uint64_t at, uint32_t value) override { vram_[check_vram(at) / 4] = value; }
    uint64_t now_us() override {
        timespec t;
        clock_gettime(CLOCK_MONOTONIC, &t);
        return uint64_t(t.tv_sec) * 1000000 + uint64_t(t.tv_nsec) / 1000;
    }
    void delay_us(uint32_t us) override {
        const timespec t{time_t(us / 1000000), long(us % 1000000) * 1000};
        nanosleep(&t, nullptr);
    }
    uint64_t vram_size() const { return vramSize_; }

    HostWindow host() { // none if the kernel has none, or one in pieces
        uint64_t at[3] = {};
        uint32_t n = 2;
        HostWindow w;
        if (IOConnectCallScalarMethod(connection_, WF_SEL_HOST, nullptr, 0, at, &n) != KERN_SUCCESS || n != 2 || !at[1] || (at[0] | at[1]) & 0xfff) return w;
        mach_vm_address_t address = 0;
        mach_vm_size_t size = 0;
        if (IOConnectMapMemory64(connection_, WF_MAP_HOST_WINDOW, mach_task_self(), &address, &size, kIOMapAnywhere) != KERN_SUCCESS || size < 4096) return w;
        w.address = at[0], w.bytes = at[1], w.cpu = reinterpret_cast<volatile uint32_t *>(address);
        return w;
    }
    void hand_off(const Shared::Handoff &in) {
        const kern_return_t error = IOConnectCallScalarMethod(connection_, WF_SEL_HANDOFF, in.data(), uint32_t(in.size()), nullptr, nullptr);
        if (error != KERN_SUCCESS) fail("the kernel doesn't take the card (0x%x): is its Windfall new enough?", unsigned(error));
    }
    // Another context of this program got longer (Queue::through). Once the kernel has the card
    void push(uint32_t context) {
        const uint64_t in = context;
        uint64_t out = 0;
        kern_return_t error = KERN_SUCCESS;
        for (int tries = 0; tries < 10; tries++) { // busy: the GuC hasn't read what it got before
            uint32_t n = 1;
            if ((error = IOConnectCallScalarMethod(connection_, WF_SEL_PUSH, &in, 1, &out, &n)) == KERN_SUCCESS) return;
            delay_us(1000);
        }
        fail("the kernel doesn't take the copies (0x%x): is its Windfall new enough?", unsigned(error));
    }
    uint64_t caps() {
        uint64_t info[9] = {};
        uint32_t n = 9;
        return IOConnectCallScalarMethod(connection_, WF_SEL_INFO, nullptr, 0, info, &n) == KERN_SUCCESS && n == 9 ? info[8] : 0;
    }
    io_connect_t connection() const { return connection_; } // for displays/kernel_host.hpp
    bool allocate(uint64_t bytes, uint32_t flags, uint64_t &offset) {
        const uint64_t in[2] = {bytes, flags};
        uint32_t n = 1;
        return IOConnectCallScalarMethod(connection_, WF_SEL_ALLOC, in, 2, &offset, &n) == KERN_SUCCESS;
    }
    void release(uint64_t offset) { IOConnectCallScalarMethod(connection_, WF_SEL_FREE, &offset, 1, nullptr, nullptr); }
    // A finished frame in host memory, for the host's second screen (VGA). Width 0: no more
    bool second_screen(uint64_t handle, uint32_t width, uint32_t height, uint32_t pitch, uint64_t &held) {
        const uint64_t in[4] = {handle, width | uint64_t(height) << 32, pitch, 0};
        uint32_t n = 1;
        return IOConnectCallScalarMethod(connection_, WF_SEL_VGA, in, 4, &held, &n) == KERN_SUCCESS;
    }
    void take_back() { // programs get errors from here on
        Shared::Handoff none{};
        none[8] = WF_XE_CARD;
        hand_off(none);
    }
    bool runs() { return caps() & WF_CAP_INTEL; } // the kernel has the card's queue, so programs can use it
    uint16_t id = 0;
    uint8_t revision = 0;

private:
    static constexpr uint64_t kRegisters = 16 << 20;
    static void barrier() {
#ifdef __aarch64__
        __asm__ volatile("dsb sy" ::: "memory");
#endif
    }
    static uint32_t check(uint32_t reg) {
        if (reg & 3 || reg >= kRegisters) fail("register 0x%x is outside of BAR0", reg);
        return reg;
    }
    uint64_t check_vram(uint64_t at) const {
        if (at & 3 || at >= vramSize_) fail("VRAM address 0x%llx isn't mapped", (unsigned long long)at);
        return at;
    }
    mach_vm_address_t map(uint32_t type, uint64_t want, const char *what) {
        mach_vm_address_t address = 0;
        mach_vm_size_t size = 0;
        const kern_return_t error = IOConnectMapMemory64(connection_, type, mach_task_self(), &address, &size, kIOMapAnywhere);
        if (error != KERN_SUCCESS || size < want) fail("could not map the %s (0x%x)", what, unsigned(error));
        return address;
    }
    io_connect_t connection_ = 0;
    volatile uint32_t *regs_ = nullptr, *vram_ = nullptr;
    uint64_t vramSize_ = 0;
};

} // namespace windfall::intel

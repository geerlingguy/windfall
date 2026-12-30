// SPDX-License-Identifier: MIT
// The card on macOS, through the kernel's WindfallAccelerator (include/windfall_abi.h): it maps the registers for root, and
// its host window is memory that belongs to the card alone, so a firmware that is still running can't hurt anything else.
// The kernel turned the card's DMA on at boot, or hosts/mac's driver extension when it opened the card. The includer declares IOKit (amdgpu/malum_iokit.h).
#pragma once
#include "gsp.hpp"
#include "windfall_service.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <time.h>

namespace windfall::nvidia {

class KextBus final : public Bus {
public:
    // `starts`: a card that is silent since the Mac slept is looked for anew by macOS, see `replugged`
    explicit KextBus(bool starts = false) {
        const io_service_t service = wf_find_accelerator();
        if (!service) fail("the kernel has no " WF_SERVICE_CLASS ": was it made for this card?");
        const kern_return_t error = IOServiceOpen(service, mach_task_self(), 0, &connection_);
        IOObjectRelease(service);
        if (error != KERN_SUCCESS) fail("could not open " WF_SERVICE_CLASS " (0x%x)", unsigned(error));
        uint64_t ids[7] = {};
        uint32_t n = 7;
        if (IOConnectCallScalarMethod(connection_, WF_SEL_IDS, nullptr, 0, ids, &n) != KERN_SUCCESS) fail("the kernel doesn't tell which card it has");
        if (ids[5] < kRegisters) fail("the kernel has 0x%llx bytes of registers, not an Nvidia card's 16 MiB", (unsigned long long)ids[5]);
        regs_ = reinterpret_cast<volatile uint32_t *>(map(WF_MAP_REGS, kRegisters, "registers (as root?)"));
        if (starts && rd32(0) == 0xffffffff && (replugged = replug())) return; // before anything needs an answer
        // The card shows its PCI configuration among its registers.
        configAt_ = identify(*this).config();
        info.id = config(0);
        if ((info.id & 0xffff) != 0x10de || info.id >> 16 != ids[0]) fail("not an Nvidia card (ID %08x, the kernel has %04llx)", info.id, (unsigned long long)ids[0]);
        vramSize_ = ids[6];
        info.revision = uint8_t(config(8));
        info.subsystem = config(0x2c);
        const uint32_t wide = (config(0x10) & 6) == 4 ? 4 : 0; // an address of 64 bits, as some Blackwell cards have it
        const auto address = [&](uint32_t at) { return uint64_t(config(at + 4)) << 32 | (config(at) & ~15u); };
        info.bar0 = wide ? address(0x10) : config(0x10) & ~15u;
        info.bar1 = address(0x14 + wide);
        info.bar3 = address(0x1c + wide);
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

    // 0: the kernel has the card's channels, so apps can use it. 1: it hasn't yet. 2: no Nvidia card. Not only for root
    static int state() {
        const io_service_t service = wf_find_accelerator();
        io_connect_t c = 0;
        if (!service) return 2;
        const kern_return_t error = IOServiceOpen(service, mach_task_self(), 0, &c);
        IOObjectRelease(service);
        if (error != KERN_SUCCESS) return 2;
        uint64_t ids[7] = {}, info[9] = {};
        uint32_t n = 7, m = 9;
        const bool card = IOConnectCallScalarMethod(c, WF_SEL_IDS, nullptr, 0, ids, &n) == KERN_SUCCESS && ids[5] == kRegisters;
        const bool runs = card && IOConnectCallScalarMethod(c, WF_SEL_INFO, nullptr, 0, info, &m) == KERN_SUCCESS && info[8] & WF_CAP_NVIDIA;
        IOServiceClose(c);
        return runs ? 0 : card ? 1 : 2;
    }

    void allow_dma() {
        uint64_t window[2] = {};
        uint32_t n = 2;
        if (IOConnectCallScalarMethod(connection_, WF_SEL_HOST, nullptr, 0, window, &n) != KERN_SUCCESS || !window[1])
            fail("the kernel has no host memory for the card");
        if (!(config(4) & 4)) fail("the kernel left the card's DMA off");
        uint64_t kernel[9] = {};
        n = 9;
        if (IOConnectCallScalarMethod(connection_, WF_SEL_INFO, nullptr, 0, kernel, &n) != KERN_SUCCESS || n < 9) fail("the kernel's Windfall is too old");
        caps_ = kernel[8];
        coherent_ = kernel[8] & WF_CAP_COHERENT;
        window_ = reinterpret_cast<uint8_t *>(map(WF_MAP_HOST_WINDOW, window[1], "host memory"));
        address_ = window[0];
        size_ = window[1];
        host_ = {window_, size_, {}};
        for (uint64_t at = 0; at < size_;) {
            uint64_t piece[2] = {};
            n = 2;
            if (IOConnectCallScalarMethod(connection_, WF_SEL_HOST, &at, 1, piece, &n) != KERN_SUCCESS) { // a host without pieces
                if (at) fail("the kernel doesn't say where all of its host memory is");
                piece[0] = address_, piece[1] = size_;
            }
            if (!piece[1] || piece[1] % 4096 || piece[1] > size_ - at) fail("the kernel's host memory has a piece of 0x%llx bytes", (unsigned long long)piece[1]);
            for (uint64_t i = 0; i < piece[1]; i += 4096) host_.pages.push_back(piece[0] + i);
            ends_.push_back(at += piece[1]);
        }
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
    // macOS maps RAM cacheable even where the kernel asks for write-combined.
    void sync([[maybe_unused]] const void *p, [[maybe_unused]] size_t size) override {
#ifdef __aarch64__
        if (coherent_) return;
        for (uintptr_t a = uintptr_t(p) & ~uintptr_t(63); a < uintptr_t(p) + size; a += 64) __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
        __asm__ volatile("dsb sy" ::: "memory");
#endif
    }
    Memory alloc(size_t size) override {
        if (!window_) fail("no memory for the card yet");
        size = (size + 4095) & ~size_t(4095);
        for (const uint64_t end : ends_) // what is small enough to have no gaps (gsp.hpp) goes behind one
            if (size <= kNoGaps && used_ < end && used_ + size > end) used_ = end;
        if (size > size_ - used_) fail("the kernel's host memory for the card is full (0x%llx bytes)", (unsigned long long)size_);
        Memory m;
        m.cpu = window_ + used_;
        m.size = size;
        for (size_t i = 0; i < size; i += 4096) m.pages.push_back(host_.address(used_ + i));
        used_ += size;
        memset(m.cpu, 0, size);
        sync(m.cpu, size);
        return m;
    }
    uint64_t bar1_size() override {
        if (!vram_) vram_ = reinterpret_cast<volatile uint32_t *>(map(WF_MAP_VRAM, vramSize_, "window into VRAM"));
        return vramSize_;
    }
    uint32_t bar1_rd32(uint64_t at) override {
        barrier(); // it is write-combined
        return vram_[at / 4];
    }
    void bar1_wr32(uint64_t at, uint32_t value) override { vram_[at / 4] = value; }

    uint64_t window() const { return address_; }
    uint8_t *window_cpu() const { return window_; }
    uint64_t window_size() const { return size_; }
    uint64_t window_used() const { return used_; }
    const Memory &window_memory() const { return host_; } // where each page of it is on the bus
    void hand_off(const uint64_t *in, uint32_t count) { // the channel, to the kernel; no memory is left for alloc() then
        size_ = used_;
        const kern_return_t error = IOConnectCallScalarMethod(connection_, WF_SEL_HANDOFF, in, count, nullptr, nullptr);
        if (error != KERN_SUCCESS) fail("the kernel doesn't take the card (0x%x): is its Windfall new enough?", unsigned(error));
    }
    // After hand_off() memory comes from the kernel, for any thread: WF_ALLOC_* flags
    bool allocate(uint64_t bytes, uint32_t flags, uint64_t &offset) {
        const uint64_t in[2] = {bytes, flags};
        uint32_t n = 1;
        return IOConnectCallScalarMethod(connection_, WF_SEL_ALLOC, in, 2, &offset, &n) == KERN_SUCCESS;
    }
    void release(uint64_t offset) { IOConnectCallScalarMethod(connection_, WF_SEL_FREE, &offset, 1, nullptr, nullptr); }
    // The host's display (windfall_abi.h: DISPLAY, SCREEN)
    void display(uint64_t what, uint64_t argument, const wf_display *monitor, uint64_t out[2]) {
        const uint64_t in[2] = {what, argument};
        uint32_t n = 2;
        const kern_return_t error = IOConnectCallMethod(connection_, WF_SEL_DISPLAY, in, 2, monitor, monitor ? sizeof *monitor : 0, out, &n, nullptr, nullptr);
        if (error != KERN_SUCCESS) fail("the kernel's display doesn't answer (%u: 0x%x)", unsigned(what), unsigned(error));
    }
    void screen(uint64_t glyph, uint64_t out[3]) {
        uint32_t n = 3;
        const kern_return_t error = IOConnectCallScalarMethod(connection_, WF_SEL_SCREEN, &glyph, 1, out, &n);
        if (error != KERN_SUCCESS) fail("the kernel doesn't say what to show (0x%x): is its Windfall new enough?", unsigned(error));
    }
    // The host's displays that can each have a monitor (WF_CAP_DISPLAYS): those only for the card, if it draws the desktop and
    // there are any, or else those with a picture in RAM
    struct Displays { uint32_t first, count; };
    Displays displays(bool drawn) {
        uint64_t out[2] = {};
        display(WF_DISPLAY_COUNT, 0, nullptr, out);
        const uint64_t first = drawn && out[0] > out[1] ? out[1] : 0;
        return {uint32_t(first), uint32_t(std::clamp<uint64_t>((first ? out[0] : out[1]) - first, 1, WF_DISPLAYS))};
    }
    uint64_t caps() const { return caps_; } // after allow_dma()
    // The host's own display (SCANOUT), for a mirror of it; how many of the 8 values came, or 0
    // With WF_CAP_DISPLAYS, of any one of its displays
    uint32_t scanout(uint64_t out[8], int display = -1) {
        const uint64_t in[2] = {WF_SCANOUT_VIEW, uint64_t(display)};
        uint32_t n = 8;
        return IOConnectCallScalarMethod(connection_, WF_SEL_SCANOUT, in, display < 0 ? 0 : 2, out, &n) == KERN_SUCCESS ? n : 0;
    }
    // The hidden buffer of one of the host's displays with a picture in RAM, to copy a frame into, and then to show it
    kern_return_t scanout_target(uint32_t display, uint64_t out[5]) {
        const uint64_t in[2] = {WF_SCANOUT_TARGET, display};
        uint32_t n = 5;
        const kern_return_t error = IOConnectCallScalarMethod(connection_, WF_SEL_SCANOUT, in, 2, out, &n);
        return error != KERN_SUCCESS || n == 5 ? error : kIOReturnUnsupported;
    }
    bool scanout_flip(uint32_t display, uint32_t index) {
        const uint64_t in[3] = {WF_SCANOUT_FLIP, index, display};
        uint64_t out[5];
        uint32_t n = 5;
        return IOConnectCallScalarMethod(connection_, WF_SEL_SCANOUT, in, 3, out, &n) == KERN_SUCCESS;
    }
    // Commands on a channel that this program gets with its first; and whether the one with that number has run
    uint64_t push(uint64_t entry) {
        const uint64_t zero = 0;
        uint64_t sequence = 0;
        uint32_t n = 1;
        kern_return_t error;
        for (int tries = 0; (error = IOConnectCallMethod(connection_, WF_SEL_PUSH, &zero, 1, &entry, sizeof entry, &sequence, &n, nullptr, nullptr)) != KERN_SUCCESS && tries < 10; tries++) delay_us(1000);
        if (error != KERN_SUCCESS) fail("the kernel doesn't take the copies (0x%x)", unsigned(error));
        return sequence;
    }
    bool done(uint64_t sequence) {
        const uint64_t in[2] = {sequence, 0};
        uint64_t last = 0;
        uint32_t n = 1;
        return IOConnectCallScalarMethod(connection_, WF_SEL_WAIT, in, 2, &last, &n) == KERN_SUCCESS;
    }
    void follow_pointer() { // the host tells the card about its pointer and its framebuffers from here on
        const uint64_t off[4] = {};
        const kern_return_t error = IOConnectCallScalarMethod(connection_, WF_SEL_MIRROR, off, 4, nullptr, nullptr);
        if (error != KERN_SUCCESS) fail("the kernel's pointer doesn't come to the card (0x%x)", unsigned(error));
    }
    bool reset() override { // hosts/mac's driver; the kernels of the other hosts don't
        uint64_t info[9] = {};
        uint32_t n = 9;
        if (IOConnectCallScalarMethod(connection_, WF_SEL_INFO, nullptr, 0, info, &n) == KERN_SUCCESS && !(info[8] & WF_CAP_RESET)) return false;
        const uint64_t how = WF_RESET_BUS; // INFO fails if the card went silent, and that is what a reset may help against
        const kern_return_t error = IOConnectCallScalarMethod(connection_, WF_SEL_RESET, &how, 1, nullptr, nullptr);
        if (error != KERN_SUCCESS) log("the card can't be reset (0x" + hex(unsigned(error)) + ")");
        return error == KERN_SUCCESS;
    }
    void log(const std::string &line) override {
        printf("%s\n", line.c_str());
        fflush(stdout);
    }
    PciInfo info{};
    bool replugged = false; // this connection leads nowhere, and the card comes back as a new one

private:
    static constexpr uint64_t kRegisters = 16 << 20, kNoGaps = 2 << 20;
    static std::string hex(unsigned v) {
        char text[12];
        snprintf(text, sizeof text, "%x", v);
        return text;
    }
    static uint32_t check(uint32_t reg) {
        if (reg & 3 || reg >= kRegisters) fail("register 0x%x is outside of BAR0", reg);
        return reg;
    }
    bool replug() {
        const uint64_t how = WF_RESET_REPLUG;
        const kern_return_t error = IOConnectCallScalarMethod(connection_, WF_SEL_RESET, &how, 1, nullptr, nullptr);
        if (error != KERN_SUCCESS) log("macOS can't look for the silent card anew (0x" + hex(unsigned(error)) + ")");
        return error == KERN_SUCCESS;
    }
    uint32_t config(uint32_t at) { return rd32(configAt_ + at); }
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
    uint32_t configAt_ = 0;
    uint8_t *window_ = nullptr;
    bool coherent_ = false;
    uint64_t caps_ = 0;
    uint64_t address_ = 0, size_ = 0, used_ = 0;
    Memory host_;                // the whole window
    std::vector<uint64_t> ends_; // of the pieces it is made of
};

} // namespace windfall::nvidia

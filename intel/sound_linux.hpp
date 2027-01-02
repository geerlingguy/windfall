// SPDX-License-Identifier: MIT
// A tone through the card's HD Audio function on Linux, to test amdgpu/hda.hpp there. The function needs its memory decode and bus
// mastering on, and no IOMMU that translates: the sound is in a huge page, at its physical address.
#pragma once
#include "xe2.hpp"
#include "../amdgpu/hda.hpp"

#include <cinttypes>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <string>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

namespace windfall::intel {

class Tone {
public:
    Tone() {
        const char *pci = getenv("WINDFALL_SOUND_PCI");
        if (!pci || strlen(pci) != 12 || strchr(pci, '/')) fail("set WINDFALL_SOUND_PCI to the address of the card's HD Audio function");
        const int fd = open((std::string("/sys/bus/pci/devices/") + pci + "/resource0").c_str(), O_RDWR | O_SYNC | O_CLOEXEC);
        regs_ = fd < 0 ? MAP_FAILED : mmap(nullptr, kRegs, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (fd >= 0) close(fd);
        if (regs_ == MAP_FAILED) fail("can't map the registers of %s", pci);
        ram_ = mmap(nullptr, kPage, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB | MAP_LOCKED | 21 << MAP_HUGE_SHIFT, -1, 0);
        if (ram_ == MAP_FAILED) fail("no huge page of 2 MiB (echo 4 > /sys/kernel/mm/hugepages/hugepages-2048kB/nr_hugepages)");
        memset(ram_, 0, kPage);
        const uint64_t small = uint64_t(sysconf(_SC_PAGESIZE));
        uint64_t entry = 0;
        const int map = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
        const bool read = map >= 0 && pread(map, &entry, 8, off_t(uintptr_t(ram_) / small * 8)) == 8;
        if (map >= 0) close(map);
        const uint64_t at = (entry & ((1ull << 55) - 1)) * small;
        if (!read || !(entry >> 63) || !at || at % kPage) fail("the kernel doesn't tell where the huge page is");
        hda_ = std::make_unique<Hda>(HdaBus{static_cast<volatile uint8_t *>(regs_), static_cast<volatile uint8_t *>(ram_), at, [](uint32_t us) { usleep(us); }, [](const volatile void *p, uint32_t n) {
            (void)p, (void)n;
#ifdef __aarch64__
            for (uintptr_t a = uintptr_t(p) & ~uintptr_t(63); a < uintptr_t(p) + n; a += 64) __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
            __asm__ volatile("dsb sy" ::: "memory");
#endif
        }});
    }
    ~Tone() {
        if (runs_) hda_->stop();
        hda_.reset();
        if (regs_ && regs_ != MAP_FAILED) *reinterpret_cast<volatile uint32_t *>(static_cast<volatile uint8_t *>(regs_) + 8) = 0; // reset: nothing reads the page any more
        usleep(1000);
        munmap(ram_, kPage), munmap(regs_, kRegs);
    }
    Tone(const Tone &) = delete;
    // sounds: as Display::sounds() gives them
    void start(const std::string &sounds) {
        if (!hda_->open()) return;
        const int output = hda_->monitor();
        if (output < 0) return void(printf("the codec sees no monitor\n"));
        unsigned pin = 0, dp = 0;
        bool found = false;
        for (const char *s = sounds.c_str(); *s && !found; s = strchr(s, '\n') + 1) found = sscanf(s, "%u %u", &pin, &dp) == 2 && pin == hda_->pin(output);
        printf("the codec has a monitor on node %u, %s\n", hda_->pin(output), !found ? "which is NOT one of ours" : dp ? "over DisplayPort" : "over HDMI");
        for (uint32_t i = 0; i < Hda::kFrames; i++) { // 439 Hz, whole waves
            const int16_t v = int16_t(6000 * std::sin(2 * M_PI * 150 * i / Hda::kFrames));
            hda_->ring()[i * 2] = v;
            hda_->ring()[i * 2 + 1] = v;
        }
        runs_ = found && hda_->start(output, dp);
        last_ = runs_ ? hda_->position() : 0;
        begin_ = now();
        for (const double until = begin_ + 1; runs_ && now() < until; usleep(20000)) { // its clock
            const uint32_t p = hda_->position();
            frames_ += (p - last_) % Hda::kFrames, last_ = p;
        }
        rate_ = double(frames_) / (now() - begin_);
        printf("it plays %.0f frames a second\n", rate_);
    }
    bool end() {
        if (runs_) hda_->keep();
        const bool good = runs_ && !hda_->lost() && std::fabs(rate_ - Hda::kRate) < Hda::kRate * 0.03;
        printf("%s: sound\n", good ? "PASS" : "FAIL");
        return good;
    }

private:
    static constexpr size_t kRegs = 16384, kPage = 2 << 20;
    static double now() {
        timespec t;
        clock_gettime(CLOCK_MONOTONIC, &t);
        return double(t.tv_sec) + double(t.tv_nsec) / 1e9;
    }
    void *regs_ = nullptr, *ram_ = nullptr;
    std::unique_ptr<Hda> hda_;
    bool runs_ = false;
    uint32_t last_ = 0;
    uint64_t frames_ = 0;
    double begin_ = 0, rate_ = 0;
};

} // namespace windfall::intel

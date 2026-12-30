// SPDX-License-Identifier: MIT
// windfall-nvidia: brings up an Nvidia GA10x card (RTX 3060 first) or GB20x card (Blackwell, not yet tried on a real one) without a
// driver, on Linux, or on macOS (Malum) with Windfall's kernel part.
// Usage: WINDFALL_PCI=DDDD:BB:DD.F windfall-nvidia COMMAND
//   identify              the chip, its VRAM and whether firmware is loaded; only reads
//   save-rom FILE         the VBIOS from the card's flash; only reads
//   check ROM FWDIR       offline, no card: takes the VBIOS and the firmware files apart. ROM - is for Blackwell, which needs no VBIOS
//   start FWDIR [--hold SECONDS] [--logs DIR]
//                         starts the GSP firmware, prints what it says about the card, and stops it again
//   compute FWDIR [--hold SECONDS] [--logs DIR]
//                         the same, and in between runs compute shaders and Metal kernels and checks their results
//   video-test FWDIR [--logs DIR] [STREAM.h264|STREAM.hevc ...]
//                         decodes the streams, each to STREAM.yuv, then encodes and decodes pictures of its own;
//                         --logs also keeps what it encoded
//   serve FWDIR [--logs DIR] [--clocks max|auto] [--monitor hdmi|dp|any|none] [--mode WIDTHxHEIGHT[@HZ]]
//                         macOS: starts the firmware and gives the card to the kernel, for Metal, until Ctrl-C or SIGTERM.
//                         Linux: gives it to programs under renderer/test/nvidia_kernel.c instead.
//                         --clocks max keeps the card in its fastest state; auto, the default, leaves that to the firmware,
//                         except while video or the frames of `desktop` keep the card's engines busy
//                         --monitor (macOS) also shows the desktop on the card's HDMI, DisplayPort, or whichever has a monitor
//                         On a stock Mac that monitor is black until `desktop` runs; --mode picks its mode, or it is the first that fits
//   desktop [--fps N] [--seconds N] [--left yes] [--only yes] [--copy gpu|cpu]
//                         a stock Mac, beside `serve --monitor`: a second display of the Mac's on that monitor, until Ctrl-C
//                         --only yes: the Mac's own displays are off meanwhile
//   monitor [--seconds N] beside `serve`, no root needed: the card's power, temperature and clocks, a line each second until Ctrl-C, and
//                         then the average and the highest power
// On macOS WINDFALL_PCI can be left out. On Linux start, compute and serve need WINDFALL_HUGE: a directory with a hugetlbfs of 2 MiB pages, about
// 90 MiB free and for serve twice that (test-linux.sh makes one).
#include "compute.hpp"
#include "gsp.hpp"
#include "host_monitors.hpp"
#include "mirror.hpp"
#include "screen.hpp"
#include "screens.hpp"
#include "sensors.hpp"
#include "shared_test.hpp"
#include "video_service.hpp"
#include "video_test.hpp"
#include "../video/protocol.hpp"

#include <algorithm>
#include <cerrno>
#include <cinttypes>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#ifdef __linux__
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#elif defined(WINDFALL_MALUM)
#include <fcntl.h>
#include <pwd.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <unistd.h>

#include "malum_iokit.h"
#include "kext_bus.hpp"
#include "windfall_ahead.h"
#include "windfall_desktop.h"
#endif
#ifdef WINDFALL_MAC
#include "mac_screen.hpp"
[[maybe_unused]] constexpr bool kStockMac = true;
#else
[[maybe_unused]] constexpr bool kStockMac = false;
#endif
#if defined(WINDFALL_MAC) || defined(WINDFALL_PI5)
[[maybe_unused]] constexpr bool kFrameClocks = true; // the firmware is slow to raise the clocks for a program that draws
#else
[[maybe_unused]] constexpr bool kFrameClocks = false;
#endif

using namespace windfall::nvidia;

namespace {

std::vector<uint8_t> read_file(const std::string &path) {
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) fail("%s: %s", path.c_str(), strerror(errno));
    std::vector<uint8_t> b;
    uint8_t buffer[65536];
    for (size_t n; (n = fread(buffer, 1, sizeof buffer, f)) > 0;) b.insert(b.end(), buffer, buffer + n);
    fclose(f);
    return b;
}
void write_file(const std::string &path, const void *data, size_t size) {
    FILE *f = fopen(path.c_str(), "wb");
    if (!f) fail("%s: %s", path.c_str(), strerror(errno));
    const bool written = fwrite(data, 1, size, f) == size;
    if (fclose(f) || !written) fail("%s: could not write it", path.c_str());
}
Firmware read_firmware(const std::string &dir, Generation g) {
    const auto file = [&](const char *name) { return read_file(dir + "/" + name + "-570.144.bin"); };
    if (g == Generation::Blackwell) return {file("gsp"), file("gb202/bootloader"), {}, {}, file("gb202/fmc")};
    return {file("gsp"), file("bootloader"), file("booter_load"), file("booter_unload"), {}};
}
void print_ucode(const Ucode &u) {
    printf("%-14s code 0x%x, data 0x%x, engine 0x%x, id %u, fuse versions 0x%x, %zu signatures\n", u.name.c_str(), u.imemSize, u.dmemSize,
           u.engine, u.id, u.fuseVersion, u.signatures.size() / u.signatureSize);
}
int check_files(const char *rom, const char *dir) {
    const auto gsp = [](const Firmware &fw, Generation g) {
        printf("gsp.bin: image 0x%zx bytes, signature 0x%zx\n", elf_section(fw.gsp, ".fwimage").second, elf_section(fw.gsp, firmware_signature(g)).second);
    };
    if (!strcmp(rom, "-")) {
        const Firmware fw = read_firmware(dir, Generation::Blackwell);
        const Fmc f = fmc_from_file(fw.fmc);
        printf("fmc.bin: image 0x%zx bytes, hash %zu, public key %zu, signature %zu\n", f.image.size(), f.hash.size(), f.publicKey.size(), f.signature.size());
        gsp(fw, Generation::Blackwell);
        return 0;
    }
    const auto b = read_file(rom);
    const Firmware fw = read_firmware(dir, Generation::Ampere);
    print_ucode(fwsec_from_rom(b, Fwsec::Frts, {0, 1 << 20}));
    print_ucode(fwsec_from_rom(b, Fwsec::Sb, {}));
    print_ucode(booter_from_file(fw.booterLoad, "booter_load"));
    print_ucode(booter_from_file(fw.booterUnload, "booter_unload"));
    gsp(fw, Generation::Ampere);
    return 0;
}

#if defined(__linux__) || defined(WINDFALL_MALUM)
volatile sig_atomic_t interrupted;
#endif

#ifdef __linux__
class SysfsBus final : public Bus {
public:
    SysfsBus() {
        const char *pci = getenv("WINDFALL_PCI");
        unsigned domain, bus, device, function;
        int used = 0;
        if (!pci || sscanf(pci, "%4x:%2x:%2x.%1u%n", &domain, &bus, &device, &function, &used) != 4 || pci[used])
            fail("set WINDFALL_PCI to the card's address, such as 0004:03:00.0");
        dir_ = std::string("/sys/bus/pci/devices/") + pci + "/";
        info.busDevFn = uint16_t(bus << 8 | device << 3 | function);
        config_ = open((dir_ + "config").c_str(), O_RDWR | O_CLOEXEC);
        if (config_ < 0) fail("%sconfig: %s", dir_.c_str(), strerror(errno));
        info.id = config32(0);
        info.revision = uint8_t(config32(8));
        info.subsystem = config32(0x2c);
        if ((info.id & 0xffff) != 0x10de) fail("%s is not an Nvidia card (ID %08x)", pci, info.id);
        char link[256];
        const ssize_t n = readlink((dir_ + "driver").c_str(), link, sizeof link - 1);
        if (n > 0) fail("%s has a driver (%s). Unbind it first", pci, std::string(link, size_t(n)).c_str());
        FILE *f = fopen((dir_ + "resource").c_str(), "r");
        uint64_t bars[5][3] = {};
        for (auto &b : bars)
            if (!f || fscanf(f, "%" SCNx64 " %" SCNx64 " %" SCNx64, &b[0], &b[1], &b[2]) != 3) fail("could not read %sresource", dir_.c_str());
        fclose(f);
        const uint32_t wide = bars[0][2] & 0x100000 ? 1 : 0; // IORESOURCE_MEM_64: the registers take two, as on some Blackwell cards
        vramBar_ = 1 + wide;
        info.bar0 = bars[0][0], info.bar1 = bars[vramBar_][0], info.bar3 = bars[3 + wide][0];
        regsSize_ = bars[0][1] - bars[0][0] + 1;
        if (!info.bar0 || regsSize_ < 0x1000000) fail("BAR0 has 0x%" PRIx64 " bytes, want 16 MiB of registers", regsSize_);
        if (!(config32(4) & 2)) fail("memory access is off (echo 1 > %senable)", dir_.c_str());
        const int fd = open((dir_ + "resource0").c_str(), O_RDWR | O_SYNC | O_CLOEXEC);
        void *p = fd < 0 ? MAP_FAILED : mmap(nullptr, regsSize_, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) fail("%sresource0: %s", dir_.c_str(), strerror(errno));
        close(fd);
        regs_ = static_cast<volatile uint32_t *>(p);
        vramSize_ = bars[vramBar_][1] - bars[vramBar_][0] + 1;
    }
    // Lets the card reach host memory. The pages live in files, so if this program is killed they stay allocated,
    // and the card's firmware can't write into memory that belongs to something else by then.
    void allow_dma() {
        const char *huge = getenv("WINDFALL_HUGE");
        if (!huge) fail("set WINDFALL_HUGE to a directory with a hugetlbfs of 2 MiB pages");
        huge_ = huge;
        // An IOMMU that translates would need its own mappings (VFIO).
        if (FILE *f = fopen((dir_ + "iommu_group/type").c_str(), "r")) {
            char type[32] = {};
            if (fscanf(f, "%31s", type) != 1) type[0] = 0;
            fclose(f);
            if (strcmp(type, "identity")) fail("the IOMMU translates this card's addresses (%s). Boot Linux with iommu.passthrough=1", type);
        }
        // PCIe device control: no "no snoop", so that the CPU's caches are always asked
        uint8_t at = 0;
        for (uint8_t p = uint8_t(config32(0x34)) & 0xfc, i = 0; p && i < 48; i++, p = uint8_t(config32(p) >> 8) & 0xfc)
            if ((config32(p) & 0xff) == 0x10) at = p;
        if (!at) fail("no PCIe capability");
        config16(at + 8, uint16_t(config32(at + 8) & ~0x0800u));
        if (config32(at + 8) & 0x0800) fail("could not turn No Snoop off");
        dma_ = true;
        config16(4, uint16_t((config32(4) | 0x0404) & 0xffff)); // bus master on, interrupt line off
    }
    ~SysfsBus() override {
        if (dma_) {
            config16(4, uint16_t(config32(4) & 0xfffb)); // the card can't reach memory from here on
            config32(4);
            usleep(1000);
        }
        for (const auto &path : files_) unlink(path.c_str());
        if (regs_) munmap(const_cast<uint32_t *>(regs_), regsSize_);
        if (vram_) munmap(const_cast<uint32_t *>(vram_), vramSize_);
        close(config_);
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
        if (!dma_) fail("no memory for the card yet");
        size = (size + 4095) & ~size_t(4095);
        Memory m;
        if (size <= kHuge) { // within one huge page
            if (used_ + size > kHuge || !block_.cpu) block_ = map(kHuge), used_ = 0;
            m.cpu = block_.cpu + used_;
            m.pages.assign(block_.pages.begin() + long(used_ / 4096), block_.pages.begin() + long((used_ + size) / 4096));
            used_ += size;
        } else {
            m = map(size);
        }
        m.size = size;
        return m;
    }
    uint64_t bar1_size() override {
        if (vram_) return vramSize_;
        const std::string path = dir_ + "resource" + std::to_string(vramBar_);
        const int fd = open(path.c_str(), O_RDWR | O_SYNC | O_CLOEXEC);
        void *p = fd < 0 ? MAP_FAILED : mmap(nullptr, vramSize_, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        const int error = errno;
        if (fd >= 0) close(fd);
        if (p == MAP_FAILED) fail("%s: %s", path.c_str(), strerror(error));
        vram_ = static_cast<volatile uint32_t *>(p);
        return vramSize_;
    }
    uint32_t bar1_rd32(uint64_t at) override { return vram_[at / 4]; }
    void bar1_wr32(uint64_t at, uint32_t value) override { vram_[at / 4] = value; }
    void log(const std::string &line) override {
        printf("%s\n", line.c_str());
        fflush(stdout);
    }
    const std::string &directory() const { return dir_; }
    const std::string &last_file() const { return files_.back(); } // of an alloc() of more than 2 MiB
    PciInfo info;

private:
    static constexpr size_t kHuge = 2u << 20;
    uint32_t check(uint32_t reg) const {
        if (reg & 3 || reg >= regsSize_) fail("register 0x%x is outside of BAR0", reg);
        return reg;
    }
    uint32_t config32(uint32_t at) const {
        uint32_t v;
        if (pread(config_, &v, 4, at) != 4) fail("could not read config space at 0x%x (as root?)", at);
        return v;
    }
    void config16(uint32_t at, uint16_t v) const {
        if (pwrite(config_, &v, 2, at) != 2) fprintf(stderr, "could not write config space at 0x%x\n", at);
    }
    Memory map(size_t size) {
        size = (size + kHuge - 1) & ~(kHuge - 1);
        const std::string path = huge_ + "/windfall-nvidia." + std::to_string(files_.size());
        const int fd = open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0 && errno == EEXIST)
            fail("%s is left from a start that was killed. Reset the card, then delete it", path.c_str());
        struct stat st {};
        if (fd < 0 || fstat(fd, &st)) fail("%s: %s", path.c_str(), strerror(errno));
        files_.push_back(path);
        if (st.st_blksize != long(kHuge)) fail("%s has pages of %ld bytes, want 2 MiB", huge_.c_str(), long(st.st_blksize));
        void *p = ftruncate(fd, long(size)) ? MAP_FAILED : mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        const int error = errno;
        close(fd);
        if (p == MAP_FAILED) fail("no huge pages for 0x%zx bytes: %s", size, strerror(error));
        Memory m;
        m.cpu = static_cast<uint8_t *>(p);
        m.size = size;
        memset(p, 0, size);
        const int map = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
        const uint64_t page = uint64_t(sysconf(_SC_PAGESIZE));
        for (size_t at = 0; at < size; at += kHuge) {
            uint64_t entry = 0;
            const auto index = off_t((reinterpret_cast<uintptr_t>(p) + at) / page * 8);
            if (map < 0 || pread(map, &entry, 8, index) != 8 || !(entry >> 63) || !(entry & ((1ull << 55) - 1)))
                fail("could not get a physical address (as root?)");
            const uint64_t physical = (entry & ((1ull << 55) - 1)) * page;
            if (physical & (kHuge - 1)) fail("the huge page at 0x%" PRIx64 " isn't aligned", physical);
            for (size_t i = 0; i < kHuge; i += 4096) m.pages.push_back(physical + i);
        }
        close(map);
        return m;
    }

    std::string dir_, huge_;
    int config_ = -1;
    bool dma_ = false;
    volatile uint32_t *regs_ = nullptr, *vram_ = nullptr;
    uint64_t regsSize_ = 0, vramSize_ = 0;
    uint32_t vramBar_ = 1;
    std::vector<std::string> files_;
    Memory block_;
    size_t used_ = 0;
};

using CardBus = SysfsBus;
#elif defined(WINDFALL_MALUM)
using CardBus = KextBus;
#endif

#if defined(__linux__) || defined(WINDFALL_MALUM)
int print_identity(CardBus &bus) {
    const Identity id = identify(bus);
    printf("PCI ID %04x:%04x rev %02x, subsystem %04x:%04x, BAR0 0x%" PRIx64 ", BAR1 0x%" PRIx64 "\n", bus.info.id & 0xffff, bus.info.id >> 16,
           bus.info.revision, bus.info.subsystem & 0xffff, bus.info.subsystem >> 16, bus.info.bar0, bus.info.bar1);
    printf("chip 0x%x (%s), boot register 0x%08x\n", id.chipset, id.name ? id.name : "neither a GA10x nor a GB20x", id.boot0);
    if (!id.name) return 1;
#ifdef __linux__ // kext_bus.hpp gets all of this from the registers
    const auto config = [&](uint32_t at) { return bus.rd32(id.config() + at); };
    const auto bar = [&](uint32_t at) { return uint64_t(config(at + 4)) << 32 | (config(at) & ~15u); };
    const uint32_t wide = (config(0x10) & 6) == 4 ? 4 : 0;
    const bool same = config(0) == bus.info.id && (config(8) & 0xff) == bus.info.revision && config(0x2c) == bus.info.subsystem &&
                      (wide ? bar(0x10) : config(0x10) & ~15u) == bus.info.bar0 && bar(0x14 + wide) == bus.info.bar1 && bar(0x1c + wide) == bus.info.bar3;
    printf("the PCI configuration in the registers %s\n", same ? "is the same" : "DIFFERS");
#endif
    printf("the card's boot firmware %s, %" PRIu64 " MiB of VRAM\n", id.booted ? "has finished" : "has NOT finished", id.vram >> 20);
    if (id.wpr2High) printf("GSP firmware is loaded: VRAM 0x%" PRIx64 " to 0x%" PRIx64 " is protected\n", id.wpr2Low, id.wpr2High);
    else printf("no GSP firmware is loaded\n");
    return id.booted ? 0 : 1;
}

void compute(CardBus &bus, Gsp &gsp, const StaticInfo &info) {
    const auto timed = [&](const char *what, auto f) {
        const uint64_t begin = bus.now_us();
        f();
        printf("%s: %.3f ms\n", what, double(bus.now_us() - begin) / 1e3);
        fflush(stdout);
    };
    Compute c(bus, gsp, info);
    timed("three channels set up", [&] { c.start(3); });
    timed("first fences", [&] { for (uint32_t i = 0; i < 3; i++) c.fence(i); });
    timed("shader, 64 numbers in host memory", [&] { test_collatz(c, 1, false); });
    timed("shader, 65536 numbers in host memory", [&] { test_collatz(c, 1024, false); });
    timed("shader, 65536 numbers in VRAM", [&] { test_collatz(c, 1024, true); });
    timed("1000 fences", [&] { for (int i = 0; i < 1000 && !interrupted; i++) c.fence(); }); // the ring wraps
    const auto host = c.host_buffer(1 << 20);
    Sensors sensors(c);
    const bool readings = sensors.start();
    Compute::Handoff handoff;
#ifdef __linux__ // it shares no host memory: there would be nobody to use it
    timed("VRAM shared", [&] { handoff = c.share(0, 0, 0); });
#else
    timed("VRAM and host memory shared", [&] { handoff = c.share(bus.window(), bus.window_size(), bus.window_used(), &bus.window_memory()); });
#endif
    timed("Metal kernels", [&] { test_metal_kernels(bus, c, handoff, host); });
    timed("two channels at once", [&] { test_two_channels(bus, c, {c.handoff(1), c.handoff(2)}, host); });
    if (readings) {
        Readings r = sensors.read();
        for (int i = 0; i < 30 && r.power < 0 && !interrupted; i++) gsp.poll(100000), r = sensors.read(); // the first may take a while
        printf("%s\n%s\n", readings_header().c_str(), readings_line(r).c_str());
        sensors.stop();
    }
    timed("channels freed", [&] { c.stop(); });
}

// The video engines, on their own: what comes out of the encoder goes through the decoder again. Then streams from files
void video(CardBus &bus, Gsp &gsp, const StaticInfo &info, const std::string &out, const std::vector<std::string> &files) {
    Compute c(bus, gsp, info);
    c.start(1);
    c.fence();
    VideoEngines engines(c, bus);
    printf("%zu decoders, %zu encoders and %zu copy engines\n", engines.decoders(), engines.encoders(), engines.copiers());
    fflush(stdout);
#ifdef __linux__
    constexpr uint64_t kWindow = 0xb0000000, kWindowSize = 96 << 20;
    const Memory host = bus.alloc(kWindowSize);
    const auto handoff = c.share(kWindow, kWindowSize, 0, &host);
    VideoArena arena(kWindow, host.cpu, kWindowSize, Compute::kVramBase + handoff[6], handoff[7]);
#else
    const uint64_t used = (bus.window_used() + 0xffff) & ~0xffffull;
    const auto handoff = c.share(bus.window(), bus.window_size(), used, &bus.window_memory());
    VideoArena arena(bus.window() + used, bus.window_cpu() + used, bus.window_size() - used, Compute::kVramBase + handoff[6], handoff[7]);
#endif
    const uint32_t bad = test_video(bus, c, engines, arena, out, files, [] { return interrupted != 0; });
    c.stop();
    if (bad) fail("%u video tests failed", bad);
}

void list(const std::vector<Display::Output> &outputs) {
    for (const auto &o : outputs) {
        printf("display 0x%x, %s: %s", o.id, o.name().c_str(), o.connected ? "connected" : "nothing connected");
        if (o.connected && !o.monitorKnown) printf(", its EDID can't be read");
        if (o.monitorKnown) {
            printf(", \"%s\"%s, modes:", o.monitor.name, o.monitor.hdmi ? " (HDMI)" : "");
            for (const windfall::Mode &m : o.monitor.modes) printf(" %ux%u@%u", m.hdisplay, m.vdisplay, (m.millihertz() + 500) / 1000);
        }
        printf("\n");
    }
    fflush(stdout);
}
// "outputs" looks for monitors; "picture" also shows a test picture on the first one, for `hold` seconds
void display(CardBus &bus, Gsp &gsp, const StaticInfo &info, bool picture, Screen::Port port, double hold) {
    Compute c(bus, gsp, info);
    Display d(c);
    d.start();
    printf("%u heads, windows 0x%x\n", d.heads(), d.windows());
    const auto outputs = d.outputs();
    list(outputs);
    if (picture) {
        const auto o = std::find_if(outputs.begin(), outputs.end(), [&](const auto &x) { return x.connected && (port == Screen::Any || x.hdmi_port() == (port == Screen::Hdmi)); });
        if (o == outputs.end()) fail("no monitor there");
        const windfall::Mode *best = Display::best_mode(*o);
        if (o->display_port()) printf("DisplayPort %x.%x, up to %u lanes at %.2f Gbit/s, %u repeaters\n", o->sink.revision >> 4, o->sink.revision & 15, o->sink.lanes, o->sink.rate * 0.27, o->repeaters);
        const windfall::Mode mode = best ? *best : *windfall::cta_mode(16); // without an EDID: 1920x1080 at 60 Hz
        uint64_t begin = bus.now_us();
        const auto p = d.make_picture(mode.hdisplay, mode.vdisplay);
        d.draw_test(p);
        printf("test picture drawn in %.2f s\n", double(bus.now_us() - begin) / 1e6);
        begin = bus.now_us();
        d.show(*o, mode, p);
        printf("%ux%u at %.2f Hz on %s, set in %.0f ms\n", mode.hdisplay, mode.vdisplay, mode.millihertz() / 1e3, o->name().c_str(), double(bus.now_us() - begin) / 1e3);
        std::string lines;
        bool moves = false;
        const uint32_t first = d.line();
        for (int i = 0; i < 8; i++) {
            bus.delay_us(1700);
            const uint32_t line = d.line();
            moves |= line != first;
            lines += " " + std::to_string(line);
        }
        printf("lines being sent, 1.7 ms apart:%s\n", lines.c_str());
        fflush(stdout);
        if (!moves) fail("the head sends nothing");
        for (const uint64_t end = bus.now_us() + uint64_t(hold * 1e6); bus.now_us() < end && !interrupted;) gsp.poll(100000);
    }
    d.stop();
}

// The PCIe link as the card sees it: an idle card may sit at 2.5 GT/s
std::string link_state(CardBus &bus) {
    const uint32_t base = identify(bus).config();
    const auto config = [&](uint32_t at) { return bus.rd32(base + at); };
    for (uint32_t at = config(0x34) & 0xfc, i = 0; at && i < 48; i++, at = config(at) >> 8 & 0xfc)
        if ((config(at) & 0xff) == 0x10) {
            const uint32_t best = config(at + 0xc), now = config(at + 0x10) >> 16;
            char text[64];
            snprintf(text, sizeof text, "PCIe gen %u x%u (the card: gen %u x%u)", now & 15, now >> 4 & 63, best & 15, best >> 4 & 63);
            return text;
        }
    return "PCIe link unknown";
}
void begin_work(CardBus &bus, Compute &c, bool fast) {
    printf("performance state P%d", c.performance_state());
    if (fast) {
        const bool taken = c.boost(true);
        printf(taken ? ", the fastest asked for: P%d" : ", the fastest REFUSED: P%d", c.performance_state());
    }
    printf(", %s\n", link_state(bus).c_str());
}
void end_work(CardBus &bus, Compute &c, bool fast) {
    printf("performance state P%d at the end, %s\n", c.performance_state(), link_state(bus).c_str());
    if (fast) c.boost(false);
}

// What `serve` does for `monitor`. Nothing that goes wrong here ends `serve`.
class Readout {
public:
    Readout(CardBus &bus, Compute &c, const StaticInfo &info) : bus_(bus), sensors_(c), card_(info.name) {}
    void start() { on_ = sensors_.start(); } // before Compute::share()
    void tick() {
        const uint64_t now = bus_.now_us();
        if (!on_ || now < next_) return;
        next_ = now + Sensors::kInterval * 1000;
        try {
            if (!file_) file_ = std::make_unique<SensorFile>(card_);
            const Readings r = sensors_.read();
            busy_ = r.busy;
            file_->write(r);
        } catch (const Error &e) {
            printf("no readings for `monitor`: %s\n", e.what());
            fflush(stdout);
            file_.reset();
            on_ = false;
        }
    }
    int32_t busy() const { return on_ ? busy_ : -1; } // the shaders, in percent, or -1
    void stop() {
        file_.reset();
        sensors_.stop();
    }

private:
    CardBus &bus_;
    Sensors sensors_;
    const std::string card_;
    std::unique_ptr<SensorFile> file_;
    uint64_t next_ = 0;
    int32_t busy_ = -1;
    bool on_ = false;
};

#ifdef __linux__
// Three channels for the renderer's tests, which bring their own IOKit (renderer/test/nvidia_kernel.c). It reads this file.
void serve(CardBus &bus, Gsp &gsp, const StaticInfo &info, bool fast) {
    const char *file = getenv("WINDFALL_NVIDIA_CARD");
    if (!file) fail("set WINDFALL_NVIDIA_CARD to the file that the programs read");
    constexpr uint32_t kChannels = 3;
    constexpr uint64_t kWindow = 0xb0000000, kWindowSize = 96 << 20;
    Compute c(bus, gsp, info);
    c.start(kChannels);
    for (uint32_t i = 0; i < kChannels; i++) c.fence(i);
    begin_work(bus, c, fast);
    Readout readout(bus, c, info);
    readout.start();
    const Memory host = bus.alloc(kWindowSize);
    const std::string hostfile = bus.last_file();
    const auto first = c.share(kWindow, kWindowSize, 0, &host);
    const std::string temporary = std::string(file) + ".new";
    FILE *f = fopen(temporary.c_str(), "w");
    if (!f) fail("%s: %s", temporary.c_str(), strerror(errno));
    fprintf(f, "pci %s\nhost %" PRIx64 " %" PRIx64 "\nhostfile %s\nchannels %u\n", bus.directory().c_str(), kWindow, kWindowSize, hostfile.c_str(), kChannels);
    for (uint32_t i = 0; i < kChannels; i++)
        for (const uint64_t v : c.handoff(i)) fprintf(f, "%" PRIx64 "\n", v);
    if (fclose(f) || rename(temporary.c_str(), file)) fail("%s: %s", file, strerror(errno));
    printf("%u channels in %s: %" PRIu64 " MiB of VRAM\n", kChannels, file, first[7] >> 20);
    fflush(stdout);
    try {
        while (!interrupted) c.watch(100000), readout.tick();
    } catch (...) {
        unlink(file); // the programs stop when it is gone
        throw;
    }
    unlink(file);
    readout.stop();
    end_work(bus, c, fast);
    c.stop();
}
#endif

#ifdef WINDFALL_MALUM
// For WindowServer's renderer, which runs as _windowserver
wf_desktop *open_frames(uint32_t vramMib, uint32_t stepMib, uint32_t buffers) {
    const passwd *const user = getpwnam("_windowserver");
    unlink(WF_DESKTOP_PATH);
    const int fd = user ? open(WF_DESKTOP_PATH, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW, 0600) : -1;
    void *p = MAP_FAILED;
    if (fd >= 0 && !ftruncate(fd, sizeof(wf_desktop))) p = mmap(nullptr, sizeof(wf_desktop), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    const int error = errno;
    if (p != MAP_FAILED) {
        auto *const f = static_cast<wf_desktop *>(p);
        f->version = WF_DESKTOP_VERSION, f->vram_mib = vramMib, f->step_mib = stepMib, f->buffers = buffers;
        __atomic_store_n(&f->magic, WF_DESKTOP_MAGIC, __ATOMIC_SEQ_CST);
        if (!fchown(fd, user->pw_uid, user->pw_gid)) return close(fd), f;
        munmap(p, sizeof(wf_desktop));
    }
    if (fd >= 0) close(fd), unlink(WF_DESKTOP_PATH);
    printf("the card can't draw the desktop itself: %s: %s\n", WF_DESKTOP_PATH, strerror(error));
    return nullptr;
}

// For the renderer, which may tell WindowServer that a frame is done before it is. Tested on the RTX A4000, so only that card has it
// unless WINDFALL_AHEAD=1 asks for it; 0 turns it off
wf_ahead *open_ahead(uint32_t id) {
    unlink(WF_AHEAD_PATH);
    const char *const want = getenv("WINDFALL_AHEAD");
    if (want ? *want != '1' : id != 0x24b010de) return nullptr;
    const int fd = open(WF_AHEAD_PATH, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    void *p = MAP_FAILED;
    if (fd >= 0 && !ftruncate(fd, sizeof(wf_ahead))) p = mmap(nullptr, sizeof(wf_ahead), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    const int error = errno;
    if (fd >= 0) close(fd);
    if (p == MAP_FAILED) return printf("WindowServer waits for each of its frames: %s: %s\n", WF_AHEAD_PATH, strerror(error)), nullptr;
    auto *const a = static_cast<wf_ahead *>(p);
    a->version = WF_AHEAD_VERSION, a->server = getpid();
    __atomic_store_n(&a->magic, WF_AHEAD_MAGIC, __ATOMIC_SEQ_CST);
    return a;
}

constexpr uint32_t kHostPorts = 2; // at most

// What the renderer has to know, before and after there is a file for it
struct Frames {
    wf_desktop *file = nullptr; // from the renderer, when the card draws the desktop
    uint32_t shown[WF_DESKTOP_DISPLAYS] = {};
    static_assert(WF_DESKTOP_DISPLAYS == WF_DISPLAYS + kHostPorts && WF_DESKTOP_BUFFERS >= WF_DISPLAYS * Screens::kBuffers + kHostPorts * HostMonitors::kBuffers);
    void open(uint32_t vramMib, uint32_t stepMib, uint32_t buffers) {
        file = open_frames(vramMib, stepMib, buffers);
        for (uint32_t i = 0; i < WF_DESKTOP_DISPLAYS; i++) hold(i, shown[i]);
    }
    void hold(uint32_t display, uint32_t slots) {
        shown[display] = slots;
        if (file) __atomic_store_n(&file->shown[display], slots, __ATOMIC_SEQ_CST);
    }
    Mirror::Drawn drawn(uint32_t surface) const {
        const pid_t renderer = file ? __atomic_load_n(&file->renderer, __ATOMIC_SEQ_CST) : 0;
        if (renderer <= 0 || (kill(renderer, 0) && errno == ESRCH)) return {};
        Mirror::Drawn d{true};
        d.slot = wf_desktop_find(file, surface, &d.width, &d.height);
        return d;
    }
    int follows(int display) const { // which of the host's displays that one mirrors, or -1
        const uint32_t n = file && uint32_t(display) < WF_DESKTOP_DISPLAYS ? __atomic_load_n(&file->follows[display], __ATOMIC_SEQ_CST) : 0;
        if (!n || n > WF_DESKTOP_DISPLAYS || __atomic_load_n(&file->follows[n - 1], __ATOMIC_SEQ_CST)) return -1; // that one shows its own
        return int(n) - 1;
    }
};

bool look_at(CardBus &bus, int display, Mirror::View &v) {
    uint64_t o[8] = {};
    const uint32_t n = bus.scanout(o, display);
    if (n < 4 || !(display < 0 ? o[0] : o[1])) return false; // one of several may have no picture in RAM
    v = {.picture = o[0], .width = uint32_t(o[1]), .height = uint32_t(o[1] >> 32), .pitch = uint32_t(o[2]), .flips = uint32_t(o[3]), .swaps = n >= 8 && o[7],
         .pointer = o[4], .x = int32_t(uint32_t(o[5])), .y = int32_t(uint32_t(o[5] >> 32)),
         .pointerWidth = uint32_t(o[6] & 0xffff), .pointerHeight = uint32_t(o[6] >> 16 & 0xffff), .pointerPitch = uint32_t(o[6] >> 32),
         .off = (o[3] & WF_SCANOUT_OFF) != 0, .surface = n >= 8 ? uint32_t(o[7]) : 0};
    if (!o[0]) v.rate = std::exchange(v.flips, 0);
    return true;
}

// display: which one of the host's, where there may be several; or -1. place: which one here, from 0
std::unique_ptr<Mirror> make_mirror(Compute &c, CardBus &bus, const windfall::Mode &size, Frames &all, int display = -1, uint32_t place = 0, bool own = false) {
    Mirror::Host host;
    host.look = [&bus, &all, display](Mirror::View &v) {
        if (!look_at(bus, display, v)) return false;
        Mirror::View other;
        if (const int o = all.follows(display); o >= 0 && look_at(bus, o, other)) v = v.mirroring(other);
        return true;
    };
    host.drawn = [&all](uint32_t surface) { return all.drawn(surface); };
    host.push = [&bus](uint64_t entry) { return bus.push(entry); };
    host.done = [&bus](uint64_t sequence) { return bus.done(sequence); };
    if (bus.caps() & WF_CAP_DISPLAY) host.modes = [&bus, display](const wf_display &d) { uint64_t out[2]; bus.display(WF_DISPLAY_MODES, display < 0 ? 0 : uint64_t(display), &d, out); };
    host.holds = [&all, place](uint32_t slots) { all.hold(place, slots); };
    host.own = own;
    if (display >= 0) host.gone = [&bus, display] { uint64_t out[2]; bus.display(WF_DISPLAY_GONE, uint64_t(display), nullptr, out); };
    return std::make_unique<Mirror>(c, bus, host, size);
}

std::unique_ptr<HostMonitors> make_host_monitors(Compute &c, CardBus &bus, uint32_t count, Frames &all) {
    HostMonitors::Host host;
    host.target = [&bus, &all](uint32_t display, HostMonitors::Target &t) {
        uint64_t o[5] = {};
        const kern_return_t error = bus.scanout_target(display, o);
        if (static bool told = false; error == kIOReturnUnsupported && !std::exchange(told, true)) printf("the kernel gives no buffer for the host's port %u\n", display + 1), fflush(stdout);
        if (error == kIOReturnNotReady || error == kIOReturnUnsupported) return HostMonitors::Answer::NoMonitor;
        if (error != KERN_SUCCESS) return HostMonitors::Answer::Wait;
        t = {o[0], uint32_t(o[1]), uint32_t(o[1] >> 32), uint32_t(o[2]), uint32_t(o[3]), uint32_t(o[4])};
        Mirror::View other;
        if (const int i = all.follows(int(display)); i >= 0 && look_at(bus, i, other)) t.surface = other.surface;
        return HostMonitors::Answer::Yes;
    };
    host.flip = [&bus](uint32_t display, uint32_t index) { return bus.scanout_flip(display, index); };
    host.push = [&bus](uint64_t entry) { return bus.push(entry); };
    host.done = [&bus](uint64_t sequence) { return bus.done(sequence); };
    host.drawn = [&all](uint32_t surface) { return all.drawn(surface); };
    host.holds = [&all](uint32_t display, uint32_t slots) { all.hold(WF_DISPLAYS + display, slots); };
    return std::make_unique<HostMonitors>(c, bus, count, host);
}

// The kernel's WindfallAccelerator puts its clients' work into the channel; the firmware's messages still come here.
// With a `port` the desktop is also on a monitor there.
void serve(CardBus &bus, Gsp &gsp, const StaticInfo &info, bool fast, std::optional<Screen::Port> port, const windfall::Mode &wantMode, bool drawn) {
    uint32_t channels = WF_NV_MAX_CHANNELS; // one for all clients that SUBMIT, and one for each that PUSHes: the desktop, every app
    Compute c(bus, gsp, info);
    c.start(channels);
    if (kStockMac) { // so that a picture comes back over the dock while the card draws the next one
        std::string why;
        const uint32_t copies = c.open_copies(WF_NV_MAX_COPIES, why);
        printf("%u channels for copies beside the drawing%s%s\n", copies, copies == WF_NV_MAX_COPIES ? "" : ": ", copies == WF_NV_MAX_COPIES ? "" : why.c_str());
        fflush(stdout);
    }
    for (uint32_t i = 0; i < channels; i++) c.fence(i);
    begin_work(bus, c, fast);
    Readout readout(bus, c, info);
    readout.start();
    Display display(c);
    std::unique_ptr<Screen> screen;
    std::unique_ptr<Mirror> mirror;
    std::unique_ptr<Screens> screens; // instead of `screen`: a host that has a display for each of several monitors
    std::vector<std::unique_ptr<Mirror>> mirrors;
    CardBus::Displays hosts{};
    std::unique_ptr<HostMonitors> hostMonitors; // which the card copies its frames to
    Frames frames;
    wf_ahead *ahead = nullptr; // for it, when WindowServer's swaps say which buffer to show
    unlink(WF_DESKTOP_PATH);
    // Whatever goes wrong with the monitor, the desktop stays on the other screen
    const auto try_screen = [&](const char *what, auto f) {
        try {
            if ((!screen && !screens) || f()) return;
        } catch (const Error &e) {
            printf("no picture on the card, %s: %s\n", what, e.what());
            fflush(stdout);
        }
        screen.reset(), screens.reset();
        if (ahead) ahead->server = 0;
    };
    if (port) {
        // On a stock Mac its memory comes out of what the CPU reaches: 16 MiB a buffer are enough for 2560x1600. One more of them
        // than elsewhere, so a program that draws into them itself needn't wait for the monitor
        const bool small = kStockMac && uint32_t(wantMode.hdisplay) * wantMode.vdisplay <= 2560 * 1600;
        if (bus.caps() & WF_CAP_DISPLAYS && *port == Screen::Any)
            hosts = bus.displays(drawn), screens = std::make_unique<Screens>(c, display, hosts.count, [&](uint32_t i, const Screen &s) { return mirrors[i]->screen_host(s); }, Screen::Any,
                                                                             std::min(hosts.first, kHostPorts) * HostMonitors::kBuffers);
        else screen = std::make_unique<Screen>(c, display, small ? 16 : Screen::kBufferMiB, bus.caps() & WF_CAP_SCANOUT, small ? 4 : Screen::kBuffers);
        try_screen("start", [&] { return display.start(), true; });
        // A host that draws the desktop itself, into RAM (the Pi 5)
        if (screens) try_screen("copies", [&] {
            for (uint32_t i = 0; i < hosts.count; i++) mirrors.push_back(make_mirror(c, bus, wantMode, frames, int(hosts.first + i), i, hosts.first > 0));
            if (hosts.first) hostMonitors = make_host_monitors(c, bus, std::min(hosts.first, kHostPorts), frames);
            return true;
        });
        else if (bus.caps() & WF_CAP_SCANOUT) try_screen("copies", [&] { return mirror = make_mirror(c, bus, wantMode, frames), true; });
    }
    // Nor does anything that goes wrong with video
    std::unique_ptr<VideoEngines> engines;
    std::unique_ptr<VideoService> service;
    VideoMemory memory;
    const auto try_video = [&](auto f) {
        try {
            f();
        } catch (const Error &e) {
            printf("no video encoder and decoder: %s\n", e.what()), fflush(stdout);
            service.reset(), engines.reset();
        }
    };
    try_video([&] {
        engines = std::make_unique<VideoEngines>(c, bus);
        if (!engines->works()) engines.reset();
    });
    Compute::Handoff handoff = c.share(bus.window(), bus.window_size(), bus.window_used(), &bus.window_memory());
    std::array<uint64_t, 15> all{};
    std::copy(handoff.begin(), handoff.end(), all.begin());
    all[14] = c.copies();
    try {
        bus.hand_off(all.data(), all[14] ? 15 : 14); // older ones ignore the last
    } catch (const Error &) { // a kernel from before December 28, 2026 takes 8
        channels = 8;
        handoff[12] = WF_NV_CHANNELS(channels, handoff[12] >> 32);
        bus.hand_off(handoff.data(), uint32_t(handoff.size()));
    }
    const uint64_t *copies = nullptr; // of a stock Mac's frames: how long they took
    const uint32_t *copied = nullptr; // ... and how many there were
    bool waits = false; // for a first monitor: one may still be asleep, and the desktop can be copied to it whenever it comes
    const auto first_picture = [&] {
        waits = false;
        ScreenHost host;
#ifdef WINDFALL_MAC
        MacScreen *const file = MacScreen::open(true);
        if (!file) fail("%s: %s", MacScreen::kPath, strerror(errno));
        host.hold = [] {};
        host.shown = [file](uint32_t rate) { file->millihertz = rate; };
        host.state = [file, &screen](uint64_t) {
            ScreenHost::State s{file->slot(screen->buffers()), 0, 0, false};
            s.pointer = file->pointer_now(s.x, s.y) && s.slot != MacScreen::kBlack;
            return s;
        };
        host.taken = [file](uint32_t slot) { MacScreen::put(file->taken, slot); };
        host.choose = [&](const std::vector<windfall::Mode> &modes) {
            const auto fit = [&](const windfall::Mode &m) {
                return !wantMode.hdisplay || (m.hdisplay == wantMode.hdisplay && m.vdisplay == wantMode.vdisplay && (!wantMode.clock || (m.millihertz() + 500) / 1000 == wantMode.clock));
            };
            const auto m = std::find_if(modes.begin(), modes.end(), fit);
            if (m == modes.end()) fail("the monitor has no mode %ux%u here (see `outputs`)", wantMode.hdisplay, wantMode.vdisplay);
            return size_t(m - modes.begin());
        };
        if (!screen->begin(host, *port)) return false;
        file->vram = uint64_t(screen->vram_mib()) << 20, file->step = screen->buffer_bytes();
        file->buffers = screen->buffers();
        file->width = screen->width(), file->height = screen->height(), file->pitch = screen->pitch();
        file->serial = uint32_t(screen->monitor().maker) << 16 | screen->monitor().product, file->product = bus.info.id >> 16;
        snprintf(file->name, sizeof file->name, "%s", screen->monitor().name);
        file->version = MacScreen::kVersion, file->server = getpid();
        MacScreen::put(file->magic, MacScreen::kMagic);
        copies = &file->busy, copied = &file->copies;
        printf("the monitor is black until 'windfall-mac desktop' runs\n");
        return true;
#endif
        if (mirror) {
            if (!screen->begin(mirror->screen_host(*screen), *port)) return waits = screen->no_monitor();
            printf("the card copies the desktop to its monitor\n");
            frames.open(screen->vram_mib(), uint32_t(screen->buffer_bytes() >> 20), screen->buffers());
            return true;
        }
        host.modes = [&](const wf_display &d) { uint64_t out[2]; bus.display(WF_DISPLAY_MODES, 0, &d, out); };
        host.wanted = [&] {
            uint64_t out[2] = {};
            bus.display(WF_DISPLAY_WANTED, 0, nullptr, out);
            return ScreenHost::Pick{uint32_t(out[0]), uint32_t(out[1] & 0xffff), uint32_t(out[1] >> 16 & 0xffff), uint32_t(out[1] >> 32)};
        };
        host.hold = [&] { uint64_t out[2]; bus.display(WF_DISPLAY_HOLD, 0, nullptr, out); };
        host.shown = [&](uint32_t rate) { uint64_t out[2]; bus.display(WF_DISPLAY_SHOWN, rate, nullptr, out); };
        host.state = [&](uint64_t glyph) {
            uint64_t out[3] = {};
            bus.screen(glyph, out);
            return ScreenHost::State{uint32_t(out[0]), int32_t(uint32_t(out[1])), int32_t(uint32_t(out[1] >> 32)), out[2] != 0};
        };
        ahead = open_ahead(bus.info.id);
        if (ahead) host.next = [ahead](uint32_t reads, uint32_t shown, uint32_t swapped) { return wf_ahead_next(ahead, reads, shown, swapped); };
        if (!screen->begin(host, *port)) return false;
        uint64_t out[3];
        bus.screen(screen->glyph(), out); // a kernel without it says so now
        bus.follow_pointer();
        printf("the renderer's frames go to VRAM +%u MiB, %u MiB apart\n", screen->vram_mib(), Screen::kBufferMiB); // the startup job reads this
        return true;
    };
    if (screen) try_screen("first picture", first_picture);
    printf("the card is the kernel's, with %u channels: %" PRIu64 " MiB of VRAM, %" PRIu64 " MiB in the CPU's reach\n", channels, (handoff[13] - 16) - (handoff[6] >> 20), handoff[7] >> 20);
    fflush(stdout);
    try_video([&] {
        if (!engines) return;
        memory.allocate = [&bus](uint64_t bytes, bool host, VideoMemory::Piece &p) {
            uint64_t at = 0;
            if (!bus.allocate(bytes, host ? WF_ALLOC_HOST : WF_ALLOC_HIGH, at) && (host || !bus.allocate(bytes, WF_ALLOC_TOP, at))) return false;
            const uint64_t offset = host ? at - WF_HOST_OFFSET : at;
            p = {host ? bus.window() + offset : Compute::kVramBase + offset, host ? bus.window_cpu() + offset : nullptr, at};
            return true;
        };
        memory.release = [&bus](const VideoMemory::Piece &p) { bus.release(p.handle); };
        service = std::make_unique<VideoService>(*engines, memory, windfall::video::kSocket);
        printf("%zu video decoders and %zu encoders at %s\n", engines->decoders(), engines->encoders(), windfall::video::kSocket), fflush(stdout);
    });
    std::string error;
    size_t lost = 0;
    try {
        const uint64_t since = bus.now_us();
        uint64_t asked = since, looked = since;
        int state = c.performance_state();
        // Copies alone don't wake the card up: a 1080p frame takes 10 ms in its slowest state. Three pictures tell, so that a
        // movement's beginning is as even as the rest
        VideoClocks clocks, copyClocks(20, 5, 50000);
        FrameClocks frameClocks;
        bool boosted = false, drawing = false, framesTried = false;
        while (!interrupted) {
            c.watch(screen || screens ? 0 : kFrameClocks ? FrameClocks::kEvery : 100000);
            readout.tick();
            if (const size_t n = service ? engines->check(c) : lost; n != lost) {
                printf("%zu video or copy engines are off the card\n", lost = n), fflush(stdout);
                if (!engines->works()) service.reset(); // programs use macOS's own from here on
            }
            if (kFrameClocks && !fast && frameClocks.due(bus.now_us())) {
                const uint32_t ours = copied ? __atomic_load_n(copied, __ATOMIC_ACQUIRE) : 0;
                drawing = frameClocks.fast(bus.now_us(), c.finished() - ours, readout.busy());
            }
            if ((service || copies || kFrameClocks) && !fast) {
                const bool video = service && clocks.fast(bus.now_us(), engines->busy_us());
                const bool copying = copies && copyClocks.fast(bus.now_us(), __atomic_load_n(copies, __ATOMIC_ACQUIRE));
                if (const bool want = video || copying || drawing; want != boosted) {
                    const bool taken = c.boost(boosted = want);
                    printf("%s: %s%s\n", drawing ? "a program draws" : copies ? "video or the Mac's frames" : kFrameClocks ? "programs" : "video", want ? "the fastest state asked for" : "the clocks are the firmware's again", taken ? "" : ", REFUSED"), fflush(stdout);
                }
            }
            if (const uint64_t now = bus.now_us(); now - asked >= 1000000) { // what the firmware makes of the load
                asked = now;
                if (const int p = c.performance_state(); p != state) printf("performance state P%d after %.0f s\n", state = p, double(now - since) / 1e6), fflush(stdout);
            }
            if (waits && bus.now_us() - looked >= 1000000) try_screen("first picture", first_picture), looked = bus.now_us();
            try_screen("later", [&] {
                if (screen) return screen->tick(), true;
                screens->tick();
                if (hostMonitors && frames.file) hostMonitors->tick(uint64_t(screens->vram_mib()) << 20, uint64_t(screens->buffer_mib()) << 20);
                if (!framesTried && (hostMonitors || screens->lit())) framesTried = true, frames.open(screens->vram_mib(), screens->buffer_mib(), screens->buffers());
                return true;
            });
            if (screen || screens) bus.delay_us(1000);
        }
        if (boosted) c.boost(false);
        if (screen) printf("%u frames on the card's monitor\n", screen->frames());
        if (screens) printf("%u frames on the card's monitors\n", screens->frames());
        if (hostMonitors) printf("%" PRIu64 " frames on the host's own monitors\n", hostMonitors->copies());
        for (const auto &m : mirrors) printf("%" PRIu64 " pictures copied\n", m->copies());
        if (screen && mirror) printf("%" PRIu64 " pictures copied\n", mirror->copies());
        display.stop();
        if (frames.file) unlink(WF_DESKTOP_PATH);
        if (ahead) ahead->server = 0, unlink(WF_AHEAD_PATH);
    } catch (const Error &e) {
        error = e.what();
    }
    service.reset(); // ends its streams
    handoff = {};
    handoff[8] = WF_NV_CARD; // no ring: clients get errors from here on
    bus.hand_off(handoff.data(), uint32_t(handoff.size()));
    if (!error.empty()) fail("%s", error.c_str());
    readout.stop();
    end_work(bus, c, fast);
    c.stop();
}
#endif

int start(const std::string &dir, double hold, const char *logs, const std::string &what, const std::vector<std::string> &files, bool fast, std::optional<Screen::Port> port, [[maybe_unused]] const windfall::Mode &wantMode, [[maybe_unused]] bool drawn) {
#ifdef WINDFALL_MAC
    // A card that another windfall-nvidia still runs looks like one that was left running, and that one gets a reset. Held until the end
    // windfall-mac finds this program by the PID in it, also while the Mac shuts down, when pgrep doesn't work any more
    const int only = open("/tmp/windfall-nvidia.lock", O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (only < 0 || flock(only, LOCK_EX | LOCK_NB)) fail("another windfall-nvidia runs the card (/tmp/windfall-nvidia.lock: %s)", strerror(errno));
    if (ftruncate(only, 0) || dprintf(only, "%d\n", int(getpid())) < 0) fail("/tmp/windfall-nvidia.lock: %s", strerror(errno));
#endif
#ifdef WINDFALL_MAC
    CardBus bus(true);
    if (bus.replugged) return printf("the card was silent, so macOS looks for it anew\n"), WF_EXIT_REPLUGGED;
#else
    CardBus bus;
#endif
    if (print_identity(bus)) return 1;
    if (identify(bus).wpr2High && reset_card(bus)) printf("the card wasn't stopped the last time, so it was reset\n");
    const Generation generation = identify(bus).generation;
    const Firmware fw = read_firmware(dir, generation);
    std::vector<uint8_t> rom;
    if (generation == Generation::Ampere) rom = read_rom(bus); // Blackwell starts without it
    struct sigaction action {};
    action.sa_handler = [](int) { interrupted = 1; };
    for (const int s : {SIGINT, SIGTERM, SIGHUP}) sigaction(s, &action, nullptr);
    signal(SIGPIPE, SIG_IGN);
    bus.allow_dma();
    Gsp gsp(bus, bus.info, fw, std::move(rom));
    bool good = false;
    try {
        const uint64_t begin = bus.now_us();
        gsp.start();
        printf("started in %.2f s\n", double(bus.now_us() - begin) / 1e6);
        const StaticInfo i = gsp.static_info();
        printf("%s (%s), %" PRIu64 " MiB of VRAM\n", i.name.c_str(), i.shortName.c_str(), i.vram >> 20);
        for (const Region &r : i.usable) printf("usable VRAM: 0x%" PRIx64 ", %" PRIu64 " MiB\n", r.address, r.size >> 20);
        printf("handles: client 0x%x, device 0x%x, subdevice 0x%x\n", i.client, i.device, i.subdevice);
        fflush(stdout);
        if (what == "compute") compute(bus, gsp, i);
        if (what == "video-test") video(bus, gsp, i, logs ? logs : "", files);
#ifdef WINDFALL_MALUM
        if (what == "serve") serve(bus, gsp, i, fast, port, wantMode, drawn);
#else
        if (what == "serve") serve(bus, gsp, i, fast);
#endif
        if (what == "outputs" || what == "picture") display(bus, gsp, i, what == "picture", port.value_or(Screen::Any), hold ? hold : 20), hold = 0;
        for (const uint64_t end = bus.now_us() + uint64_t(hold * 1e6); bus.now_us() < end && !interrupted;) gsp.poll(100000);
        good = true;
    } catch (const Error &e) {
        printf("FAILED: %s\n", e.what());
    }
    bool clean = gsp.stop();
    for (int i = 0; logs && i < 3; i++) {
        const Memory &m = gsp.log_buffer(i);
        if (!m.cpu) continue;
        try {
            bus.sync(m.cpu, m.size);
            write_file(std::string(logs) + "/" + Gsp::log_name(i) + ".bin", m.cpu, m.size);
        } catch (const Error &e) {
            printf("%s\n", e.what());
        }
    }
    if (!clean && (clean = reset_card(bus))) printf("it did not stop by itself, so it was reset\n");
    printf(clean ? "stopped, the card is as it was\n" : "NOT stopped cleanly: reset the card (or restart the machine) before the next start\n");
    printf(good && clean ? "PASS\n" : "FAIL\n");
    return good && clean ? 0 : 1;
}
#endif

// Reads what `serve` writes down. A line per second, but the average and the highest power count every reading.
int monitor(double seconds) {
    auto now = SensorFile::read();
    if (!now) {
        fprintf(stderr, "no readings: `windfall-nvidia serve` isn't running, or is an older one, or its card doesn't give any (see what it printed)\n");
        return 1;
    }
    struct sigaction action {};
    action.sa_handler = [](int) { interrupted = 1; };
    for (const int s : {SIGINT, SIGTERM, SIGHUP}) sigaction(s, &action, nullptr);
    const auto clock = [] {
        timespec t;
        clock_gettime(CLOCK_MONOTONIC, &t);
        return double(t.tv_sec) + double(t.tv_nsec) / 1e9;
    };
    printf("%s\n%-8s%s\n", now->card, "time", readings_header().c_str());
    const double begin = clock();
    double line = begin, fresh = begin, sum = 0;
    int32_t highest = -1;
    uint32_t powers = 0, count = now->count - 1;
    bool lost = false;
    while (!interrupted && (seconds <= 0 || clock() - begin < seconds)) {
        now = SensorFile::read();
        const double t = clock();
        if ((lost = !now || t - fresh > 10)) break;
        if (now->count != count) {
            count = now->count, fresh = t;
            if (now->readings.power >= 0) sum += now->readings.power, powers++, highest = std::max(highest, now->readings.power);
        }
        if (t >= line) {
            const time_t wall = time(nullptr);
            char text[16] = "";
            if (tm local; localtime_r(&wall, &local)) strftime(text, sizeof text, "%H:%M:%S", &local);
            printf("%s%s\n", text, readings_line(now->readings).c_str());
            fflush(stdout);
            line += 1;
        }
        const timespec pause{0, 100000000};
        nanosleep(&pause, nullptr);
    }
    if (powers) printf("average %.1f W, highest %.1f W, in %.0f s (the card alone, not the whole computer)\n", sum / powers / 1e3, highest / 1e3, clock() - begin);
    if (lost) printf("`serve` gives no more readings\n");
    return lost ? 1 : 0;
}

int usage() {
    fprintf(stderr, "usage: windfall-nvidia identify | ready | save-rom FILE | check ROM FWDIR | start|compute|serve|outputs|picture FWDIR [--hold SECONDS] [--logs DIR] [--clocks max|auto] [--monitor hdmi|dp|any|none] [--mode WIDTHxHEIGHT[@HZ]] | video-test FWDIR [--logs DIR] [STREAM.h264|STREAM.hevc ...] | monitor [--seconds N] | desktop [--fps N] [--seconds N] [--left yes] [--only yes] [--copy gpu|cpu]\n");
    return 2;
}

} // namespace

int main(int argc, char **argv) try {
    const std::string command = argc > 1 ? argv[1] : "";
#ifdef WINDFALL_MAC
    if (command == "desktop" && argc % 2 == 0) {
        double fps = 0, seconds = 0; // 0: as the monitor
        bool left = false, cpu = false, only = false;
        for (int i = 2; i < argc; i += 2) {
            if (!strcmp(argv[i], "--fps")) fps = atof(argv[i + 1]);
            else if (!strcmp(argv[i], "--seconds")) seconds = atof(argv[i + 1]);
            else if (!strcmp(argv[i], "--left")) left = !strcmp(argv[i + 1], "yes");
            else if (!strcmp(argv[i], "--only")) only = !strcmp(argv[i + 1], "yes");
            else if (!strcmp(argv[i], "--copy")) cpu = !strcmp(argv[i + 1], "cpu");
            else return usage();
        }
        if (fps && !(fps >= 1 && fps <= 240)) return usage();
        return run_desktop(fps, seconds, left, cpu, only);
    }
#endif
    if (command == "check" && argc == 4) return check_files(argv[2], argv[3]);
#if defined(__linux__) || defined(WINDFALL_MALUM)
    if (command == "identify" && argc == 2) {
        CardBus bus;
        return print_identity(bus);
    }
    if (command == "monitor" && (argc == 2 || (argc == 4 && !strcmp(argv[2], "--seconds")))) return monitor(argc == 4 ? atof(argv[3]) : 0);
#ifdef WINDFALL_MALUM
    if (command == "ready" && argc == 2) return KextBus::state();
#endif
    if (command == "save-rom" && argc == 3) {
        CardBus bus;
        const auto rom = read_rom(bus);
        write_file(argv[2], rom.data(), rom.size());
        printf("%zu bytes in %s\n", rom.size(), argv[2]);
        return 0;
    }
    if ((command == "start" || command == "compute" || command == "serve" || command == "outputs" || command == "picture" || command == "video-test") && argc >= 3) {
        double hold = 0;
        const char *logs = nullptr;
        bool fast = false, drawn = false;
        std::optional<Screen::Port> port;
        windfall::Mode mode{}; // of --mode: its size, and in the place of the clock its rate in Hz
        std::vector<std::string> files;
        if (command == "video-test")
            while (argc > 3 && argv[argc - 1][0] != '-' && (argc == 4 || strncmp(argv[argc - 2], "--", 2))) files.insert(files.begin(), argv[--argc]);
        for (int i = 3; i < argc; i += 2) {
            if (i + 1 == argc) return usage();
            if (!strcmp(argv[i], "--hold")) hold = atof(argv[i + 1]);
            else if (!strcmp(argv[i], "--logs")) logs = argv[i + 1];
            else if (!strcmp(argv[i], "--clocks") && (!strcmp(argv[i + 1], "max") || !strcmp(argv[i + 1], "auto"))) fast = argv[i + 1][0] == 'm';
            else if (!strcmp(argv[i], "--desktop") && !strcmp(argv[i + 1], "card")) drawn = true;
            else if (!strcmp(argv[i], "--monitor") && !strcmp(argv[i + 1], "hdmi")) port = Screen::Hdmi;
            else if (!strcmp(argv[i], "--monitor") && !strcmp(argv[i + 1], "dp")) port = Screen::DisplayPort;
            else if (!strcmp(argv[i], "--monitor") && !strcmp(argv[i + 1], "any")) port = Screen::Any;
            else if (!strcmp(argv[i], "--monitor") && !strcmp(argv[i + 1], "none")) port.reset();
            else if (unsigned w = 0, h = 0, hz = 0; !strcmp(argv[i], "--mode") && sscanf(argv[i + 1], "%ux%u@%u", &w, &h, &hz) >= 2 && w && h && w < 8192 && h < 8192)
                mode.hdisplay = uint16_t(w), mode.vdisplay = uint16_t(h), mode.clock = hz;
            else return usage();
        }
        return start(argv[2], hold, logs, command, files, fast, port, mode, drawn);
    }
#endif
    return usage();
} catch (const Error &e) {
    fprintf(stderr, "windfall-nvidia: %s\n", e.what());
    return 1;
}

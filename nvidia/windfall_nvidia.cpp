// SPDX-License-Identifier: MIT
// windfall-nvidia: brings up an Nvidia GA10x card (RTX 3060 first) without a driver, on Linux, or on macOS (Malum) with Windfall's
// kernel part.
// Usage: WINDFALL_PCI=DDDD:BB:DD.F windfall-nvidia COMMAND
//   identify              the chip, its VRAM and whether firmware is loaded; only reads
//   save-rom FILE         the VBIOS from the card's flash; only reads
//   check ROM FWDIR       offline, no card: takes the VBIOS and the firmware files apart
//   start FWDIR [--hold SECONDS] [--logs DIR]
//                         starts the GSP firmware, prints what it says about the card, and stops it again
//   compute FWDIR [--hold SECONDS] [--logs DIR]
//                         the same, and in between runs a compute shader and checks its results
// On macOS WINDFALL_PCI can be left out. On Linux start and compute need WINDFALL_HUGE: a directory with a hugetlbfs of 2 MiB pages, about 90 MiB free (test-linux.sh makes one).
#include "compute.hpp"
#include "gsp.hpp"

#include <cerrno>
#include <cinttypes>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#ifdef __linux__
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#elif defined(WINDFALL_MALUM)
#include "malum_iokit.h"
#include "kext_bus.hpp"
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
Firmware read_firmware(const std::string &dir) {
    const auto file = [&](const char *name) { return read_file(dir + "/" + name + "-570.144.bin"); };
    return {file("gsp"), file("bootloader"), file("booter_load"), file("booter_unload")};
}
void print_ucode(const Ucode &u) {
    printf("%-14s code 0x%x, data 0x%x, engine 0x%x, id %u, fuse versions 0x%x, %zu signatures\n", u.name.c_str(), u.imemSize, u.dmemSize,
           u.engine, u.id, u.fuseVersion, u.signatures.size() / u.signatureSize);
}
int check_files(const char *rom, const char *dir) {
    const auto b = read_file(rom);
    const Firmware fw = read_firmware(dir);
    print_ucode(fwsec_from_rom(b, Fwsec::Frts, {0, 1 << 20}));
    print_ucode(fwsec_from_rom(b, Fwsec::Sb, {}));
    print_ucode(booter_from_file(fw.booterLoad, "booter_load"));
    print_ucode(booter_from_file(fw.booterUnload, "booter_unload"));
    printf("gsp.bin: image 0x%zx bytes, signature 0x%zx\n", elf_section(fw.gsp, ".fwimage").second, elf_section(fw.gsp, ".fwsignature_ga10x").second);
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
        uint64_t bars[4][3] = {};
        for (auto &b : bars)
            if (!f || fscanf(f, "%" SCNx64 " %" SCNx64 " %" SCNx64, &b[0], &b[1], &b[2]) != 3) fail("could not read %sresource", dir_.c_str());
        fclose(f);
        info.bar0 = bars[0][0], info.bar1 = bars[1][0], info.bar3 = bars[3][0];
        regsSize_ = bars[0][1] - bars[0][0] + 1;
        if (!info.bar0 || regsSize_ < 0x1000000) fail("BAR0 has 0x%" PRIx64 " bytes, want 16 MiB of registers", regsSize_);
        if (!(config32(4) & 2)) fail("memory access is off (echo 1 > %senable)", dir_.c_str());
        const int fd = open((dir_ + "resource0").c_str(), O_RDWR | O_SYNC | O_CLOEXEC);
        void *p = fd < 0 ? MAP_FAILED : mmap(nullptr, regsSize_, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) fail("%sresource0: %s", dir_.c_str(), strerror(errno));
        close(fd);
        regs_ = static_cast<volatile uint32_t *>(p);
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
    void log(const std::string &line) override {
        printf("%s\n", line.c_str());
        fflush(stdout);
    }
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
    volatile uint32_t *regs_ = nullptr;
    uint64_t regsSize_ = 0;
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
    printf("chip 0x%x (%s), boot register 0x%08x\n", id.chipset, id.name ? id.name : "not a GA10x", id.boot0);
    if (!id.name) return 1;
#ifdef __linux__ // kext_bus.hpp gets all of this from the registers
    const auto config = [&](uint32_t at) { return bus.rd32(0x88000 + at); };
    const auto bar = [&](uint32_t at) { return uint64_t(config(at + 4)) << 32 | (config(at) & ~15u); };
    const bool same = config(0) == bus.info.id && (config(8) & 0xff) == bus.info.revision && config(0x2c) == bus.info.subsystem &&
                      (config(0x10) & ~15u) == bus.info.bar0 && bar(0x14) == bus.info.bar1 && bar(0x1c) == bus.info.bar3;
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
    timed("channel set up", [&] { c.start(); });
    timed("first fence", [&] { c.fence(); });
    timed("shader, 64 numbers in host memory", [&] { test_collatz(c, 1, false); });
    timed("shader, 65536 numbers in host memory", [&] { test_collatz(c, 1024, false); });
    timed("shader, 65536 numbers in VRAM", [&] { test_collatz(c, 1024, true); });
    timed("1000 fences", [&] { for (int i = 0; i < 1000 && !interrupted; i++) c.fence(); }); // the ring wraps
    timed("channel freed", [&] { c.stop(); });
}

int start(const std::string &dir, double hold, const char *logs, bool withCompute) {
    const Firmware fw = read_firmware(dir);
    CardBus bus;
    if (print_identity(bus)) return 1;
    auto rom = read_rom(bus);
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
        if (withCompute) compute(bus, gsp, i);
        for (const uint64_t end = bus.now_us() + uint64_t(hold * 1e6); bus.now_us() < end && !interrupted;) gsp.poll(100000);
        good = true;
    } catch (const Error &e) {
        printf("FAILED: %s\n", e.what());
    }
    const bool clean = gsp.stop();
    for (int i = 0; logs && i < 3; i++) {
        const Memory &m = gsp.log_buffer(i);
        if (!m.cpu) continue;
        try {
            write_file(std::string(logs) + "/" + Gsp::log_name(i) + ".bin", m.cpu, m.size);
        } catch (const Error &e) {
            printf("%s\n", e.what());
        }
    }
    printf(clean ? "stopped, the card is as it was\n" : "NOT stopped cleanly: reset the card (or restart the machine) before the next start\n");
    printf(good && clean ? "PASS\n" : "FAIL\n");
    return good && clean ? 0 : 1;
}
#endif

int usage() {
    fprintf(stderr, "usage: windfall-nvidia identify | save-rom FILE | check ROM FWDIR | start|compute FWDIR [--hold SECONDS] [--logs DIR]\n");
    return 2;
}

} // namespace

int main(int argc, char **argv) try {
    const std::string command = argc > 1 ? argv[1] : "";
    if (command == "check" && argc == 4) return check_files(argv[2], argv[3]);
#if defined(__linux__) || defined(WINDFALL_MALUM)
    if (command == "identify" && argc == 2) {
        CardBus bus;
        return print_identity(bus);
    }
    if (command == "save-rom" && argc == 3) {
        CardBus bus;
        const auto rom = read_rom(bus);
        write_file(argv[2], rom.data(), rom.size());
        printf("%zu bytes in %s\n", rom.size(), argv[2]);
        return 0;
    }
    if ((command == "start" || command == "compute") && argc >= 3) {
        double hold = 0;
        const char *logs = nullptr;
        for (int i = 3; i < argc; i += 2) {
            if (i + 1 == argc) return usage();
            if (!strcmp(argv[i], "--hold")) hold = atof(argv[i + 1]);
            else if (!strcmp(argv[i], "--logs")) logs = argv[i + 1];
            else return usage();
        }
        return start(argv[2], hold, logs, command == "compute");
    }
#endif
    return usage();
} catch (const Error &e) {
    fprintf(stderr, "windfall-nvidia: %s\n", e.what());
    return 1;
}

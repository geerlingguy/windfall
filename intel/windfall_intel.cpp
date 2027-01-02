// SPDX-License-Identifier: MIT
// windfall-intel: the start of bring-up for Intel Arc B-series cards (Battlemage), on Linux and on macOS (Malum), where the kernel knows the card's address.
// Usage: WINDFALL_PCI=DDDD:BB:DD.F windfall-intel COMMAND
//   identify        the chip, and whether the card's own firmware started it well; only reads
//   details         the same, and wakes the graphics part up for a moment to read its VRAM, its cores and the state of its GuC.
//                   The card must have no driver, because that uses the same registers
//   start GUC.bin   starts the GuC with that file, prints the card's own table of its features, stops it, and does it all again.
//                   Writes to VRAM and registers; no driver, like details. Until the card's next reset the size of the GuC's
//                   protected memory stays set, to the same numbers as Linux's
//   jobs GUC.bin    the same, but gives every engine jobs that write numbers, and the copy engines one that copies, and then
//                   a compute engine some as macOS's kernel will. Resets the
//                   graphics part (not the card) before and after
//   video GUC.bin   the same on the video engines, which are a part of their own with a GuC of their own
//   shaders GUC.bin the same, then runs small compute shaders on the render and compute engines and checks what they write
//   outputs         starts the display engine, not the GuC, and prints the monitors with their modes. All pictures go off.
//                   Writes to registers; no driver, like details
//   picture SECONDS [WIDTHxHEIGHT[@HZ]]
//                   the same, then shows a test picture on every monitor, with its preferred mode or this one: bars, a gray ramp, a
//                   white frame, and one small square for the first monitor, two for the second. It moves the pointer, and
//                   changes to a second picture with the bars the other way around and back each second. Writes to VRAM
//   sound SECONDS [WIDTHxHEIGHT[@HZ]]
//                   Linux: the same as picture, with a quiet tone for one of the monitors. WINDFALL_SOUND_PCI is the address of the
//                   card's HD Audio function, which has no driver either
//   serve GUC.bin [any [WIDTHxHEIGHT[@HZ]]]
//                   macOS: starts the GuC and gives the card to the kernel, for Metal, until Ctrl-C or SIGTERM. With any, each
//                   monitor on the card also gets a desktop
//   lend GUC.bin FILE
//                   Linux: the same for programs with renderer/test/intel_kernel.c, which find the card through FILE
//   check GUC.bin   offline, no card: takes linux-firmware's xe/bmg_guc_70.bin apart
#include "displays.hpp"
#include "video.hpp"
#include "../video/service.hpp"
#include "share.hpp"
#include "shaders.hpp"

#include <algorithm>
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <csignal>
#include <optional>
#include <time.h>
#include <unistd.h>
#ifdef WINDFALL_MALUM
#include "malum_iokit.h"
#include "kext_bus.hpp"
#include "../displays/kernel_host.hpp"
#include "../amdgpu/sound_mac.hpp"
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include "sound_linux.hpp"
#endif

using namespace windfall::intel;

namespace {

#ifndef WINDFALL_MALUM
class SysfsBus final : public Bus {
public:
    explicit SysfsBus(bool write) {
        const char *pci = getenv("WINDFALL_PCI");
        unsigned domain, bus, device, function;
        int used = 0;
        if (!pci || sscanf(pci, "%4x:%2x:%2x.%1u%n", &domain, &bus, &device, &function, &used) != 4 || pci[used])
            fail("set WINDFALL_PCI to the card's address, such as 0004:03:00.0");
        dir_ = std::string("/sys/bus/pci/devices/") + pci + "/";
        const uint64_t vendor = number("vendor");
        id = uint16_t(number("device"));
        revision = uint8_t(number("revision"));
        if (vendor != 0x8086 || !is_battlemage(id)) fail("%s is not a Battlemage card (%04x:%04x)", pci, unsigned(vendor), id);
        char link[256];
        const ssize_t n = readlink((dir_ + "driver").c_str(), link, sizeof link - 1);
        if (write && n > 0) fail("%s has a driver (%s). Unbind it first", pci, std::string(link, size_t(n)).c_str());
        FILE *f = fopen((dir_ + "resource").c_str(), "r");
        uint64_t bars[3][3] = {};
        for (auto &b : bars)
            if (!f || fscanf(f, "%" SCNx64 " %" SCNx64 " %" SCNx64, &b[0], &b[1], &b[2]) != 3) fail("could not read %sresource", dir_.c_str());
        fclose(f);
        bar0 = bars[0][0], bar2 = bars[2][0];
        size_ = bar0 ? bars[0][1] - bar0 + 1 : 0;
        bar2Size = bar2 ? bars[2][1] - bar2 + 1 : 0;
        if (size_ < 0x1000000) fail("BAR0 has 0x%" PRIx64 " bytes, want 16 MiB", size_);
        uint8_t command = 0;
        const int config = open((dir_ + "config").c_str(), O_RDONLY | O_CLOEXEC);
        const bool read = config >= 0 && pread(config, &command, 1, 4) == 1;
        if (config >= 0) close(config);
        if (!read || !(command & 2)) fail("memory access is off (echo 1 > %senable)", dir_.c_str());
        const int fd = open((dir_ + "resource0").c_str(), (write ? O_RDWR : O_RDONLY) | O_SYNC | O_CLOEXEC);
        void *p = fd < 0 ? MAP_FAILED : mmap(nullptr, size_, write ? PROT_READ | PROT_WRITE : PROT_READ, MAP_SHARED, fd, 0);
        const int error = errno;
        if (fd >= 0) close(fd);
        if (p == MAP_FAILED) fail("%sresource0: %s", dir_.c_str(), strerror(error));
        regs_ = static_cast<volatile uint32_t *>(p);
    }
    void open_vram(uint64_t end) {
        if (bar2Size < end) fail("the CPU sees only %" PRIu64 " MiB of the VRAM", bar2Size >> 20);
        const int fd = open((dir_ + "resource2").c_str(), O_RDWR | O_SYNC | O_CLOEXEC);
        void *p = fd < 0 ? MAP_FAILED : mmap(nullptr, end, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        const int error = errno;
        if (fd >= 0) close(fd);
        if (p == MAP_FAILED) fail("%sresource2: %s", dir_.c_str(), strerror(error));
        vram_ = static_cast<volatile uint32_t *>(p);
        vramSize_ = end;
    }
    ~SysfsBus() override {
        if (vram_) munmap(const_cast<uint32_t *>(vram_), vramSize_);
        if (regs_) munmap(const_cast<uint32_t *>(regs_), size_);
    }
    uint32_t rd32(uint32_t reg) override { return regs_[check(reg) / 4]; }
    void wr32(uint32_t reg, uint32_t value) override { regs_[check(reg) / 4] = value; }
    void wr64(uint32_t reg, uint64_t value) override {
        if (reg & 7) fail("register 0x%x isn't aligned", reg);
        *reinterpret_cast<volatile uint64_t *>(regs_ + check(reg) / 4) = value;
    }
    uint32_t vram32(uint64_t at) override { return vram_[check_vram(at) / 4]; }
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
    uint16_t id = 0;
    uint8_t revision = 0;
    uint64_t bar0 = 0, bar2 = 0, bar2Size = 0;

private:
    uint64_t number(const char *name) const {
        FILE *f = fopen((dir_ + name).c_str(), "r");
        uint64_t v = 0;
        const bool read = f && fscanf(f, "%" SCNx64, &v) == 1;
        if (f) fclose(f);
        if (!read) fail("could not read %s%s", dir_.c_str(), name);
        return v;
    }
    uint32_t check(uint32_t reg) const {
        if (reg & 3 || reg >= size_) fail("register 0x%x is outside of BAR0", reg);
        return reg;
    }
    uint64_t check_vram(uint64_t at) const {
        if (at & 3 || at >= vramSize_) fail("VRAM address 0x%" PRIx64 " isn't mapped", at);
        return at;
    }
    std::string dir_;
    volatile uint32_t *vram_ = nullptr;
    uint64_t vramSize_ = 0;
    volatile uint32_t *regs_ = nullptr;
    uint64_t size_ = 0;
};

using CardBus = SysfsBus;
#else
class CardBus : public KextBus {
public:
    explicit CardBus(bool) : bar2Size(vram_size()) {}
    void open_vram(uint64_t end) const {
        if (bar2Size < end) fail("the CPU sees only %" PRIu64 " MiB of the VRAM", bar2Size >> 20);
    }
    const uint64_t bar0 = 0, bar2 = 0, bar2Size; // the kernel doesn't tell where they are
};
#endif

int show(bool more) {
    CardBus bus(more);
    const char *name = model(bus.id);
    printf("%s, PCI ID 8086:%04x rev %02x\n", name ? name : "a Battlemage card", bus.id, bus.revision);
    printf("BAR0 0x%" PRIx64 ", BAR2 0x%" PRIx64 " with %" PRIu64 " MiB\n", bus.bar0, bus.bar2, bus.bar2Size >> 20);
    const Identity id = identify(bus);
    printf("graphics %u.%02u step %u, media %u.%02u step %u%s\n", id.graphics / 100, id.graphics % 100, id.graphicsStep, id.media / 100,
           id.media % 100, id.mediaStep, id.known ? "" : ": NOT a Battlemage's");
    printf("the card's own firmware: start %s (%u), VRAM %s\n", id.bootFailed ? "FAILED" : "without a failure", id.bootStatus, id.vramReady ? "ready" : "NOT ready");
    printf("VRAM temperature: %u C\n", id.vramTemperature);
    fflush(stdout);
    if (!more) return id.known && !id.bootFailed && id.vramReady ? 0 : 1;
    const Details d = details(bus, id);
    printf("VRAM %" PRIu64 " MiB, %" PRIu64 " MiB of it usable, GGTT at 0x%" PRIx64 "\n", d.vram >> 20, d.usable >> 20, d.ggtt);
    printf("Xe cores: %u for graphics, %u for compute, with %u vector engines each; %u L3 nodes\n", d.geometryCores, d.computeCores, d.unitsPerCore, d.l3Nodes);
    printf("GPU temperature: %u C (register 0x%08x)\n", d.packageTemperature & 0xff, d.packageTemperature);
    printf("GuC status 0x%08x: %s\n", d.guc, d.gucInReset ? "in reset" : "NOT in reset");
    if (bus.bar2Size < d.vram) printf("the CPU sees only %" PRIu64 " MiB of the VRAM at a time\n", bus.bar2Size >> 20);
    return 0;
}

std::vector<uint8_t> load(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) fail("%s: %s", path, strerror(errno));
    std::vector<uint8_t> b;
    uint8_t buffer[65536];
    for (size_t n; (n = fread(buffer, 1, sizeof buffer, f)) > 0;) b.insert(b.end(), buffer, buffer + n);
    fclose(f);
    return b;
}

int start(const char *path) {
    const auto file = load(path);
    CardBus bus(true);
    const Identity id = identify(bus);
    const Details d = details(bus, id);
    Guc guc(bus, id, d, file, bus.id, bus.revision);
    bus.open_vram(Guc::kVram + guc.size());
    std::vector<uint32_t> first;
    for (int run = 1; run <= 2; run++) {
        printf("start %d...\n", run);
        fflush(stdout);
        guc.start();
        printf("the GuC is ready after %" PRIu64 " us, status 0x%08x\n", guc.startedIn, guc.status);
        fflush(stdout);
        const auto words = guc.hardware();
        if (run == 1) {
            first = words;
            printf("the card's own table, %zu words:\n", words.size());
            for (size_t i = 0; i + 2 <= words.size(); i += 2 + words[i + 1]) {
                printf("  [%u]", words[i]);
                for (uint32_t k = 0; k < words[i + 1]; k++) printf(" %u", words[i + 2 + k]);
                printf("\n");
            }
        } else if (words != first) {
            fail("the second start gives another table");
        }
        guc.stop();
        printf("stopped\n");
        fflush(stdout);
    }
    printf("PASS: the GuC starts, answers and stops, twice\n");
    return 0;
}

int jobs(const char *path, bool shaders) {
    const auto file = load(path);
    CardBus bus(true);
    const Identity id = identify(bus);
    const Details d = details(bus, id);
    Guc guc(bus, id, d, file, bus.id, bus.revision, Guc::Mode::Work);
    bus.open_vram(d.usable); // as programs on macOS see it
    for (int run = 1; run <= 2; run++) {
        printf("start %d...\n", run);
        fflush(stdout);
        guc.start();
        printf("the GuC is ready after %" PRIu64 " us, status 0x%08x, and has its queues\n", guc.startedIn, guc.status);
        fflush(stdout);
        if (shaders && run == 2) { // the first time at the clock that the card starts with
            const Clocks clocks(guc);
            printf("the GuC chooses a clock from %u to %u MHz now\n", clocks.lowest, clocks.highest);
            fflush(stdout);
        }
        for (const auto &line : first_jobs(guc)) printf("  %s\n", line.c_str());
        fflush(stdout);
        printf("  as macOS's kernel gives them: 700 jobs right, %.0f us each\n", test_shared(guc, d));
        test_contexts(guc, d, facts(guc, id, d, parse_guc(file), bus.id));
        printf("  three programs with a space of their own: 450 jobs right\n");
        fflush(stdout);
        test_copier(guc, Shared::kClients);
        printf("  copies of rows right\n");
        fflush(stdout);
        if (shaders)
            for (const auto &line : first_shaders(guc, d)) printf("  %s\n", line.c_str());
        guc.stop();
        printf("stopped\n");
        fflush(stdout);
    }
    printf("PASS: every engine runs jobs%s, twice\n", shaders ? ", and shaders run" : "");
    return 0;
}

int video(const char *path) {
    const auto file = load(path);
    CardBus bus(true);
    const Identity id = identify(bus);
    const Details d = details(bus, id);
    VideoBus part(bus);
    Guc graphics(bus, id, d, file, bus.id, bus.revision, Guc::Mode::Work), guc(part, id, d, file, bus.id, bus.revision, Guc::Mode::Video);
    bus.open_vram(d.usable);
    for (int run = 1; run <= 2; run++) {
        printf("start %d...\n", run);
        fflush(stdout);
        if (run == 2) graphics.start(); // as in macOS. The first time alone
        guc.start();
        printf("the video part's GuC is ready after %" PRIu64 " us, status 0x%08x, and has its queues\n", guc.startedIn, guc.status);
        fflush(stdout);
        if (run == 2) {
            const Clocks clocks(guc);
            printf("it chooses a clock from %u to %u MHz now\n", clocks.lowest, clocks.highest);
            fflush(stdout);
        }
        for (const auto &line : first_jobs(guc)) printf("  %s\n", line.c_str());
        guc.stop();
        if (run == 2) {
            for (const auto &line : first_jobs(graphics)) printf("  %s\n", line.c_str());
            graphics.stop();
        }
        printf("stopped\n");
        fflush(stdout);
    }
    printf("PASS: every video engine runs jobs, twice\n");
    return 0;
}

// files: to decode. Or a directory for what the encoder makes of a test picture
int films(const char *path, const std::vector<std::string> &files, const char *out) {
    const auto file = load(path);
    CardBus bus(true);
    const Identity id = identify(bus);
    const Details d = details(bus, id);
    VideoBus part(bus);
    Guc graphics(bus, id, d, file, bus.id, bus.revision, Guc::Mode::Work), guc(part, id, d, file, bus.id, bus.revision, Guc::Mode::Video);
    bus.open_vram(d.usable);
    graphics.start(), guc.start();
    const Clocks clocks(guc), copies(graphics);
    uint32_t bad;
    {
        constexpr uint64_t kBytes = 2ull << 30;
        VideoEngines engines(guc, graphics, 1, Shared::kClients, kBytes);
        uint64_t taken = 0;
        uint32_t pieces = 0;
        const VideoMemory memory{[&](uint64_t bytes, bool, VideoMemory::Piece &p) {
                                     bytes = (bytes + 0xffff) & ~0xffffull;
                                     if (bytes > kBytes - taken) return false;
                                     p = {Shared::kClients + taken, nullptr, 0}, taken += bytes, pieces++;
                                     return true;
                                 },
                                 [&](const VideoMemory::Piece &) { if (!--pieces) taken = 0; }};
        printf("%zu video engines, up to %u MHz\n", engines.decoders(), clocks.highest), fflush(stdout);
        bad = out ? encode_tests(engines, memory, out) : decode_files(engines, memory, files);
    }
    guc.stop(), graphics.stop();
    if (bad) fail("%u of them went wrong", bad);
    printf("PASS: everything %s\n", out ? "encoded" : "decoded");
    return 0;
}

void draw_test(Bus &bus, const Display::Picture &p, uint32_t number, bool other) {
    static constexpr uint32_t kBars[] = {0xffffff, 0xffff00, 0x00ffff, 0x00ff00, 0xff00ff, 0xff0000, 0x0000ff, 0x000000};
    for (uint32_t y = 0; y < p.height; y++)
        for (uint32_t x = 0; x < p.width; x++) {
            const uint32_t gray = x * 255 / (p.width - 1), bar = x * 8 / p.width, square = (x - 64) / 32;
            const bool frame = x < 4 || y < 4 || x >= p.width - 4 || y >= p.height - 4;
            const bool mark = y >= 64 && y < 88 && x >= 64 && square % 2 == 0 && (x - 64) % 32 < 24 && square / 2 < number;
            const uint32_t v = frame ? 0xffffff : mark ? 0x202020 : y >= p.height * 3 / 4 ? gray * 0x10101 : kBars[other ? 7 - bar : bar];
            bus.set_vram32(p.vram + uint64_t(y) * p.pitch + x * 4, 0xff000000 | v);
        }
}

int pictures(double seconds, const char *want, [[maybe_unused]] bool sound = false) {
    unsigned width = 0, height = 0, hz = 0;
    if (want && sscanf(want, "%ux%u@%u", &width, &height, &hz) < 2) fail("%s is no mode, such as 1920x1080@60", want);
    CardBus bus(true);
    const Identity id = identify(bus);
    const Details d = details(bus, id);
    Display display(bus);
    display.start();
    const auto outputs = display.outputs();
    for (const auto &o : outputs) {
        printf("%s: %s", o.name().c_str(), o.connected ? "a monitor" : "nothing");
        if (o.connected && !o.monitorKnown) printf(" that doesn't tell what it can do");
        if (o.monitorKnown) {
            printf(", %s, over %s", o.monitor.name, o.displayPort ? "DisplayPort" : o.monitor.hdmi ? "HDMI" : "DVI");
            if (o.displayPort) printf(" %u.%u, up to %u lanes at %.2f Gbit/s%s", o.sink.revision >> 4, o.sink.revision & 15, o.sink.lanes, o.sink.rate * 0.27, o.sink.adapter ? ", through an adapter" : "");
            printf("%s\n ", o.monitor.pcm ? ", with sound" : "");
            for (const auto &m : o.monitor.modes)
                if (o.can_send(m)) printf(" %ux%u@%.2f", m.hdisplay, m.vdisplay, m.millihertz() / 1e3);
        }
        printf("\n");
    }
    fflush(stdout);
    if (seconds <= 0) return 0;
    constexpr uint64_t kPictures = 512ull << 20, kEach = 48 << 20; // two for each head, and the pointer
    bus.open_vram(kPictures + 9 * kEach);
    if (d.usable < kPictures + 9 * kEach) fail("not enough VRAM");
    display.window(kPictures, 9 * kEach);
    for (uint32_t i = 0; i < 128 * 128; i++) bus.set_vram32(kPictures + 8 * kEach + i * 4, i % 128 <= i / 128 && i / 128 < 96 ? 0xffff8000 : 0);
    struct Shown {
        uint32_t head, flips = 0, late = 0;
        Display::Picture pictures[2];
        windfall::Mode mode;
    };
    std::vector<Shown> shown;
    uint32_t failed = 0;
    for (const auto &o : outputs) {
        if (!o.monitorKnown || shown.size() == Display::kHeads) continue;
        const windfall::Mode *m = nullptr;
        windfall::Mode found;
        for (const auto &x : o.monitor.modes)
            if (!m && o.can_send(x)) m = &x;
        if (want && windfall::find_mode(o.monitor.modes, width, height, hz, found) && o.can_send(found)) m = &found;
        if (!m) { printf("%s: no mode that can be sent\n", o.name().c_str()), failed++; continue; }
        Shown s{uint32_t(shown.size()), 0, 0, {}, *m};
        for (uint32_t i = 0; i < 2; i++) {
            s.pictures[i] = {kPictures + (s.head * 2 + i) * kEach, m->hdisplay, m->vdisplay, (m->hdisplay * 4u + 255) & ~255u};
            draw_test(bus, s.pictures[i], s.head + 1, i);
        }
        try {
            const uint64_t begin = bus.now_us();
            display.show(o, *m, s.pictures[0], s.head);
            printf("%s: %ux%u at %.2f Hz, set in %.0f ms\n", o.name().c_str(), m->hdisplay, m->vdisplay, m->millihertz() / 1e3, double(bus.now_us() - begin) / 1e3);
            display.pointer_image(kPictures + 8 * kEach, s.head);
            shown.push_back(s);
        } catch (const Error &e) {
            printf("%s: NO picture: %s\n", o.name().c_str(), e.what()), failed++;
        }
        fflush(stdout);
    }
    bus.delay_us(50000);
    for (const auto &s : shown) {
        const uint32_t before = display.frames(s.head);
        const uint64_t begin = bus.now_us();
        bus.delay_us(500000);
        printf("head %u: %.2f frames a second, line %u, %s\n", s.head, double(display.frames(s.head) - before) * 1e6 / double(bus.now_us() - begin), display.line(s.head), display.describe(s.head).c_str());
        fflush(stdout);
    }
#ifndef WINDFALL_MALUM
    std::unique_ptr<Tone> tone;
    if (sound) {
        printf("with sound:\n%s", display.sounds().c_str());
        tone = std::make_unique<Tone>();
        tone->start(display.sounds());
        fflush(stdout);
    }
#endif
    const uint64_t begin = bus.now_us();
    for (uint32_t tick = 1; double(bus.now_us() - begin) < seconds * 1e6; tick++) {
        bus.delay_us(10000);
        for (auto &s : shown) {
            const auto &p = s.pictures[0];
            display.pointer(true, int32_t(tick * 8 % (p.width + 128)) - 128, int32_t(tick * 3 % (p.height + 128)) - 128, s.head);
            if (tick % 100 == 0) display.flip(s.pictures[++s.flips % 2], s.head) ? void() : void(s.late++);
        }
    }
    for (const auto &s : shown) printf("head %u: %u changes of the picture, %u not taken; %s\n", s.head, s.flips, s.late, display.describe(s.head).c_str());
#ifndef WINDFALL_MALUM
    if (tone && !tone->end()) failed++;
#endif
    display.stop();
    printf("%s: %zu of %zu monitors had a picture\n", failed || shown.empty() ? "FAIL" : "PASS", shown.size(), shown.size() + failed);
    return failed || shown.empty();
}

#ifdef WINDFALL_MALUM
volatile sig_atomic_t interrupted = 0;

// The desktop on the card's monitors. Whatever goes wrong here, programs keep the card
class Monitors {
public:
    Monitors(CardBus &bus, Guc &guc, uint64_t window, const windfall::Mode &size) : bus_(bus), window_(window), display_(bus), heads_(display_, bus), kernel_(bus.connection()) {
        const uint64_t caps = bus.caps();
        attempt("start", [&] {
            if ((caps & (WF_CAP_DISPLAYS | WF_CAP_SCANOUT)) != (WF_CAP_DISPLAYS | WF_CAP_SCANOUT)) fail("this kernel has no display for each of several monitors");
            const auto allocate = [&](uint64_t pictures, uint64_t glyphs) {
                constexpr uint64_t kWhole = 2 << 20;
                const uint64_t from = Shared::kClients, behind = from + pictures;
                kept_ = (pictures + glyphs + kWhole - 1) & ~(kWhole - 1);
                bus_.open_vram(from + kept_);
                for (uint64_t i = 0; i < glyphs; i += 4) bus_.set_vram32(behind + i, 0);
                return windfall::displays::Area{from, behind};
            };
            desktop_ = std::make_unique<windfall::displays::Desktop>(heads_, allocate, kernel_, caps, false, size);
            display_.start();
            display_.window(Shared::kClients, kept_);
            windfall::displays::SecondScreen::Host second;
            second.allocate = [this](uint64_t bytes, uint64_t &handle, uint64_t &address) {
                if (!window_ || !bus_.allocate(bytes, WF_ALLOC_HOST, handle)) return false;
                address = window_ + (handle - WF_HOST_OFFSET);
                return true;
            };
            second.release = [this](uint64_t handle) { bus_.release(handle); };
            second.show = [this](uint64_t handle, uint32_t width, uint32_t height, uint32_t pitch, uint64_t &held) { return bus_.second_screen(handle, width, height, pitch, held); };
            uint32_t id = 2; // Shared has 1
            desktop_->open([&](bool) {
                auto c = std::make_unique<Copier>(guc, id++, Shared::kClients, kept_);
                copiers_.push_back(c.get());
                return c;
            }, &second);
        });
    }
    uint64_t kept() const { return kept_; } // for Shared::handoff()
    void handed_off() {
        for (Copier *const c : desktop_ ? copiers_ : std::vector<Copier *>{}) c->through([this](uint32_t id) { bus_.push(id); });
    }
    bool tick() { // about once a millisecond
        attempt("later", [&] { desktop_->tick(); });
        if (++ticks_ % 64 == 0) tell_sounds(desktop_ ? display_.sounds() : "");
        return desktop_ != nullptr;
    }
    void end() { // before the kernel gives the card back
        attempt("at the end", [&] { desktop_->end(), display_.stop(); });
        tell_sounds("");
        for (uint32_t i = 0; i < 1000 && desktop_ && !std::all_of(copiers_.begin(), copiers_.end(), [](Copier *c) { return c->done(); }); i++) bus_.delay_us(1000);
    }
    void taken_back() {
        for (Copier *const c : desktop_ ? copiers_ : std::vector<Copier *>{}) c->through({});
        desktop_.reset();
    }

private:
    void tell_sounds(const std::string &now) { // to `windfall-amdgpu audio`, another process
        if (now == sounds_) return;
        sounds_ = now;
        const char *const half = WINDFALL_INTEL_SOUNDS ".new";
        FILE *f = fopen(half, "w");
        if (!f) return;
        fputs(now.c_str(), f);
        if (fclose(f) || rename(half, WINDFALL_INTEL_SOUNDS)) unlink(half);
    }
    template <class F> void attempt(const char *what, F f) {
        try {
            if (desktop_ || !strcmp(what, "start")) f();
        } catch (const std::runtime_error &e) {
            printf("no picture on the card, %s: %s\n", what, e.what());
            fflush(stdout);
            broken_ = std::move(desktop_); // its contexts may still have work, and the GuC belongs to the kernel
        }
    }
    CardBus &bus_;
    const uint64_t window_; // on the bus, or 0
    Display display_;
    Heads heads_;
    windfall::displays::KernelHost kernel_;
    uint64_t kept_ = 0;
    uint32_t ticks_ = 0;
    std::string sounds_;
    std::vector<Copier *> copiers_; // the desktop's
    std::unique_ptr<windfall::displays::Desktop> desktop_, broken_;
};

// The card's video engines for other programs' VideoToolbox (video/). The card works without them too
class Video {
public:
    Video(CardBus &bus, Guc &graphics, const Identity &id, const Details &d, const std::vector<uint8_t> &file, const HostWindow &host) : bus_(bus), host_(host), part_(bus) {
        if (!host.bytes) return;
        attempt([&] {
            guc_ = std::make_unique<Guc>(part_, id, d, file, bus.id, bus.revision, Guc::Mode::Video);
            guc_->start();
            clocks_.emplace(*guc_);
            constexpr uint64_t kWhole = 2 << 20;
            engines_ = std::make_unique<VideoEngines>(*guc_, graphics, 63, Shared::kClients, (d.usable & ~(kWhole - 1)) - Shared::kClients); // the last context before Shared's own
        });
    }
    ~Video() {
        service_.reset(), engines_.reset();
        if (guc_) guc_->stop();
    }
    void handed_off() {
        if (!engines_) return;
        attempt([&] {
            engines_->through([this](uint32_t id) { bus_.push(id); });
            memory_.allocate = [this](uint64_t bytes, bool host, VideoMemory::Piece &p) {
                uint64_t at = 0;
                if (!bus_.allocate(bytes, host ? WF_ALLOC_HOST : WF_ALLOC_TOP, at)) return false;
                const uint64_t offset = host ? at - WF_HOST_OFFSET : at;
                p = {host ? host_.address + offset : offset, host ? reinterpret_cast<uint8_t *>(const_cast<uint32_t *>(host_.cpu)) + offset : nullptr, at};
                return true;
            };
            memory_.release = [this](const VideoMemory::Piece &p) { bus_.release(p.handle); };
            service_ = std::make_unique<windfall::video::Service>(windfall::video::card<EncodeSession, DecodeSession>(*engines_, memory_, EncodeSession::parameter_sets), windfall::video::socket_path());
            printf("%zu video engines, up to %u MHz, at %s\n", engines_->decoders(), clocks_->highest, windfall::video::socket_path()), fflush(stdout);
        });
    }
    void end() { service_.reset(); } // before the kernel gives the card back
    void taken_back() {
        if (engines_) engines_->through({});
    }

private:
    template <class F> void attempt(F f) {
        try {
            f();
        } catch (const std::runtime_error &e) {
            printf("no video encoder and decoder: %s\n", e.what()), fflush(stdout);
            service_.reset();
        }
    }
    CardBus &bus_;
    const HostWindow host_;
    VideoBus part_;
    VideoMemory memory_;
    std::unique_ptr<Guc> guc_;
    std::optional<Clocks> clocks_;
    std::unique_ptr<VideoEngines> engines_;
    std::unique_ptr<windfall::video::Service> service_;
};

int serve(const char *path, bool monitors, const char *want) {
    windfall::Mode size{};
    if (want) {
        unsigned width = 0, height = 0, hz = 0;
        if (sscanf(want, "%ux%u@%u", &width, &height, &hz) < 2) fail("%s is no mode, such as 1920x1080@60", want);
        size.hdisplay = uint16_t(width), size.vdisplay = uint16_t(height), size.clock = hz;
    }
    const auto file = load(path);
    CardBus bus(true);
    if (bus.runs()) fail("the kernel has the card already: is another windfall-intel running?");
    const Identity id = identify(bus);
    const Details d = details(bus, id);
    struct sigaction action {};
    action.sa_handler = [](int) { interrupted = 1; };
    for (const int s : {SIGINT, SIGTERM, SIGHUP}) sigaction(s, &action, nullptr);
    Guc guc(bus, id, d, file, bus.id, bus.revision, Guc::Mode::Work);
    bus.open_vram(Guc::kVram + guc.size());
    guc.start();
    HostWindow host = bus.host();
    std::optional<Shared> queue;
    try {
        queue.emplace(guc, d, host);
    } catch (const Error &e) {
        if (!host.bytes) throw;
        printf("without the host's memory: %s\n", e.what());
        guc.stop(); // the GuC doesn't go on with a queue that failed
        guc.start();
        host = {};
        queue.emplace(guc, d);
    }
    const Clocks clocks(guc);
    std::string error;
    {
        Shared &shared = *queue;
        std::optional<Monitors> screens;
        if (monitors) screens.emplace(bus, guc, host.address, size);
        shared.open_contexts(24, facts(guc, id, d, parse_guc(file), bus.id)); // programs that draw have one each
        Video video(bus, guc, id, d, file, host);
        Shared::Handoff h = shared.handoff(screens ? screens->kept() : 0);
        if (!host.bytes) h[11] = bus.host().bytes; // nothing of it for programs
        bus.hand_off(h);
        if (screens) screens->handed_off();
        video.handed_off();
        const char *name = model(bus.id);
        printf("macOS has the %s: %" PRIu64 " MiB of VRAM for programs, %u to %u MHz\n", name ? name : "card", h[7] >> 20, clocks.lowest, clocks.highest);
        fflush(stdout);
        const bool printClock = getenv("WINDFALL_CLOCK");
        uint64_t sum = 0, looked = 0;
        uint32_t seen = 0, most = 0, least = ~0u;
        try {
            for (uint32_t i = 0; !interrupted; i++) {
                const bool shows = screens && screens->tick(), often = shows || printClock;
                if (bus.now_us() - looked >= 50000) { // by the clock, as ticks take longer with monitors. The GuC gives a job that doesn't give way 640 ms
                    looked = bus.now_us();
                    if (const std::string slow = shared.watch(); !slow.empty()) printf("%s\n", slow.c_str()), fflush(stdout);
                    guc.listen(); // what the GuC reports, such as a page fault. The kernel only writes to it
                }
                bus.delay_us(often ? 1000 : 100000);
                if (!printClock) continue; // WINDFALL_CLOCK=1: its clock, each second
                const uint32_t is = Clocks::now(bus);
                sum += is, most = std::max(most, is), least = std::min(least, is);
                if (++seen < 1000) continue;
                printf("%u to %u MHz, %u on average\n", least, most, uint32_t(sum / seen)), fflush(stdout);
                seen = most = 0, sum = 0, least = ~0u;
            }
            if (screens) screens->end();
        } catch (const Error &e) {
            error = std::string(e.what()) + ". " + guc.describe(shared.engine());
            if (const std::string job = shared.watch(0); !job.empty()) printf("%s\n", job.c_str()), fflush(stdout); // if it wasn't named yet
        }
        video.end();
        bus.take_back();
        shared.returned();
        video.taken_back();
        if (screens) screens->taken_back();
        if (error.empty()) bus.delay_us(100000); // for the last job. If that isn't enough, the stop below resets the graphics part
    }
    queue.reset();
    guc.stop();
    if (!error.empty()) fail("%s", error.c_str());
    printf("stopped\n");
    return 0;
}
#else
volatile sig_atomic_t interrupted = 0;

// Linux has no kernel part: renderer/test/intel_kernel.c is it, in each program, and learns from `to` what is where
int lend(const char *path, const char *to) {
    const auto file = load(path);
    CardBus bus(true);
    const Identity id = identify(bus);
    const Details d = details(bus, id);
    struct sigaction action {};
    action.sa_handler = [](int) { interrupted = 1; };
    for (const int s : {SIGINT, SIGTERM, SIGHUP}) sigaction(s, &action, nullptr);
    Guc guc(bus, id, d, file, bus.id, bus.revision, Guc::Mode::Work);
    bus.open_vram(d.usable);
    guc.start();
    std::string error;
    {
        Shared shared(guc, d);
        const Clocks clocks(guc);
        shared.open_contexts(24, facts(guc, id, d, parse_guc(file), bus.id));
        std::optional<Storm> storm;
        if (const char *how = getenv("WINDFALL_STORM")) storm.emplace(guc, d, how); // beside the programs (shaders.hpp)
        const Shared::Handoff h = shared.handoff();
        const std::string half = std::string(to) + ".new";
        FILE *f = fopen(half.c_str(), "w");
        if (!f) fail("can't write %s", half.c_str());
        fprintf(f, "pci /sys/bus/pci/devices/%s\n", getenv("WINDFALL_PCI"));
        for (const uint64_t v : h) fprintf(f, "%" PRIx64 "\n", v);
        if (fclose(f) || rename(half.c_str(), to)) fail("can't write %s", to);
        printf("lent: WINDFALL_INTEL_CARD=%s, %u to %u MHz\n", to, clocks.lowest, clocks.highest), fflush(stdout);
        try {
            for (uint32_t i = 0; !interrupted; i++) {
                guc.listen(), bus.delay_us(10000);
                if (!storm || i % 100) continue;
                if (const std::string line = storm->look(); !line.empty() && i % 1000 == 0) printf("%s\n", line.c_str()), fflush(stdout);
            }
        } catch (const Error &e) {
            error = std::string(e.what()) + ". " + guc.describe(storm ? storm->engine() : shared.engine());
        }
        if (storm) storm->end();
        unlink(to);
        bus.delay_us(100000);
        shared.returned();
    }
    guc.stop();
    if (!error.empty()) fail("%s", error.c_str());
    printf("stopped\n");
    return 0;
}
#endif

int check(const char *path) {
    const GucFile g = parse_guc(load(path));
    printf("GuC %u.%u.%u, submission interface %u.%u.%u\n", g.major, g.minor, g.patch, g.submitMajor, g.submitMinor, g.submitPatch);
    printf("code 0x%x bytes at 0x%x, key 0x%x at 0x%x, %u KiB of VRAM for itself\n", g.codeSize, g.codeAt, g.keySize, g.keyAt, g.privateSize >> 10);
    return 0;
}

} // namespace

int main(int argc, char **argv) {
    try {
        const std::string command = argc > 1 ? argv[1] : "";
        if (argc == 2 && command == "identify") return show(false);
        if (argc == 2 && command == "details") return show(true);
        if (argc == 2 && command == "outputs") return pictures(0, nullptr);
        if ((argc == 3 || argc == 4) && command == "picture") return pictures(atof(argv[2]), argc == 4 ? argv[3] : nullptr);
        if (argc == 3 && command == "start") return start(argv[2]);
        if (argc == 3 && command == "jobs") return jobs(argv[2], false);
        if (argc == 3 && command == "video") return video(argv[2]);
        if (argc >= 4 && command == "decode") return films(argv[2], {argv + 3, argv + argc}, nullptr);
        if (argc == 4 && command == "encode") return films(argv[2], {}, argv[3]);
        if (argc == 3 && command == "shaders") return jobs(argv[2], true);
#ifdef WINDFALL_MALUM
        if (argc >= 3 && argc <= 5 && command == "serve" && (argc == 3 || !strcmp(argv[3], "any"))) return serve(argv[2], argc > 3, argc > 4 ? argv[4] : nullptr);
#else
        if ((argc == 3 || argc == 4) && command == "sound") return pictures(atof(argv[2]), argc == 4 ? argv[3] : nullptr, true);
        if (argc == 4 && command == "lend") return lend(argv[2], argv[3]);
#endif
        if (argc == 3 && command == "check") return check(argv[2]);
        fprintf(stderr, "usage: [WINDFALL_PCI=DDDD:BB:DD.F] windfall-intel identify|details|outputs|picture SECONDS [MODE], or windfall-intel start|jobs|video|shaders|serve|check GUC.bin, or windfall-intel decode GUC.bin FILE.h264|FILE.hevc ..., or windfall-intel encode GUC.bin DIRECTORY. Linux needs the address, and has sound SECONDS [MODE], and lend GUC.bin FILE for serve\n");
        return 2;
    } catch (const Error &e) {
        fflush(stdout);
        fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    }
}

// SPDX-License-Identifier: MIT
// Runs gsp.cpp against a simulated GA106: its flash, the GSP and SEC2 Falcons with their loaders and signature check,
// and a stand-in for the GSP firmware that reads its arguments and answers messages. It checks the order of the steps,
// the addresses and the layouts in memory. It can't tell whether real hardware agrees, and it checks no real signature.
// Offsets are written out here, not taken from gsp_abi.hpp, so that a mistake there shows.
// Usage: gsp_sim [FWDIR]   made-up firmware files, or with FWDIR the real ones (570.144)
#include "gsp.hpp"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace windfall::nvidia;
using Bytes = std::vector<uint8_t>;

namespace {

int problems;
const char *current = "";
void bad(const char *format, ...) __attribute__((format(printf, 1, 2)));
void bad(const char *format, ...) {
    va_list args;
    va_start(args, format);
    printf("  WRONG (%s): ", current);
    vprintf(format, args);
    printf("\n");
    va_end(args);
    if (++problems > 40) exit(1);
}
#define CHECK(condition) do { if (!(condition)) bad("line %d: %s", __LINE__, #condition); } while (0)

template <class T> T at(const Bytes &b, size_t offset) {
    T v{};
    if (offset + sizeof v > b.size()) bad("read at 0x%zx of 0x%zx", offset, b.size());
    else memcpy(&v, b.data() + offset, sizeof v);
    return v;
}
template <class T> void set(Bytes &b, size_t offset, T v) {
    if (offset + sizeof v > b.size()) b.resize(offset + sizeof v);
    memcpy(b.data() + offset, &v, sizeof v);
}
void words(Bytes &b, size_t offset, std::initializer_list<uint32_t> list) {
    for (const uint32_t v : list) set(b, offset, v), offset += 4;
}

constexpr uint64_t M = 1 << 20, kVram = 12288 * M;
constexpr uint32_t kChecks = 384; // bytes of a signature

// What a Falcon must have been given before it runs a program
struct Program {
    Bytes code, data;                // data without the signature
    uint32_t codeTo = 0, dataTo = 0; // where in the Falcon
    uint32_t signature = 0, engine = 0, id = 0, vector = 0;
    std::map<uint32_t, Bytes> accepted; // by the fuses' version
};
struct Files {
    Firmware fw;
    Program load, unload;
};

Bytes pattern(size_t size, uint32_t seed) {
    Bytes b(size);
    for (auto &v : b) seed = seed * 1103515245 + 12345, v = uint8_t(seed >> 16);
    return b;
}

Bytes made_up_booter(uint32_t seed, uint32_t codeSize, uint32_t dataSize) {
    Bytes f;
    const uint32_t header = 0x18, data = 0x400;
    words(f, 0, {0x10de, 1, 0, header, data, 0x100 + codeSize + dataSize});
    words(f, header, {0x40, 2 * kChecks, 0x340, 0x344, 0x348, 12, 0x354, 0x358, 36});
    for (uint32_t i = 0; i < 2 * kChecks; i++) set(f, 0x40 + i, uint8_t(0x50 + i / kChecks + seed)); // the newest first
    words(f, 0x340, {0x100 + codeSize + 0x10, 0, /* fuse version, engine, id */ 2, 1, 3, /* signatures */ 2});
    words(f, 0x358, {0, 0x100, 0x100 + codeSize, dataSize, 1, 0x100, codeSize, 0x100, 0});
    f.resize(data);
    const Bytes body = pattern(0x100 + codeSize + dataSize, seed);
    f.insert(f.end(), body.begin(), body.end());
    return f;
}
// Offsets as in the real files, looked up by hand; the made-up ones use the same format.
Program booter_program(const Bytes &file) {
    Program p;
    const uint32_t hs = at<uint32_t>(file, 12), data = at<uint32_t>(file, 16), load = at<uint32_t>(file, hs + 28);
    const uint32_t meta = at<uint32_t>(file, hs + 16), n = at<uint32_t>(file, at<uint32_t>(file, hs + 24));
    const uint32_t code = at<uint32_t>(file, load + 20), codeSize = at<uint32_t>(file, load + 24);
    const uint32_t d = at<uint32_t>(file, load + 8), dataSize = at<uint32_t>(file, load + 12);
    p.code.assign(file.begin() + data + code, file.begin() + data + code + codeSize);
    p.data.assign(file.begin() + data + d, file.begin() + data + d + dataSize);
    p.signature = at<uint32_t>(file, at<uint32_t>(file, hs + 8)) - d;
    p.vector = code;
    p.engine = at<uint32_t>(file, meta + 4);
    p.id = at<uint32_t>(file, meta + 8);
    const uint32_t version = at<uint32_t>(file, meta), signatures = at<uint32_t>(file, hs);
    for (uint32_t i = 0; i < n; i++) {
        const auto from = file.begin() + signatures + i * kChecks;
        p.accepted[version - i] = Bytes(from, from + kChecks);
    }
    return p;
}

Bytes made_up_elf() {
    const char names[] = "\0.fwimage\0.fwsignature_ad10x\0.fwsignature_ga10x\0.shstrtab";
    const Bytes image = pattern(5 * M + 0x3000, 7);
    Bytes f = {0x7f, 'E', 'L', 'F', 2, 1, 1};
    f.resize(64);
    const uint64_t signature = 64 + image.size(), strings = signature + 0x2000, table = (strings + sizeof names + 7) & ~7ull;
    f.insert(f.end(), image.begin(), image.end());
    f.resize(signature + 0x1000, 0xad);
    f.resize(strings, 0x6a);
    f.insert(f.end(), names, names + sizeof names);
    const uint64_t sections[5][3] = {{0, 0, 0}, {1, 64, image.size()}, {10, signature, 0x1000}, {29, signature + 0x1000, 0x1000}, {48, strings, sizeof names}};
    for (int i = 0; i < 5; i++) {
        set(f, table + i * 64, uint32_t(sections[i][0]));
        set(f, table + i * 64 + 0x18, sections[i][1]);
        set(f, table + i * 64 + 0x20, sections[i][2]);
        set(f, table + i * 64 + 0x38, uint64_t(0));
    }
    set(f, 0x28, table);
    set(f, 0x3c, uint16_t(5));
    set(f, 0x3e, uint16_t(4));
    return f;
}

Files made_up_files() {
    Files s;
    s.fw.gsp = made_up_elf();
    Bytes &b = s.fw.bootloader;
    words(b, 0, {0x10de, 1, 0, 0x18, 0x80, 0x3000});
    words(b, 0x18, {5, 0, 0, 0, 0, 0, 0, 0x1234567, 0x700, 0x800, 0x800, 0x1000, 0x1900, 0x1000});
    b.resize(0x80);
    const Bytes body = pattern(0x3000, 9);
    b.insert(b.end(), body.begin(), body.end());
    s.fw.booterLoad = made_up_booter(1, 0x1200, 0x700);
    s.fw.booterUnload = made_up_booter(2, 0xc00, 0x500);
    return s;
}
Files real_files(const std::string &dir) {
    const auto file = [&](const char *name) {
        const std::string path = dir + "/" + name + "-570.144.bin";
        FILE *f = fopen(path.c_str(), "rb");
        if (!f) printf("no %s\n", path.c_str()), exit(1);
        fseek(f, 0, SEEK_END);
        Bytes b(size_t(ftell(f)));
        rewind(f);
        if (fread(b.data(), 1, b.size(), f) != b.size()) exit(1);
        fclose(f);
        return b;
    };
    Files s;
    s.fw = {file("gsp"), file("bootloader"), file("booter_load"), file("booter_unload")};
    return s;
}

// A flash with an image for BIOS, one for UEFI and one of type 0xe0, which holds FWSEC
constexpr uint32_t kFirst = 0x8000, kUefi = 0x4000, kExtension = kFirst + kUefi;
constexpr uint32_t kFwsecCode = 0x900, kFwsecData = 0x480, kFwsecSignature = 0x20, kMapper = 0x240, kCommand = 0x300;
Bytes make_rom(Program &fwsec) {
    Bytes r(0x100000, 0xff);
    const auto image = [&](uint32_t base, uint16_t signature, uint32_t size, uint8_t type, bool last, bool wrongSize) {
        set(r, base, signature);
        set(r, base + 0x18, uint16_t(0x40));
        memcpy(&r[base + 0x40], "PCIR", 4);
        set(r, base + 0x4a, uint16_t(0x18));
        set(r, base + 0x50, uint16_t(size / 512 / (wrongSize ? 2 : 1)));
        r[base + 0x54] = type;
        r[base + 0x55] = last || wrongSize ? 0x80 : 0;
        memcpy(&r[base + 0x60], "NPDE", 4); // this one is right
        set(r, base + 0x68, uint16_t(size / 512));
        r[base + 0x6a] = last ? 0x80 : 0;
    };
    image(0, 0xaa55, kFirst, 0, false, true);
    image(kFirst, 0xaa55, kUefi, 3, false, false);
    image(kExtension, 0x4e56, 0x8000, 0xe0, true, false);
    const uint32_t bit = 0x1b2;
    memcpy(&r[bit], "\xff\xb8" "BIT\0\0\1\14\6\2", 11);
    const uint8_t tokens[] = {'i', 2, 0x40, 0, 0, 3, 'p', 2, 4, 0, 0x20, 3};
    memcpy(&r[bit + 12], tokens, sizeof tokens);
    set(r, 0x320, kFirst + 0x200);
    const uint32_t table = kExtension + 0x200;
    const uint8_t header[] = {1, 6, 6, 3};
    memcpy(&r[table], header, 4);
    const uint8_t types[] = {0x07, 0x85, 0x45};
    for (uint32_t i = 0; i < 3; i++) {
        r[table + 6 + i * 6] = types[i];
        set(r, table + 6 + i * 6 + 2, uint32_t(kFirst + 0x400 + (i == 1 ? 0 : 0x100000)));
    }
    const uint32_t desc = kExtension + 0x400, size = 0x2c + 2 * kChecks;
    words(r, desc, {size << 16 | 3 << 8 | 1, kFwsecCode + kFwsecData, kFwsecSignature, 0x1c0, 0, kFwsecCode, 0, 0, kFwsecData});
    set(r, desc + 0x24, uint16_t(0x400));
    r[desc + 0x26] = 9; // id
    r[desc + 0x27] = 2;
    set(r, desc + 0x28, uint16_t(0b0110)); // signatures for the fuse versions 1 and 2
    fwsec = {};
    for (uint32_t i = 0; i < 2; i++) {
        fwsec.accepted[1 + i] = pattern(kChecks, 100 + i);
        std::copy(fwsec.accepted[1 + i].begin(), fwsec.accepted[1 + i].end(), &r[desc + 0x2c + i * kChecks]);
    }
    fwsec.code = pattern(kFwsecCode, 11);
    fwsec.data = pattern(kFwsecData, 12);
    const uint8_t interfaces[] = {1, 4, 8, 2, 1, 0, 0, 0, 0, 0, 0, 0, 4, 0, 0, 0, 0x40, 2, 0, 0};
    std::copy(std::begin(interfaces), std::end(interfaces), &fwsec.data[0x1c0]);
    set(fwsec.data, kMapper + 8, kCommand);
    fwsec.signature = kFwsecSignature;
    fwsec.engine = 0x400;
    fwsec.id = 9;
    std::copy(fwsec.code.begin(), fwsec.code.end(), &r[desc + size]);
    std::copy(fwsec.data.begin(), fwsec.data.end(), &r[desc + size + kFwsecCode]);
    return r;
}

enum Fault { NONE, FLASH_HEADER, FLASH_HEADER_3, LATE, NEVER_BOOTS, LOADED, OTHER_CHIP, GONE, VGA_LOW, VGA_SET, NEWER_FUSES, UNKNOWN_FUSES, NO_DMA,
             FWSEC_ERROR, NO_WPR, BOOTER_REFUSES, CORE_DEAD, SILENT, INIT_ERROR, SEC2_FAILS, GARBAGE, SILENT_STOP, KEEPS_WPR, kFaults };
struct Case { const char *name, *error; bool clean; };
const Case kCases[kFaults] = {
    {"a good card", nullptr, true},
    {"a flash with a version 1 header", nullptr, true},
    {"a flash with a version 3 header", nullptr, true},
    {"a card that boots late", nullptr, true},
    {"a card that never boots", "own boot firmware", true},
    {"firmware from an earlier start", "still loaded", true},
    {"another chip", "not a GA10x", true},
    {"a card that is gone", "doesn't answer", true},
    {"a VGA workspace that is too low", nullptr, true},
    {"a VGA workspace in the last MiB", nullptr, true},
    {"newer fuses", nullptr, true},
    {"fuses newer than every signature", "fuse version", true},
    {"no DMA", "loading stopped", false},
    {"an error from FWSEC", "error 0x0042", true},
    {"no protected VRAM", "no part of VRAM", true},
    {"a booter that refuses", "booter_load: failed with 0x31", true},
    {"a RISC-V core that stays off", "RISC-V core doesn't run", false},
    {"firmware that says nothing", "no answer 0x1001", false},
    {"firmware that fails", "answers 0x1001 with error 0x55", true},
    {"SEC2 failing in the sequencer", "SEC2 failed", false},
    {"garbage in the queue", "makes no sense", false},
    {"firmware that doesn't stop", nullptr, false},
    {"VRAM that stays protected", nullptr, false},
};

struct Falcon {
    uint32_t base;
    std::map<uint32_t, uint32_t> reg{};
    Bytes code = Bytes(0x20000), data = Bytes(0x20000);
    std::map<uint32_t, uint32_t> tags{}; // code block → the address it runs at
    bool riscv = false, clean = false, inReset = false;
    int scrub = 0;
    const Program *loaded = nullptr;
};

class Card final : public Bus {
public:
    Card(Fault f, const Files &files) : fault(f), files_(files) {
        rom = make_rom(fwsec);
        if (f == FLASH_HEADER || f == FLASH_HEADER_3) {
            const uint32_t start = 0x9400;
            Bytes h(start, 0);
            memcpy(h.data(), "NVGI", 4);
            if (f == FLASH_HEADER) {
                words(h, 4, {0x200u << 16 | 1 << 8});
                words(h, 0x204, {start});
            } else {
                words(h, 4, {3 << 8, 0x300});
                words(h, 0x300, {0x4000});
                words(h, 0x5000, {0x44524652, 0, start});
            }
            rom.insert(rom.begin(), h.begin(), h.end());
            rom.resize(0x100000);
        }
        if (f == LOADED) wprLow = kVram - 200 * M, wprHigh = kVram - 2 * M;
        if (f == VGA_LOW) vga = uint32_t((kVram - 8 * M) >> 8) | 9;
        if (f == VGA_SET) vga = uint32_t((kVram - 0x50000) >> 8) | 9;
        vgaAt = f == VGA_LOW ? kVram - 0x20000 : f == VGA_SET ? kVram - 0x50000 : kVram - M;
        wprEnd = vgaAt & ~0x1ffffull;
        fuses = f == NEWER_FUSES ? 3 : f == UNKNOWN_FUSES ? 7 : 1;
    }

    // --- Bus
    uint32_t rd32(uint32_t r) override {
        tick(1);
        if (fault == GONE) return 0xffffffff;
        if (r == 0) return fault == OTHER_CHIP ? 0x164000a1 : 0x176000a1;
        if (r >= 0x300000 && r < 0x400000) return at<uint32_t>(rom, r - 0x300000);
        const bool up = fault == NEVER_BOOTS ? false : fault == LATE ? time > 1000000 : true;
        switch (r) {
        case 0x118128: return time > 500 || fault != LATE;
        case 0x118234: return up ? 0x3ff : 0x112;
        case 0x1183a4: CHECK(up); return uint32_t(kVram >> 20);
        case 0x625f04: return vga;
        case 0x1fa824: return uint32_t(wprLow >> 12) << 4;
        case 0x1fa828: return uint32_t(wprHigh >> 12) << 4;
        case 0x1438: return fault == FWSEC_ERROR && frtsRan ? 0x420000 : 0;
        case 0x1454: return 0xffff0000;
        case 0x8241c0 + 8 * 4: case 0x824140 + 2 * 4: return fuses;
        case 0x1180f8: return handedOver ? 0x04000000 : 0;
        default: break;
        }
        if (Falcon *f = falcon(r)) return falcon_read(*f, r - f->base);
        if (r >= 0x9000 && r < 0x9100) return other[r];
        bad("read of register 0x%x", r);
        return 0;
    }
    void wr32(uint32_t r, uint32_t v) override {
        tick(1);
        if (Falcon *f = falcon(r)) return falcon_write(*f, r - f->base, v);
        if (r >= 0x9000 && r < 0x9100) { other[r] = v; return; } // the sequencer's
        bad("write of register 0x%x", r);
    }
    uint64_t now_us() override { return time; }
    void delay_us(uint32_t us) override { tick(us); }
    void barrier() override {}
    // High addresses as on the Altra, and no two pieces of 2 MiB next to each other
    Memory alloc(size_t size) override {
        size = (size + 4095) & ~size_t(4095);
        store_.push_back(std::make_unique<Bytes>(size));
        Memory m;
        m.cpu = store_.back()->data();
        m.size = size;
        for (size_t offset = 0; offset < size; offset += 2 * M) {
            next_ -= 6 * M;
            const size_t n = std::min<size_t>(size - offset, 2 * M);
            pieces[next_] = {m.cpu + offset, n};
            for (size_t i = 0; i < n; i += 4096) m.pages.push_back(next_ + i);
        }
        return m;
    }
    void log(const std::string &line) override { lines.push_back(line); }

    // --- the card's view of host memory
    void copy(uint64_t address, void *to, size_t size, bool write = false) {
        auto *p = static_cast<uint8_t *>(to);
        while (size) {
            auto it = pieces.upper_bound(address);
            if (it == pieces.begin() || (--it, address - it->first >= it->second.second)) return bad("DMA to 0x%llx", (unsigned long long)address);
            const size_t at = address - it->first, n = std::min(size, it->second.second - at);
            if (write) memcpy(it->second.first + at, p, n);
            else memcpy(p, it->second.first + at, n);
            address += n, p += n, size -= n;
        }
    }
    template <class T> T host(uint64_t address) {
        T v{};
        copy(address, &v, sizeof v);
        return v;
    }
    Bytes host(uint64_t address, size_t size) {
        Bytes b(size);
        copy(address, b.data(), size);
        return b;
    }

    // --- Falcons
    Falcon *falcon(uint32_t r) {
        for (Falcon *f : {&gsp, &sec2})
            if (r >= f->base && r < f->base + 0x2000) return f;
        return nullptr;
    }
    uint32_t falcon_read(Falcon &f, uint32_t r) {
        switch (r) {
        case 0x0f4: return (f.scrub > 0 && f.scrub-- ? 0x1000 : 0) | 0x80000400;
        case 0x100: return f.reg[r] & ~2u;
        case 0x118: return fault == NO_DMA ? 0 : 2;
        case 0x1388: return f.riscv && rmState && fault != CORE_DEAD ? 0x80 : 0;
        case 0x1668: return f.riscv ? 0x111 : 1;
        default: return f.reg[r];
        }
    }
    void falcon_write(Falcon &f, uint32_t r, uint32_t v) {
        CHECK(!f.inReset || r == 0x3c0);
        switch (r) {
        case 0x3c0:
            if (v & 1) {
                f.inReset = true;
                if (&f == &gsp) {
                    if (rmState && !sequencing && rmState != kStopped && fault != SILENT_STOP && fault != SILENT && fault != INIT_ERROR &&
                        fault != GARBAGE && fault != CORE_DEAD && fault != SEC2_FAILS) bad("reset of the GSP while its firmware runs");
                    rmState = kOff;
                }
            } else if (f.inReset) {
                const uint32_t base = f.base;
                f = Falcon{base};
                f.clean = true;
                f.scrub = 3;
            }
            return;
        case 0x1668:
            f.riscv = v & 0x10;
            if (f.riscv) CHECK(&f == &gsp && (v & 0x111) == 0x111 && f.clean);
            return;
        case 0x118: {
            CHECK(!f.scrub && !f.riscv && f.clean);
            CHECK((v & ~0x14u) == 0x600);
            CHECK((f.reg[0x600] & 7) == 5 && f.reg[0x624] & 0x80 && !(f.reg[0x10c] & 1));
            const uint64_t from = (uint64_t(f.reg[0x128]) << 40 | uint64_t(f.reg[0x110]) << 8) + f.reg[0x11c];
            const uint32_t to = f.reg[0x114];
            CHECK(!(to & 0xff) && !(f.reg[0x11c] & 0xff));
            if (fault == NO_DMA) return;
            const bool code = v & 0x10;
            CHECK(code == bool(v & 4));
            Bytes &memory = code ? f.code : f.data;
            if (to + 256 > memory.size()) return bad("load to 0x%x", to);
            copy(from, &memory[to], 256);
            if (code) f.tags[to] = f.reg[0x11c];
            return;
        }
        case 0x100: case 0x130:
            f.reg[0x100] &= ~0x10u;
            CHECK(v == 2);
            falcon_run(f);
            return;
        case 0xc00:
            CHECK(&f == &gsp);
            firmware();
            return;
        default: f.reg[r] = v;
        }
    }
    bool matches(const Falcon &f, const Program &p) {
        return std::equal(p.code.begin(), p.code.end(), &f.code[p.codeTo]);
    }
    void falcon_run(Falcon &f) {
        f.reg[0x100] |= 0x10; // halts, once it is done
        if (sequencing && &f == &gsp) return; // a program the firmware put there itself
        if (sequencing) {
            CHECK(f.loaded == &load);
            CHECK(gsp.riscv && gsp.reg[0x40] == uint32_t(libos) && gsp.reg[0x44] == uint32_t(libos >> 32));
            handedOver = true;
            f.reg[0x40] = fault == SEC2_FAILS ? 0x77 : 0;
            if (fault == SEC2_FAILS) sequencing = false;
            else rmState = kResumed;
            return;
        }
        const Program *p = nullptr;
        if (&f == &gsp) p = &fwsec;
        else p = matches(f, load) ? &load : matches(f, unload) ? &unload : nullptr;
        if (!p || !matches(f, *p)) return bad("Falcon 0x%x runs something unknown", f.base);
        f.loaded = p;
        f.clean = false;
        CHECK(f.reg[0x104] == p->vector);
        for (uint32_t i = 0; i < p->code.size(); i += 256) CHECK(f.tags[i] == p->vector + i);
        CHECK(f.reg[0x1210] == p->signature && f.reg[0x119c] == p->engine && f.reg[0x1198] == p->id && f.reg[0x1180] == 1);
        // The boot ROM: only the signature for the version in the fuses counts
        const uint32_t version = std::max(p->accepted.begin()->first, uint32_t(32 - __builtin_clz(fuses)));
        const auto want = p->accepted.find(version);
        if (want == p->accepted.end() || !std::equal(want->second.begin(), want->second.end(), &f.data[p->signature]))
            return bad("Falcon 0x%x: the signature for fuse version %u is missing", f.base, version);
        Bytes data(f.data.begin(), f.data.begin() + long(p->data.size()));
        std::copy_n(&p->data[p->signature], kChecks, &data[p->signature]);
        if (p == &fwsec) run_fwsec(data);
        else if (data != p->data) bad("Falcon 0x%x: its data changed", f.base);
        else if (p == &load) run_load();
        else run_unload();
    }
    void run_fwsec(Bytes &d) {
        const uint32_t command = at<uint32_t>(d, kMapper + 0x2c);
        CHECK(at<uint32_t>(d, kCommand) == 1 && at<uint32_t>(d, kCommand + 4) == 24 && at<uint64_t>(d, kCommand + 8) == 0 &&
              at<uint32_t>(d, kCommand + 16) == 0 && at<uint32_t>(d, kCommand + 20) == 2);
        CHECK(gsp.reg[0x40] == 0);
        order += command == 0x15 ? 'F' : command == 0x19 ? 'S' : '?';
        if (command == 0x19) return;
        CHECK(command == 0x15 && at<uint32_t>(d, kCommand + 24) == 1 && at<uint32_t>(d, kCommand + 28) == 20 && at<uint32_t>(d, kCommand + 40) == 2);
        const uint64_t frts = uint64_t(at<uint32_t>(d, kCommand + 32)) << 12, size = uint64_t(at<uint32_t>(d, kCommand + 36)) << 12;
        CHECK(size == M && frts + size == wprEnd);
        CHECK(!wprHigh);
        frtsRan = true;
        if (fault != NO_WPR && fault != FWSEC_ERROR) wprLow = frts, wprHigh = frts + size;
    }
    void run_unload() {
        CHECK(sec2.reg[0x40] == 0xff && sec2.reg[0x44] == 0xff);
        CHECK(order.size() && order.back() == 'S');
        order += 'U';
        sec2.reg[0x40] = 0;
        if (fault != KEEPS_WPR) wprLow = wprHigh = 0;
    }
    // Loads the firmware the way booter must: from the description in host memory, checking all of it
    void run_load() {
        order += 'L';
        if (fault == BOOTER_REFUSES) { sec2.reg[0x40] = 0x31; return; }
        const Bytes m = host(uint64_t(sec2.reg[0x44]) << 32 | sec2.reg[0x40], 256);
        const auto q = [&](int i) { return at<uint64_t>(m, size_t(i) * 8); };
        CHECK(q(0) == 0xdc3aae21371a60b3 && q(1) == 1 && wprHigh);
        const Bytes &elf = files_.fw.gsp;
        const uint64_t table = at<uint64_t>(elf, 0x28);
        // sections by number: made up 1 and 3, real 1 and 10
        const auto section = [&](int i) {
            const auto from = elf.begin() + long(at<uint64_t>(elf, table + uint64_t(i) * 64 + 0x18));
            return Bytes(from, from + long(at<uint64_t>(elf, table + uint64_t(i) * 64 + 0x20)));
        };
        const bool real = at<uint16_t>(elf, 0x3c) != 5;
        const Bytes image = section(1), signature = section(real ? 10 : 3);
        CHECK(q(3) == image.size() && q(10) == signature.size() && host(q(9), signature.size()) == signature);
        const uint64_t top = host<uint64_t>(q(2));
        for (size_t i = 0; i < image.size(); i += 4096) {
            const uint64_t list = host<uint64_t>(top + (i >> 21) * 8), page = host<uint64_t>(list + (i >> 12 & 511) * 8);
            if (page & 4095 || host(page, 4096) != Bytes(image.begin() + long(i), image.begin() + long(i + 4096))) {
                bad("the firmware's page 0x%zx is wrong", i >> 12);
                break;
            }
        }
        const Bytes &bl = files_.fw.bootloader;
        const uint32_t blData = at<uint32_t>(bl, 16), blSize = at<uint32_t>(bl, 20), desc = at<uint32_t>(bl, 12);
        CHECK(q(5) == blSize && host(q(4), blSize) == Bytes(bl.begin() + blData, bl.begin() + blData + blSize));
        CHECK(q(6) == at<uint32_t>(bl, desc + 48) && q(7) == at<uint32_t>(bl, desc + 40) && q(8) == at<uint32_t>(bl, desc + 32));
        // VRAM, from the bottom up: plain heap, WPR2 [description, heap, firmware, bootloader, FRTS], VGA workspace
        const uint64_t reserved = q(11), plain = q(12), plainSize = q(13), start = q(14), heap = q(15), heapSize = q(16), fw = q(17), boot = q(18),
                       frts = q(19), frtsSize = q(20), end = q(21);
        CHECK(reserved == plain && plainSize == M && plain + plainSize == start && !(start & (M - 1)));
        CHECK(start + 256 <= heap && !(heap & (M - 1)) && heapSize >= 128 * M && heap + heapSize <= fw && !(fw & 0xffff));
        CHECK(fw + image.size() <= boot && !(boot & 0xfff) && boot + blSize <= frts && frts == wprLow && frts + frtsSize == end && end == wprHigh);
        CHECK(q(22) == kVram && q(23) == vgaAt && q(24) == kVram - vgaAt && q(25) == 0 && q(31) == 0);
        CHECK(gsp.riscv && gsp.clean);
        libos = uint64_t(gsp.reg[0x44]) << 32 | gsp.reg[0x40];
        wprLow = start;
        sec2.reg[0x40] = 0;
        rmState = kStarted;
        started = time;
    }

    // --- the firmware's stand-in
    enum { kOff, kStarted, kWaiting, kResumed, kReady, kStopped };
    void tick(uint64_t us) {
        time += us;
        if (rmState && !busy) firmware();
    }
    uint32_t word(uint64_t address) { return host<uint32_t>(address); }
    void put_word(uint64_t address, uint32_t v) { copy(address, &v, 4, true); }
    void answer(uint32_t function, Bytes payload, uint32_t result = 0, uint32_t signature = 0x43505256) { waiting.push_back({function, result, signature, std::move(payload)}); }
    struct Answer { uint32_t function, result, signature; Bytes payload; };

    void firmware() {
        if (busy || !rmState || rmState == kStopped || fault == CORE_DEAD || fault == SILENT) return;
        busy = true;
        if (rmState == kStarted && time > started + 2000) {
            read_arguments();
            read_commands();
            CHECK(functions == (std::vector<uint32_t>{72, 73}));
            if (fault == GARBAGE) answer(0x1001, {}, 0, 0x1234);
            answer(0x100c, pattern(4 * 4096 + 77, 3));
            for (int i = 0; i < 56; i++) answer(0x1020, pattern(200, uint32_t(i)));
            Bytes error(12 + 256 + 4);
            memcpy(&error[12], "made-up error", 14);
            answer(0x1006, error);
            // The next message starts in the queue's last page and goes on in its first, where the commands are.
            std::vector<uint32_t> program;
            for (int i = 0; i < 520; i++) program.insert(program.end(), {3, 1});
            program.insert(program.end(), {0, 0x9000, 0xf0f0, 1, 0x9000, 0xff, 0x5a, 2, 0x9000, 0xffff, 0xf05a, 100, 1, 3, 50,
                                           4, 0x9000, 7, 5, 6, 7, 8});
            Bytes run(8 + 32);
            set(run, 0, uint32_t(program.size() + 100));
            set(run, 4, uint32_t(program.size()));
            for (size_t i = 0; i < program.size(); i++) set(run, 40 + i * 4, program[i]);
            run.resize(run.size() + 400, 0xee);
            answer(0x1002, run);
            rmState = kWaiting;
        } else if (rmState == kResumed) {
            CHECK(other[0x9000] == 0xf05a);
            sequencing = false;
            answer(0x1001, {}, fault == INIT_ERROR ? 0x55 : 0);
            rmState = kReady;
        } else if (rmState == kReady) {
            read_commands();
        }
        write_answers();
        busy = false;
    }
    void read_arguments() {
        CHECK(gsp.reg[0x80] == at<uint32_t>(files_.fw.bootloader, at<uint32_t>(files_.fw.bootloader, 12) + 28));
        const char *const names[] = {"LOGINIT", "LOGINTR", "LOGRM", "RMARGS"};
        for (int i = 0; i < 4; i++) {
            const Bytes r = host(libos + uint64_t(i) * 32, 32);
            uint64_t id = 0;
            for (const char *c = names[i]; *c; c++) id = id << 8 | uint8_t(*c);
            const uint64_t address = at<uint64_t>(r, 8), size = at<uint64_t>(r, 16);
            CHECK(at<uint64_t>(r, 0) == id && size == (i < 3 ? 0x10000 : 0x1000) && r[24] == 1 && r[25] == 1);
            for (uint64_t p = 0; i < 3 && p < size; p += 4096) CHECK(host<uint64_t>(address + 8 + p / 512) == address + p);
            if (i == 3) arguments = address;
        }
        CHECK(host<uint64_t>(libos + 4 * 32) == 0);
        const Bytes a = host(arguments, 0x48);
        const uint64_t shared = at<uint64_t>(a, 0), pages = at<uint32_t>(a, 8);
        CHECK(pages == 129 && a[0x30] == 1 && at<uint32_t>(a, 0x20) == 0 && a[0x28] == 0);
        for (uint64_t i = 0; i < pages; i++) CHECK(host<uint64_t>(shared + i * 8) == shared + i * 4096);
        commands = shared + at<uint64_t>(a, 0x10);
        status = shared + at<uint64_t>(a, 0x18);
        CHECK(commands == shared + 0x1000 && status == commands + 0x40000);
        const uint32_t header[] = {0, 0x40000, 0x1000, 63, 2, 1, 32, 0x1000};
        for (uint32_t i = 0; i < 8; i++) CHECK(word(commands + i * 4) == header[i]);
        for (uint32_t i = 0; i < 8; i++) put_word(status + i * 4, i == 4 ? 0 : header[i]);
    }
    void read_commands() {
        for (;;) {
            const uint32_t to = word(commands + 16), from = word(status + 32);
            if (to == from) return;
            CHECK(to < 63);
            const uint64_t entry = commands + 0x1000 + from * 4096ull;
            const uint32_t count = word(entry + 40), length = word(entry + 0x38);
            CHECK(count == (0x30 + length + 4095) / 4096 && count < 63);
            Bytes b;
            for (uint32_t i = 0; i < count; i++) {
                const Bytes page = host(commands + 0x1000 + (from + i) % 63 * 4096ull, 4096);
                b.insert(b.end(), page.begin(), page.end());
            }
            uint32_t sum = 0;
            for (size_t i = 0; i < b.size(); i += 4) sum ^= at<uint32_t>(b, i);
            CHECK(sum == 0 && at<uint32_t>(b, 36) == elements++);
            const uint32_t function = at<uint32_t>(b, 0x3c);
            CHECK(at<uint32_t>(b, 0x30) == 0x03000000 && at<uint32_t>(b, 0x34) == 0x43505256 && at<uint32_t>(b, 0x40) == 0xffffffff);
            CHECK(at<uint32_t>(b, 0x48) == (function == 72 || function == 73 ? 0 : calls++));
            put_word(status + 32, (from + count) % 63);
            command(function, Bytes(b.begin() + 0x50, b.begin() + 0x30 + length));
        }
    }
    void command(uint32_t function, const Bytes &p) {
        functions.push_back(function);
        if (function == 72) {
            CHECK(p.size() == 0x3a0 && at<uint64_t>(p, 0) == 0x50000000 && at<uint64_t>(p, 8) == 0x280000000000 && at<uint64_t>(p, 16) == 0x280400000000);
            CHECK(at<uint64_t>(p, 0x20) == 0x300 && at<uint64_t>(p, 0x48) == 0x7ffffffff000 && at<uint32_t>(p, 0x50) == 0x88000 && at<uint32_t>(p, 0x54) == 0x1000);
            CHECK(at<uint32_t>(p, 0x58) == 0x250310de && at<uint32_t>(p, 0x5c) == 0x12345678 && at<uint32_t>(p, 0x60) == 0xa1);
        } else if (function == 73) {
            CHECK(at<uint32_t>(p, 0) == p.size() && at<uint32_t>(p, 4) == 3);
            std::string names;
            for (uint32_t i = 0; i < 3; i++) {
                names += std::string(reinterpret_cast<const char *>(&p[at<uint32_t>(p, 8 + i * 16)])) + " ";
                CHECK(p[12 + i * 16] == 1 && at<uint32_t>(p, 16 + i * 16) == 1 && at<uint32_t>(p, 20 + i * 16) == 4);
            }
            CHECK(names == "RMSecBusResetEnable RMForcePcieConfigSave RMDevidCheckIgnore ");
        } else if (function == 65) {
            CHECK(p.size() == 0x678);
            Bytes s(0x678);
            set(s, 0x158, uint32_t(3));
            const uint64_t regions[3][3] = {{0, 0xfffff, 1}, {M, 11000 * M - 1, 0}, {11000 * M, kVram - 1, 0}};
            for (int i = 0; i < 3; i++)
                for (int j = 0; j < 3; j++) set(s, 0x160 + size_t(i) * 0x30 + size_t(j) * 8, regions[i][j]);
            s[0x160 + 2 * 0x30 + 0x1e] = 1; // protected
            set(s, 0x4c8, kVram);
            words(s, 0x4d8, {192});
            words(s, 0x4e8, {3u << 20});
            memcpy(&s[0x4ec], "NVIDIA made-up card", 20);
            memcpy(&s[0x52c], "GA106-A", 8);
            words(s, 0x640, {0xc1e00004, 0xcaf00000, 0xcaf00001});
            answer(0x1020, pattern(5000, 1)); // something else first
            answer(65, s);
        } else if (function == 47) {
            CHECK(p == Bytes(8));
            if (fault == SILENT_STOP) return;
            answer(47, p);
            write_answers();
            CHECK(waiting.empty());
            gsp.reg[0x40] = 0x80000000;
            rmState = kStopped;
            order += 'X';
        } else {
            bad("message %u", function);
        }
    }
    void write_answers() {
        while (!waiting.empty()) {
            const Answer &a = waiting.front();
            Bytes b(0x50);
            words(b, 0x30, {0x03000000, a.signature, uint32_t(0x20 + a.payload.size()), a.function, a.result, a.result, 0, 0});
            b.insert(b.end(), a.payload.begin(), a.payload.end());
            b.resize((b.size() + 4095) & ~4095ull);
            const uint32_t count = uint32_t(b.size() / 4096), to = word(status + 16), from = word(commands + 32);
            if ((from + 63 - to - 1) % 63 < count) return;
            for (uint32_t i = 0; i < count; i++) copy(status + 0x1000 + (to + i) % 63 * 4096ull, &b[i * 4096], 4096, true);
            put_word(status + 16, (to + count) % 63);
            if (a.function == 0x1002) sequencing = true, handedOver = false;
            waiting.pop_front();
        }
    }

    Fault fault;
    const Files &files_;
    Program fwsec, load, unload;
    Bytes rom;
    Falcon gsp{0x110000}, sec2{0x840000};
    std::map<uint32_t, uint32_t> other;
    std::map<uint64_t, std::pair<uint8_t *, size_t>> pieces;
    std::vector<std::unique_ptr<Bytes>> store_;
    uint64_t next_ = 0x90000000000, time = 0, started = 0;
    uint64_t wprLow = 0, wprHigh = 0, wprEnd = 0, vgaAt = 0, libos = 0, arguments = 0, commands = 0, status = 0;
    uint32_t vga = 0, fuses = 1, elements = 0, calls = 0;
    int rmState = kOff;
    bool frtsRan = false, handedOver = false, sequencing = false, busy = false;
    std::vector<uint32_t> functions;
    std::deque<Answer> waiting;
    std::vector<std::string> lines;
    std::string order;
};

void run_case(Fault fault, const Files &files) {
    const Case &c = kCases[fault];
    current = c.name;
    Card card(fault, files);
    card.load = files.load;
    card.unload = files.unload;
    const PciInfo pci{0x50000000, 0x280000000000, 0x280400000000, 0x250310de, 0x12345678, 0xa1, 0x300};
    std::string error;
    Bytes rom;
    try {
        if (fault != GONE) rom = read_rom(card);
    } catch (const Error &e) {
        error = e.what();
    }
    Gsp gsp(card, pci, files.fw, rom);
    try {
        gsp.start();
        for (int i = 0; i < 70; i++) { // long enough for both queues to wrap
            const StaticInfo s = gsp.static_info();
            CHECK(s.name == "NVIDIA made-up card" && s.shortName == "GA106-A" && s.vram == kVram && s.busWidth == 192 && s.l2Cache == 3u << 20);
            CHECK(s.usable.size() == 1 && s.usable[0].address == M && s.usable[0].size == 10999 * M);
            CHECK(s.client == 0xc1e00004 && s.device == 0xcaf00000 && s.subdevice == 0xcaf00001);
        }
        gsp.poll(1000);
        CHECK(std::count(card.lines.begin(), card.lines.end(), "firmware error 0: made-up error") == 1);
    } catch (const Error &e) {
        error = e.what();
    }
    if (c.error ? error.find(c.error) == std::string::npos : !error.empty()) bad("error \"%s\", want \"%s\"", error.c_str(), c.error ? c.error : "");
    bool clean = false;
    try {
        clean = gsp.stop();
        if (clean) CHECK(gsp.stop());
    } catch (const Error &e) {
        bad("stop() throws: %s", e.what());
    }
    CHECK(clean == c.clean);
    if (clean && fault != LOADED) CHECK(!card.wprHigh && (card.rmState == Card::kOff || fault == GONE));
    if (!c.error && c.clean) CHECK(card.order == "FLXSU");
    printf("%-36s %s%s\n", c.name, error.empty() ? "started" : error.c_str(), clean ? "" : " (not clean)");
}

void check_broken_files(const Files &files) {
    current = "broken files";
    Program p;
    const Bytes rom = make_rom(p);
    // Cut or changed anywhere, a file may be refused but never read past its end (the sanitizers watch).
    uint32_t seed = 5, refused = 0, tried = 0;
    const auto random = [&](size_t n) { return size_t(seed = seed * 1664525 + 1013904223) % n; };
    const auto attempt = [&](auto f) {
        tried++;
        try {
            f();
        } catch (const Error &) {
            refused++;
        }
    };
    for (int i = 0; i < 3000; i++) {
        Bytes r(rom.begin(), rom.begin() + 0x10000), b = files.fw.booterLoad;
        for (int n = 0; n < 3; n++) {
            r[(i & 1 ? kExtension : 0) + random(0x800)] = uint8_t(random(256));
            b[random(0x400)] = uint8_t(random(256));
        }
        if (i % 3 == 0) r.resize(random(r.size())), b.resize(random(b.size()));
        attempt([&] { fwsec_from_rom(r, Fwsec::Frts, {}); });
        attempt([&] { booter_from_file(b, "booter"); });
    }
    Bytes head(files.fw.gsp.begin(), files.fw.gsp.begin() + 64);
    attempt([&] { elf_section(head, ".fwimage"); });
    CHECK(refused > tried / 10 && refused < tried);
    printf("broken files: %u of %u refused\n", refused, tried);
}

} // namespace

int main(int argc, char **argv) {
    setvbuf(stdout, nullptr, _IOLBF, 0);
    Files files = argc > 1 ? real_files(argv[1]) : made_up_files();
    files.load = booter_program(files.fw.booterLoad);
    files.unload = booter_program(files.fw.booterUnload);
    if (argc > 1) {
        run_case(NONE, files);
    } else {
        for (int f = 0; f < kFaults; f++) run_case(Fault(f), files);
        check_broken_files(files);
    }
    printf(problems ? "%d problems\n" : "all good\n", problems);
    return problems ? 1 : 0;
}

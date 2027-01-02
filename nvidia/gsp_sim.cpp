// SPDX-License-Identifier: MIT
// Runs gsp.cpp against a simulated GA106, an AD103 (Ada), which differs in its programs and some classes, and a GB202 (Blackwell) that its security processor starts: its flash, the GSP and SEC2 Falcons with their loaders and signature check,
// and a stand-in for the GSP firmware that reads its arguments and answers messages. It checks the order of the steps,
// the addresses and the layouts in memory. It can't tell whether real hardware agrees, and it checks no real signature.
// Offsets are written out here, not taken from gsp_abi.hpp, so that a mistake there shows.
// Then compute.cpp: the stand-in takes channels and page tables, and the card carries out the commands for a compute shader.
// It doesn't execute the shader's code: it checks that the code arrives and does the same work itself.
// And display.cpp: the card takes the channels and settings for a picture on HDMI or DisplayPort (display_sim.inc).
// Usage: gsp_sim [FWDIR]   made-up firmware files, or with FWDIR the real ones (570.144; for the AD103 and the GB202 if it has ad102/ and gb202/)
#include "compute.hpp"
#include "dp_sim.hpp"
#include "mac_buffers.hpp"
#include "displays.hpp"
#include "mac_screen.hpp"
#include "sensors.hpp"
#include "gsp.hpp"
#include "paco_nvidia.h"
#include "shaders/collatz.hpp"
#include "shaders/collatz_blackwell.hpp"
#include "shaders/metal_kernels.hpp"
#include "shaders/metal_kernels_blackwell.hpp"
#include "shared_test.hpp"
#include "../video/service.hpp"
#include "video_test.hpp"
#include "parallel.hpp"
#include "../video/client.hpp"
#include "windfall_ahead.h"
#include "second_screen.hpp"
#include "windfall_desktop.h"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// macOS's side for kext_bus.hpp: a kernel with a card whose registers are plain memory
using kern_return_t = int;
using io_object_t = unsigned;
using io_service_t = unsigned;
using io_connect_t = unsigned;
using mach_vm_address_t = uint64_t;
using mach_vm_size_t = uint64_t;
constexpr kern_return_t KERN_SUCCESS = 0;
constexpr kern_return_t kIOReturnUnsupported = int(0xe00002c7);
constexpr unsigned kIOMainPortDefault = 0, kIOMapAnywhere = 1;
struct {
    std::vector<uint32_t> registers;
    std::vector<uint8_t> window;
    uint64_t registerBytes = 16 << 20, address = 0xa4800000;
    uint64_t piece = 0; // 0: the window is in one piece, as before the Pi 5 had an Nvidia card
    uint64_t bus(uint64_t at) const { return piece ? address + (window.size() / piece - 1 - at / piece) * (piece + 0x10000) + at % piece : address + at; }
    uint32_t device = 0x2503;
    int open = 0;
} kernel;
const char *IOServiceMatching(const char *name) { return name; }
const char *IOServiceNameMatching(const char *) { return ""; }
io_service_t IOServiceGetMatchingService(unsigned, const char *name) { return std::string(name) == "WindfallAccelerator" ? 7 : 0; }
kern_return_t IOServiceOpen(io_service_t, unsigned, unsigned, io_connect_t *c) { kernel.open++, *c = 9; return 0; }
void IOServiceClose(io_connect_t) { kernel.open--; }
void IOObjectRelease(io_object_t) {}
unsigned mach_task_self() { return 1; }
kern_return_t IOConnectCallScalarMethod(io_connect_t c, uint32_t selector, const uint64_t *in, uint32_t inputs, uint64_t *out, uint32_t *n) {
    if (c == 9 && !selector && *n == 9) return out[8] = WF_CAP_COHERENT, 0;
    if (c != 9 || (selector == 6 ? *n != 7 : selector != 8 || *n != 2)) return 1;
    if (selector == 6) out[0] = kernel.device, out[5] = kernel.registerBytes;
    else if (inputs && kernel.piece) out[0] = kernel.bus(*in), out[1] = kernel.piece - *in % kernel.piece;
    else out[0] = kernel.address, out[1] = kernel.window.size();
    return 0;
}
kern_return_t IOConnectCallMethod(io_connect_t, uint32_t, const uint64_t *, uint32_t, const void *, size_t, uint64_t *, uint32_t *, void *, size_t *) { return 1; }
kern_return_t IOConnectMapMemory64(io_connect_t, uint32_t type, unsigned, mach_vm_address_t *at, mach_vm_size_t *size, uint32_t) {
    if (type != 1 && type != 3) return 1;
    *at = type == 1 ? reinterpret_cast<uint64_t>(kernel.registers.data()) : reinterpret_cast<uint64_t>(kernel.window.data());
    *size = type == 1 ? kernel.registers.size() * 4 : kernel.window.size();
    return 0;
}
#include "kext_bus.hpp"
#include "../hosts/mac/accel.hpp"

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

constexpr uint64_t M = 1 << 20;
struct Model {
    const char *name;
    uint32_t boot0;
    uint64_t vram;
    uint64_t usable() const { return vram - 1288 * M; } // up to here for anyone, the firmware says
};
const Model kModels[] = {{"RTX 3060 12GB", 0x176000a1, 12288 * M}, {"RTX A2000 6GB", 0x176000a1, 6144 * M}, {"RTX A4000 16GB", 0x174000a1, 16384 * M}, {"RTX 3080 10GB", 0x172000a1, 10240 * M}};
const Model kAda[] = {{"RTX 4080 SUPER 16GB", 0x193000a1, 16376 * M}, {"RTX 4070 Ti 12GB", 0x194000a1, 12282 * M}, {"RTX 4090 24GB", 0x192000a1, 24564 * M}};
const Model kBlackwell = {"GB202", 0x1b2000a1, 97887 * M};
Model model = kModels[0]; // the first runs every test, the others only the good ones
bool gb = false; // the card is a GB202
bool ad = false; // the card is an AD10x
uint32_t card_id() { return gb ? 0x2bb410de : ad ? 0x270210de : 0x250310de; }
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
    Bytes fmc, hash, key, sign; // what the security processor must get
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
    const char names[] = "\0.fwimage\0.fwsignature_gb20x\0.fwsignature_ga10x\0.fwsignature_ad10x\0.shstrtab";
    const Bytes image = pattern(5 * M + 0x3000, 7);
    Bytes f = {0x7f, 'E', 'L', 'F', 2, 1, 1};
    f.resize(64);
    const uint64_t signature = 64 + image.size(), strings = signature + 0x3000, table = (strings + sizeof names + 7) & ~7ull;
    f.insert(f.end(), image.begin(), image.end());
    f.resize(signature + 0x1000, 0xad);
    f.resize(signature + 0x2000, 0x6a);
    f.resize(strings, 0x4d);
    f.insert(f.end(), names, names + sizeof names);
    const uint64_t sections[6][3] = {{0, 0, 0}, {1, 64, image.size()}, {10, signature, 0x1000}, {29, signature + 0x1000, 0x1000}, {48, signature + 0x2000, 0x1000}, {67, strings, sizeof names}};
    for (int i = 0; i < 6; i++) {
        set(f, table + i * 64, uint32_t(sections[i][0]));
        set(f, table + i * 64 + 0x18, sections[i][1]);
        set(f, table + i * 64 + 0x20, sections[i][2]);
        set(f, table + i * 64 + 0x38, uint64_t(0));
    }
    set(f, 0x28, table);
    set(f, 0x3c, uint16_t(6));
    set(f, 0x3e, uint16_t(5));
    return f;
}

uint32_t crc(const Bytes &b) {
    uint32_t v = ~0u;
    for (const uint8_t x : b)
        for (int i = 0; i < 8; i++) v = v >> 1 ^ ((v ^ x >> i) & 1 ? 0xedb88320 : 0);
    return ~v;
}
// The GB202's first program: a 32-bit ELF file
Bytes made_up_fmc() {
    const char names[] = "\0hash\0signature\0publickey\0image\0.shstrtab";
    const Bytes parts[] = {pattern(48, 21), pattern(384, 22), pattern(384, 23), pattern(0x3123, 24)};
    const uint32_t at[] = {1, 6, 16, 26};
    Bytes f = {0x7f, 'E', 'L', 'F', 1, 1, 1};
    f.resize(52);
    uint32_t from[4];
    for (int i = 0; i < 4; i++) from[i] = uint32_t(f.size()), f.insert(f.end(), parts[i].begin(), parts[i].end());
    const uint32_t strings = uint32_t(f.size());
    f.insert(f.end(), names, names + sizeof names);
    f.resize((f.size() + 3) & ~size_t(3));
    const uint32_t table = uint32_t(f.size());
    f.resize(table + 6 * 40);
    for (uint32_t i = 0; i < 4; i++) {
        words(f, table + (i + 1) * 40, {at[i], 1, 0, 0, from[i], uint32_t(parts[i].size()), 0, crc(parts[i])});
    }
    words(f, table + 5 * 40, {32, 3, 0, 0, strings, sizeof names});
    set(f, 0x20, table);
    set(f, 0x30, uint16_t(6));
    set(f, 0x32, uint16_t(5));
    return f;
}
void fmc_parts(Files &s) { // the sections by number: made up and real alike
    const uint32_t table = at<uint32_t>(s.fw.fmc, 0x20), names = at<uint32_t>(s.fw.fmc, table + at<uint16_t>(s.fw.fmc, 0x32) * 40u + 0x10);
    for (uint32_t i = 1; i < at<uint16_t>(s.fw.fmc, 0x30); i++) {
        const uint32_t h = table + i * 40, from = at<uint32_t>(s.fw.fmc, h + 0x10), size = at<uint32_t>(s.fw.fmc, h + 0x14);
        const std::string name = reinterpret_cast<const char *>(&s.fw.fmc[names + at<uint32_t>(s.fw.fmc, h)]);
        Bytes *const to = name == "image" ? &s.fmc : name == "hash" ? &s.hash : name == "publickey" ? &s.key : name == "signature" ? &s.sign : nullptr;
        if (to) to->assign(s.fw.fmc.begin() + from, s.fw.fmc.begin() + from + size);
    }
    CHECK(s.hash.size() == 48 && s.fmc.size() > 0x3000);
    s.key.resize(384), s.sign.resize(384);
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
    s.fw.fmc = made_up_fmc();
    return s;
}
Files real_files(const std::string &dir) { // of the card that is set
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
    if (gb) s.fw = {file("gsp"), file("gb202/bootloader"), {}, {}, file("gb202/fmc")};
    else if (ad) s.fw = {file("gsp"), file("ad102/bootloader"), file("ad102/booter_load"), file("ad102/booter_unload"), {}};
    else s.fw = {file("gsp"), file("bootloader"), file("booter_load"), file("booter_unload"), {}};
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
             FWSEC_ERROR, NO_WPR, BOOTER_REFUSES, CORE_DEAD, SILENT, INIT_ERROR, SEC2_FAILS, GARBAGE, SILENT_STOP, KEEPS_WPR, CORE_WAITS, kFaults,
             /* with a channel */ REFUSES, NO_GRAPHICS, NO_COPIES, COPIES_REFUSED, COPIES_NOTHING, COPIES_HANG, COPIES_EARLY, TLB_HANGS, CHANNEL_HANGS, BAR1_WRONG, WRONG_RESULT, /* with a display */ NO_MONITOR, DISPLAY_HANGS,
             /* a GB202 */ FSP_BUSY, FSP_SILENT, FSP_REFUSES, FSP_GARBAGE, FMC_ERROR, FMC_LOCKED };
struct Case { const char *name, *error; bool clean; };
const Case kCases[kFaults] = {
    {"a good card", nullptr, true},
    {"a flash with a version 1 header", nullptr, true},
    {"a flash with a version 3 header", nullptr, true},
    {"a card that boots late", nullptr, true},
    {"a card that never boots", "own boot firmware", true},
    {"firmware from an earlier start", "still loaded", true},
    {"another chip", "is no GA10x, AD10x or GB20x", true},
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
    {"firmware that already waits for us", nullptr, true},
};

struct BlackwellCase { Fault fault; const char *name, *error; bool clean; };
const BlackwellCase kBlackwellCases[] = {
    {NONE, "a good card", nullptr, true},
    {LATE, "a card that boots late", nullptr, true},
    {NEVER_BOOTS, "a card that never boots", "own boot firmware", true},
    {LOADED, "firmware from an earlier start", "still loaded", true},
    {GONE, "a card that is gone", "doesn't answer", true},
    {FSP_BUSY, "an FSP that is busy", "doesn't take messages", true},
    {FSP_SILENT, "an FSP that says nothing", "the FSP doesn't answer", false},
    {FSP_REFUSES, "an FSP that refuses", "the FSP refuses to start the GSP: error 0x2a", true},
    {FSP_GARBAGE, "garbage from the FSP", "answer makes no sense", false},
    {FMC_ERROR, "a first program that fails", "first program failed with 0x99", false},
    {FMC_LOCKED, "registers that stay locked", "isn't done after 30 s", false},
    {CORE_DEAD, "a RISC-V core that stays off", "RISC-V core doesn't run", false},
    {SILENT, "firmware that says nothing", "no answer 0x1001", false},
    {INIT_ERROR, "firmware that fails", "answers 0x1001 with error 0x55", true},
    {GARBAGE, "garbage in the queue", "makes no sense", false},
    {SILENT_STOP, "firmware that doesn't stop", nullptr, false},
    {KEEPS_WPR, "VRAM that stays protected", nullptr, false},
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

struct DisplayChannel {
    uint64_t commands = 0;
    uint32_t get = 0, handle = 0;
    std::map<uint32_t, uint32_t> next, used; // settings, by method: written, and taken over by an update
    bool open = false, waits = false;        // waits: for the other channel's update
};
// A head with its window, its pointer and the picture on its monitor. The card itself is the first; for a while on_head() makes it the second
struct HeadState {
    DisplayChannel screenWindow;
    std::map<uint32_t, uint32_t> infoframe; // by the first head's registers
    uint32_t sorOf = 0, sorNumber = 1; // which display has a SOR; not number 0, so that a mix-up with the head shows
    bool hdmiOn = false, picture = false;
    uint32_t pictures = 0, flips = 0, clockHz = 0;
    uint64_t flipNotifier = 0; // of the flip under way
    uint32_t pictureWidth = 1280, pictureHeight = 720; // expected; other sizes than 1280x720 aren't the test picture
    bool pointerBuffer = false, pointerOpen = false;
    uint32_t pointerNext = 0, pointerAt = 0, pointerRoom = 4;
    uint64_t pictureAt = 0, pointerPicture = 0;
};

class Card final : public Bus, public HeadState {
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
        if (f == LOADED) wprLow = model.vram - 200 * M, wprHigh = model.vram - 2 * M;
        if (f == VGA_LOW) vga = uint32_t((model.vram - 8 * M) >> 8) | 9;
        if (f == VGA_SET) vga = uint32_t((model.vram - 0x50000) >> 8) | 9;
        vgaAt = f == VGA_LOW ? model.vram - 0x20000 : f == VGA_SET ? model.vram - 0x50000 : model.vram - M;
        wprEnd = vgaAt & ~0x1ffffull;
        fuses = f == NEWER_FUSES ? 3 : f == UNKNOWN_FUSES ? 7 : 1;
    }

    // --- Bus
    uint32_t rd32(uint32_t r) override {
        tick(1);
        if (fault == GONE || time < silentUntil) return 0xffffffff;
        if (r == 0) return fault == OTHER_CHIP ? 0x164000a1 : model.boot0;
        if (gb) CHECK(!(r >= 0x300000 && r < 0x400000) && r != 0x118128 && r != 0x118234 && r != 0x625f04 && !(r >= 0x840000 && r < 0x842000));
        else CHECK(r != 0xad00bc && r >> 12 != 0x8f2 && r != 0x8a1d5c && r != 0x8a1d58);
        if (r >= 0x300000 && r < 0x400000) return at<uint32_t>(rom, r - 0x300000);
        const bool up = fault == NEVER_BOOTS ? false : fault == LATE ? time > 1000000 : true;
        switch (r) {
        case 0x118128: return time > 500 || fault != LATE;
        case 0x118234: return up ? 0x3ff : 0x112;
        case 0xad00bc: return up ? 0xff : 0x12;
        case 0x8a1d58: return uint32_t(flushPage);
        case 0x8a1d5c: return uint32_t(flushPage >> 32);
        case 0x8f2c00: return fault == FSP_BUSY ? 4 : fsp[0];
        case 0x8f2c04: return fsp[1];
        case 0x8f2c80: return fsp[2];
        case 0x8f2c84: return fsp[3];
        case 0x8f2ac4: {
            CHECK(fspControl == 1u << 25 && fspAt + 4 <= fspMemory.size());
            const auto v = at<uint32_t>(fspMemory, fspAt);
            fspAt += 4;
            return v;
        }
        case 0x1183a4: CHECK(up); return uint32_t(model.vram >> 20);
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
        if (r >= 0x700000 && r < 0x800000) return flushed |= gb, vram<uint32_t>(window + (r & 0xfffff)); // a read waits for the writes
        if (uint32_t v; display_read(r, v)) return v;
        if (r == 0xb830b0) return fault == TLB_HANGS ? 0x80000001 : 1;
        bad("read of register 0x%x", r);
        return 0;
    }
    void wr32(uint32_t r, uint32_t v) override {
        if (r >= 0x700000 && r < 0x800000) time++; // clearing VRAM is most of what the driver writes: the firmware looks later
        else tick(1);
        if (Falcon *f = falcon(r)) return falcon_write(*f, r - f->base, v);
        if (r >= 0x9000 && r < 0x9100) { other[r] = v; return; } // the sequencer's
        if (r == (gb ? 0x10fd40 : 0x1700)) { window = uint64_t(v) << 16; return; }
        if (gb && r == 0x8a1d5c) { flushHigh = v; return; }
        if (gb && r == 0x8a1d58) { flushPage = uint64_t(flushHigh) << 32 | v; return; }
        if (gb && r == 0x8f2ac0) { fspControl = v, fspAt = 0; CHECK(v == 1u << 24 || v == 1u << 25); return; }
        if (gb && r == 0x8f2ac4) { CHECK(fspControl == 1u << 24); set(fspMemory, fspAt, v), fspAt += 4; return; }
        if (gb && (r == 0x8f2c04 || r == 0x8f2c80 || r == 0x8f2c84)) { fsp[r == 0x8f2c04 ? 1 : r == 0x8f2c80 ? 2 : 3] = v; return; }
        if (gb && r == 0x8f2c00) { fsp[0] = v; return security_processor(); }
        if (r >= 0x700000 && r < 0x800000) {
            const uint64_t a = window + (r & 0xfffff);
            CHECK((a >= M && a < model.usable()) || a >> 3 == bar1Root >> 3);
            if (tables.count(a >> 12)) stale = true;
            return set_vram(a, v);
        }
        if (r == 0xb830a0 || r == 0xb830a4) { other[r] = v; return; }
        if (r == 0xb830b0) {
            CHECK((v == 0x80000001 || (v == 0x80000007 && other[0xb830a0] == bar1Root >> 8)) && other[0xb830a4] == 0);
            if (v == 0x80000007) {
                bar1Stale = false;
                return;
            }
            if (!root || other[0xb830a0] == root >> 8) stale = false;
            return;
        }
        if (r == 0xbb0090) return doorbell(v);
        if (display_write(r, v)) return;
        bad("write of register 0x%x", r);
    }
    uint64_t now_us() override { return time; }
    void delay_us(uint32_t us) override {
        tick(us);
        for (auto &[_, c] : channels) // the CPU may have written what one waits for
            if (c.waits) run(c);
    }
    // Everything that ran is gone, and the card is silent for a while. The fault went with it.
    bool reset() override {
        resets++;
        if (resetFails) return false;
        silentUntil = time + (gb ? 3000000 : 300000);
        if (resetDoesNothing) return true;
        fault = NONE;
        vramPages.clear(), tables.clear(), contexts.clear(), objects.clear(), channels.clear(), other.clear(), functions.clear(), waiting.clear();
        gsp = Falcon{0x110000}, sec2 = Falcon{0x840000};
        flushPage = kOldFlushPage, first = unlocked = started = window = root = 0;
        fspMemory.assign(1024, 0xcc), memset(fsp, 0, sizeof fsp), flushHigh = fspControl = fspAt = 0;
        wprLow = wprHigh = libos = arguments = commands = status = 0;
        elements = calls = promoted = launches = 0, now = nullptr;
        rmState = kOff, frtsRan = handedOver = sequencing = busy = golden = stale = false, bar1Stale = true;
        order.clear(), lines.clear();
        return true;
    }
    bool resetFails = false, resetDoesNothing = false;
    int resets = 0;
    void barrier() override {}
    // Without snooping the CPU works on copies of the card's memory. A line goes one way in sync(), as in a cache.
    void sync(const void *p, size_t size) override {
        if (snoops) return;
        const auto *const at = static_cast<const uint8_t *>(p);
        for (auto &c : cached_) {
            if (at < c.cpu.data() || at >= c.cpu.data() + c.cpu.size()) continue;
            const size_t first = size_t(at - c.cpu.data());
            CHECK(first + size <= c.cpu.size());
            for (size_t line = first / 64 * 64; line < first + size; line += 64) {
                const bool dirty = memcmp(&c.cpu[line], &c.clean[line], 64), written = memcmp(&c.memory[line], &c.clean[line], 64);
                if (dirty && written) bad("a line of host memory written by the CPU and the card");
                if (dirty) memcpy(&c.memory[line], &c.cpu[line], 64);
                else if (written) memcpy(&c.cpu[line], &c.memory[line], 64);
                memcpy(&c.clean[line], &c.cpu[line], 64);
            }
            return;
        }
        bad("sync() of memory that isn't the card's");
    }
    inline static bool snoops = true; // false: the Pi 5
    bool full = false;
    // High addresses as on the Altra, and no two pieces of 2 MiB next to each other
    Memory alloc(size_t size) override {
        size = (size + 4095) & ~size_t(4095);
        if (full) fail("no host memory left");
        store_.push_back(std::make_unique<Bytes>(size));
        Memory m;
        m.cpu = store_.back()->data();
        uint8_t *memory = m.cpu;
        if (!snoops) {
            cached_.push_back({Bytes(size), Bytes(size), Bytes(size)});
            m.cpu = cached_.back().cpu.data(), memory = cached_.back().memory.data();
        }
        m.size = size;
        for (size_t offset = 0; offset < size; offset += 2 * M) {
            next_ -= 6 * M;
            const size_t n = std::min<size_t>(size - offset, 2 * M);
            pieces[next_] = {memory + offset, n};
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
    // --- the GB202's security processor, which starts the GSP
    void security_processor() {
        const uint32_t size = fsp[1] - fsp[0] + 4;
        CHECK(size == 868 && fspAt == 868 && fsp[2] == fsp[3]);
        const Bytes m(fspMemory.begin(), fspMemory.begin() + 868);
        fsp[0] = fsp[1] = 0;
        if (fault == FSP_SILENT) return;
        CHECK(at<uint32_t>(m, 0) == 0xc0000000 && at<uint32_t>(m, 4) == 0x1410de7e && at<uint16_t>(m, 8) == 2 && at<uint16_t>(m, 10) == 860);
        CHECK(host(at<uint64_t>(m, 12), files_.fmc.size()) == files_.fmc && !(at<uint64_t>(m, 12) & 4095));
        CHECK(at<uint64_t>(m, 20) == 0 && at<uint32_t>(m, 28) == 0 && at<uint64_t>(m, 32) == 0x1c00000 && at<uint32_t>(m, 40) == 0x100000);
        const auto part = [&](uint32_t from, uint32_t bytes) { return Bytes(m.begin() + from, m.begin() + from + bytes); };
        CHECK(part(44, 48) == files_.hash && part(92, 384) == files_.key && part(476, 384) == files_.sign);
        CHECK(flushPage != kOldFlushPage && host(flushPage, 4096) == Bytes(4096));
        fspMemory.assign(1024, 0xcc);
        words(fspMemory, 0, {0xc0000000, fault == FSP_GARBAGE ? 0x1310de7eu : 0x1510de7eu, 0, 0x14, fault == FSP_REFUSES ? 0x2au : 0});
        fsp[2] = 0, fsp[3] = 16;
        if (fault == FSP_GARBAGE || fault == FSP_REFUSES) return;

        first = at<uint64_t>(m, 860);
        const Bytes a = host(first, 80);
        CHECK(at<uint64_t>(a, 0) == 0 && at<uint32_t>(a, 8) == 1 && at<uint32_t>(a, 12) == 256 && at<uint64_t>(a, 24) == 0 && at<uint32_t>(a, 32) == 0);
        CHECK(at<uint32_t>(a, 36) == 1 && at<uint32_t>(a, 40) == 2 && at<uint32_t>(a, 44) == 0);
        for (uint32_t i = 56; i < 80; i += 4) CHECK(at<uint32_t>(a, i) == 0);
        libos = at<uint64_t>(a, 48);
        const Bytes d = host(at<uint64_t>(a, 16), 256);
        check_image(d);
        // It places everything itself: only sizes
        const auto q = [&](int i) { return at<uint64_t>(d, size_t(i) * 8); };
        for (const int i : {11, 12, 14, 15, 17, 18, 19, 21, 22, 23, 25}) CHECK(q(i) == 0);
        CHECK(q(13) == 0x220000 && q(16) == 170 * M && q(20) == 0x100000 && q(24) == 0x20000);
        CHECK(at<uint32_t>(d, 244) == 0x1820000);
        order += 'B';
        unlocked = time + (fault == FMC_LOCKED ? ~0ull >> 1 : 1500000);
        gsp.riscv = true;
        if (fault == FMC_ERROR) return;
        wprHigh = model.vram - 0x1c00000 + M, wprLow = wprHigh - 300 * M;
        rmState = kStarted;
        started = unlocked + 3000;
    }
    uint32_t gsp_read(uint32_t r) {
        if (time < unlocked) return 0xbadf4100 | (r >> 2 & 0xff);
        switch (r) {
        case 0x040: return fault == FMC_ERROR ? 0x99 : uint32_t(first);
        case 0x044: return fault == FMC_ERROR ? 0 : uint32_t(first >> 32);
        case 0x0f4: return 0x80000400 | (time < unlocked + 3000 ? 0x2000 : 0);
        case 0x1388: return rmState == kStopped ? 0x10 : fault == CORE_DEAD ? 0 : 0x80;
        default: bad("read of GSP register 0x%x", r); return 0;
        }
    }
    void gsp_write(uint32_t r, uint32_t v) {
        CHECK(time >= unlocked + 3000 && order[0] == 'B');
        if (r == 0x080) gsp.reg[r] = v;
        else if (r == 0xc00) firmware();
        else bad("write of GSP register 0x%x", r);
    }
    void queued(uint32_t r) { CHECK(r == 0xc00); } // messages wait in memory until the firmware runs
    uint32_t falcon_read(Falcon &f, uint32_t r) {
        if (gb) return gsp_read(r);
        switch (r) {
        case 0x0f4: return (f.scrub > 0 && f.scrub-- ? 0x1000 : 0) | 0x80000400;
        case 0x100: return f.reg[r] & ~2u;
        case 0x118: return fault == NO_DMA ? 0 : 2;
        case 0x1388: return f.riscv && rmState && fault != CORE_DEAD && (fault != CORE_WAITS || rmState > kWaiting) ? 0x80 : 0;
        case 0x1668: return f.riscv ? 0x111 : 1;
        default: return f.reg[r];
        }
    }
    void falcon_write(Falcon &f, uint32_t r, uint32_t v) {
        if (gb) return &f == &gsp && !order.empty() ? gsp_write(r, v) : queued(r);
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
        CHECK(wprHigh);
        const auto [imageSize, blSize] = check_image(m);
        // VRAM, from the bottom up: plain heap, WPR2 [description, heap, firmware, bootloader, FRTS], VGA workspace
        const uint64_t reserved = q(11), plain = q(12), plainSize = q(13), start = q(14), heap = q(15), heapSize = q(16), fw = q(17), boot = q(18),
                       frts = q(19), frtsSize = q(20), end = q(21);
        CHECK(reserved == plain && plainSize == M && plain + plainSize == start && !(start & (M - 1)));
        CHECK(start + 256 <= heap && !(heap & (M - 1)) && heapSize >= 127 * M && heap + heapSize <= fw && !(fw & 0xffff));
        CHECK(fw + imageSize <= boot && !(boot & 0xfff) && boot + blSize <= frts && frts == wprLow && frts + frtsSize == end && end == wprHigh);
        CHECK(q(22) == model.vram && q(23) == vgaAt && q(24) == model.vram - vgaAt && q(25) == 0 && q(31) == 0);
        CHECK(gsp.riscv && gsp.clean);
        libos = uint64_t(gsp.reg[0x44]) << 32 | gsp.reg[0x40];
        wprLow = start;
        sec2.reg[0x40] = 0;
        rmState = kStarted;
        started = time;
    }
    // The description's part that all cards share: the firmware and its bootloader. Returns their sizes
    std::pair<uint64_t, uint64_t> check_image(const Bytes &m) {
        const auto q = [&](int i) { return at<uint64_t>(m, size_t(i) * 8); };
        CHECK(q(0) == 0xdc3aae21371a60b3 && q(1) == 1);
        const Bytes &elf = files_.fw.gsp;
        const uint64_t table = at<uint64_t>(elf, 0x28);
        // sections by number: the image is 1
        const auto section = [&](int i) {
            const auto from = elf.begin() + long(at<uint64_t>(elf, table + uint64_t(i) * 64 + 0x18));
            return Bytes(from, from + long(at<uint64_t>(elf, table + uint64_t(i) * 64 + 0x20)));
        };
        const bool real = at<uint16_t>(elf, 0x3c) != 6;
        const Bytes image = section(1), signature = section(real ? real_signature() : gb ? 2 : ad ? 4 : 3);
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
        return {image.size(), blSize};
    }
    int real_signature() { // the section's number in the real file
        const Bytes &elf = files_.fw.gsp;
        const uint64_t table = at<uint64_t>(elf, 0x28), names = at<uint64_t>(elf, table + at<uint16_t>(elf, 0x3e) * 64ull + 0x18);
        for (int i = 1; i < at<uint16_t>(elf, 0x3c); i++)
            if (!strcmp(reinterpret_cast<const char *>(&elf[names + at<uint32_t>(elf, table + uint64_t(i) * 64)]), gb ? ".fwsignature_gb20x" : ad ? ".fwsignature_ad10x" : ".fwsignature_ga10x")) return i;
        bad("no signature for this card");
        return 1;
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
            program.insert(program.end(), {0, 0x9000, 0xf0f0, 1, 0x9000, 0xff, 0x5a, 2, 0x9000, 0xffff, 0xf05a, 100, 1, 3, 50, 4, 0x9000, 7});
            if (!gb) program.insert(program.end(), {5, 6, 7, 8});
            Bytes run(8 + 32);
            set(run, 0, uint32_t(program.size() + 100));
            set(run, 4, uint32_t(program.size()));
            for (size_t i = 0; i < program.size(); i++) set(run, 40 + i * 4, program[i]);
            run.resize(run.size() + 400, 0xee);
            answer(0x1002, run);
            rmState = kWaiting;
        } else if (rmState == kResumed || (gb && rmState == kWaiting && other[0x9000] == 0xf05a)) {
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
            CHECK(at<uint64_t>(p, 0x20) == 0x300 && at<uint64_t>(p, 0x48) == 0x7ffffffff000 && at<uint32_t>(p, 0x50) == (gb ? 0x92000 : 0x88000) && at<uint32_t>(p, 0x54) == 0x1000);
            CHECK(at<uint32_t>(p, 0x58) == card_id() && at<uint32_t>(p, 0x5c) == 0x12345678 && at<uint32_t>(p, 0x60) == 0xa1);
        } else if (function == 73) {
            CHECK(at<uint32_t>(p, 0) == p.size() && at<uint32_t>(p, 4) == (linkSpeeds ? 4 : 3));
            std::string names;
            for (uint32_t i = 0; i < at<uint32_t>(p, 4); i++) {
                names += std::string(reinterpret_cast<const char *>(&p[at<uint32_t>(p, 8 + i * 16)])) + " ";
                CHECK(p[12 + i * 16] == 1 && at<uint32_t>(p, 16 + i * 16) == (i < 3 ? 1 : linkSpeeds) && at<uint32_t>(p, 20 + i * 16) == 4);
            }
            CHECK(names == std::string("RMSecBusResetEnable RMForcePcieConfigSave RMDevidCheckIgnore ") + (linkSpeeds ? "RMPcieLinkSpeed " : ""));
        } else if (function == 65) {
            CHECK(p.size() == 0x678);
            Bytes s(0x678);
            set(s, 0x158, uint32_t(3));
            const uint64_t regions[3][3] = {{0, 0xfffff, 1}, {M, model.usable() - 1, 0}, {model.usable(), model.vram - 1, 0}};
            for (int i = 0; i < 3; i++)
                for (int j = 0; j < 3; j++) set(s, 0x160 + size_t(i) * 0x30 + size_t(j) * 8, regions[i][j]);
            s[0x160 + 2 * 0x30 + 0x1e] = 1; // protected
            set(s, 0x4c8, model.vram);
            set(s, 0x600, bar1Root);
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
            if (gb && fault != KEEPS_WPR) wprLow = wprHigh = 0;
            order += 'X';
        } else if (function == 103) {
            Bytes b = p;
            set(b, 16, allocate(p));
            answer(103, b);
        } else if (function == 76) {
            Bytes b = p;
            control(b);
            answer(76, b);
        } else if (function == 10) {
            const std::pair object{at<uint32_t>(p, 0), at<uint32_t>(p, 8)};
            CHECK(p.size() == 16 && objects.count(object));
            for (const auto &[key, o] : objects) CHECK(key.first != object.first || o.parent != object.second || key == object); // children first
            display_free(objects[object].cls);
            objects.erase(object);
            answer(10, p);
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
            if (a.function == 0x1002 && !gb) sequencing = true, handedOver = false;
            waiting.pop_front();
        }
    }

    // --- VRAM, and what the firmware does with objects
    struct Object { uint32_t cls, parent; };
    using Range = std::pair<uint64_t, uint64_t>;
    struct Engine { // what the graphics engine remembers, for each channel
        std::map<uint32_t, uint32_t> methods;
        bool fresh = false, idle = false, headersSeen = false, samplersSeen = false;
        std::vector<Range> unseen;    // what launches wrote since the last barrier
        std::vector<Range> unsampled; // and since textures were last read anew
        std::set<uint32_t> known;     // launches the card may remember
    };
    struct Channel {
        uint64_t ring = 0, instance = 0;
        uint32_t entries = 0, id = 0, get = 0;
        bool bound = false, on = false, dead = false;
        bool held = false, waits = false; // a test keeps it from running; it waits for another channel's number
        Engine engine;
        uint32_t unit = 1; // the number of its engine, as channels are asked for
    };
    Channel &channel_of(uint32_t object) {
        const auto c = channels.find(object & 0xff);
        if (c != channels.end()) return c->second;
        bad("no channel for object 0x%x", object);
        return channels[object & 0xff];
    }
    static constexpr uint32_t kRunlist = 5;
    static uint32_t runlist_of(uint32_t unit) { return unit == 1 ? kRunlist : unit == copies_unit() ? 0 : unit; }
    static uint32_t copies_unit() { return gb ? 13 : 9; } // the copy engine with a runlist of its own
    static bool video_unit(uint32_t unit) { return gb ? (unit >= 0x13 && unit < 0x17) || (unit >= 0x1b && unit < 0x1e) : unit == 0x13 || unit == 0x1b; }
    static uint32_t video_state(uint32_t unit) { return unit == 0x13 ? 0x2000 : 0x1000; }
    static constexpr uint32_t kChannelClass(bool blackwell) { return blackwell ? 0xca6f : 0xc56f; }
    const uint32_t channelClass = kChannelClass(gb), computeClass = gb ? 0xcec0 : ad ? 0xc9c0 : 0xc7c0;
    template <class T> T vram(uint64_t a) {
        T v{};
        const auto page = vramPages.find(a >> 12);
        if (page != vramPages.end()) memcpy(&v, &page->second[a & 4095], sizeof v);
        return v;
    }
    template <class T> void set_vram(uint64_t a, T v) {
        Bytes &page = vramPages[a >> 12];
        page.resize(4096);
        memcpy(&page[a & 4095], &v, sizeof v);
    }
    uint32_t class_of(uint32_t client, uint32_t object) {
        const auto o = objects.find({client, object});
        if (o != objects.end()) return o->second.cls;
        bad("no object 0x%x of client 0x%x", object, client);
        return ~0u;
    }
    uint32_t allocate(const Bytes &p) {
        const uint32_t client = at<uint32_t>(p, 0), parent = at<uint32_t>(p, 4), object = at<uint32_t>(p, 8), cls = at<uint32_t>(p, 12);
        CHECK(at<uint32_t>(p, 16) == 0 && at<uint32_t>(p, 20) == p.size() - 32 && at<uint32_t>(p, 24) == 0);
        CHECK(!objects.count({client, object}));
        const Bytes a(p.begin() + 32, p.end());
        const uint32_t above = cls ? class_of(client, parent) : 0;
        switch (cls) {
        case 0: CHECK(client == object && client == parent && a.size() == 0x78 && at<uint32_t>(a, 0) == client && at<uint32_t>(a, 4) == ~0u); break;
        case 0x80: CHECK(above == 0 && a.size() == 0x38 && at<uint32_t>(a, 0) == 0 && at<uint32_t>(a, 4) == client); break;
        case 0x2080: CHECK(above == 0x80 && a == Bytes(4)); break;
        case 0x90f1:
            CHECK(above == 0x80 && a.size() == 0x30 && at<uint32_t>(a, 0) == 0 && at<uint32_t>(a, 4) == (golden ? 8u : 0u));
            root = 0;
            break;
        case kChannelClass(false): case kChannelClass(true): {
            CHECK(cls == channelClass);
            if (fault == REFUSES || (fault == COPIES_REFUSED && at<uint32_t>(a, 0x80) == copies_unit() && (object & 0xff) == 34 + 3)) return 0x1a;
            uint32_t flags = at<uint32_t>(a, 0x14);
            const bool ours = flags || !video_unit(at<uint32_t>(a, 0x80)); // else the firmware picks the number
            if (!ours) flags = 0x200000 | (object & 7) << 8 | (object & 0xff) / 8 << 12;
            const uint32_t id = (flags >> 8 & 7) + (flags >> 12 & 0x1ff) * 8;
            CHECK(above == 0x80 && a.size() == 0x170 && root && class_of(client, at<uint32_t>(a, 0x1c)) == 0x90f1);
            const uint32_t unit = at<uint32_t>(a, 0x80);
            CHECK(unit == 1 || (golden && id >= 34 && (video_unit(unit) || (unit == copies_unit() && id < 34 + WF_NV_MAX_COPIES))));
            CHECK((flags & ~0x1ff700u) == (golden ? 0x200000u : 0x200020u)); // privileged only for the golden context
            CHECK(at<uint32_t>(a, 0xf4) == (golden ? 0x14u : 0x15u));
            const uint64_t instance = at<uint64_t>(a, 0x90), method = at<uint64_t>(a, 0xd8);
            const uint64_t parts[3][2] = {{instance, 0x1000}, {instance + 0x1000, 0x200}, {instance, 0x200}}; // instance, USERD, RAMFC
            for (size_t i = 0; i < 3; i++)
                CHECK(at<uint64_t>(a, 0x90 + i * 24) == parts[i][0] && at<uint64_t>(a, 0x98 + i * 24) == parts[i][1] &&
                      at<uint32_t>(a, 0xa0 + i * 24) == 2 && at<uint32_t>(a, 0xa4 + i * 24) == 1);
            CHECK(!(instance & 4095) && !tables.count(instance >> 12));
            for (uint32_t i = 0; i < 0x2000; i += 4) CHECK(vram<uint32_t>(instance + i) == 0);
            CHECK(at<uint64_t>(a, 0xe0) == 0x6000 && at<uint32_t>(a, 0xe8) == 1 && at<uint32_t>(a, 0xec) == 0);
            CHECK(host(method, 0x6000) == Bytes(0x6000));
            CHECK((object & 0xff) == id && at<uint32_t>(a, 0x10) == 512);
            for (const auto &[other, c] : channels) CHECK(golden ? other != id && (other == 1 || c.instance != instance) : false);
            channels[id] = {at<uint64_t>(a, 8), instance, at<uint32_t>(a, 0x10), id, 0, false, false, false, false, false, {}, unit};
            break;
        }
        case 0xc797: case 0xc997: case 0xce97:
            CHECK(cls == (gb ? 0xce97 : ad ? 0xc997 : 0xc797));
            if (golden) {
                CHECK(above == channelClass && a.empty() && promoted == 8 && channel_of(parent).on);
                break;
            }
            CHECK(above == channelClass && a.empty() && promoted == 9);
            golden = true;
            promoted = 0;
            for (const auto &[page, id] : contexts) set_vram(page << 12 | 64, 0xa5a5a5a5u); // to see whether anything else is there
            break;
        case 0x902d: case 0xa140: case 0xcd40: CHECK(cls == 0x902d || cls == (gb ? 0xcd40 : 0xa140)); CHECK(golden && above == channelClass && a.empty() && channel_of(parent).on); break;
        case 0xc7b5: case 0xcab5: CHECK(cls == (gb ? 0xcab5 : 0xc7b5)); CHECK(golden && above == channelClass && a.size() == 8 && at<uint32_t>(a, 0) == 1); CHECK(at<uint32_t>(a, 4) == (channel_of(parent).unit == copies_unit() ? copies_unit() : 10) && channel_of(parent).on); break;
        case 0xcfb0: case 0xcfb7: case 0xc7b0: case 0xc7b7: case 0xc9b0: case 0xc9b7: CHECK(cls >> 8 == (gb ? 0xcf : ad ? 0xc9 : 0xc7) && above == channelClass && a.size() == 12 && at<uint32_t>(a, 0) == 12 && !at<uint32_t>(a, 4) && channel_of(parent).unit == ((cls & 0xff) == 0xb0 ? 0x13 : 0x1b) + at<uint32_t>(a, 8)); break;
        case 0xc7c0: case 0xc9c0: case 0xcec0: CHECK(cls == computeClass); CHECK(golden && above == channelClass && a.empty() && promoted == 8 && channel_of(parent).on); break;
        case 0x7e:
            if (noEvents) return 0x56;
            CHECK(above == 0x2080 && a.size() == 24 && at<uint32_t>(a, 0) == client && !at<uint32_t>(a, 4) && at<uint32_t>(a, 8) == cls && at<uint32_t>(a, 12) == (0x04000001u | (object & 1) * 6) && object >> 1 == 0x3f0000 && !at<uint64_t>(a, 16));
            break;
        case 0x73: case 0xc670: case 0xc67a: case 0xc67d: case 0xc67e: case 0xc770: case 0xc77d: case 0xca70: case 0xca7a: case 0xca7d: case 0xca7e: display_object(cls, above, object, a); break;
        default: bad("object of class 0x%x", cls);
        }
        objects[{client, object}] = {cls, parent};
        return 0;
    }
    bool boosted = false, noReadings = false, polled = false;
    uint64_t readings = 0; // where the host wants them
    // The offsets are those of NV00DE_SHARED_DATA in Nvidia's cl00de.h, 570.144
    void measure(uint64_t when, uint32_t milliwatts) {
        CHECK(polled);
        const auto part = [&](uint32_t offset, uint64_t t, std::initializer_list<uint32_t> values) {
            copy(readings + offset, &t, 8, true);
            for (uint32_t v : values) copy(readings + (offset += 4) + 4, &v, 4, true);
        };
        part(72, when, {2100, 7000, 1800, 0});
        part(96, when, {4});
        part(112, when, {97, 41});
        part(264, when, {1});
        part(280, when, {170000, 165000});
        part(296, when, {uint32_t(61 * 256 + 128)});
        part(368, when, {milliwatts - 5000, 0, 0});
        part(392, when, {milliwatts, 0, 0});
    }
    void control(Bytes &b) {
        const uint32_t client = at<uint32_t>(b, 0), object = at<uint32_t>(b, 4), command = at<uint32_t>(b, 8), size = at<uint32_t>(b, 16);
        CHECK(at<uint32_t>(b, 12) == 0 && size == b.size() - 24 && at<uint32_t>(b, 20) == 0);
        const Bytes p(b.begin() + 24, b.end());
        if (display_control(client, object, command, p, b)) return;
        const bool query = command == 0x20800a32 || command == 0x20801112 || command == 0x20802a08 || command == 0x20802068 || command == 0x208001b0;
        if (query) CHECK(client == 0xc1e00004 && object == 0xcaf00001 && p == Bytes(size)); // the firmware's own subdevice
        const uint32_t cls = query || command == 0x20800a9a || command == 0x20800afe || command == 0x20800aff ? 0 : class_of(client, object);
        switch (command) {
        case 0x20800a32: { // sizes of context buffers, per engine 26 of them, the graphics engine first
            CHECK(size == 8 * 0x1a * 8);
            const uint32_t sizes[][2] = {{0, 0x14e00}, {0x10, 0x2000}, {0x11, 0x3000}, {0x12, 0x20000}, {0x13, 0x2f0000}, {0x14, 0x80000}, {0x17, 0x1000}, {0x18, fault ? 0x3000u : 0x210000u}};
            for (const auto &x : sizes) set(b, 24 + x[0] * 8, x[1]);
            break;
        }
        case 0x20801112:
            CHECK(size == 12 + 32 * 0x64);
            {
                std::vector<std::pair<uint32_t, uint32_t>> table; // engine, runlist
                if (gb) table = {{2, 1}, {11, 1}}; // another graphics engine and its copy engine
                if (gb) table.push_back({9, 2}); // as on an RTX 5090: one for a graphics engine that isn't listed
                table.push_back({fault == NO_COPIES ? 0x3fu : copies_unit(), 0}); // the copy engine beside the drawing
                table.push_back({fault == NO_GRAPHICS ? 12u : 1u, kRunlist});
                table.push_back({0x1d, runlist_of(0x13)}); // NVDEC
                table.push_back({10, kRunlist}); // the copy engine that belongs to graphics
                for (const uint32_t e : {0x25u, gb ? 0x1eu : 0x30u, gb ? 0x1fu : 0x31u, gb ? 0x20u : 0x32u, gb ? 0x26u : 0x33u, gb ? 0x27u : 0x34u}) table.push_back({e, runlist_of(e - 10)});
                set(b, 24 + 4, uint32_t(table.size()));
                for (uint32_t i = 0; i < table.size(); i++) {
                    set(b, 24 + 12 + i * 0x64, 0x5000 + table[i].first);
                    set(b, 24 + 12 + i * 0x64 + 8, table[i].first);
                    set(b, 24 + 12 + i * 0x64 + 12, table[i].second);
                }
            }
            break;
        case 0x20802a08:
            CHECK(size == 4);
            set(b, 24, uint32_t(0x6000));
            break;
        case 0x208001b0: // the first decoder and the first encoder: how much memory for their state
            CHECK(size == 4 + 0x40 * 20);
            set(b, 24, 3u);
            words(b, 28, {0x5001, 0, 0x100000, 0, 0}), words(b, 48, {0x501d, 0, 0x1800, 0, 0}), words(b, 68, {0x5025, 0, 0x100, 0, 0});
            break;
        case 0x20802068: CHECK(size == 4); set(b, 24, boosted ? 1u : 0x100u); break;
        case 0x20800a9a:
            CHECK(client == 0xc1e00004 && object == 0xcaf00001 && size == 8 && (p[0] == 2 ? at<uint32_t>(p, 4) == ~0u : !p[0] && at<uint32_t>(p, 4) == 0));
            boosted = p[0] != 0;
            break;
        case 0x20800afe:
            CHECK(client == 0xc1e00004 && object == 0xcaf00001 && size == 8 && at<uint64_t>(p, 0) && !polled && !(at<uint64_t>(p, 0) & 0xfff));
            if (noReadings) { set(b, 12, 0x56u); break; }
            readings = at<uint64_t>(p, 0);
            break;
        case 0x20800aff:
            CHECK(client == 0xc1e00004 && object == 0xcaf00001 && size == 16 && readings && (at<uint64_t>(p, 0) ? at<uint64_t>(p, 0) == 27 && at<uint32_t>(p, 8) == 500 : polled));
            polled = at<uint64_t>(p, 0) != 0;
            break;
        case 0x90f10106: {
            CHECK(!golden && cls == 0x90f1 && size == 0xb8 && at<uint32_t>(p, 0) == 0 && at<uint32_t>(p, 4) == 0);
            CHECK(at<uint64_t>(p, 8) == 0x20000000 && at<uint64_t>(p, 16) == 0x100000000 && at<uint64_t>(p, 24) == 0x11fffffff && at<uint32_t>(p, 32) == (gb ? 4 : 3));
            root = at<uint64_t>(p, 0x28);
            uint64_t table = root;
            const std::vector<uint32_t> shift = gb ? std::vector<uint32_t>{56, 47, 38, 29} : std::vector<uint32_t>{47, 38, 29};
            for (size_t i = 0; i < shift.size(); i++) {
                const uint32_t bytes = i ? 0x1000 : gb ? 0x10 : 0x20;
                CHECK(at<uint64_t>(p, 0x28 + i * 24) == table && at<uint64_t>(p, 0x30 + i * 24) == bytes && at<uint32_t>(p, 0x38 + i * 24) == 1 && p[0x3c + i * 24] == shift[i]);
                const uint64_t entry = table + (0x100000000 >> shift[i]) % 512 * 8;
                if (i + 1 < shift.size()) table = next_table(vram<uint64_t>(entry));
                else CHECK(vram<uint64_t>(entry) == 0);
            }
            set_vram(table + (0x100000000 >> 29) % 512 * 8, uint64_t(gb ? 0x7770012 : 0x7770002)); // the firmware's own tables
            break;
        }
        case 0x801813:
            CHECK(golden && cls == 0x80 && size == 0x20 && at<uint32_t>(p, 8) == (gb ? 2 : 4) && at<uint32_t>(p, 12) == 0 && class_of(client, at<uint32_t>(p, 16)) == 0x90f1);
            CHECK(at<uint32_t>(p, 20) == 0 && at<uint32_t>(p, 24) == 0 && at<uint32_t>(p, 28) == 0);
            root = at<uint64_t>(p, 0);
            break;
        case 0x801814: CHECK(cls == 0x80 && size == 8 && class_of(client, at<uint32_t>(p, 0)) == 0x90f1 && root); root = 0; break;
        case 0xa06f0104: CHECK(cls == channelClass && size == 4 && at<uint32_t>(p, 0) == channel_of(object).unit); channel_of(object).bound = true; break;
        case 0xa06f0103: CHECK(cls == channelClass && size == 2 && p[0] == 1 && p[1] == 0 && channel_of(object).bound); channel_of(object).on = true; break;
        case 0xc36f0108: CHECK(cls == channelClass && size == 4); set(b, 24, channel_of(object).id); break;
        case 0x2080012b: promote(client, cls, p); break;
        default: bad("command 0x%x", command);
        }
    }
    void promote(uint32_t client, uint32_t cls, const Bytes &p) {
        if (at<uint32_t>(p, 0) != 1) { // a video engine's one buffer: where it is, then where the channel sees it
            const Channel &c = channel_of(at<uint32_t>(p, 16));
            CHECK(cls == 0x2080 && p.size() == 0x230 && at<uint32_t>(p, 0) == c.unit && at<uint32_t>(p, 12) == client);
            if (!at<uint32_t>(p, 0x28)) {
                CHECK(at<uint64_t>(p, 0x20) == video_state(c.unit) && walk(at<uint64_t>(p, 0x18)) && !(walk(at<uint64_t>(p, 0x18)) & 0x60));
                return;
            }
            CHECK(at<uint32_t>(p, 0x28) == 1);
            const uint64_t physical = at<uint64_t>(p, 0x30), address = at<uint64_t>(p, 0x38);
            CHECK(!at<uint16_t>(p, 0x4c) && at<uint64_t>(p, 0x40) == (physical ? video_state(c.unit) : 0) && at<uint32_t>(p, 0x48) == (physical ? 4 : 0) && p[0x4e] == (physical != 0) && p[0x4f] == (physical != 0));
            if (physical) videoState = physical;
            else for (uint32_t i = 0; i < video_state(c.unit); i += 0x1000) CHECK((walk(address + i) & ~0xfffull) == videoState + i && !(walk(address + i) & 0x60));
            CHECK(!physical || !address);
            return;
        }
        CHECK(cls == 0x2080 && p.size() == 0x230 && at<uint32_t>(p, 0) == 1 && at<uint32_t>(p, 4) == 0 && at<uint32_t>(p, 8) == 0);
        CHECK(at<uint32_t>(p, 12) == client && class_of(client, at<uint32_t>(p, 16)) == channelClass);
        // By number: size, whether all contexts share it, whether it must be zero and named by its physical address
        struct Want { uint64_t size; bool global, zero; };
        const std::map<uint32_t, Want> want = {{0, {0x55000, false, true}}, {2, {0x2000, false, true}}, {3, {0x3000, true, false}}, {4, {0x20000, true, false}},
            {5, {0x2f0000, true, false}}, {6, {0x80000, true, false}}, {9, {0x1000, true, true}}, {10, {fault ? 0x3000u : 0x210000u, true, true}}, {11, {fault ? 0x3000u : 0x210000u, true, true}}};
        promoted = at<uint32_t>(p, 0x28);
        CHECK(promoted == (golden ? 8 : 9));
        std::set<uint32_t> seen;
        for (uint32_t i = 0; i < promoted; i++) {
            const Bytes e(p.begin() + 0x30 + i * 32, p.begin() + 0x50 + i * 32);
            const uint32_t id = at<uint16_t>(e, 0x1c);
            const uint64_t physical = at<uint64_t>(e, 0), address = at<uint64_t>(e, 8);
            const auto w = want.find(id);
            if (w == want.end() || !seen.insert(id).second || (golden && id == 11)) { bad("context buffer %u", id); continue; }
            const bool fresh = !golden || !w->second.global;
            CHECK(e[0x1e] == (fresh && w->second.zero) && e[0x1f] == (!golden && id == 10));
            if (e[0x1e]) CHECK(physical && at<uint64_t>(e, 0x10) == w->second.size && at<uint32_t>(e, 0x18) == 4);
            else CHECK(!physical && !at<uint64_t>(e, 0x10) && !at<uint32_t>(e, 0x18));
            CHECK(e[0x1f] ? !address : address >= 0x200000000 && !(address & 4095));
            if (id == 5) CHECK(!(address & 0x3fffff)); // aligned to its size, rounded up to a power of two
            for (uint64_t at = 0; at < w->second.size; at += 4096) {
                uint64_t page = physical + at;
                if (address) {
                    const uint64_t entry = walk(address + at);
                    page = (entry & ~0xfffull);
                    CHECK(entry & 1 && !(entry & 6) && entry & 0x20 && bool(entry & 0x40) == (id >= 10)); // VRAM, privileged
                    if (physical) CHECK(page == physical + at);
                }
                CHECK(!tables.count(page >> 12));
                for (const auto &[_, c] : channels) CHECK(page >> 12 != c.instance >> 12);
                if (fresh) CHECK(contexts.emplace(page >> 12, id).second); // nobody else's
                else CHECK(contexts.count(page >> 12) && contexts[page >> 12] == id);
                if (fresh && w->second.zero && vramPages.count(page >> 12)) CHECK(vramPages[page >> 12] == Bytes(4096));
                else if (fresh && w->second.zero) bad("context buffer %u isn't cleared at 0x%llx", id, (unsigned long long)at);
            }
        }
    }

    // --- the card's side of a channel
    uint64_t next_table(uint64_t entry) {
        CHECK(gb ? (entry & 0xfff) == 0x12 && entry >> 12 : (entry & 0xff) == 2 && entry >> 8); // in VRAM
        const uint64_t table = gb ? entry & ~0xfffull : (entry & ~0xffull) << 4;
        tables.insert(table >> 12);
        return table;
    }
    // The page behind an address: its physical address, with the low bits of its entry (valid, aperture, volatile, privileged, read-only). 0: none
    uint64_t walk(uint64_t a) { return walk(a, root); }
    uint64_t walk(uint64_t a, uint64_t from) {
        if (!from || a >> (gb ? 57 : 49)) return 0;
        tables.insert(from >> 12);
        uint64_t table = from;
        for (const uint32_t shift : {56, 47, 38, 29}) {
            if (shift == 56 && !gb) continue;
            const uint64_t entry = vram<uint64_t>(table + (a >> shift) % (shift == 56 ? 2 : shift == 47 && !gb ? 4 : 512) * 8);
            if (!entry) return 0;
            table = next_table(entry);
        }
        const uint64_t slot = table + (a >> 21) % 256 * 16, large = vram<uint64_t>(slot), small = vram<uint64_t>(slot + 8);
        CHECK(!large || !small);
        if (gb) {
            const uint64_t entry = large ? large : small ? vram<uint64_t>(next_table(small) + (a >> 12) % 512 * 8) : 0;
            if (!(entry & 1)) return 0;
            const uint64_t page = entry >> 12 << 12, access = entry >> 3 & 31;
            if (large) CHECK(!(page & (2 * M - 1)) && (entry >> 8 & 15) == (from == root ? kind_of(a) : 0));
            CHECK((access & 0x18) == 0x10 && !(entry >> 52));
            return page + (large ? a & (2 * M - 1) & ~4095ull : 0) + (entry & 7) + (access & 1) * 8 + (access >> 1 & 1) * 0x20 + (access >> 2 & 1) * 0x40;
        }
        if (large) {
            const uint64_t place = large & ~0xffull & ~(0xffull << 56);
            CHECK(large & 1 && !(place << 4 & (2 * M - 1)));
            CHECK(large >> 56 == (from == root ? kind_of(a) : 0));
            return (place << 4) + (a & (2 * M - 1) & ~4095ull) + (large & 0xff);
        }
        if (!small) return 0;
        const uint64_t entry = vram<uint64_t>(next_table(small) + (a >> 12) % 512 * 8);
        return entry & 1 ? ((entry & ~0xffull) << 4) + (entry & 0xff) : 0;
    }
    static uint64_t kind_of(uint64_t address) { // the kind of page that belongs there
        static constexpr uint8_t kKinds[WF_NV_KINDS] = {0, 6, 1, 2, 3, 4, 5};
        const uint64_t n = (address >> 37) - 1;
        return address >> 37 && n < WF_NV_KINDS ? kKinds[n] : 0;
    }
    // --- BAR1, whose tables start in the firmware's memory
    uint64_t bar1_size() override { return 256 * M; }
    uint64_t bar1(uint64_t at) {
        CHECK(!bar1Stale && at < bar1_size() && !(at & 3));
        const uint64_t entry = walk(at, bar1Root), physical = (entry & ~4095ull) + (at & 4095);
        CHECK((entry & 0xff) == 1 && !contexts.count(physical >> 12) && !tables.count(physical >> 12));
        return physical;
    }
    uint32_t bar1_rd32(uint64_t at) override {
        tick(1);
        return vram<uint32_t>(bar1(at));
    }
    void bar1_wr32(uint64_t at, uint32_t v) override { set_vram(bar1(at), fault == BAR1_WRONG ? v ^ 1 : v); }

    struct PageFault { uint64_t address; };
    struct Waits {}; // for a number that isn't there yet
    void gpu(uint64_t address, void *to, size_t size, bool write = false) {
        auto *p = static_cast<uint8_t *>(to);
        while (size) {
            const uint64_t entry = walk(address), physical = (entry & ~4095ull) + (address & 4095);
            if (!entry || entry & 0x20 || (write && entry & 0x40)) throw PageFault{address};
            const size_t n = std::min<size_t>(size, 4096 - (address & 4095));
            if ((entry >> 1 & 3) == 2) {
                CHECK(entry & 8);
                copy(physical, p, n, write);
            } else {
                CHECK((entry >> 1 & 3) == 0);
                Bytes &page = vramPages[physical >> 12];
                page.resize(4096);
                if (write) memcpy(&page[address & 4095], p, n);
                else memcpy(p, &page[address & 4095], n);
            }
            address += n, p += n, size -= n;
        }
    }
    template <class T> T gpu(uint64_t address) {
        T v{};
        gpu(address, &v, sizeof v);
        return v;
    }
    void doorbell(uint32_t v) {
        Channel &channel = channel_of(v & 0xffff);
        CHECK(v >> 16 == ((gb ? 0x4000 : 0) | runlist_of(channel.unit)) && objects.size() >= 5);
        CHECK(channel.id == (v & 0xffff) && channel.on);
        run(channel);
    }
    // Lets a channel go on, then those that waited for it
    void run(Channel &first) {
        if (!run_one(first)) return;
        for (bool more = true; more;) {
            more = false;
            for (auto &[_, c] : channels)
                if (c.waits && run_one(c)) more = true;
        }
    }
    void hold(uint32_t id, bool on) {
        channel_of(id).held = on;
        if (!on) run(channel_of(id));
    }
    bool run_one(Channel &channel) { // true: it did something
        const uint32_t before = channel.get;
        running = channel.unit;
        now = &channel.engine;
        channel.waits = false;
        if (fault == CHANNEL_HANGS || channel.dead || channel.held || (fault == COPIES_HANG && running == copies_unit())) return false;
        CHECK(!stale);
        try {
            const uint32_t put = vram<uint32_t>(channel.instance + 0x108c);
            CHECK(put < channel.entries);
            while (channel.get != put) {
                const auto entry = gpu<uint64_t>(channel.ring + channel.get * 8ull);
                CHECK(!(entry & 0x30000000003) && !(entry >> 63));
                Bytes c((entry >> 42 & 0x1fffff) * 4);
                gpu(entry & 0xffffffffff, c.data(), c.size());
                run_commands(c);
                channel.get = (channel.get + 1) % channel.entries;
                set_vram(channel.instance + 0x1088, channel.get);
            }
        } catch (const Waits &) {
            channel.waits = true;
        } catch (const PageFault &f) {
            channel.dead = true;
            Bytes b(0x28);
            words(b, 0, {1, channel.id, 0, 0, 31, 1, 0, uint32_t(f.address), uint32_t(f.address >> 32), 2});
            answer(0x1004, b);
        }
        return channel.get != before;
    }
    void run_commands(const Bytes &c) {
        for (size_t i = 0; i + 4 <= c.size();) {
            const uint32_t header = at<uint32_t>(c, i), count = header >> 16 & 0x1fff, unit = header >> 13 & 7;
            CHECK(header >> 29 == 1 && (running == 1 ? unit < 2 || unit == 4 : unit == 4 || (running == copies_unit() && !unit)) && i + 4 + count * 4 <= c.size());
            i += 4;
            for (uint32_t n = 0; n < count; n++, i += 4) method(unit, (header & 0xfff) * 4 + n * 4, at<uint32_t>(c, i));
        }
    }
    void method(uint32_t unit, uint32_t m, uint32_t v) {
        if (unit == 4) return video_method(m, v); // or the copy engine
        if (unit == 0) { // the host
            CHECK(m >= 0x5c && m <= 0x6c);
            now->methods[m] = v;
            if (m != 0x6c) return;
            uint32_t value = now->methods[0x64];
            if (v == 0x1003 && fault == COPIES_EARLY) return;
            if (v == 0x1003) { // waits until that much is there
                if (int32_t(gpu<uint32_t>(uint64_t(now->methods[0x60]) << 32 | now->methods[0x5c]) - value) < 0) throw Waits{};
                return;
            }
            CHECK(v == 0x100001 && now->methods[0x68] == 0); // 32 bits, once everything before it is done
            gpu(uint64_t(now->methods[0x60]) << 32 | now->methods[0x5c], &value, 4, true);
            return;
        }
        CHECK(m == 0 || now->methods[0] == computeClass);
        now->methods[m] = v;
        switch (m) {
        case 0: CHECK(v == computeClass); break;
        case 0x2a0: case 0x2a4: case 0x7b0: case 0x7b4: break;
        case 0x21c: CHECK((v & ~1u) == 0x1010 && now->idle); now->fresh = true, now->idle = false; now->unseen.clear(); break;
        case 0x1338: CHECK(v == 0 && now->fresh); now->unsampled.clear(); break;
        case 0x155c: case 0x1560: case 0x1564: case 0x1574: case 0x1578: case 0x157c: break;
        case 0x1330: case 0x1334: CHECK(v == 0 && now->methods.count(m == 0x1330 ? 0x1564 : 0x157c)); (m == 0x1330 ? now->samplersSeen : now->headersSeen) = true; break;
        case 0x110: CHECK(v == 0); now->idle = true; break;
        case 0x298: CHECK(v == 0 && now->fresh); now->known.clear(); break;
        case 0x2b4: break;
        case 0x2c0:
            CHECK(v == (gb ? 10u : 3u) && now->fresh && now->methods.count(0x298) && pair(0x2a0) == (gb ? 1ull << 32 : 0xfe000000) && pair(0x7b0) == 0xff000000);
            CHECK(now->known.insert(now->methods[0x2b4]).second); // or it could use an old one
            launch(uint64_t(now->methods[0x2b4]) << 8);
            break;
        default: bad("compute method 0x%x", m);
        }
    }
#define CARD_PART
#include "video_sim.inc"
#undef CARD_PART
    struct Launch { // what a description says
        uint64_t code, constants;
        uint32_t constantBytes, groups[3], local[3], registers, barriers, shared, least, most, wanted;
    };
    Launch describe(uint64_t qmd) {
        uint32_t q[96];
        gpu(qmd, q, gb ? sizeof q : 256);
        const auto field = [&](uint32_t bit, uint32_t n) {
            uint64_t v = 0;
            for (uint32_t i = 0; i < n; i++) v |= uint64_t(q[(bit + i) / 32] >> (bit + i) % 32 & 1) << i;
            return v;
        };
        const auto f = [&](uint32_t bit, uint32_t n) { return uint32_t(field(bit, n)); };
        if (gb) { // clcec0qmd.h, version 5.0
            CHECK(f(468, 4) == 5 && f(464, 4) == 0 && f(151, 3) == 2 && f(456, 1) == 1 && f(624, 2) == 1 && f(1856, 1) == 1);
            return {field(1024, 53) << 4, field(1344, 51) << 6, f(1395, 13) * 16, {f(1248, 32), f(1280, 16), f(1312, 16)}, {f(1088, 16), f(1104, 16), f(1120, 8)},
                    f(1128, 9), f(1137, 5), f(1152, 11) << 7, f(1163, 6), f(1169, 6), f(1175, 6)};
        }
        CHECK((q[11] >> 16 & 3) == 1 && q[20] & 1);
        const Launch l{field(1536, 49), field(1024, 40), f(1075, 13) * 16, {q[12], q[13], q[14]}, {f(592, 16), f(608, 16), f(624, 16)},
                       f(648, 9), f(763, 5), f(544, 18), f(562, 6), f(569, 6), f(657, 6)};
        CHECK(!(l.constants & 0xff));
        return l;
    }
    void launch(uint64_t qmd) { return gb ? launch_with(describe(qmd), windfall::nvidia::collatz_blackwell::kCode) : launch_with(describe(qmd), windfall::nvidia::collatz::kCode); }
    template <size_t N> void launch_with(const Launch &l, const uint32_t (&shader)[N]) {
        const uint32_t groups = l.groups[0];
        const uint64_t code = l.code, constants = l.constants;
        CHECK(!(code & 127));
        if (gpu<uint32_t>(code) != shader[0] || gpu<uint32_t>(code + 16) != shader[4]) return metal_launch(l, code, constants);
        CHECK(l.groups[1] == 1 && l.groups[2] == 1 && l.constantBytes == 0x100 && l.local[0] == 64 && l.local[1] == 1 && l.local[2] == 1);
        for (uint32_t i = 0; i < N; i++) CHECK(gpu<uint32_t>(code + i * 4) == shader[i]);
        gpu<uint64_t>(code + sizeof shader + 0x800); // reads ahead
        const uint64_t from = gpu<uint64_t>(constants), to = gpu<uint64_t>(constants + 8);
        std::vector<uint32_t> values(groups * 64);
        gpu(from, values.data(), values.size() * 4);
        for (size_t i = 0; i < values.size(); i++) {
            uint32_t steps = 0;
            for (uint32_t v = values[i]; v >= 2; steps++) v = v % 2 ? v * 3 + 1 : v / 2;
            values[i] = steps * 65536 ^ uint32_t(i / 64);
        }
        if (fault == WRONG_RESULT) values[27] ^= 1;
        gpu(to, values.data(), values.size() * 4, true);
        launches++;
    }

    // The kernels of metal_kernels.hpp, done by the CPU from what the launch and its constants say
    void metal_launch(const Launch &l, uint64_t code, uint64_t constants) {
        namespace metal = windfall::nvidia::metal;
        namespace blackwell = windfall::nvidia::metal_blackwell;
        const auto matches = [&](const auto &file) {
            paco_header h;
            memcpy(&h, file, sizeof h);
            std::vector<uint32_t> there(h.code_dw);
            gpu(code, there.data(), there.size() * 4);
            if (memcmp(there.data(), file + sizeof h / 4, there.size() * 4)) return false;
            CHECK(h.gfx == (gb ? 120 : 86) && l.registers == h.num_vgprs && l.barriers == h.rsrc1 && l.shared == ((h.lds_bytes + 255) & ~255u));
            return true;
        };
        const auto is = [&](const auto &ampere, const auto &other) { return gb ? matches(other) : matches(ampere); };
        const uint32_t *const groups = l.groups, *const local = l.local;
        CHECK(groups[0] && groups[1] && groups[2] && groups[1] < 65536 && groups[2] < 65536);
        const auto args = gpu<paco_nv_args>(constants);
        const auto buffer = [&](uint32_t slot) { return gpu<uint64_t>(constants + sizeof args + slot * 16); };
        CHECK(l.constantBytes >= sizeof args + 16);
        launches++;
        if (is(metal::kPositions, blackwell::kPositions)) {
            CHECK(l.least == 3 && l.most == 26 && l.wanted >= 3 && l.wanted <= 26);
            for (uint32_t gz = 0; gz < groups[2]; gz++) for (uint32_t gy = 0; gy < groups[1]; gy++) for (uint32_t gx = 0; gx < groups[0]; gx++) {
                const uint32_t g[] = {args.first[0] + gx, args.first[1] + gy, args.first[2] + gz};
                const auto pack = [](uint32_t x, uint32_t y, uint32_t z) { return x | y << 12 | z << 22; };
                const uint32_t threads = local[0] * local[1] * local[2];
                for (uint32_t i = 0; i < threads; i++) {
                    const uint32_t x = g[0] * 8 + i % local[0], y = g[1] * 5 + i / local[0] % local[1], z = g[2] * 3 + i / local[0] / local[1];
                    uint32_t out[] = {pack(x, y, z), pack(g[0], g[1], g[2]), pack(g[0] * 8, g[1] * 5, g[2] * 3), pack(args.groups[0], args.groups[1], args.groups[2]),
                                      std::min(32u, threads - i / 32 * 32)};
                    gpu(buffer(0) + ((uint64_t(z) * args.grid[1] + y) * args.grid[0] + x) * 32, out, sizeof out, true);
                }
            }
            return;
        }
        if (is(metal::kPlane, blackwell::kPlane)) return plane_copy(groups, local, buffer(0), buffer(1), gpu<std::array<uint32_t, 12>>(buffer(2)));
        for (const bool sample : {false, true})
            if (sample ? is(metal::kSample, blackwell::kSample) : is(metal::kReadWrite, blackwell::kReadWrite)) return texels(groups, local, args, constants + sizeof args + (sample ? 32 : 0), sample);
        const bool fill = is(metal::kFill, blackwell::kFill);
        CHECK(fill || is(metal::kCopy, blackwell::kCopy));
        const uint64_t threads = uint64_t(groups[0]) * local[0];
        CHECK(local[1] == 1 && local[2] == 1 && args.first[0] == 0 && args.grid[0] == threads && args.grid[1] == groups[1]);
        const auto p = gpu<std::array<uint32_t, 8>>(buffer(fill ? 1 : 2));
        if (fill) {
            CHECK(threads * 4 >= p[0] + p[1]);
            Bytes b(p[1], uint8_t(p[2]));
            now->unseen.push_back({buffer(0) + p[0], buffer(0) + p[0] + p[1]});
            return gpu(buffer(0) + p[0], b.data(), b.size(), true);
        }
        CHECK(groups[1] == p[3] && threads >= p[6] && p[6] * 4 >= p[0] + p[2]);
        for (uint32_t r = 0; r < p[3]; r++) {
            Bytes b(p[2]);
            const uint64_t from = buffer(1) + p[1] + r * p[5];
            for (const auto &[begin, end] : now->unseen) CHECK(from >= end || from + p[2] <= begin); // written, but nobody waited for it
            gpu(from, b.data(), b.size());
            gpu(buffer(0) + p[0] + r * p[4], b.data(), b.size(), true);
        }
        now->unseen.push_back({buffer(0) + p[0], buffer(0) + p[0] + (p[3] - 1) * p[4] + p[2]});
    }

    void plane_copy(const uint32_t *groups, const uint32_t *local, uint64_t to, uint64_t from, const std::array<uint32_t, 12> &p) {
        CHECK(groups[1] == p[1] && groups[0] * local[0] >= p[2] && local[1] == 1 && p[2] * 4 >= p[0] + 3 && !(to & 3) && !(from & 3));
        const auto at = [&](const uint32_t *side, uint32_t x, uint32_t y) -> uint64_t { // struct paco_plane_side
            if (!side[2]) return side[0] + x + uint64_t(y) * side[3];
            return tiled(side[2] & 0xff, side[2] >> 8 & 0xff, side[3], side[0] + x, side[1] + y);
        };
        for (uint32_t y = 0; y < p[1]; y++)
            for (uint32_t x = 0; x < p[0]; x++) {
                const uint64_t source = from + at(&p[8], x, y);
                for (const auto &[begin, end] : now->unseen) CHECK(source < begin || source >= end);
                auto b = gpu<uint8_t>(source);
                gpu(to + at(&p[4], x, y), &b, 1, true);
            }
        const uint64_t a = to + at(&p[4], 0, 0), b = to + at(&p[4], p[0] - 1, p[1] - 1) + 1;
        now->unseen.push_back({a, b}), now->unsampled.push_back({a, b});
    }
    static uint64_t tiled(uint32_t yLog2, uint32_t blockLog2, uint32_t rowBytes, uint32_t x, uint32_t y) {
        const uint32_t inBlock = y % (8u << yLog2), piece = inBlock / 8, row = y % 8;
        return uint64_t(y / (8u << yLog2)) * rowBytes + (uint64_t(x / 64) << blockLog2) + piece * 512 + (x / 32 % 2) * 256 + row / 4 * 128 + (x / 16 % 2) * 64 + row % 4 * 16 + x % 16;
    }
    // copy_2d and sample_arg of aco/test/textures.ll, for metal_kernels.hpp's texture: through its headers, whose address must lead to generic memory
    void texels(const uint32_t *groups, const uint32_t *local, const paco_nv_args &args, uint64_t entries, bool sample) {
        namespace metal = windfall::nvidia::metal;
        CHECK(now->headersSeen && now->samplersSeen);
        const auto header = [&](uint32_t place) {
            CHECK(place && place <= now->methods[0x157c]);
            auto h = gpu<std::array<uint32_t, 8>>(pair(0x1574) + place * 32);
            if (gb) { // the address comes first, 57 bits of it
                const auto &want = windfall::nvidia::metal_blackwell::kTextureHeaders[0];
                const uint64_t base = (uint64_t(h[1]) << 32 | h[0]) & 0x1ffffffffffffff, was = (uint64_t(want[1]) << 32 | want[0]) & 0x1ffffffffffffff;
                CHECK(!memcmp(&h[3], &want[3], 12) && base > was && !(base & 511) && base >= Compute::kVramBase + WF_NV_TILED);
                return base;
            }
            uint64_t base = 0, was = 0, bits;
            memcpy(&bits, &h[1], 8);
            memcpy(&was, &metal::kTextureHeaders[0][1], 8);
            base = bits & 0xffffffffffff, was &= 0xffffffffffff;
            CHECK(bits >> 48 == uint64_t(metal::kTextureHeaders[0][2]) >> 16 && h[0] == metal::kTextureHeaders[0][0] && base > was && !(base & 511) && base >= Compute::kVramBase + WF_NV_TILED);
            return base;
        };
        const uint64_t from = header(gpu<uint32_t>(entries)), to = header(gpu<uint32_t>(entries + 32) + 1);
        CHECK(gpu<uint32_t>(entries + 4) == 3);
        if (sample) {
            const auto sampler = gpu<std::array<uint32_t, 8>>(pair(0x155c) + (gpu<uint32_t>(entries + 64) >> 20) * 32);
            CHECK(gpu<uint32_t>(entries + 64) >> 20 <= now->methods[0x1564] && !memcmp(&sampler, metal::kSamplerHeaders[1], 32));
        }
        for (const auto &[begin, end] : now->unsampled) CHECK(from - WF_NV_TILED >= end || from - WF_NV_TILED + metal::kTextureBytes <= begin);
        const metal::Plane &p = metal::kTexturePlanes[0];
        const auto at = [&](uint32_t x, uint32_t y) { return p.offset + tiled(p.yLog2, p.blockLog2, p.rowBytes, x * 4, y); };
        for (uint32_t y = args.first[1] * 8; y < args.first[1] * 8 + groups[1] * local[1]; y++)
            for (uint32_t x = args.first[0] * 8; x < args.first[0] * 8 + groups[0] * local[0]; x++) {
                CHECK(x < metal::kTextureWidth && y < metal::kTextureHeight);
                const auto texel = [&](uint32_t x, uint32_t y) { return gpu<std::array<uint8_t, 4>>(from + at(x, y)); };
                auto t = texel(x, y);
                if (sample) {
                    const auto a = texel(x ? x - 1 : 0, y), b = texel(x, y ? y - 1 : 0), c = texel(x ? x - 1 : 0, y ? y - 1 : 0);
                    for (int i = 0; i < 4; i++) t[i] = uint8_t((t[i] + a[i] + b[i] + c[i] + 2) / 4);
                }
                gpu(to + at(x, y), &t, 4, true);
            }
        now->unseen.push_back({to - WF_NV_TILED, to - WF_NV_TILED + metal::kTextureBytes});
    }

    // --- the display engine
#include "display_sim.inc"

    uint64_t pair(uint32_t high) { return uint64_t(now->methods[high]) << 32 | now->methods[high + 4]; }

    Fault fault;
    const Files &files_;
    std::unordered_map<uint64_t, Bytes> vramPages;
    std::unordered_set<uint64_t> tables;             // pages that hold page tables
    std::map<uint64_t, uint32_t> contexts; // pages of context buffers, and their numbers
    std::map<std::pair<uint32_t, uint32_t>, Object> objects;
    std::map<uint32_t, Channel> channels;
    Engine *now = nullptr; // of the channel whose commands run
    uint64_t window = 0, root = 0;
    uint32_t promoted = 0, launches = 0;
    uint32_t running = 1; // the engine of the channel whose commands run
    uint64_t videoState = 0;
    bool golden = false, stale = false, bar1Stale = true;
    const uint64_t bar1Root = model.vram - 100 * M;
    Program fwsec, load, unload;
    Bytes rom;
    Falcon gsp{0x110000}, sec2{0x840000};
    std::map<uint32_t, uint32_t> other;
    std::map<uint64_t, std::pair<uint8_t *, size_t>> pieces;
    std::vector<std::unique_ptr<Bytes>> store_;
    struct Cached { Bytes cpu, memory, clean; }; // clean: both, when they were last the same
    std::vector<Cached> cached_;
    static constexpr uint64_t kOldFlushPage = 0x1234567000;
    uint64_t flushPage = kOldFlushPage, first = 0, unlocked = 0;
    uint32_t flushHigh = 0, fsp[4] = {}, fspControl = 0, fspAt = 0;
    Bytes fspMemory = Bytes(1024, 0xcc);
    uint64_t next_ = 0x90000000000, time = 0, started = 0, silentUntil = 0;
    uint64_t wprLow = 0, wprHigh = 0, wprEnd = 0, vgaAt = 0, libos = 0, arguments = 0, commands = 0, status = 0;
    uint32_t vga = 0, fuses = 1, elements = 0, calls = 0;
    int rmState = kOff;
    bool frtsRan = false, handedOver = false, sequencing = false, busy = false;
    std::vector<uint32_t> functions;
    std::deque<Answer> waiting;
    Bytes windowMemory = Bytes(4 * M); // macOS's host window
    uint32_t linkSpeeds = 0; // the RMPcieLinkSpeed that should come
    std::vector<std::string> lines;
    std::string order;
};

void run_display(const char *name, Fault fault, const char *want, const Files &files) {
    current = name;
    Card card(fault, files);
    card.load = files.load;
    card.unload = files.unload;
    const PciInfo pci{0x50000000, 0x280000000000, 0x280400000000, card_id(), 0x12345678, 0xa1, 0x300, 3};
    card.linkSpeeds = gb ? 0x800000a5 : 0x80000025; // 0x80000025 ran on an RTX 3080 Ti (issue 530)
    Gsp gsp(card, pci, files.fw, gb ? Bytes() : read_rom(card));
    std::string error;
    try {
        gsp.start();
        Compute compute(card, gsp, gsp.static_info());
        Display display(compute);
        display.start();
        const auto outputs = display.outputs();
        CHECK(outputs.size() == 4 && outputs[0].name() == "HDMI" && outputs[1].name() == "DisplayPort" && !outputs[1].connected && display.heads() == 4 && display.windows() == 0xff);
        const auto &hdmi = outputs[0];
        if (fault == NO_MONITOR) CHECK(!hdmi.connected && !hdmi.monitorKnown && !Display::best_mode(hdmi));
        else CHECK(hdmi.connected && hdmi.monitorKnown && hdmi.monitor.hdmi && Display::best_mode(hdmi));
        const windfall::Mode mode = fault == NO_MONITOR ? *windfall::cta_mode(4) : *Display::best_mode(hdmi);
        const auto picture = display.make_picture(mode.hdisplay, mode.vdisplay);
        display.draw_test(picture);
        for (int i = 0; i < 12; i++) display.show(hdmi, mode, picture); // the commands' memory wraps
        CHECK(card.pictures == 12 && card.picture && card.sounds == 12 && card.soundTold == 0x100 && display.sound());
        const uint32_t line = display.line();
        card.delay_us(100);
        CHECK(display.line() != line);
        display.stop();
        CHECK(card.objects.empty() && !card.picture);
    } catch (const Error &e) {
        error = e.what();
    }
    if (want ? error.find(want) == std::string::npos : !error.empty()) bad("error \"%s\", want \"%s\"", error.c_str(), want ? want : "");
    CHECK(gsp.stop());
    printf("%-36s %s\n", name, error.empty() ? "all pictures right" : error.c_str());
}

// A picture on DisplayPort: which link comes about, over which way
struct PortCase {
    const char *name;
    uint8_t goodRate = 0x14, goodLanes = 4; // what the cable carries
    uint32_t repeaters = 0, busy = 0, deaf = 0;
    uint8_t rate = 0x14, lanes = 4; // the link that is wanted; 0 lanes: none comes about
    bool adapterAlone = false;      // an adapter with no monitor behind it
    bool hdmiFirst = false;         // the picture starts on HDMI, and UEFI's was here
};
void run_port(const PortCase &k, const Files &files) {
    current = k.name;
    Card card(NONE, files);
    card.load = files.load;
    card.unload = files.unload;
    card.dp.edid = Card::monitor_edid();
    card.dp.plugged = true, card.uefiSor = 0x901;
    card.dp.goodRate = k.goodRate, card.dp.goodLanes = k.goodLanes, card.dp.deaf = k.deaf;
    card.repeaters = k.repeaters, card.dpBusy = k.busy;
    if (k.adapterAlone) card.dp.dpcd[5] = 1, card.dp.dpcd[0x80] = 3, card.dp.dpcd[0x200] = 0;
    const PciInfo pci{0x50000000, 0x280000000000, 0x280400000000, card_id(), 0x12345678, 0xa1, 0x300};
    Gsp gsp(card, pci, files.fw, gb ? Bytes() : read_rom(card));
    std::string error;
    try {
        gsp.start();
        Compute compute(card, gsp, gsp.static_info());
        Display display(compute);
        display.start();
        const auto outputs = display.outputs();
        const auto &port = outputs[1];
        CHECK(port.display_port() && port.connected == !k.adapterAlone && port.monitorKnown == port.connected);
        if (port.connected) {
            CHECK(port.repeaters == k.repeaters && port.sink.rate == 0x14 && port.sink.lanes == 4 && port.monitor.modes.size() == 1);
            const windfall::Mode mode = *Display::best_mode(port);
            const auto picture = display.make_picture(mode.hdisplay, mode.vdisplay);
            display.draw_test(picture);
            if (k.hdmiFirst) {
                card.dp.on = true; // UEFI's link
                display.show(outputs[0], mode, picture);
                CHECK(card.picture && !card.dp.on && card.dp.dpcd[0x600] == 2);
                card.pictures = 0;
            }
            for (uint32_t i = 1; i < 4; i++) { // a failed attempt mustn't spoil the next
                try {
                    display.show(port, mode, picture);
                    CHECK(card.pictures == i && !display.lost(port) && card.soundTold == 0x200);
                } catch (const Error &) {
                    CHECK(!card.picture);
                    if (i == 3) throw;
                }
                CHECK(display.link().rate == k.rate && display.link().lanes == k.lanes);
            }
            card.dp.forget();
            CHECK(display.lost(port));
            display.show(outputs[0], mode, picture); // to HDMI
            CHECK(!card.dp.on && display.link().lanes == 0 && !display.lost(outputs[0]));
        }
        display.stop();
        CHECK(card.objects.empty() && !card.picture && !card.dp.on);
    } catch (const Error &e) {
        error = e.what();
    }
    CHECK(error == (k.lanes ? "" : "DisplayPort: the link doesn't train") && !card.dp.on);
    CHECK(!card.dp.problems);
    card.full = true;
    CHECK(gsp.stop());
    printf("%-36s %s\n", k.name, !error.empty() ? error.c_str() : k.adapterAlone ? "nothing connected" : "all pictures right");
}

// macOS's desktop on the monitor: the kernel's side is made up here
void run_screen(const char *name, Fault fault, const Files &files, Screen::Port port = Screen::Hdmi, bool events = true) {
    current = name;
    Card card(fault, files);
    card.noEvents = !events;
    card.load = files.load;
    card.unload = files.unload;
    card.testPicture = false;
    card.dp.plugged = port == Screen::DisplayPort, card.uefiSor = port == Screen::DisplayPort ? 0x901 : 0x101;
    card.dp.edid = Card::monitor_edid();
    const PciInfo pci{0x50000000, 0x280000000000, 0x280400000000, card_id(), 0x12345678, 0xa1, 0x300};
    Gsp gsp(card, pci, files.fw, gb ? Bytes() : read_rom(card));
    uint32_t offered = 0, held = 0, rate = 0;
    ScreenHost::Pick pick{1, 0, 1280, 720};
    ScreenHost::State state{};
    uint64_t glyph = 0;
    ScreenHost host;
    host.modes = [&](const wf_display &d) {
        offered++;
        const wf_mode &m = d.modes[0];
        CHECK(d.count == 1 && (card.otherMonitor ? m.clock == 25200 && m.htotal == 800 && m.vtotal == 525 : m.clock == 74250 && m.htotal == 1650 && m.vtotal == 750));
        CHECK(windfall::edid_block_ok(d.edid));
    };
    host.wanted = [&] { return pick; };
    host.hold = [&] { held++; };
    host.shown = [&](uint32_t r) { CHECK(held); held--, rate = r; };
    wf_ahead ahead{};
    host.next = [&](uint32_t reads, uint32_t shown, uint32_t swapped) { return wf_ahead_next(&ahead, reads, shown, swapped); };
    host.state = [&](uint64_t g) { glyph = g; return state; };
    try {
        gsp.start();
        Compute compute(card, gsp, gsp.static_info());
        compute.start(WF_NV_MAX_CHANNELS);
        Display display(compute);
        Heads heads(display);
        Screen screen(heads, show_area(compute, false));
        display.start();
        const uint64_t window = 0x90000000, base = uint64_t(screen.vram_mib()) << 20, step = uint64_t(Screen::kBufferMiB) << 20;
        const auto handoff = compute.share(window, card.windowMemory.size(), 3 * M);
        CHECK(!(base & (2 * M - 1)) && handoff[6] >= base + 3 * step + 65536);                                   // clients get other memory
        for (uint64_t i = 0; i < 3 * step; i += 2 * M) CHECK((card.walk(handoff[5] + base + i) & ~4095ull) == base + i); // but reach this
        for (uint32_t i = 0; i < 65536; i += 4) CHECK(!card.vram<uint32_t>(base + 3 * step + i));
        card.hdmiPlugged = fault != NONE || port != Screen::Hdmi;
        if (!card.hdmiPlugged) CHECK(!screen.begin(host, port) && screen.no_monitor() && !card.picture); // it comes later
        card.hdmiPlugged = true;
        const bool on = screen.begin(host, port);
        CHECK(on == (fault == NONE));
        const auto ticks = [&](int n) { for (int i = 0; i < n; i++) screen.tick(); };
        const auto poll = [&] { gsp.poll(1000); };
        if (on) {
            CHECK(card.pictures == 1 && card.pictureAt == base && card.pointerPicture == base + 3 * step && rate == 60000 && !held);
            CHECK((card.pointerAt & 0xffff) >= 4096); // hidden
            ticks(40);
            CHECK(!card.flips && !offered && glyph == card.pointerPicture); // nothing drawn yet
            for (uint32_t i = 0; i < 1000; i++) { // the commands' memory wraps
                state.slot = 1 + (i + 1) % 3;
                ticks(1);
                CHECK(card.pictureAt == base + (state.slot - 1) * step);
            }
            CHECK(card.flips == 1000 && screen.frames() == 1000 && offered == 1);
            ticks(3);
            CHECK(card.flips == 1000);
            state.pointer = true, state.x = -5, state.y = 300;
            ticks(1);
            CHECK(card.pointerAt == (300u << 16 | 0xfffb));
            card.pointerRoom = 0, state.x = 77;
            ticks(1);
            card.pointerRoom = 4;
            ticks(1);
            CHECK(card.pointerAt == (300u << 16 | 77)); // later, not lost
            // Frames that WindowServer swaps in before they are drawn: each is shown once it is finished
            uint32_t at = state.slot;
            const auto shown = [&] { return card.pictureAt == base + (at - 1) * step; };
            for (uint32_t i = 0; i < 200; i++) {
                const uint32_t next = 1 + at % 3, old = at;
                ticks(1);
                CHECK(wf_ahead_busy(&ahead, at) && !wf_ahead_busy(&ahead, next)); // free to be drawn into
                wf_ahead_begin(&ahead, next);
                state.slot = next;
                ticks(3);
                CHECK(shown() && !wf_ahead_busy(&ahead, next));
                card.framesPass = i % 2;
                wf_ahead_done(&ahead, next);
                ticks(1);
                at = next;
                CHECK(i % 2 == 0 || shown());
                ticks(2);
                CHECK(wf_ahead_busy(&ahead, next) && wf_ahead_busy(&ahead, old) == !(i % 2)); // until the next frame begins
                if (i % 2 == 0) {
                    card.framesPass = true, card.next_frame();
                    ticks(1);
                    CHECK(shown() && !wf_ahead_busy(&ahead, old));
                }
            }
            { // the next is swapped in before the monitor turned to a late one, and goes into the buffer that is shown
                const uint32_t second = 1 + at % 3, first = at;
                wf_ahead_begin(&ahead, second), state.slot = second, ticks(2);
                CHECK(shown());
                wf_ahead_begin(&ahead, first), wf_ahead_done(&ahead, second), wf_ahead_whole(&ahead, second), state.slot = first;
                ticks(1), at = second;
                CHECK(shown());
                ticks(1);
                CHECK(!wf_ahead_busy(&ahead, first));
                wf_ahead_done(&ahead, first), ticks(1), at = first;
                CHECK(shown());
            }
            card.pictureWidth = 800, card.pictureHeight = 600;
            pick = {2, 0, 800, 600};
            ticks(16);
            CHECK(card.pictures == 2 && card.pictureAt == base + (state.slot - 1) * step && card.pointerAt == (300u << 16 | 77));
            pick = {3, 0, 1920, 1080}; // larger than the monitor's only mode
            ticks(40);
            CHECK(card.pictures == 2 && card.picture);
            pick = {4, 0, 800, 600};
            ticks(16);
            state.pointer = false;
            state.slot = 1 + state.slot % 3;
            ticks(1);
            CHECK((card.pointerAt & 0xffff) >= 4096 && card.pictureAt == base + (state.slot - 1) * step);
        }
        if (on && port == Screen::Hdmi) { // the cable is pulled out, and put back or into another monitor
            const uint32_t pictures = card.pictures;
            const auto swap = [&](bool other) {
                card.hdmiPlugged = false, card.tell(0, 0x100);
                poll(), ticks(3000);
                CHECK(card.picture);
                card.otherMonitor = other, card.hdmiPlugged = true, card.tell(0x100, 0);
                poll(), ticks(1100);
            };
            swap(false);
            CHECK(card.pictures == pictures + 1 && offered == 1 && card.soundTold == 0x100);
            swap(true); // 640x480: too small for the frames, until macOS draws smaller ones
            CHECK(card.pictures == pictures + 1 && !card.picture && offered == 2 && !held);
            state.slot = 1 + state.slot % 3;
            ticks(2);
            card.pictureWidth = 640, card.pictureHeight = 480;
            pick = {5, 0, 640, 480};
            ticks(16);
            CHECK(card.pictures == pictures + 2 && card.picture && card.pictureAt == base + (state.slot - 1) * step && card.soundTold == 0x100);
            swap(false); // the first again: the frames fit at once
            CHECK(card.pictures == pictures + 3 && card.picture && offered == 3 && !held);
            const uint32_t asked = card.asked;
            ticks(40000);
            CHECK(card.noEvents ? card.asked > asked + 35 : card.asked == asked); // it costs frames
            if (!card.noEvents) {
                card.tell(0x100, 0x100), poll(), ticks(1100); // the same one, back at once
                CHECK(card.pictures == pictures + 3 && card.picture);
                card.otherMonitor = true, card.tell(0x100, 0x100), poll(), ticks(2100); // another, as quickly
                CHECK(card.picture && offered == 4 && screen.monitor().modes[0].hdisplay == 640);
            }
        }
        if (on && port == Screen::DisplayPort) { // the monitor is switched off and on
            const uint32_t pictures = card.pictures, flips = card.flips;
            card.dp.plugged = false, card.dp.forget(), card.tell(0, 0x200);
            poll(), ticks(5000);
            CHECK(card.pictures == pictures);
            card.dp.plugged = true, card.dp.goodLanes = 0, card.tell(0x200, 0); // and at first it takes no link
            poll(), ticks(5000);
            CHECK(card.pictures == pictures && !card.picture && !held);
            state.slot = 1 + state.slot % 3;
            ticks(2);
            CHECK(card.flips == flips);
            card.dp.goodLanes = 4;
            ticks(2100);
            CHECK(card.pictures == pictures + 1 && card.pictureAt == base + (state.slot - 1) * step && !held && card.dp.receives());
            state.slot = 1 + state.slot % 3;
            ticks(2);
            CHECK(card.flips == flips + 1 && card.pictures == pictures + 1);
        }
        if (on && port == Screen::DisplayPort && !card.noEvents) { // it forgets its link, and says so
            const uint32_t pictures = card.pictures;
            card.dp.forget(), card.tell(0x200, 0, true);
            poll(), ticks(1100);
            CHECK(card.pictures == pictures + 1 && card.dp.receives());
        }
        display.stop();
        compute.stop();
        CHECK(card.objects.empty() && !card.picture && !card.pointerOpen);
    } catch (const Error &e) {
        bad("%s", e.what());
    }
    card.full = true;
    CHECK(gsp.stop());
    printf("%-36s %s\n", name, "as it should be");
}

// Two of the host's displays on two monitors, which come and go
void run_screens(const char *name, const Files &files, bool events) {
    current = name;
    Card card(NONE, files);
    card.noEvents = !events;
    card.load = files.load;
    card.unload = files.unload;
    card.testPicture = false;
    card.dp.plugged = true, card.uefiSor = 0x901, card.dp.edid = Card::monitor_edid();
    const PciInfo pci{0x50000000, 0x280000000000, 0x280400000000, card_id(), 0x12345678, 0xa1, 0x300};
    Gsp gsp(card, pci, files.fw, gb ? Bytes() : read_rom(card));
    constexpr uint64_t kBus = 0x1234560000;
    Bytes ram(16 * M);
    struct Shown { // one of macOS's displays
        bool there = false;
        uint32_t offered = 0, gone = 0, turn = 0;
        Mirror::View view;
    } mac[2];
    for (uint32_t i = 0; i < 2; i++) mac[i].view = {.picture = kBus + i * 4 * M, .width = 1280, .height = 720, .pitch = 5120, .flips = 1, .swaps = true, .surface = 100 + i * 10};
    mac[0].there = true;
    wf_desktop frames{};
    frames.buffers = 2 * Screens::kBuffers;
    uint64_t filled[WF_DESKTOP_BUFFERS] = {}, painted = 0;
    bool renders = false;
    std::vector<uint64_t> pushed;
    uint32_t pushes = 0;
    const auto run = [&] {
        for (const uint64_t entry : std::exchange(pushed, {})) {
            const uint64_t from = entry & ((1ull << 40) - 1);
            std::vector<uint32_t> c(entry >> 42);
            card.gpu(from, c.data(), c.size() * 4);
            for (size_t i = kCopyBeginDwords; i < c.size(); i += kCopyDwords) {
                Bytes row(c[i + 7]);
                for (uint32_t y = 0; y < c[i + 8]; y++) {
                    card.gpu((uint64_t(c[i + 1]) << 32 | c[i + 2]) + uint64_t(y) * c[i + 5], row.data(), row.size());
                    card.gpu((uint64_t(c[i + 3]) << 32 | c[i + 4]) + uint64_t(y) * c[i + 6], row.data(), row.size(), true);
                }
            }
        }
    };
    try {
        gsp.start();
        Compute compute(card, gsp, gsp.static_info());
        compute.start(WF_NV_MAX_CHANNELS);
        Display display(compute);
        std::vector<std::unique_ptr<Mirror>> mirrors;
        Heads heads(display);
        Screens screens(heads, show_area(compute, true), 2, [&](uint32_t i, const Screen &s) { return mirrors[i]->screen_host(s); });
        display.start();
        for (uint32_t i = 0; i < 2; i++) {
            Mirror::Host host;
            Channel channel;
            host.look = [&, i](Mirror::View &v) { return v = mac[i].view, mac[i].there; };
            host.drawn = [&](uint32_t surface) {
                Mirror::Drawn d{renders};
                if (renders) d.slot = wf_desktop_find(&frames, surface, &d.width, &d.height);
                return d;
            };
            channel.push = [&](uint64_t entry) { pushed.push_back(entry); return uint64_t(++pushes); };
            channel.done = [&](uint64_t n) { return n <= pushes - pushed.size(); };
            host.modes = [&, i](const wf_display &d) { CHECK(windfall::edid_block_ok(d.edid)); mac[i].offered++, mac[i].there = true; };
            host.holds = [&, i](uint32_t slots) { frames.shown[i] = slots; };
            host.gone = [&, i] { mac[i].gone++, mac[i].there = false; };
            mirrors.push_back(std::make_unique<Mirror>(std::make_unique<Copier>(compute, card, channel), host));
        }
        const uint64_t base = uint64_t(screens.vram_mib()) << 20;
        compute.share(0x90000000, card.windowMemory.size(), 3 * M);
        card.pieces[kBus] = {ram.data(), ram.size()};
        const auto ticks = [&](int n) { for (int i = 0; i < n; i++) screens.tick(), run(); };
        const auto poll = [&] { gsp.poll(1000); };
        const HeadState *const head[2] = {&card, &card.second};
        const auto shown = [&](uint32_t i) { return uint32_t((head[i]->pictureAt - base) / (32 * M)); };
        // Each display draws frames, in turn and at its own pace, and only its own monitor changes
        const auto draws = [&](uint32_t i, const char *when) {
            for (uint32_t n = 0; n < 9; n++) {
                Shown &m = mac[i];
                const uint64_t other = head[!i]->pictureAt;
                const uint32_t surface = 100 + i * 10 + ++m.turn % 3, buffer = wf_desktop_pick(&frames, surface, filled);
                if ((head[0]->picture && buffer == shown(0)) || (head[1]->picture && buffer == shown(1))) bad("%s: display %u draws into a picture that is shown", when, i);
                filled[buffer] = ++painted;
                wf_desktop_begin(&frames, buffer, 1), wf_desktop_done(&frames, buffer, surface, 1280, 720);
                m.view.surface = surface, m.view.flips++;
                ticks(4);
                if (!head[i]->picture || shown(i) != buffer || head[!i]->pictureAt != other) bad("%s: display %u's frame %u isn't shown", when, i, n);
            }
        };
        const auto copies = [&](uint32_t i, uint8_t seed) {
            memset(&ram[i * 4 * M], seed, 1280 * 720 * 4);
            mac[i].view.flips++;
            ticks(8);
            return head[i]->picture && card.vram<uint32_t>(head[i]->pictureAt + 5120 * 719 + 5116) == seed * 0x01010101u;
        };
        const int soon = events ? 4 * 1024 + 8 : 24 * 1024;
        ticks(3 * 1024);
        CHECK(screens.lit() == 3 && card.picture && card.second.picture && card.sorOf == 0x100 && card.second.sorOf == 0x200);
        CHECK(mac[0].offered == 1 && mac[1].offered == 1 && !mac[0].gone && !mac[1].gone && card.soundTold == 0x300 && card.dp.receives());
        CHECK(copies(0, 0x11) && copies(1, 0x22) && copies(0, 0x33) && card.vram<uint32_t>(card.second.pictureAt) == 0x22222222);
        CHECK(card.pictureAt != card.second.pictureAt && card.pointerPicture != card.second.pointerPicture);
        mac[1].view.pointer = kBus + 0xf00000, mac[1].view.x = 5, mac[1].view.y = 6, mac[1].view.pointerWidth = mac[1].view.pointerHeight = 32, mac[1].view.pointerPitch = 128;
        ticks(4);
        CHECK(card.second.pointerAt == (6u << 16 | 5) && (card.pointerAt & 0xffff) >= 4096); // it is on one of them
        renders = true;
        mac[1].view.picture = 0; // a display that only the card draws has none
        for (int i = 0; i < 3; i++) draws(0, "both"), draws(1, "both");
        mac[1].view.surface = mac[0].view.surface; // mirrored: one framebuffer on both
        ticks(4);
        CHECK(card.pictureAt == card.second.pictureAt);
        draws(1, "both again");

        // macOS turns the displays off, each by itself, and draws on. A monitor that goes silent in standby isn't unplugged
        mac[1].view.off = true;
        ticks(4);
        CHECK(!card.second.picture && card.picture && !card.dp.on && card.dp.dpcd[0x600] == 2 && screens.lit() == 3);
        draws(0, "the other one is off");
        mac[0].view.off = true;
        card.dp.plugged = false, card.tell(0, 0x200), poll();
        ticks(soon);
        CHECK(!card.picture && !card.second.picture && screens.lit() == 3 && !mac[0].gone && !mac[1].gone);
        mac[0].view.off = mac[1].view.off = false;
        ticks(3000);
        CHECK(card.picture && screens.lit() == 3 && !mac[1].gone);
        card.dp.plugged = true, card.tell(0x200, 0), poll();
        ticks(soon);
        CHECK(card.second.picture && card.dp.receives() && !mac[1].gone && mac[0].offered == 1 && mac[1].offered == 1);
        draws(0, "on again"), draws(1, "on again");

        const auto hdmi = [&](bool in) { card.hdmiPlugged = in, card.tell(in ? 0x100 : 0, in ? 0 : 0x100), poll(); };
        const auto dp = [&](bool in) { card.dp.plugged = in; if (!in) card.dp.forget(); card.tell(in ? 0x200 : 0, in ? 0 : 0x200), poll(); };
        const uint32_t pictures = card.second.pictures;
        hdmi(false);
        ticks(1030);
        CHECK(card.picture && !mac[0].gone); // it may only move to another port
        draws(1, "one just unplugged");
        ticks(soon);
        CHECK(screens.lit() == 2 && !card.picture && mac[0].gone == 1 && !mac[1].gone && card.soundTold == 0x200 && card.second.pictures == pictures);
        draws(1, "HDMI unplugged");
        const uint32_t asked = card.asked;
        ticks(12 * 1024);
        const uint32_t later = card.asked;
        ticks(30000);
        CHECK(!events || (later <= asked + 20 && card.asked == later)); // it costs frames
        hdmi(true);
        ticks(soon);
        CHECK(screens.lit() == 3 && card.picture && mac[0].offered == 2 && mac[1].offered == 1 && card.second.pictures == pictures && card.soundTold == 0x300);
        draws(0, "HDMI is back"), draws(1, "HDMI is back");

        dp(false);
        ticks(soon);
        CHECK(screens.lit() == 1 && !card.second.picture && mac[1].gone == 1 && !mac[1].there);
        draws(0, "DisplayPort unplugged");
        hdmi(false); // the last one: macOS keeps its display
        ticks(soon);
        CHECK(screens.lit() == 1 && mac[0].gone == 1 && mac[0].there);
        card.dp.plugged = true, card.tell(0x200, 0), poll();
        ticks(soon);
        CHECK(screens.lit() == 1 && card.picture && card.sorOf == 0x200 && mac[0].offered == 3 && card.dp.receives());
        draws(0, "from HDMI to DisplayPort");
        card.otherMonitor = true; // a smaller one, for the second display
        card.second.pictureWidth = 640, card.second.pictureHeight = 480;
        mac[1].view.width = 640, mac[1].view.height = 480, mac[1].view.pitch = 2560;
        hdmi(true);
        ticks(soon);
        CHECK(screens.lit() == 3 && !card.second.picture && mac[1].offered == 2); // its last frame is still a large one
        const uint32_t small = wf_desktop_pick(&frames, 900, filled);
        wf_desktop_begin(&frames, small, 1), wf_desktop_done(&frames, small, 900, 640, 480);
        mac[1].view.surface = 900;
        ticks(40);
        CHECK(screens.lit() == 3 && card.second.picture && card.second.sorOf == 0x100 && mac[1].offered == 2 && screens.screen(1).width() == 640);
        renders = false;
        ticks(4);
        CHECK(copies(0, 0x44) && card.second.pictureAt != card.pictureAt);
        if (const uint32_t frames_now = screens.frames(); frames_now < 100) bad("only %u frames", frames_now);
        display.stop();
        compute.stop();
        CHECK(card.objects.empty() && !card.picture && !card.second.picture && !card.pointerOpen && !card.second.pointerOpen);
    } catch (const Error &e) {
        bad("%s", e.what());
    } catch (const Card::PageFault &f) {
        bad("the copy engine finds nothing at 0x%llx", (unsigned long long)f.address);
    }
    card.pieces.erase(kBus);
    card.full = true;
    CHECK(gsp.stop());
    printf("%-36s %s\n", name, "as it should be");
}

// A display that only the card draws: the monitor's highest rate at first, then what macOS picks
void run_rates(const Files &files) {
    current = "the monitor's rates";
    Card card(NONE, files);
    card.load = files.load;
    card.unload = files.unload;
    card.testPicture = false;
    card.hdmiPlugged = false, card.fastMonitor = true;
    card.dp.plugged = true, card.uefiSor = 0x901, card.dp.edid = Card::monitor_edid(false, true);
    const PciInfo pci{0x50000000, 0x280000000000, 0x280400000000, card_id(), 0x12345678, 0xa1, 0x300};
    Gsp gsp(card, pci, files.fw, gb ? Bytes() : read_rom(card));
    Mirror::View view;
    wf_display offered{};
    wf_desktop frames{};
    frames.buffers = Screens::kBuffers;
    try {
        gsp.start();
        Compute compute(card, gsp, gsp.static_info());
        compute.start(WF_NV_MAX_CHANNELS);
        Display display(compute);
        std::unique_ptr<Mirror> mirror;
        Heads heads(display);
        Screens screens(heads, show_area(compute, true), 1, [&](uint32_t, const Screen &s) { return mirror->screen_host(s); });
        display.start();
        Mirror::Host host;
        Channel channel;
        host.look = [&](Mirror::View &v) { return v = view, v.width != 0; };
        host.drawn = [&](uint32_t surface) {
            Mirror::Drawn d{true};
            d.slot = wf_desktop_find(&frames, surface, &d.width, &d.height);
            return d;
        };
        channel.push = [](uint64_t) -> uint64_t { bad("a copy, of a picture that there isn't"); return 0; };
        channel.done = [](uint64_t) { return true; };
        host.modes = [&](const wf_display &d) { offered = d, view.width = d.modes[0].hdisplay, view.height = d.modes[0].vdisplay, view.rate = uint32_t(d.modes[0].clock * 1000000ull / (d.modes[0].htotal * d.modes[0].vtotal)); };
        host.holds = [&](uint32_t slots) { frames.shown[0] = slots; };
        host.gone = [&] { view = {}; };
        host.own = true;
        mirror = std::make_unique<Mirror>(std::make_unique<Copier>(compute, card, channel), host);
        compute.share(0x90000000, card.windowMemory.size(), 3 * M);
        const auto ticks = [&](int n) { for (int i = 0; i < n; i++) screens.tick(); };
        const auto draw = [&](uint32_t buffer, uint32_t surface) { wf_desktop_begin(&frames, buffer, 1), wf_desktop_done(&frames, buffer, surface, 1280, 720), view.surface = surface; };
        ticks(2048);
        CHECK(screens.lit() == 1 && offered.count == 2 && view.rate == 120000 && !memcmp(offered.edid, card.dp.edid.data(), 128));
        CHECK(card.picture && card.clockHz == 148500000 && card.pictures == 1); // not at 60 Hz first
        draw(0, 7);
        ticks(8);
        CHECK(card.pictureAt == uint64_t(screens.vram_mib()) << 20);
        view.rate = 60001; // macOS computes it in its own way
        ticks(32);
        CHECK(card.clockHz == 74250000);
        draw(1, 8);
        ticks(8);
        CHECK(card.pictureAt == (uint64_t(screens.vram_mib()) + 32) << 20);
        view.rate = 120000;
        ticks(32);
        CHECK(card.clockHz == 148500000 && screens.lit() == 1);

        // It mirrors another display: that one's frame and pointer, on the monitor's own mode
        const Mirror::View own = view;
        Mirror::View other = view;
        const auto shows = [&](uint32_t buffer) { return card.pictureAt == (uint64_t(screens.vram_mib()) + 32 * buffer) << 20; };
        const auto follow = [&](uint32_t w, uint32_t h, uint32_t buffer, uint32_t surface) {
            wf_desktop_begin(&frames, buffer, 1), wf_desktop_done(&frames, buffer, surface, w, h);
            card.pictureWidth = w, card.pictureHeight = h;
            other.width = w, other.height = h, other.rate = 60000, other.surface = surface;
            view = own.mirroring(other);
        };
        const uint32_t sets = card.pictures;
        follow(1280, 720, 0, 20);
        ticks(32);
        CHECK(shows(0) && card.clockHz == 148500000 && card.pictures == sets);
        follow(640, 480, 2, 21); // smaller: enlarged
        ticks(40);
        CHECK(shows(2) && screens.screen(0).width() == 640 && card.clockHz == 148500000);
        follow(1920, 1200, 0, 22); // larger than all modes: the last frame that fits stays
        ticks(64);
        CHECK(shows(2) && screens.lit() == 1 && screens.screen(0).width() == 640);
        card.pictureWidth = 1280, card.pictureHeight = 720;
        view = own; // on its own again
        draw(1, 23);
        ticks(40);
        CHECK(shows(1) && screens.screen(0).width() == 1280);
        display.stop();
        compute.stop();
    } catch (const Error &e) {
        bad("%s", e.what());
    }
    card.full = true;
    CHECK(gsp.stop());
    printf("%-36s %s\n", current, "as it should be");
}

// Monitors on the host's own two ports, for frames that the card draws
void run_host_monitors(const Files &files) {
    current = "monitors on the host's ports";
    Card card(NONE, files);
    card.load = files.load;
    card.unload = files.unload;
    const PciInfo pci{0x50000000, 0x280000000000, 0x280400000000, card_id(), 0x12345678, 0xa1, 0x300};
    Gsp gsp(card, pci, files.fw, gb ? Bytes() : read_rom(card));
    constexpr uint64_t kBus = 0x1234560000, kStep = 32 * M;
    constexpr uint32_t kPitch = 5376;
    Bytes ram(16 * M);
    struct Port {
        bool plugged = true, refuses = false;
        uint32_t surface = 0, front = 0, height = 720, flips = 0;
    } port[2];
    wf_desktop frames{};
    frames.buffers = WF_DESKTOP_BUFFERS;
    uint64_t filled[WF_DESKTOP_BUFFERS] = {}, painted = 0, pictures = 0;
    std::vector<uint64_t> pushed;
    uint32_t pushes = 0;
    const auto run = [&] {
        for (const uint64_t entry : std::exchange(pushed, {})) {
            std::vector<uint32_t> c(entry >> 42);
            card.gpu(entry & ((1ull << 40) - 1), c.data(), c.size() * 4);
            CHECK(c.size() == kCopyBeginDwords + kCopyDwords);
            const uint32_t *const p = &c[kCopyBeginDwords];
            const uint64_t from = uint64_t(p[1]) << 32 | p[2], to = uint64_t(p[3]) << 32 | p[4];
            CHECK(!(card.walk(to) & 0x40) && p[7] == 5120 && p[8] == 720); // the card may write there
            Bytes row(p[7]);
            for (uint32_t y = 0; y < p[8]; y++) card.gpu(from + uint64_t(y) * p[5], row.data(), row.size()), card.gpu(to + uint64_t(y) * p[6], row.data(), row.size(), true);
        }
    };
    try {
        gsp.start();
        Compute compute(card, gsp, gsp.static_info());
        compute.start(WF_NV_MAX_CHANNELS);
        pictures = compute.show_area(WF_DESKTOP_BUFFERS * kStep, 4096, true).pictures;
        const auto place = [&](uint32_t i, uint32_t index) { return (i * 2 + index) * 4 * M; };
        HostMonitors::Host host;
        Channel channel;
        host.target = [&](uint32_t i, HostMonitors::Target &t) {
            if (!port[i].plugged) return HostMonitors::Answer::NoMonitor;
            const uint32_t back = port[i].front ^ 1;
            t = {kBus + place(i, back), 1280, port[i].height, kPitch, back, port[i].surface};
            return HostMonitors::Answer::Yes;
        };
        host.flip = [&](uint32_t i, uint32_t index) {
            CHECK(index == (port[i].front ^ 1u));
            if (std::exchange(port[i].refuses, false)) return false;
            return port[i].front = index, port[i].flips++, true;
        };
        channel.push = [&](uint64_t entry) { pushed.push_back(entry); return uint64_t(++pushes); };
        channel.done = [&](uint64_t n) { return n <= pushes - pushed.size(); };
        host.drawn = [&](uint32_t surface) {
            Mirror::Drawn d{true};
            d.slot = wf_desktop_find(&frames, surface, &d.width, &d.height);
            return d;
        };
        host.holds = [&](uint32_t i, uint32_t slots) { frames.shown[WF_DISPLAYS + i] = slots; };
        std::vector<std::unique_ptr<windfall::displays::Copier>> copiers;
        for (int i = 0; i < 2; i++) copiers.push_back(std::make_unique<Copier>(compute, card, channel, true));
        HostMonitors monitors(std::move(copiers), host);
        compute.share(0x90000000, card.windowMemory.size(), 3 * M);
        card.pieces[kBus] = {ram.data(), ram.size()};
        const auto draw = [&](uint32_t i, uint32_t surface, uint32_t seed) {
            const uint32_t buffer = wf_desktop_pick(&frames, surface, filled);
            CHECK(!((frames.shown[WF_DISPLAYS] | frames.shown[WF_DISPLAYS + 1]) >> buffer & 1));
            filled[buffer] = ++painted;
            wf_desktop_begin(&frames, buffer, 1);
            for (const uint32_t y : {0u, 719u}) card.set_vram<uint32_t>(pictures + buffer * kStep + y * 5120 + 5116, seed + y);
            wf_desktop_done(&frames, buffer, surface, 1280, 720);
            port[i].surface = surface;
        };
        const auto shows = [&](uint32_t i, uint32_t seed) {
            for (const uint32_t y : {0u, 719u}) {
                uint32_t v;
                memcpy(&v, &ram[place(i, port[i].front) + y * kPitch + 5116], 4);
                if (v != seed + y) return false;
            }
            return true;
        };
        const auto ticks = [&](int n) { for (int i = 0; i < n; i++) monitors.tick(pictures, kStep), run(); };
        for (uint32_t n = 0; n < 40; n++) { // both at once, and only once for each frame
            draw(0, 10 + n % 3, n << 16), draw(1, 20 + n % 3, n << 16 | 1 << 12);
            ticks(16);
            if (!shows(0, n << 16) || !shows(1, n << 16 | 1 << 12) || port[0].flips != n + 1 || port[1].flips != n + 1) bad("frame %u isn't on the host's monitors", n);
        }
        port[0].refuses = true; // the host changes its mode while the card copies
        draw(0, 10, 77 << 16);
        ticks(24);
        CHECK(shows(0, 77 << 16) && port[0].flips == 41);
        port[1].height = 600; // until macOS draws for the new size, the old frame doesn't fit
        draw(1, 20, 78 << 16);
        ticks(24);
        CHECK(port[1].flips == 40);
        port[1].height = 720, port[1].plugged = false;
        ticks(8);
        CHECK(!frames.shown[WF_DISPLAYS + 1]);
        port[1].plugged = true;
        ticks(1100);
        CHECK(shows(1, 78 << 16) && port[1].flips == 41);
        compute.stop();
    } catch (const Error &e) {
        bad("%s", e.what());
    }
    card.full = true;
    CHECK(gsp.stop());
    printf("%-36s %s\n", current, "as it should be");
}

// The host's second screen (the Altra's VGA), for frames that the card draws
void run_second_screen(const Files &files) {
    current = "the host's second screen";
    Card card(NONE, files);
    card.load = files.load;
    card.unload = files.unload;
    const PciInfo pci{0x50000000, 0x280000000000, 0x280400000000, card_id(), 0x12345678, 0xa1, 0x300};
    Gsp gsp(card, pci, files.fw, gb ? Bytes() : read_rom(card));
    constexpr uint64_t kBus = 0x1234600000, kHandle = 0x7000000, kStep = 32 * M;
    Bytes ram(16 * M);
    uint64_t pending = 0;
    uint32_t pushes = 0, ran = 0, shown = 0, stops = 0, holds = 0, buffers = 0, given[2] = {};
    uint64_t front = 0, before = 0; // handles: the frame given last, and the one that the host may still read
    Mirror::Drawn drawn{true};
    bool refuses = false;
    try {
        gsp.start();
        Compute compute(card, gsp, gsp.static_info());
        compute.start(WF_NV_MAX_CHANNELS);
        const uint64_t pictures = compute.show_area(4 * kStep, 4096, true).pictures;
        Channel channel;
        channel.push = [&](uint64_t entry) { CHECK(!pending); pending = entry; return uint64_t(++pushes); };
        channel.done = [&](uint64_t n) { return n <= ran; };
        const auto run = [&] {
            if (!pending) return;
            std::vector<uint32_t> c(pending >> 42);
            card.gpu(std::exchange(pending, 0) & ((1ull << 40) - 1), c.data(), c.size() * 4);
            CHECK(c.size() == kCopyBeginDwords + kCopyDwords);
            const uint32_t *const p = &c[kCopyBeginDwords];
            const uint64_t from = uint64_t(p[1]) << 32 | p[2], to = uint64_t(p[3]) << 32 | p[4];
            CHECK(!(card.walk(to) & 0x40)); // the card may write there
            Bytes row(p[7]);
            for (uint32_t y = 0; y < p[8]; y++) card.gpu(from + uint64_t(y) * p[5], row.data(), row.size()), card.gpu(to + uint64_t(y) * p[6], row.data(), row.size(), true);
            ran++;
        };
        windfall::displays::SecondScreen::Host host;
        host.drawn = [&] { return drawn; };
        host.holds = [&](uint32_t slots) { holds = slots; };
        host.allocate = [&](uint64_t bytes, uint64_t &handle, uint64_t &bus) { CHECK(bytes <= ram.size()); return handle = kHandle, bus = kBus, buffers++, true; };
        host.release = [&](uint64_t handle) { CHECK(handle == kHandle && !front); buffers--; };
        host.show = [&](uint64_t handle, uint32_t w, uint32_t h, uint32_t, uint64_t &held) {
            if (!w) return front = before = 0, stops++, true;
            if (refuses) return false;
            CHECK(handle != front && handle != before);
            held = before = front, front = handle, given[0] = w, given[1] = h, shown++;
            return true;
        };
        windfall::displays::SecondScreen screen(std::make_unique<Copier>(compute, card, channel, true), host);
        compute.share(0x90000000, card.windowMemory.size(), 3 * M);
        card.pieces[kBus] = {ram.data(), ram.size()};
        const auto draw = [&](uint32_t slot, uint32_t w, uint32_t h, uint32_t seed) {
            for (const uint32_t y : {0u, h - 1}) card.set_vram<uint32_t>(pictures + (slot - 1) * kStep + uint64_t(y) * ((w + 63) / 64 * 256) + w * 4 - 4, seed + y);
            drawn = {true, slot, w, h};
        };
        const auto shows = [&](uint32_t w, uint32_t h, uint32_t seed) {
            for (const uint32_t y : {0u, h - 1}) {
                uint32_t v;
                memcpy(&v, &ram[front - kHandle + uint64_t(y) * ((w * 4 + 255) & ~255u) + w * 4 - 4], 4);
                if (v != seed + y) return false;
            }
            return given[0] == w && given[1] == h;
        };
        const auto ticks = [&](int n) { for (int i = 0; i < n; i++) screen.tick(pictures, kStep), run(); };
        ticks(16);
        CHECK(!shown && !buffers);
        for (uint32_t n = 0; n < 12; n++) { // each frame once, and its buffer stays held
            draw(1 + n % 3, 1280, 720, n << 16);
            ticks(16);
            if (shown != n + 1 || !shows(1280, 720, n << 16) || holds != 1u << n % 3) bad("frame %u isn't on the second screen", n);
        }
        draw(4, 800, 600, 50 << 16); // another mode
        ticks(16);
        CHECK(shows(800, 600, 50 << 16) && buffers == 1 && stops == 1);
        drawn = {};
        ticks(16);
        CHECK(stops == 2 && !front && !holds);
        draw(1, 800, 600, 51 << 16);
        ticks(16);
        CHECK(shows(800, 600, 51 << 16));
        refuses = true;
        draw(2, 800, 600, 52 << 16);
        ticks(32);
        CHECK(stops == 3 && !holds && shown == 14);
        compute.stop();
    } catch (const Error &e) {
        bad("%s", e.what());
    }
    card.full = true;
    CHECK(gsp.stop());
    printf("%-36s %s\n", current, "as it should be");
}

// The Pi 5's own display on it: the card copies the picture and the pointer out of the host's RAM
void run_mirror(const Files &files) {
    current = "the host's display";
    Card card(NONE, files);
    card.load = files.load;
    card.unload = files.unload;
    card.testPicture = false;
    const PciInfo pci{0x50000000, 0x280000000000, 0x280400000000, card_id(), 0x12345678, 0xa1, 0x300};
    Gsp gsp(card, pci, files.fw, gb ? Bytes() : read_rom(card));
    constexpr uint64_t kBus = 0x1234560000; // of the host's RAM that the card may read
    Bytes ram(16 * M);
    const auto paint = [&](uint64_t at, uint32_t w, uint32_t h, uint32_t pitch, uint32_t seed) {
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++) {
                const uint32_t v = seed ^ y << 12 ^ x;
                memcpy(&ram[at + uint64_t(y) * pitch + x * 4], &v, 4);
            }
    };
    Mirror::View view{.picture = kBus + 0x10100, .width = 1280, .height = 720, .pitch = 5376, .flips = 1, .swaps = true};
    uint32_t offered = 0, pushes = 0, copied = 0;
    uint64_t waiting = 0;
    const auto run = [&] { // the copies, only when the card gets to them
        const uint64_t entry = waiting, at = entry & ((1ull << 40) - 1);
        waiting = 0;
        const uint32_t dwords = uint32_t(entry >> 42);
        std::vector<uint32_t> c(dwords);
        card.gpu(at, c.data(), dwords * 4);
        CHECK(dwords > kCopyBeginDwords && (dwords - kCopyBeginDwords) % kCopyDwords == 0 && c[1] == (gb ? 0xcab5 : 0xc7b5));
        for (uint32_t i = kCopyBeginDwords; i < dwords; i += kCopyDwords) {
            const uint64_t from = uint64_t(c[i + 1]) << 32 | c[i + 2], to = uint64_t(c[i + 3]) << 32 | c[i + 4];
            Bytes row(c[i + 7]);
            for (uint32_t y = 0; y < c[i + 8]; y++) {
                card.gpu(from + uint64_t(y) * c[i + 5], row.data(), row.size());
                card.gpu(to + uint64_t(y) * c[i + 6], row.data(), row.size(), true);
            }
        }
        copied++;
    };
    Mirror::Host host;
    Channel channel;
    host.look = [&](Mirror::View &v) { return v = view, true; };
    std::function<Mirror::Drawn(uint32_t)> host_drawn;
    host.drawn = [&](uint32_t surface) { return host_drawn ? host_drawn(surface) : Mirror::Drawn{}; };
    channel.push = [&](uint64_t entry) { CHECK(!waiting); waiting = entry; return uint64_t(++pushes); };
    channel.done = [&](uint64_t n) { CHECK(n == pushes); return !waiting; };
    host.modes = [&](const wf_display &d) {
        offered++;
        windfall::Mode m{};
        CHECK(windfall::edid_block_ok(d.edid) && windfall::detailed_timing(d.edid + 54, m) && m.hdisplay == 1280 && m.vdisplay == 720);
    };
    try {
        gsp.start();
        Compute compute(card, gsp, gsp.static_info());
        compute.start(WF_NV_MAX_CHANNELS);
        Display display(compute);
        Heads heads(display);
        Screen screen(heads, show_area(compute, true));
        display.start();
        Mirror mirror(std::make_unique<Copier>(compute, card, channel), host);
        const uint64_t base = uint64_t(screen.vram_mib()) << 20, step = screen.buffer_bytes(), glyph = screen.glyph();
        const auto handoff = compute.share(0x90000000, card.windowMemory.size(), 3 * M);
        // The pictures are where the CPU doesn't look, and not the clients' either; the pointer's is in front of the clients' memory
        CHECK(base >= handoff[6] + handoff[7] && base >= (handoff[13] - 16) * M && glyph < handoff[6] && handoff[6] - glyph <= 2 * M);
        for (uint64_t i = 0; i < 3 * step; i += 2 * M) CHECK((card.walk(handoff[5] + base + i) & ~4095ull) == base + i);
        card.pieces[kBus] = {ram.data(), ram.size()};
        paint(0x10100, 1280, 720, 5376, 0x11000000);
        CHECK(screen.begin(mirror.screen_host(screen)));
        const auto ticks = [&](int n) { for (int i = 0; i < n; i++) { screen.tick(); if (waiting) run(); } };
        const auto shows = [&](uint32_t seed, uint32_t w, uint32_t h) {
            for (const uint32_t y : {0u, 1u, h - 1})
                for (const uint32_t x : {0u, w / 2, w - 1})
                    if (card.vram<uint32_t>(card.pictureAt + uint64_t(y) * screen.pitch() + x * 4) != (seed ^ y << 12 ^ x)) return false;
            return true;
        };
        ticks(6);
        CHECK(shows(0x11000000, 1280, 720) && card.flips);
        for (uint32_t i = 0; i < 12; i++) { // seven framebuffers, more than stay mapped
            view.picture = kBus + 0x10100 + i % 7 * 0x4000, view.flips++;
            paint(view.picture - kBus, 1280, 720, 5376, i << 24);
            const uint64_t before = card.pictureAt;
            screen.tick();
            CHECK(waiting && card.pictureAt == before); // the old one until the copy is done
            screen.tick();
            CHECK(card.pictureAt == before);
            run();
            ticks(4);
            CHECK(card.pictureAt != before && shows(i << 24, 1280, 720));
        }
        const uint64_t copies = mirror.copies();
        ticks(50);
        CHECK(mirror.copies() == copies && offered == 1); // nothing new
        card.delay_us(1100000);
        ticks(3);
        CHECK(mirror.copies() == copies + 1);

        view.pointer = kBus + 0xf00040, view.pointerWidth = view.pointerHeight = 64, view.pointerPitch = 256, view.x = 100, view.y = 50;
        paint(0xf00040, 64, 64, 256, 0x77000000);
        ticks(4);
        const auto glyph_is = [&](uint32_t side, uint32_t seed) {
            for (uint32_t y = 0; y < 128; y += 7)
                for (uint32_t x = 0; x < 128; x += 7)
                    if (card.vram<uint32_t>(glyph + (y * 128 + x) * 4) != (x < side && y < side ? seed ^ y << 12 ^ x : 0)) return false;
            return true;
        };
        CHECK(glyph_is(64, 0x77000000) && card.pointerAt == (50u << 16 | 100));
        paint(0xf00040, 64, 64, 256, 0x78000000); // another at the same address, and a smaller one
        view.pointerWidth = view.pointerHeight = 32, view.x = 101;
        ticks(4);
        CHECK(glyph_is(32, 0x78000000) && card.pointerAt == (50u << 16 | 101));
        view.pointer = 0;
        ticks(4);
        CHECK((card.pointerAt & 0xffff) >= 4096);

        // The card draws the desktop itself: its frames are shown when their surface is swapped in, and nothing is copied
        wf_desktop frames{};
        bool runs = true;
        host_drawn = [&](uint32_t surface) {
            Mirror::Drawn d{runs};
            if (runs) d.slot = wf_desktop_find(&frames, surface, &d.width, &d.height);
            return d;
        };
        const uint64_t before = mirror.copies(), first = card.pictureAt;
        const auto frame = [&](uint32_t buffer, uint32_t surface, uint32_t w, uint32_t h = 720) { wf_desktop_begin(&frames, buffer, 1), wf_desktop_done(&frames, buffer, surface, w, h); };
        view.surface = 7, view.flips++;
        ticks(4);
        CHECK(card.pictureAt == first); // no frame yet
        frame(0, 7, 1280);
        ticks(4);
        CHECK(card.pictureAt == base);
        frame(1, 8, 1280);
        ticks(4);
        CHECK(card.pictureAt == base); // finished, but not swapped in
        view.surface = 8;
        ticks(4);
        CHECK(card.pictureAt == base + step);
        frame(2, 7, 1280); // the first surface's next frame, in the third buffer
        view.surface = 7;
        ticks(4);
        CHECK(card.pictureAt == base + 2 * step);
        card.pictureWidth = 800, card.pictureHeight = 600; // another size, which the host's own display doesn't know
        frame(0, 9, 800, 600), view.surface = 9;
        ticks(40);
        CHECK(card.pictureAt == base && screen.width() == 800 && mirror.copies() == before);
        view.pointer = kBus + 0xf00000, view.x = 160 + 480, view.y = 360, view.pointerWidth = view.pointerHeight = 32, view.pointerPitch = 128;
        ticks(4);
        CHECK(card.pointerAt == (300u << 16 | 400));
        view.pointer = 0;
        card.pictureWidth = 1280, card.pictureHeight = 720;
        frame(1, 7, 1280), view.surface = 7;
        ticks(40);
        CHECK(card.pictureAt == base + step && screen.width() == 1280 && mirror.copies() == before);
        runs = false; // the renderer has ended
        paint(view.picture - kBus, 1280, 720, 5376, 0x33000000);
        ticks(8);
        CHECK(mirror.copies() > before && shows(0x33000000, 1280, 720));

        // A smaller size picked on the host, whose display enlarges it: so does the card's
        card.pictureWidth = 800, card.pictureHeight = 600;
        view = {.picture = kBus, .width = 800, .height = 600, .pitch = 3200, .flips = view.flips + 1, .swaps = true,
                .pointer = kBus + 0xf00000, .x = 160 + 480, .y = 360, .pointerWidth = 32, .pointerHeight = 32, .pointerPitch = 128};
        paint(0, 800, 600, 3200, 0x22000000);
        ticks(40);
        CHECK(shows(0x22000000, 800, 600) && card.pointerAt == (300u << 16 | 400));
        display.stop();
        compute.stop();
        CHECK(card.objects.empty() && !card.picture);
        CHECK(copied == pushes);
    } catch (const Error &e) {
        bad("%s", e.what());
    } catch (const Card::PageFault &f) {
        bad("the copy engine finds nothing at 0x%llx", (unsigned long long)f.address);
    }
    card.pieces.erase(kBus);
    card.full = true;
    CHECK(gsp.stop());
    printf("%-36s %s\n", current, "as it should be");
}

// A stock Mac's display on it: `serve` and `desktop` talk through a file
void run_mac_screen(const Files &files) {
    current = "a stock Mac's display";
    for (const uint32_t slots : {3u, 4u}) { // which buffer gets the next picture, and what it lacks
        MacBuffers b(slots);
        const uint32_t one[1][4] = {{1, 2, 3, 4}}, two[1][4] = {{5, 6, 7, 8}};
        CHECK(b.next(1, 1) == 2 && b.lacks(2, one, 1).whole);
        b.copied(2, one, 1);
        CHECK(b.queued() && b.show(1, 1) == 2 && !b.queued() && !b.show(2, 2));
        CHECK(b.next(2, 1) == 3 && b.lacks(3, one, 1).whole); // the monitor hasn't taken it yet
        b.copied(3, one, 1);
        CHECK(!b.show(2, 1) && b.queued() && b.next(2, 1) == 3 && b.lacks(3, two, 1).count == 1 && b.lacks(3, two, 1).at[0][0] == 5); // a newer one takes its place
        b.copied(3, two, 1);
        CHECK(b.show(2, 2) == 3 && b.next(3, 2) == (slots == 3 ? 0 : 4) && b.next(3, 3) == 2);
        const auto r = b.lacks(2, one, 1);
        CHECK(!r.whole && r.count == 3 && r.at[0][0] == 1 && r.at[1][0] == 5 && r.at[2][0] == 1);
        for (int i = 0; i < 70; i++) b.copied(3, one, 1);
        CHECK(b.lacks(2, one, 1).whole && !b.lacks(3, one, 1).whole);
        b.forget();
        CHECK(!b.queued() && b.lacks(3, one, 1).whole);
    }
    const char *path = "/tmp/windfall-nvidia-sim.screen";
    MacScreen *const mine = MacScreen::open(true, path), *const theirs = MacScreen::open(false, path);
    CHECK(mine && theirs && !MacScreen::open(false, "/tmp/windfall-nvidia-sim.none"));
    Card card(NONE, files);
    card.load = files.load;
    card.unload = files.unload;
    card.testPicture = false;
    const PciInfo pci{0x50000000, 0x280000000000, 0x280400000000, card_id(), 0x12345678, 0xa1, 0x300};
    Gsp gsp(card, pci, files.fw, gb ? Bytes() : read_rom(card));
    ScreenHost host;
    host.hold = [] {};
    host.shown = [&](uint32_t r) { mine->millihertz = r; };
    host.state = [&](uint64_t) { return ScreenHost::State{mine->slot(Screen::kBuffers), 0, 0, false}; };
    host.taken = [&](uint32_t slot) { MacScreen::put(mine->taken, slot); };
    host.choose = [](const std::vector<windfall::Mode> &) { return size_t(0); };
    try {
        gsp.start();
        Compute compute(card, gsp, gsp.static_info());
        compute.start(WF_NV_MAX_CHANNELS);
        Display display(compute);
        Heads heads(display);
        Screen screen(heads, show_area(compute, false), 16);
        display.start();
        const uint64_t base = uint64_t(screen.vram_mib()) << 20;
        const auto handoff = compute.share(0x90000000, card.windowMemory.size(), 3 * M);
        CHECK(handoff[6] >= base + 48 * M && handoff[6] < base + 64 * M && screen.buffer_bytes() == 16 * M);
        CHECK(screen.begin(host) && screen.width() == 1280 && screen.height() == 720 && screen.pitch() == 5120 && mine->millihertz == 60000);
        const auto shows = [&](uint32_t slot) {
            for (int i = 0; i < 3; i++) screen.tick();
            return card.pictureAt == base + (slot - 1) * 16 * M && MacScreen::get(theirs->taken) == slot;
        };
        CHECK(shows(1));
        MacScreen::put(theirs->wanted, 3);
        CHECK(shows(1)); // from nobody
        theirs->client = getpid();
        CHECK(shows(3));
        for (uint32_t i = 0; i < 50; i++) {
            MacScreen::put(theirs->wanted, 2 + i % 2);
            CHECK(shows(2 + i % 2));
        }
        card.framesPass = false; // the buffer of the last frame stays on the monitor until the next one begins
        MacScreen::put(theirs->wanted, 2);
        for (int i = 0; i < 5; i++) screen.tick();
        CHECK(MacScreen::get(theirs->taken) == 3 && card.pictureAt == base + 32 * M);
        MacScreen::put(theirs->wanted, 3); // and only one flip at a time
        screen.tick();
        card.framesPass = true, card.next_frame();
        CHECK(card.pictureAt == base + 16 * M && shows(3));
        MacScreen::put(theirs->wanted, 4);
        CHECK(shows(1)); // no such buffer
        MacScreen::put(theirs->wanted, 2);
        CHECK(shows(2));
        theirs->client = 0; // it is gone
        CHECK(shows(1) && card.pictures == 1);
        display.stop();
        compute.stop();
    } catch (const Error &e) {
        bad("%s", e.what());
    }
    card.full = true;
    CHECK(gsp.stop());
    unlink(path);
    printf("%-36s %s\n", current, "as it should be");
}

void run_case(Fault fault, const Case &c, const Files &files) {
    current = c.name;
    Card card(fault, files);
    card.load = files.load;
    card.unload = files.unload;
    const PciInfo pci{0x50000000, 0x280000000000, 0x280400000000, card_id(), 0x12345678, 0xa1, 0x300};
    std::string error;
    Bytes rom;
    try {
        if (fault != GONE && !gb) rom = read_rom(card);
    } catch (const Error &e) {
        error = e.what();
    }
    Gsp gsp(card, pci, files.fw, rom);
    try {
        gsp.start();
        for (int i = 0; i < 70; i++) { // long enough for both queues to wrap
            const StaticInfo s = gsp.static_info();
            CHECK(s.name == "NVIDIA made-up card" && s.shortName == "GA106-A" && s.vram == model.vram);
            CHECK(s.usable.size() == 1 && s.usable[0].address == M && s.usable[0].size == model.usable() - M);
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
    if (clean && fault != LOADED) CHECK(!card.wprHigh && (card.rmState == Card::kOff || (gb && card.rmState == Card::kStopped) || fault == GONE));
    if (clean) CHECK(card.flushPage == Card::kOldFlushPage);
    if (!c.error && c.clean) CHECK(card.order == (gb ? "BX" : "FLXSU"));
    printf("%-36s %s%s\n", c.name, error.empty() ? "started" : error.c_str(), clean ? "" : " (not clean)");
}

// What `windfall-nvidia` does on a Mac after a server that didn't stop, or whose card lost its state in the Mac's sleep
void run_recovery(const char *name, Fault fault, bool works, const Files &files, bool resetFails = false, bool resetDoesNothing = false) {
    current = name;
    Card card(fault, files);
    card.load = files.load;
    card.unload = files.unload;
    card.resetFails = resetFails, card.resetDoesNothing = resetDoesNothing;
    const PciInfo pci{0x50000000, 0x280000000000, 0x280400000000, card_id(), 0x12345678, 0xa1, 0x300};
    try {
        if (fault != LOADED) {
            Gsp gsp(card, pci, files.fw, gb ? Bytes() : read_rom(card));
            gsp.start();
            CHECK(!gsp.stop());
        }
        CHECK(reset_card(card) == works && card.resets == 1);
        if (works) {
            Gsp gsp(card, pci, files.fw, gb ? Bytes() : read_rom(card));
            gsp.start();
            CHECK(gsp.static_info().vram == model.vram);
            CHECK(gsp.stop() && !card.wprHigh);
        }
    } catch (const Error &e) {
        bad("%s", e.what());
    }
    printf("%-36s %s\n", name, works ? "starts again after a reset" : "still needs its power switched");
}
void run_recoveries(const Files &files) {
    run_recovery("a server that was killed", LOADED, true, files);
    run_recovery("a reset after a silent stop", SILENT_STOP, true, files);
    run_recovery("a reset after protected VRAM", KEEPS_WPR, true, files);
    run_recovery("a reset that fails", LOADED, false, files, true);
    run_recovery("a reset that does nothing", LOADED, false, files, false, true);
}

struct ComputeCase { Fault fault; const char *name, *error; };
const ComputeCase kComputeCases[] = {
    {NONE, "compute on a good card", nullptr},
    {REFUSES, "a refused channel", "refuses an object of class 0xc"},
    {NO_GRAPHICS, "no graphics engine", "no graphics engine among"},
    {NO_COPIES, "no copy engine for us", nullptr},
    {COPIES_REFUSED, "a refused channel for copies", nullptr},
    {COPIES_NOTHING, "a copy engine that isn't connected", nullptr},
    {COPIES_HANG, "a copy engine that hangs", nullptr},
    {COPIES_EARLY, "copies that don't wait", nullptr},
    {TLB_HANGS, "a TLB that hangs", "address translations"},
    {CHANNEL_HANGS, "a channel that does nothing", "no fence 1 from the card after 5 s (at 0, ring read up to 0 of 1)"},
    {BAR1_WRONG, "a BAR1 that shows something else", "BAR1 doesn't show VRAM"},
    {WRONG_RESULT, "a wrong result", "1 of 64 results are wrong, the first at 27: 0x6f0001, want 0x6f0000"},
};
// The stock Mac's driver (hosts/mac/accel.hpp) takes the card over and puts clients' work into its channels
void test_mac_driver(Bus &bus, Compute::Handoff handoff) {
    using namespace windfall::mac;
    auto a = std::make_unique<Accel>();
    a->io = {&bus,
             [](void *b, uint64_t at) { return static_cast<Bus *>(b)->rd32(uint32_t(at)); },
             [](void *b, uint64_t at, uint32_t v) { static_cast<Bus *>(b)->wr32(uint32_t(at), v); },
             [](void *b, uint64_t at) { return static_cast<Bus *>(b)->bar1_rd32(at); },
             [](void *b, uint64_t at, uint32_t v) { static_cast<Bus *>(b)->bar1_wr32(at, v); },
             [](void *) {}, [](void *) {}, [](void *, uint64_t) { return Result(kUnsupported); }, [](void *) {}, [](void *) {},
             [](void *b, uint64_t us) { static_cast<Bus *>(b)->delay_us(uint32_t(us)); }};
    a->nvidia = true, a->vramBytes = bus.bar1_size(), a->regsBytes = 16 * M, a->hostBus = 0x90000000, a->hostBytes = 256 * M;
    handoff[2] = bus.bar1_rd32(handoff[9] + WF_NV_GP_PUT); // the tests before this one used the channel
    const uint64_t at = handoff[6];
    uint32_t commands[WF_NV_BARRIER_DWORDS];
    const uint32_t n = wf_nv_barrier(commands, 1);
    for (uint32_t i = 0; i < n; i++) bus.bar1_wr32(at + i * 4, commands[i]);
    const uint64_t entry = wf_nv_entry(handoff[5] + at, n), in[2] = {handoff[5] + at, n}, zero = 0;
    int client[2];
    uint64_t out = 0;
    const auto run = [&](const void *who, uint64_t selector, const uint64_t *values, uint32_t count, const void *data = nullptr, uint64_t bytes = 0) {
        uint32_t room = selector == WF_SEL_HANDOFF ? 0 : 1;
        return call(*a, who, selector, values, count, &out, &room, data, bytes);
    };
    CHECK(run(client, WF_SEL_HANDOFF, handoff.data(), uint32_t(handoff.size())) == kSuccess);
    for (uint64_t i = 1; i <= 600; i++) { // around both rings
        const uint64_t wait[2] = {i, 100000};
        CHECK(run(client, WF_SEL_SUBMIT, in, 2) == kSuccess && out == i && run(client, WF_SEL_WAIT, wait, 2) == kSuccess && out == i);
        CHECK(run(client + 1, WF_SEL_PUSH, &zero, 1, &entry, sizeof entry) == kSuccess && out == i && run(client + 1, WF_SEL_WAIT, wait, 2) == kSuccess && out == i);
    }
}

// A texture that is drawn into again and again, and copied to the Mac each time (windfall #317). Drawing and copies run on two
// engines, in every order that the waits between them allow: each picture has to be the one that was drawn before its copy.
void test_copies_in_order(Card &card, Compute &compute, const Compute::Handoff &handoff) {
    using namespace windfall::mac;
    std::array<uint64_t, 15> in15{};
    std::copy(handoff.begin(), handoff.end(), in15.begin());
    in15[14] = compute.copies();
    auto a = std::make_unique<Accel>();
    a->io = {&card,
             [](void *b, uint64_t at) { return static_cast<Bus *>(b)->rd32(uint32_t(at)); },
             [](void *b, uint64_t at, uint32_t v) { static_cast<Bus *>(b)->wr32(uint32_t(at), v); },
             [](void *b, uint64_t at) { return static_cast<Bus *>(b)->bar1_rd32(at); },
             [](void *b, uint64_t at, uint32_t v) { static_cast<Bus *>(b)->bar1_wr32(at, v); },
             [](void *) {}, [](void *) {}, [](void *, uint64_t) { return Result(kUnsupported); }, [](void *) {}, [](void *) {},
             [](void *b, uint64_t us) { static_cast<Bus *>(b)->delay_us(uint32_t(us)); }};
    a->nvidia = true, a->vramBytes = card.bar1_size(), a->regsBytes = 16 * M, a->hostBus = 0x90000000, a->hostBytes = 256 * M;
    in15[2] = card.bar1_rd32(handoff[9] + WF_NV_GP_PUT);
    int client = 0;
    uint64_t out = 0;
    const auto run = [&](uint64_t selector, std::initializer_list<uint64_t> values, const uint64_t *entry = nullptr) {
        uint32_t room = selector == WF_SEL_HANDOFF ? 0 : 1;
        return call(*a, &client, selector, values.begin(), uint32_t(values.size()), &out, &room, entry, entry ? 8 : 0);
    };
    uint32_t none = 0;
    CHECK(call(*a, &client, WF_SEL_HANDOFF, in15.data(), 15, nullptr, &none) == kSuccess);
    const bool copies = a->caps & WF_CAP_COPY_CHANNELS;
    CHECK(copies == (uint32_t(compute.copies()) != 0));
    if (!copies) return;
    constexpr uint32_t kBytes = 0x3000, kSlots = 8, kRounds = 400;
    const uint64_t base = handoff[5] + handoff[6], texture = base + 0x10000, back = base + 0x20000; // `back`: kSlots pictures
    const auto commands = [&](uint32_t slot, const std::vector<uint32_t> &c) {
        for (size_t i = 0; i < c.size(); i++) card.bar1_wr32(handoff[6] + slot * 256 + i * 4, c[i]);
        return wf_nv_entry(base + slot * 256, uint32_t(c.size()));
    };
    const auto put = [](std::vector<uint32_t> &c, uint32_t method, std::initializer_list<uint32_t> values) {
        c.push_back(wf_nv_method(4, method, uint32_t(values.size())));
        c.insert(c.end(), values);
    };
    uint32_t drawn = 0, copied = 0, waited = 0;
    for (uint32_t i = 0; i < kRounds; i++) {
        const uint32_t slow = i % 4; // 1: drawing, 2: copies, 3: both, and copies go on first
        if (slow & 1) card.hold(3, true);
        if (slow & 2) card.hold(34, true);
        for (uint32_t k = 0; k < 2; k++) { // the second drawing goes over what the first copy reads
            std::vector<uint32_t> draw, copy;
            const uint32_t slot = (i * 2 + k) % kSlots, value = i * 2 + k + 1;
            put(draw, 0, {gb ? 0xcab5u : 0xc7b5u}), put(draw, 0x700, {value}), put(draw, 0x708, {4 | 3 << 16}); // a constant everywhere
            put(draw, 0x408, {uint32_t(texture >> 32), uint32_t(texture)}), put(draw, 0x418, {kBytes / 4, 1});
            put(draw, 0x300, {2 | 1 << 2 | 1 << 7 | 1 << 8 | 1 << 10});
            const uint64_t to = back + slot * 0x4000ull;
            put(copy, 0x400, {uint32_t(texture >> 32), uint32_t(texture), uint32_t(to >> 32), uint32_t(to)});
            put(copy, 0x418, {kBytes, 1}), put(copy, 0x300, {2 | 1 << 2 | 1 << 7 | 1 << 8});
            const uint64_t one = commands(slot * 2, draw), two = commands(slot * 2 + 1, copy);
            CHECK(run(WF_SEL_PUSH, {0, copied}, &one) == kSuccess && out == ++drawn);
            CHECK(run(WF_SEL_PUSH, {WF_PUSH_COPY, drawn}, &two) == kSuccess && out == ++copied);
        }
        waited += run(WF_SEL_WAIT, {copied, 100, WF_PUSH_COPY}) == kTimeout;
        if (slow & 2) card.hold(34, false);
        if (slow & 1) card.hold(3, false);
        CHECK(run(WF_SEL_WAIT, {copied, 1000, WF_PUSH_COPY}) == kSuccess && run(WF_SEL_WAIT, {drawn, 1000}) == kSuccess);
        for (uint32_t k = 0; k < 2; k++)
            for (const uint32_t at : {0u, kBytes - 4}) CHECK(card.bar1_rd32(back - handoff[5] + (i * 2 + k) % kSlots * 0x4000 + at) == i * 2 + k + 1);
    }
    CHECK(waited == kRounds / 4 * 3);
}

void check_sensors(Card &card, Compute &compute) {
    {
        card.noReadings = true;
        Sensors refused(compute);
        CHECK(!refused.start() && !refused.read().any() && !card.readings);
        card.noReadings = false;
    }
    Sensors s(compute);
    CHECK(s.start() && card.polled && !s.read().any() && s.read().state == -1);
    card.measure(1000, 151250);
    const Readings r = s.read();
    CHECK(r.power == 151250 && r.averagePower == 146250 && r.powerLimit == 165000 && r.temperature == 61 * 256 + 128 && r.memoryTemperature == Readings::kNone);
    CHECK(r.graphicsClock == 2100 && r.memoryClock == 7000 && r.state == 0 && r.busy == 97 && r.slowed == 4);
    CHECK(readings_line(r) == " 151.2W   146.2W  165.0W    62C      -       2100     7000     P0     97  power");
    CHECK(readings_line(r).find("power") == readings_header().find("slowed"));
    CHECK(readings_line({}).size() == readings_header().find("slowed") + 1);
    // While the firmware writes, and in the other way of counting
    for (const uint64_t busy : {~0ull, 0xff00000000000001ull, 0ull}) {
        card.copy(card.readings + 392, const_cast<uint64_t *>(&busy), 8, true);
        CHECK(s.read().power == -1 && s.read().averagePower == 146250);
    }
    card.measure(0xff00000000000002ull, 90000);
    CHECK(s.read().power == 90000);
    card.tick(Sensors::kOld + 1);
    CHECK(!s.read().any()); // nothing new since
    card.measure(2000, 80000);
    CHECK(s.read().power == 80000);

    const std::string path = "/tmp/windfall-sim-sensors." + std::to_string(getpid());
    CHECK(!SensorFile::read(path.c_str()));
    {
        SensorFile file("A made-up\x1b card", path.c_str());
        file.write(s.read());
        const auto got = SensorFile::read(path.c_str());
        CHECK(got && got->count == 2 && got->readings.power == 80000 && std::string(got->card) == "A made-up? card");
        CHECK(!truncate(path.c_str(), 20) && !SensorFile::read(path.c_str()));
    }
    CHECK(access(path.c_str(), F_OK)); // it is gone
    s.stop();
    CHECK(!card.polled && !s.read().any());
    for (const std::string &line : card.lines) CHECK(line.find("the readings don't stop") == std::string::npos);
}

#include "video_sim.inc"

void run_compute(const ComputeCase &c, const Files &files) {
    current = c.name;
    Card card(c.fault, files);
    card.load = files.load;
    card.unload = files.unload;
    const PciInfo pci{0x50000000, 0x280000000000, 0x280400000000, card_id(), 0x12345678, 0xa1, 0x300};
    Gsp gsp(card, pci, files.fw, gb ? Bytes() : read_rom(card));
    std::string error;
    try {
        gsp.start();
        Compute compute(card, gsp, gsp.static_info());
        compute.start(WF_NV_MAX_CHANNELS);
        std::string why;
        const uint32_t copies = compute.open_copies(WF_NV_MAX_COPIES, why);
        CHECK(copies == (c.fault == NO_COPIES || c.fault == COPIES_NOTHING || c.fault == COPIES_HANG || c.fault == COPIES_EARLY ? 0 : c.fault == COPIES_REFUSED ? 3 : WF_NV_MAX_COPIES));
        CHECK(copies == WF_NV_MAX_COPIES || !why.empty());
        CHECK(compute.performance_state() == 8 && compute.boost(true) && compute.performance_state() == 0 && compute.boost(false) && !card.boosted);
        check_sensors(card, compute);
        for (int i = 0; i < 600; i++) compute.fence(); // the ring wraps
        for (int i = 0; i < 600; i++) compute.fence(1 + i % 2);
        test_collatz(compute, 1, false);
        for (const bool vram : {false, true}) test_collatz(compute, 1024, vram);
        CHECK(card.launches == 3);
        {
            const uint64_t before = gb ? 0x7770012 : 0x7770002; // the firmware's
            card.set_vram(card.bar1Root, before);
            const auto host = compute.host_buffer(1 << 20);
            const uint64_t window = Card::snoops ? 0x90000000 : 0x1300000000, taken = 3 * M; // the Altra's, and a Pi 5's with 16 GB
            card.pieces[window] = {card.windowMemory.data(), card.windowMemory.size()};
            const auto handoff = compute.share(window, card.windowMemory.size(), taken);
            test_metal_kernels(card, compute, handoff, host);
            test_two_channels(card, compute, {compute.handoff(1), compute.handoff(2)}, host);
            const uint32_t finished = compute.finished();
            test_mac_driver(card, handoff);
            CHECK(compute.finished() - finished == 1200); // two clients, 600 each
            test_copies_in_order(card, compute, handoff);
            CHECK(card.walk(window + taken - 4096) == 0 && card.walk(window + taken) >> 12 == (window + taken) >> 12 && card.walk(window + 4 * M) == 0);
            // Another channel's fault is its client's alone, the first one's ends everything
            const auto fails = [&](uint32_t channel) {
                Bytes b(0x28);
                set(b, 0, 1u);
                set(b, 0, channel >= 34 ? Card::copies_unit() : 1u);
                set(b, 4, channel);
                set(b, 16, 31u);
                card.answer(0x1004, b);
                try {
                    compute.watch(1000);
                } catch (const Error &) {
                    return true;
                }
                return false;
            };
            CHECK(!fails(3) && card.vram<uint32_t>(compute.handoff(1)[3] + WF_NV_LOST) == 1 && !card.vram<uint32_t>(compute.handoff(2)[3] + WF_NV_LOST));
            if (copies) { // one for copies: its client's alone, too
                CHECK(!fails(34) && card.vram<uint32_t>(compute.handoff(31)[3] + (compute.handoff(1)[3] - compute.handoff(0)[3]) + WF_NV_LOST) == 1);
            }
            CHECK(fails(2) && !card.vram<uint32_t>(compute.handoff(0)[3] + WF_NV_LOST));
            compute.stop();
            CHECK(card.vram<uint64_t>(card.bar1Root) == before && card.bar1Stale == false);
        }
        CHECK(card.objects.empty());
        // A second channel, whose shader gets addresses that lead nowhere
        Compute broken(card, gsp, gsp.static_info());
        card.golden = false;
        card.contexts.clear();
        card.tables.clear();
        card.vramPages.clear();
        card.channels.clear();
        broken.start();
        std::string fault;
        try {
            if (gb) broken.run({collatz_blackwell::kCode, std::size(collatz_blackwell::kCode), collatz_blackwell::kRegisters, collatz_blackwell::kBarriers, 64}, {0x5000001000, 0}, 1);
            else broken.run({collatz::kCode, std::size(collatz::kCode), collatz::kRegisters, collatz::kBarriers, collatz::kLocalSize}, {0x5000001000, 0}, 1);
        } catch (const Error &e) {
            fault = e.what();
        }
        if (fault != "channel 2 failed: error 31, fault type 0x2 at 0x5000001000") bad("page fault: \"%s\"", fault.c_str());
    } catch (const Error &e) {
        error = e.what();
    }
    if (c.error ? error.find(c.error) == std::string::npos : !error.empty()) bad("error \"%s\", want \"%s\"", error.c_str(), c.error ? c.error : "");
    card.full = true; // the kernel has it, on macOS
    CHECK(gsp.stop());
    printf("%-36s %s\n", c.name, error.empty() ? "all results right" : error.c_str());
}

// macOS: the kernel's one piece of memory, with the simulated card's registers
class MacCard final : public Bus {
public:
    MacCard(Card &c, KextBus &k) : card(c), kext(k) {}
    uint32_t rd32(uint32_t r) override { return card.rd32(r); }
    void wr32(uint32_t r, uint32_t v) override { card.wr32(r, v); }
    uint64_t now_us() override { return card.now_us(); }
    void delay_us(uint32_t us) override { card.delay_us(us); }
    void barrier() override { kext.barrier(); }
    Memory alloc(size_t size) override { return kext.alloc(size); }
    void log(const std::string &line) override { card.log(line); }
    Card &card;
    KextBus &kext;
};
void check_macos(const Files &files) {
    current = "macOS";
    kernel.registers.assign(4 << 20, 0);
    kernel.registers[0] = 0x176000a1;
    kernel.window.assign(128 * M, 0xee);
    uint32_t *const config = &kernel.registers[0x88000 / 4];
    const uint32_t values[] = {0x250310de, 0x100006, 0x030000a1, 0, 0x20000000, 0xc, 0x2800, 0xc, 0x2804, 1, 0, 0x12345678};
    std::copy(std::begin(values), std::end(values), config);
    const auto refused = [&](const char *want) {
        std::string error;
        try {
            KextBus bus;
            bus.allow_dma();
        } catch (const Error &e) {
            error = e.what();
        }
        if (error.find(want) == std::string::npos) bad("\"%s\", want \"%s\"", error.c_str(), want);
    };
    kernel.registerBytes = 0x80000;
    refused("not an Nvidia card's 16 MiB");
    kernel.registerBytes = 16 * M;
    kernel.device = 0x7550;
    refused("not an Nvidia card");
    kernel.device = 0x2503;
    config[1] = 2;
    refused("DMA off");
    config[1] = 0x100006;
    kernel.open = 0;
    for (const uint64_t piece : {uint64_t(0), 4 * M}) {
        kernel.piece = piece;
        kernel.registers[0xbb0090 / 4] = 0;
        CHECK(KextBus::state() == 1);
        KextBus kext;
        const PciInfo &i = kext.info;
        CHECK(i.bar0 == 0x20000000 && i.bar1 == 0x280000000000 && i.bar3 == 0x280400000000 && i.id == 0x250310de);
        CHECK(i.subsystem == 0x12345678 && i.revision == 0xa1 && i.busDevFn == 0x100);
        kext.wr32(0xbb0090, 5);
        CHECK(kernel.registers[0xbb0090 / 4] == 5);
        kext.allow_dma();
        Card card(NONE, files);
        card.load = files.load;
        card.unload = files.unload;
        const uint64_t each = piece ? piece : kernel.window.size();
        for (uint64_t at = 0; at < kernel.window.size(); at += each) card.pieces[kernel.bus(at)] = {kernel.window.data() + at, each};
        MacCard bus(card, kext);
        const PciInfo pci{0x50000000, 0x280000000000, 0x280400000000, 0x250310de, 0x12345678, 0xa1, 0x300}; // what the stand-in expects
        Gsp gsp(bus, pci, files.fw, read_rom(bus));
        try {
            gsp.start();
            Compute compute(bus, gsp, gsp.static_info());
            compute.start();
            test_collatz(compute, 1024, false);
            test_collatz(compute, 1024, true);
            compute.stop();
        } catch (const Error &e) {
            bad("%s", e.what());
        }
        CHECK(gsp.stop() && card.launches == 2 && card.store_.empty());
        std::string error;
        try {
            kext.alloc(kernel.window.size());
        } catch (const Error &e) {
            error = e.what();
        }
        CHECK(error.find("is full") != std::string::npos);
    }
    CHECK(kernel.open == 0);
    printf("%-36s all results right\n", "macOS's memory for the card");
}

// Ours against the one Mesa's own code made for the same launch
void check_qmd() {
    current = "launch description";
    const auto compare = [](std::vector<uint32_t> q, const auto &mesa, uint32_t word, uint32_t bit) {
        CHECK(q.size() == std::size(mesa) && (q[word] >> bit & 3) == 1);
        q[word] &= ~(3u << bit); // Mesa makes results visible to the host in another way
        for (uint32_t i = 0; i < q.size(); i++)
            if (q[i] != mesa[i]) bad("word %u is 0x%08x, Mesa has 0x%08x", i, q[i], mesa[i]);
    };
    compare(make_qmd(Generation::Ampere, {nullptr, 0, collatz::kRegisters, collatz::kBarriers, collatz::kLocalSize}, 0x123456700, 0x2345678900, 0x100, 77), collatz::kMesaQmd, 11, 16);
    namespace blackwell = collatz_blackwell;
    compare(make_qmd(Generation::Blackwell, {nullptr, 0, blackwell::kRegisters, blackwell::kBarriers, blackwell::kLocalSize}, 0x123456700, 0x2345678900, 0x100, 77), blackwell::kMesaQmd, 19, 16);
    // A constant buffer's handle, as Mesa's nvk_nir_lower_descriptors.c packs it
    CHECK(paco_nv_constants(PACO_SM86, 0x37be900b80) == (0x37be900b80 >> 4 | 0x1000ull << 45));
    CHECK(paco_nv_constants(PACO_SM120, 0x37be900b80) == (0x37be900b80 >> 6 | 0x1000ull << 51));
    // Scratch memory per thread: SHADER_LOCAL_MEMORY_LOW_SIZE, in bytes (clc6c0qmd.h) or in 16 bytes (clcec0qmd.h)
    const wf_nv_dispatch d{0, 0, 0, 1, 0, 0, 0x1230, {1, 1, 1}, {1, 1, 1}};
    uint32_t q[WF_NV_QMD_MAX_DWORDS];
    wf_nv_qmd(WF_NV_CARD, q, &d);
    CHECK((q[23] & 0xffffff) == 0x1230);
    wf_nv_qmd(WF_NV_CARD_BLACKWELL, q, &d);
    CHECK((q[37] & 0xffff) == 0x123);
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
    for (int i = 0; i < 1000; i++) {
        Bytes f = files.fw.fmc;
        for (int n = 0; n < 3; n++) f[i & 1 ? random(52) : f.size() - 1 - random(6 * 40)] = uint8_t(random(256));
        if (i % 3 == 0) f.resize(random(f.size()));
        attempt([&] { fmc_from_file(f); });
    }
    Bytes head(files.fw.gsp.begin(), files.fw.gsp.begin() + 64);
    attempt([&] { elf_section(head, ".fwimage"); });
    CHECK(refused > tried / 10 && refused < tried);
    printf("broken files: %u of %u refused\n", refused, tried);
}

} // namespace

int main(int argc, char **argv) {
    setvbuf(stdout, nullptr, _IOLBF, 0);
    const auto blackwell = [](const Files &files) { // the GB202, with as much VRAM as an RTX Pro 6000
        printf("-- GB202\n");
        gb = true, ad = false, model = kBlackwell;
        return files;
    };
    const std::string only = argc > 1 ? argv[1] : ""; // --ga106, --pi5, --ad103, --gb202 or --screens: a part of the checks, with made-up files
    if (argc > 1 && only.substr(0, 2) != "--") {
        const std::string dir = argv[1];
        Files files = real_files(dir);
        files.load = booter_program(files.fw.booterLoad);
        files.unload = booter_program(files.fw.booterUnload);
        run_case(NONE, kCases[NONE], files);
        if (FILE *f = fopen((dir + "/ad102/bootloader-570.144.bin").c_str(), "rb")) {
            fclose(f);
            ad = true;
            files = real_files(dir);
            files.load = booter_program(files.fw.booterLoad);
            files.unload = booter_program(files.fw.booterUnload);
            for (const Model &m : kAda) {
                printf("-- %s\n", m.name);
                model = m;
                run_case(NONE, kCases[NONE], files);
            }
            ad = false;
        }
        if (FILE *f = fopen((dir + "/gb202/fmc-570.144.bin").c_str(), "rb")) {
            fclose(f);
            blackwell({});
            files = real_files(dir);
            fmc_parts(files);
            run_case(NONE, kCases[NONE], files);
        }
    } else {
        Files files = made_up_files();
        files.load = booter_program(files.fw.booterLoad);
        files.unload = booter_program(files.fw.booterUnload);
        fmc_parts(files);
        const bool ga106 = only.empty() || only == "--ga106";
        if (only == "--screens") { // quickly, while working on them
            for (const bool b : {false, true}) {
                if (b) blackwell(files);
                for (const bool events : {true, false}) run_screens(events ? "two displays" : "two displays, no events", files, events);
                run_rates(files);
                run_host_monitors(files);
                run_second_screen(files);
            }
            return printf(problems ? "%d problems\n" : "all good\n", problems), problems ? 1 : 0;
        }
        for (int f = 0; f < kFaults && ga106; f++) run_case(Fault(f), kCases[f], files);
        if (ga106) run_recoveries(files);
        if (ga106) check_broken_files(files);
        check_qmd();
        if (ga106)
            for (const ComputeCase &c : kComputeCases) run_compute(c, files);
        const auto displays = [&] {
            run_display("picture on HDMI", NONE, nullptr, files);
            run_display("no monitor", NO_MONITOR, "HDMI: no monitor", files);
            run_screen("desktop on HDMI", NONE, files);
            run_screen("desktop on HDMI, no events", NONE, files, Screen::Hdmi, false);
            run_screen("desktop on DisplayPort, no events", NONE, files, Screen::DisplayPort, false);
            run_screen("desktop without a monitor", NO_MONITOR, files);
            for (const PortCase &k : {PortCase{.name = "picture on DisplayPort"}, {.name = "DisplayPort: a cable for 2.7 Gbit/s", .goodRate = 0x0a, .rate = 0x0a},
                                      {.name = "DisplayPort: a cable with 2 lanes", .goodLanes = 2, .lanes = 2}, {.name = "DisplayPort: two repeaters", .repeaters = 2},
                                      {.name = "DisplayPort: the firmware waits", .busy = 2}, {.name = "DisplayPort: a sleepy monitor", .deaf = 3},
                                      {.name = "DisplayPort: no link", .goodLanes = 0, .rate = 0, .lanes = 0}, {.name = "DisplayPort: only an adapter", .adapterAlone = true},
                                      {.name = "HDMI first, DisplayPort asleep", .hdmiFirst = true}})
                run_port(k, files);
            run_screen("desktop on DisplayPort", NONE, files, Screen::DisplayPort);
            run_mac_screen(files);
            run_mirror(files); // copies for the Pi 5
            run_screens("two displays", files, true);
            run_screens("two displays, no events", files, false);
            run_rates(files);
            run_host_monitors(files);
            run_second_screen(files);
            run_display("display engine hangs", DISPLAY_HANGS, "no answer to new settings after 2 s", files);
        };
        if (only.empty() || only == "--pi5") { // the Altra's caches are asked by every card, the Pi's aren't
            Card::snoops = false;
            printf("without snooping:\n");
            run_case(NONE, kCases[NONE], files);
            run_compute(kComputeCases[0], files);
            run_video(files);
            for (const Model &m : kModels) {
                if (m.vram == model.vram) continue;
                model = m;
                printf("%s:\n", m.name);
                run_case(NONE, kCases[NONE], files);
                run_compute(kComputeCases[0], files);
            }
            model = kModels[0];
            Card::snoops = true;
            if (!only.empty()) return printf(problems ? "%d problems\n" : "all good\n", problems), problems ? 1 : 0;
        }
        if (only != "--gb202" && only != "--ad103") run_video(files), displays(), check_macos(files);
        if (only.empty() || only == "--ad103") {
            ad = true;
            for (const Model &m : kAda) {
                printf("-- %s\n", m.name);
                model = m;
                run_case(NONE, kCases[NONE], files);
                run_compute(kComputeCases[0], files);
            }
            model = kAda[0];
            for (const Fault f : {FWSEC_ERROR, BOOTER_REFUSES, CORE_DEAD, INIT_ERROR, KEEPS_WPR}) run_case(f, kCases[f], files);
            run_recoveries(files);
            run_video(files);
            displays();
            ad = false, model = kModels[0];
        }
        if (only == "--ad103" || only == "--ga106") return printf(problems ? "%d problems\n" : "all good\n", problems), problems ? 1 : 0;
        blackwell(files);
        for (const auto &c : kBlackwellCases) run_case(c.fault, {c.name, c.error, c.clean}, files);
        run_recoveries(files);
        for (const ComputeCase &c : kComputeCases) run_compute(c, files);
        run_video(files);
        displays();
    }
    printf(problems ? "%d problems\n" : "all good\n", problems);
    return problems ? 1 : 0;
}

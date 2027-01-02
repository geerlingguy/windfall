// SPDX-License-Identifier: MIT
#include "gsp.hpp"
#include "gsp_abi.hpp"
#include "rm_abi.hpp"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace windfall::nvidia {
namespace {

constexpr uint32_t kGsp = 0x110000, kSec2 = 0x840000; // the two Falcons this uses
// Falcon registers, from its base
constexpr uint32_t kIrqClear = 0x014, kMailbox0 = 0x040, kMailbox1 = 0x044, kInterfaces = 0x048, kOs = 0x080, kRm = 0x084,
                   kHwcfg2 = 0x0f4, kCpuctl = 0x100, kBootVector = 0x104, kDmactl = 0x10c, kDmaBase = 0x110, kDmaTo = 0x114,
                   kDmaCommand = 0x118, kDmaOffset = 0x11c, kDmaBaseHigh = 0x128, kCpuctlAlias = 0x130, kEngine = 0x3c0,
                   kTransfer = 0x600, kTransferControl = 0x624, kQueueHead = 0xc00;
constexpr uint32_t kModSel = 0x1180, kUcodeId = 0x1198, kEngineMask = 0x119c, kParameter = 0x1210, kRiscvStatus = 0x1388,
                   kCoreSelect = 0x1668;
constexpr uint32_t kWpr2Low = 0x1fa824, kWpr2High = 0x1fa828, kVgaWorkspace = 0x625f04, kVramSize = 0x1183a4;
constexpr uint64_t kCleared = 256 << 20; // kgspGetPrescrubbedTopFbSize for AD10x
// Blackwell
constexpr uint32_t kBootStatus = 0xad00bc, kFlushPageHigh = 0x8a1d5c, kFlushPageLow = 0x8a1d58;
constexpr uint32_t kFspQueueHead = 0x8f2c00, kFspQueueTail = 0x8f2c04, kFspReplyHead = 0x8f2c80, kFspReplyTail = 0x8f2c84,
                   kFspMemory = 0x8f2ac0, kFspMemoryData = 0x8f2ac4;
constexpr uint64_t kPlainHeap = 0x220000, kFrts = 0x100000, kPmuReserved = 0x1820000;
constexpr uint32_t kRom = 0x300000, kRomSize = 0x100000;
constexpr uint32_t kPage = 0x1000, kQueueSize = 0x40000, kLogSize = 0x10000;
constexpr size_t kMaxRecord = 16 * kPage - sizeof(abi::Element) - sizeof(abi::RpcHeader);

std::string text(const char *format, va_list args) {
    char buffer[512];
    vsnprintf(buffer, sizeof buffer, format, args);
    return buffer;
}
constexpr uint64_t down(uint64_t v, uint64_t to) { return v & ~(to - 1); }
constexpr uint64_t up(uint64_t v, uint64_t to) { return down(v + to - 1, to); }
uint32_t bits(uint32_t v) { return v ? 32 - uint32_t(__builtin_clz(v)) : 0; } // position of the highest set bit, from 1

template <class T> T get(const std::vector<uint8_t> &b, uint64_t at, const char *what) {
    if (at > b.size() || b.size() - at < sizeof(T)) fail("%s: 0x%llx is past its end", what, (unsigned long long)at);
    T v;
    memcpy(&v, b.data() + at, sizeof v);
    return v;
}
template <class T> void put(std::vector<uint8_t> &b, uint64_t at, const T &v, const char *what) {
    get<T>(b, at, what);
    memcpy(b.data() + at, &v, sizeof v);
}
std::vector<uint8_t> slice(const std::vector<uint8_t> &b, uint64_t at, uint64_t size, const char *what) {
    if (at > b.size() || b.size() - at < size) fail("%s: 0x%llx+0x%llx is past its end", what, (unsigned long long)at, (unsigned long long)size);
    return {b.begin() + long(at), b.begin() + long(at + size)};
}
void check(const Ucode &u) {
    const auto inside = [&](uint64_t at, uint64_t size) { return at <= u.image.size() && size <= u.image.size() - at; };
    if (!u.imemSize || !u.dmemSize || (u.imemAt | u.imemBase | u.imemSize | u.dmemAt | u.dmemBase | u.dmemSize) & 0xff ||
        !inside(u.imemAt, u.imemSize) || !inside(u.dmemAt, u.dmemSize) || !inside(u.signatureAt, u.signatureSize) ||
        !u.id || u.id > 16 || !u.signatureSize || u.signatures.size() < u.signatureSize)
        fail("%s: its layout makes no sense", u.name.c_str());
}

} // namespace

void fail(const char *format, ...) {
    va_list args;
    va_start(args, format);
    const std::string s = text(format, args);
    va_end(args);
    throw Error(s);
}

// ---------------------------------------------------------------------------
// The card and its VBIOS
// ---------------------------------------------------------------------------
Identity identify(Bus &bus) {
    Identity id;
    id.boot0 = bus.rd32(0);
    if (id.boot0 == 0xffffffff) fail("the card doesn't answer (registers read 0xffffffff)");
    id.chipset = id.boot0 >> 20 & 0x1ff;
    switch (id.chipset) {
    case 0x172: id.name = "GA102"; break;
    case 0x173: id.name = "GA103"; break;
    case 0x174: id.name = "GA104"; break;
    case 0x176: id.name = "GA106"; break;
    case 0x177: id.name = "GA107"; break;
    case 0x192: id.name = "AD102"; break;
    case 0x193: id.name = "AD103"; break;
    case 0x194: id.name = "AD104"; break;
    case 0x196: id.name = "AD106"; break;
    case 0x197: id.name = "AD107"; break;
    case 0x1b2: id.name = "GB202"; break;
    case 0x1b3: id.name = "GB203"; break;
    case 0x1b5: id.name = "GB205"; break;
    case 0x1b6: id.name = "GB206"; break;
    case 0x1b7: id.name = "GB207"; break;
    default: return id;
    }
    if (id.chipset >= 0x192) id.generation = Generation::Ada;
    if (id.chipset >= 0x1b2) {
        id.generation = Generation::Blackwell;
        id.booted = bus.rd32(kBootStatus) == 0xff;
        if (!id.booted) return id;
    } else {
        // The second register can only be read once the first one says so.
        id.booted = (bus.rd32(0x118128) & 1) && (bus.rd32(0x118234) & 0xff) == 0xff;
    }
    if (id.booted) id.vram = uint64_t(bus.rd32(kVramSize)) << 20;
    if (const uint32_t high = bus.rd32(kWpr2High)) {
        id.wpr2Low = uint64_t(bus.rd32(kWpr2Low) >> 4) << 12;
        id.wpr2High = uint64_t(high >> 4) << 12;
    }
    return id;
}

void wait_booted(Bus &bus) {
    const uint64_t end = bus.now_us() + 4000000;
    while (!identify(bus).booted) {
        if (bus.now_us() > end) fail("the card's own boot firmware hasn't finished after 4 s");
        bus.delay_us(1000);
    }
}

bool reset_card(Bus &bus) {
    if (!bus.reset()) return false;
    const uint64_t end = bus.now_us() + 10000000; // its boot firmware starts over, and a Blackwell card's takes some seconds
    do {
        bus.delay_us(100000);
        try {
            if (const Identity id = identify(bus); id.name && id.booted) return !id.wpr2High;
        } catch (const Error &) { // it doesn't answer yet
        }
    } while (bus.now_us() < end);
    return false;
}

std::vector<uint8_t> read_rom(Bus &bus) {
    // The flash can start with a header of its own, which says where the PCI option ROM is.
    uint32_t start = 0;
    const uint32_t first = bus.rd32(kRom);
    if (first == 0x4947564e) { // "NVGI"
        const uint32_t second = bus.rd32(kRom + 4), version = second >> 8 & 0xff;
        const auto at = [&](uint32_t offset) {
            if (offset >= kRomSize || offset & 3) fail("the flash's header points to 0x%x", offset);
            return bus.rd32(kRom + offset);
        };
        if (version == 1 || version == 2) {
            start = at((second >> 16 & 0x7fff) + 4);
        } else if (version == 3) {
            const uint32_t directory = at(bus.rd32(kRom + 8) & 0xfffff) + 0x1000;
            if (at(directory) != 0x44524652) fail("the flash's directory is not at 0x%x", directory); // "RFRD"
            start = at(directory + 8);
        } else {
            fail("the flash's header has version %u, want 1 to 3", version);
        }
        if (start >= kRomSize || start & 3) fail("the flash's header puts the VBIOS at 0x%x", start);
    }
    std::vector<uint8_t> rom(kRomSize - start);
    for (uint32_t i = 0; i < rom.size(); i += 4) {
        const uint32_t v = bus.rd32(kRom + start + i);
        memcpy(rom.data() + i, &v, 4);
    }
    if (rom[0] != 0x55 || rom[1] != 0xaa) fail("no VBIOS at 0x%x in the card's flash (it starts with 0x%x)", start, first);
    return rom;
}

// FWSEC sits in the VBIOS: BIT table, token 'p', Falcon table, entry 0x85.
Ucode fwsec_from_rom(const std::vector<uint8_t> &rom, Fwsec command, Region frts) {
    const char *const what = "VBIOS";
    uint64_t firstSize = 0, extension = 0;
    for (uint64_t base = 0; base < rom.size();) {
        const uint16_t signature = get<uint16_t>(rom, base, what);
        if (signature != 0xaa55 && signature != 0xbb77 && signature != 0x4e56) break;
        const uint64_t pcir = base + get<uint16_t>(rom, base + 0x18, what);
        const uint32_t tag = get<uint32_t>(rom, pcir, what);
        if (tag != 0x52494350 && tag != 0x5344504e && tag != 0x53494752) fail("VBIOS: no PCI data at 0x%llx", (unsigned long long)pcir);
        uint64_t size = get<uint16_t>(rom, pcir + 0x10, what) * 512ull;
        const uint8_t type = get<uint8_t>(rom, pcir + 0x14, what);
        bool last = get<uint8_t>(rom, pcir + 0x15, what) & 0x80;
        const uint64_t npde = up(pcir + get<uint16_t>(rom, pcir + 0xa, what), 16);
        if (type != 0x70 && npde + 12 <= rom.size() && get<uint32_t>(rom, npde, what) == 0x4544504e) { // "NPDE" overrides
            size = get<uint16_t>(rom, npde + 8, what) * 512ull;
            last = get<uint8_t>(rom, npde + 0xa, what) & 0x80;
        }
        if (!size) fail("VBIOS: the image at 0x%llx is empty", (unsigned long long)base);
        if (!base) firstSize = size;
        if (base && type == 0xe0) {
            extension = base;
            break;
        }
        if (last) break;
        base += size;
    }
    if (!extension) fail("VBIOS: no image of type 0xe0");
    // Pointers past the first image count on into the first one of type 0xe0.
    const auto real = [&](uint64_t at) { return at >= firstSize ? at - firstSize + extension : at; };

    const uint8_t pattern[] = {0xff, 0xb8, 'B', 'I', 'T'};
    const auto end = rom.begin() + long(std::min<uint64_t>(firstSize, rom.size()));
    const auto found = std::search(rom.begin(), end, std::begin(pattern), std::end(pattern));
    if (found == end) fail("VBIOS: no BIT table");
    const uint64_t bit = uint64_t(found - rom.begin());
    uint64_t table = 0;
    for (uint32_t i = 0, step = get<uint8_t>(rom, bit + 9, what), n = get<uint8_t>(rom, bit + 10, what); i < n && !table; i++) {
        const uint64_t at = bit + 12 + i * step;
        if (get<uint8_t>(rom, at, what) == 'p' && get<uint8_t>(rom, at + 1, what) == 2 && get<uint16_t>(rom, at + 2, what) >= 4)
            table = get<uint32_t>(rom, get<uint16_t>(rom, at + 4, what), what);
    }
    if (!table) fail("VBIOS: no Falcon table");
    table = real(table);
    uint64_t at = 0;
    for (uint32_t i = 0, header = get<uint8_t>(rom, table + 1, what), step = get<uint8_t>(rom, table + 2, what),
                  n = get<uint8_t>(rom, table + 3, what); i < n && !at; i++) {
        const uint64_t entry = table + header + i * step;
        if (get<uint8_t>(rom, entry, what) == 0x85) at = real(get<uint32_t>(rom, entry + 2, what));
    }
    if (!at) fail("VBIOS: no FWSEC program");

    const auto d = get<abi::FwsecDesc>(rom, at, what);
    if (!(d.header & 1) || (d.header >> 8 & 0xff) != 3) fail("VBIOS: FWSEC's header is 0x%08x, want version 3", d.header);
    const uint32_t size = d.header >> 16;
    constexpr uint32_t kSignature = 384;
    if (size < sizeof d + d.signatureCount * kSignature) fail("VBIOS: FWSEC has no room for %u signatures", d.signatureCount);
    Ucode u;
    u.name = command == Fwsec::Frts ? "FWSEC-FRTS" : "FWSEC-SB";
    u.dmemSize = uint32_t(up(d.dmemLoadSize, 256));
    u.image = slice(rom, at + size, uint64_t(d.imemLoadSize) + d.dmemLoadSize, what);
    u.image.resize(uint64_t(d.imemLoadSize) + u.dmemSize);
    u.signatures = slice(rom, at + sizeof d, d.signatureCount * kSignature, what);
    u.signatureSize = kSignature;
    u.signatureAt = d.imemLoadSize + d.pkcDataOffset;
    u.imemBase = d.imemPhysBase;
    u.imemSize = u.dmemAt = d.imemLoadSize;
    u.dmemBase = d.dmemPhysBase;
    u.dmemSignature = d.pkcDataOffset;
    u.fuseVersion = d.signatureVersions;
    u.engine = d.engineIdMask;
    u.id = d.ucodeId;
    check(u);

    // Say what to do, in the program's data
    const char *const name = u.name.c_str();
    const uint64_t dmem = u.dmemAt, interfaces = dmem + d.interfaceOffset;
    if (get<uint8_t>(u.image, interfaces, name) != 1) fail("%s: unknown interface table", name);
    for (uint32_t i = 0, header = u.image[interfaces + 1], step = get<uint8_t>(u.image, interfaces + 2, name),
                  n = get<uint8_t>(u.image, interfaces + 3, name); i < n; i++) {
        const uint64_t entry = interfaces + header + i * step;
        if (get<uint32_t>(u.image, entry, name) != 4) continue; // the memory mapper
        const uint64_t mapperAt = dmem + get<uint32_t>(u.image, entry + 4, name);
        auto mapper = get<abi::DmemMapper>(u.image, mapperAt, name);
        mapper.initCommand = uint32_t(command);
        put(u.image, mapperAt, mapper, name);
        const uint64_t commandAt = dmem + mapper.commandOffset;
        auto c = get<abi::FrtsCommand>(u.image, commandAt, name);
        c.readVbios = {1, sizeof c.readVbios, 0, 0, 2};
        if (command == Fwsec::Frts) c.region = {1, sizeof c.region, uint32_t(frts.address >> 12), uint32_t(frts.size >> 12), 2};
        put(u.image, commandAt, c, name);
        return u;
    }
    fail("%s: no memory mapper interface", name);
}

// ---------------------------------------------------------------------------
// The firmware files
// ---------------------------------------------------------------------------
Ucode booter_from_file(const std::vector<uint8_t> &file, const char *name) {
    const auto bin = get<abi::BinHeader>(file, 0, name);
    if (bin.magic != 0x10de) fail("%s: not an Nvidia firmware file", name);
    const auto hs = get<abi::HsHeader>(file, bin.headerOffset, name);
    const auto load = get<abi::HsLoadHeader>(file, hs.loadOffset, name);
    const uint32_t location = get<uint32_t>(file, hs.patchLoc, name), count = get<uint32_t>(file, hs.numSig, name);
    if (!count || !load.apps) fail("%s: no signature or no program", name);
    Ucode u;
    u.name = name;
    u.image = slice(file, bin.dataOffset, bin.dataSize, name);
    u.signatureSize = hs.sigSize / count;
    u.signatures = slice(file, uint64_t(hs.sigOffset) + get<uint32_t>(file, hs.patchSig, name), uint64_t(u.signatureSize) * count, name);
    u.signatureAt = location;
    u.imemAt = u.bootVector = load.appOffset;
    u.imemSize = load.appSize;
    u.dmemAt = load.dataOffset;
    u.dmemSize = load.dataSize;
    u.dmemSignature = location - load.dataOffset;
    u.fuseVersion = get<uint32_t>(file, hs.metaOffset, name);
    u.engine = get<uint32_t>(file, hs.metaOffset + 4, name);
    u.id = get<uint32_t>(file, hs.metaOffset + 8, name);
    check(u);
    return u;
}

std::pair<size_t, size_t> elf_section(const std::vector<uint8_t> &elf, const char *name) {
    const char *const what = "gsp.bin";
    if (get<uint32_t>(elf, 0, what) != 0x464c457f) fail("gsp.bin: not an ELF file");
    const auto table = get<uint64_t>(elf, 0x28, what);
    const uint16_t count = get<uint16_t>(elf, 0x3c, what), strings = get<uint16_t>(elf, 0x3e, what);
    const auto names = get<uint64_t>(elf, table + strings * 64ull + 0x18, what);
    for (uint16_t i = 0; i < count; i++) {
        const uint64_t header = table + i * 64ull, at = names + get<uint32_t>(elf, header, what);
        const size_t n = strlen(name) + 1;
        if (at + n > elf.size() || memcmp(elf.data() + at, name, n)) continue;
        const auto offset = get<uint64_t>(elf, header + 0x18, what), size = get<uint64_t>(elf, header + 0x20, what);
        if (!size || offset > elf.size() || size > elf.size() - offset) fail("gsp.bin: %s is past its end", name);
        return {offset, size};
    }
    fail("gsp.bin: no section %s", name);
}

uint32_t crc32(const uint8_t *p, size_t size) {
    uint32_t v = ~0u;
    for (size_t i = 0; i < size; i++) {
        v ^= p[i];
        for (int b = 0; b < 8; b++) v = v >> 1 ^ (v & 1 ? 0xedb88320 : 0);
    }
    return ~v;
}

Fmc fmc_from_file(const std::vector<uint8_t> &elf) { // a 32-bit ELF file, unlike gsp.bin
    const char *const what = "fmc.bin";
    if (get<uint32_t>(elf, 0, what) != 0x464c457f || get<uint8_t>(elf, 4, what) != 1) fail("fmc.bin: not a 32-bit ELF file");
    const uint64_t table = get<uint32_t>(elf, 0x20, what);
    const uint16_t count = get<uint16_t>(elf, 0x30, what), strings = get<uint16_t>(elf, 0x32, what);
    const uint64_t names = get<uint32_t>(elf, table + strings * 40ull + 0x10, what);
    const auto section = [&](const char *name, size_t least, size_t most) {
        for (uint16_t i = 1; i < count; i++) {
            const uint64_t header = table + i * 40ull, at = names + get<uint32_t>(elf, header, what);
            const size_t n = strlen(name) + 1;
            if (at + n > elf.size() || memcmp(elf.data() + at, name, n)) continue;
            auto b = slice(elf, get<uint32_t>(elf, header + 0x10, what), get<uint32_t>(elf, header + 0x14, what), what);
            if (b.size() < least || b.size() > most) fail("fmc.bin: %s has 0x%zx bytes", name, b.size());
            const uint32_t sum = get<uint32_t>(elf, header + 0x1c, what);
            if (sum && sum != crc32(b.data(), b.size())) fail("fmc.bin: %s is damaged", name);
            return b;
        }
        fail("fmc.bin: no section %s", name);
    };
    constexpr size_t kKey = sizeof(abi::FspBoot::publicKey);
    return {section("image", 1, 2u << 20), section("hash", 48, 48), section("publickey", 1, kKey), section("signature", 1, kKey)};
}

const char *firmware_signature(Generation g) { return g == Generation::Blackwell ? ".fwsignature_gb20x" : g == Generation::Ada ? ".fwsignature_ad10x" : ".fwsignature_ga10x"; }

uint64_t heap_size(uint64_t vram, Generation g) {
    constexpr uint64_t M = 1 << 20;
    // 22 MiB for its operating system, 8 or 14 for the resource manager, 96 KiB per GiB of VRAM, 96 MiB for 2048 channels
    const bool blackwell = g == Generation::Blackwell;
    const uint64_t heap = 22 * M + (blackwell ? 14 : 8) * M + up((up(vram, 1024 * M) >> 30) * (96 << 10), M) + 96 * M;
    return blackwell ? std::max(heap, 170 * M) : heap;
}

Layout make_layout(uint64_t vram, uint32_t vgaRegister, uint64_t bootSize, uint64_t elfSize) {
    constexpr uint64_t M = 1 << 20;
    if (vram < 2048 * M || vram > (1ull << 40)) fail("the card says it has %llu MiB of VRAM", (unsigned long long)(vram >> 20));
    Layout l;
    l.vram = vram;
    l.vga.address = vram - M;
    if (vgaRegister & 8) {
        const uint64_t at = uint64_t(vgaRegister & 0xffffff00) << 8;
        l.vga.address = at < l.vga.address ? vram - 0x20000 : at;
        if (l.vga.address >= vram) fail("the VGA workspace is at 0x%llx, past the VRAM", (unsigned long long)at);
    }
    l.vga.size = vram - l.vga.address;
    l.wprEnd = down(l.vga.address, 0x20000);
    l.frts = {l.wprEnd - M, M};
    l.boot = {down(l.frts.address - bootSize, 0x1000), bootSize};
    l.elf = {down(l.boot.address - elfSize, 0x10000), elfSize};
    l.heap.address = down(l.elf.address - heap_size(vram, Generation::Ampere), M);
    l.heap.size = down(l.elf.address - l.heap.address, M);
    l.wpr2.address = down(l.heap.address - sizeof(abi::WprMeta), M);
    l.wpr2.size = l.wprEnd - l.wpr2.address;
    l.plainHeap = {l.wpr2.address - M, M};
    return l;
}

// ---------------------------------------------------------------------------
// Starting and stopping
// ---------------------------------------------------------------------------
Gsp::Gsp(Bus &bus, const PciInfo &pci, const Firmware &firmware, std::vector<uint8_t> rom)
    : bus_(bus), pci_(pci), firmware_(firmware), rom_(std::move(rom)) {}

const char *Gsp::log_name(int i) {
    static const char *const names[] = {"LOGINIT", "LOGINTR", "LOGRM"};
    return names[i];
}
void Gsp::say(const char *format, ...) {
    va_list args;
    va_start(args, format);
    bus_.log(text(format, args));
    va_end(args);
}
uint32_t Gsp::mask(uint32_t reg, uint32_t clear, uint32_t set) {
    const uint32_t old = bus_.rd32(reg);
    bus_.wr32(reg, (old & ~clear) | set);
    return old;
}
template <class F> bool Gsp::wait(uint32_t us, F done) {
    const uint64_t end = bus_.now_us() + us;
    for (;;) {
        const bool late = bus_.now_us() > end; // before the check, so that a pause of this program is no timeout
        if (done()) return true;
        if (late) return false;
        bus_.delay_us(5);
    }
}

// The firmware stops its core soon after its start, until we have run its sequencer. If this program is late (a Raspberry Pi
// that is still starting up), only the firmware's messages show that it ran.
bool Gsp::firmware_runs() {
    constexpr size_t kWrite = offsetof(abi::QueueHeader, writePointer), kRead = sizeof(abi::QueueHeader);
    return wait(1000000, [&] { return bus_.rd32(kGsp + kRiscvStatus) & 0x80 || load(status_ + kWrite) != load(commands_ + kRead); });
}

// Everything in host memory; the card isn't touched.
void Gsp::prepare() {
    const auto [elfAt, elfSize] = elf_section(firmware_.gsp, ".fwimage");
    const auto [sigAt, sigSize] = elf_section(firmware_.gsp, firmware_signature(generation_));
    const auto bin = get<abi::BinHeader>(firmware_.bootloader, 0, "bootloader.bin");
    if (bin.magic != 0x10de) fail("bootloader.bin: not an Nvidia firmware file");
    const auto desc = get<abi::BootloaderDesc>(firmware_.bootloader, bin.headerOffset, "bootloader.bin");
    const auto boot = slice(firmware_.bootloader, bin.dataOffset, bin.dataSize, "bootloader.bin");
    if (elfSize & (kPage - 1) || elfSize > (256u << 20)) fail("gsp.bin: the image has 0x%zx bytes", elfSize);
    const bool blackwell = generation_ == Generation::Blackwell;
    if (blackwell) layout_.vram = identify(bus_).vram; // its first program places everything
    else layout_ = make_layout(identify(bus_).vram, bus_.rd32(kVgaWorkspace), boot.size(), elfSize);
    // Ada's boot firmware clears only so much at the end of VRAM. For more, Nvidia's driver runs another program first (kgspExecuteScrubberIfNeeded)
    if (generation_ == Generation::Ada && layout_.vram - layout_.plainHeap.address > kCleared)
        fail("the firmware needs 0x%llx bytes of VRAM, and only 0x%llx are cleared", (unsigned long long)(layout_.vram - layout_.plainHeap.address), (unsigned long long)kCleared);
    appVersion_ = desc.appVersion;

    image_ = bus_.alloc(elfSize);
    memcpy(image_.cpu, firmware_.gsp.data() + elfAt, elfSize);
    signature_ = bus_.alloc(sigSize);
    memcpy(signature_.cpu, firmware_.gsp.data() + sigAt, sigSize);
    boot_ = bus_.alloc(boot.size());
    memcpy(boot_.cpu, boot.data(), boot.size());

    // The image's page table: one page that points to one page that points to the pages listing the image's pages
    const size_t pages = elfSize / kPage, lists = (pages + 511) / 512;
    if (lists > 512) fail("gsp.bin: the image is too large");
    radix_ = bus_.alloc((2 + lists) * kPage);
    auto *entries = reinterpret_cast<uint64_t *>(radix_.cpu);
    entries[0] = radix_.address(kPage);
    for (size_t i = 0; i < lists; i++) entries[512 + i] = radix_.address((2 + i) * kPage);
    for (size_t i = 0; i < pages; i++) entries[1024 + i] = image_.address(i * kPage);

    meta_ = bus_.alloc(sizeof(abi::WprMeta));
    auto &m = *reinterpret_cast<abi::WprMeta *>(meta_.cpu);
    m.magic = abi::kWprMagic;
    m.revision = 1;
    m.radix3 = radix_.address();
    m.elfSize = elfSize;
    m.bootloader = boot_.address();
    m.bootloaderSize = boot.size();
    m.bootloaderCode = desc.codeOffset;
    m.bootloaderData = desc.dataOffset;
    m.bootloaderManifest = desc.manifestOffset;
    m.signature = signature_.address();
    m.signatureSize = up(sigSize, 256);
    if (blackwell) {
        m.plainHeapSize = kPlainHeap;
        m.heapSize = heap_size(layout_.vram, generation_);
        m.frtsSize = kFrts;
        m.vgaWorkspaceSize = 0x20000;
        m.pmuReserved = kPmuReserved;
    } else {
        m.reservedStart = m.plainHeap = layout_.plainHeap.address;
        m.plainHeapSize = layout_.plainHeap.size;
        m.wprStart = layout_.wpr2.address;
        m.heap = layout_.heap.address;
        m.heapSize = layout_.heap.size;
        m.elf = layout_.elf.address;
        m.bootBin = layout_.boot.address;
        m.frts = layout_.frts.address;
        m.frtsSize = layout_.frts.size;
        m.wprEnd = layout_.wprEnd;
        m.fbSize = layout_.vram;
        m.vgaWorkspace = layout_.vga.address;
        m.vgaWorkspaceSize = layout_.vga.size;
    }

    // Two message queues, with a list of their pages (and of its own) in front
    size_t queuePages = 2 * kQueueSize / kPage;
    queuePages += (queuePages * 8 + kPage - 1) / kPage;
    const size_t list = up(queuePages * 8, kPage);
    queues_ = bus_.alloc(list + 2 * kQueueSize);
    for (size_t i = 0; i < queuePages; i++) reinterpret_cast<uint64_t *>(queues_.cpu)[i] = queues_.address(i * kPage);
    commands_ = queues_.cpu + list;
    status_ = commands_ + kQueueSize;
    const abi::QueueHeader header{0, kQueueSize, kPage, kQueueSize / kPage - 1, 0, 1, sizeof(abi::QueueHeader), kPage};
    memcpy(commands_, &header, sizeof header);

    rmArgs_ = bus_.alloc(sizeof(abi::RmArguments));
    auto &a = *reinterpret_cast<abi::RmArguments *>(rmArgs_.cpu);
    a.queues = queues_.address();
    a.pageCount = uint32_t(queuePages);
    a.commandOffset = list;
    a.statusOffset = list + kQueueSize;
    a.dmemStack = 1;

    libos_ = bus_.alloc(kPage);
    auto *regions = reinterpret_cast<abi::LibosRegion *>(libos_.cpu);
    const auto region = [&](int i, const char *name, uint64_t address, uint64_t size) {
        uint64_t id = 0;
        for (const char *c = name; *c; c++) id = id << 8 | uint8_t(*c);
        regions[i] = {id, address, size, 1, 1, {}}; // contiguous, in host memory
    };
    for (int i = 0; i < 3; i++) {
        logs_[i] = bus_.alloc(kLogSize);
        for (size_t p = 0; p < kLogSize / kPage; p++) reinterpret_cast<uint64_t *>(logs_[i].cpu)[1 + p] = logs_[i].address(p * kPage);
        region(i, log_name(i), logs_[i].address(), kLogSize);
    }
    region(3, "RMARGS", rmArgs_.address(), kPage);
    for (const Memory *p : {&image_, &signature_, &boot_, &radix_, &meta_, &queues_, &rmArgs_, &libos_, &logs_[0], &logs_[1], &logs_[2]}) bus_.sync(p->cpu, p->size);
}

void Gsp::reset_engine(uint32_t base) {
    wait(150, [&] { return bus_.rd32(base + kHwcfg2) & 0x80000000; }); // ready for a reset; some never say so
    mask(base + kEngine, 1, 1);
    bus_.delay_us(10);
    mask(base + kEngine, 1, 0);
    bus_.rd32(base + kMailbox0);
    if (!wait(20000, [&] { return !(bus_.rd32(base + kHwcfg2) & 0x1000); })) fail("Falcon 0x%x: its memory isn't cleared after a reset", base);
}
void Gsp::select_falcon(uint32_t base) {
    if (!(bus_.rd32(base + kCoreSelect) & 0x10)) return;
    bus_.wr32(base + kCoreSelect, 0);
    if (!wait(10000, [&] { return bus_.rd32(base + kCoreSelect) & 1; })) fail("Falcon 0x%x: can't leave RISC-V mode", base);
}
void Gsp::falcon_reset(uint32_t base) {
    select_falcon(base);
    mask(base + kInterfaces, 3, 0);
    bus_.wr32(base + kIrqClear, 0xffffffff);
    reset_engine(base);
    select_falcon(base);
    bus_.wr32(base + kRm, bus_.rd32(0));
}
void Gsp::falcon_start(uint32_t base) {
    bus_.barrier();
    bus_.wr32(base + (bus_.rd32(base + kCpuctl) & 0x40 ? kCpuctlAlias : kCpuctl), 2);
}
void Gsp::gsp_riscv_reset() {
    reset_engine(kGsp);
    mask(kGsp + kCoreSelect, 0x111, 0x111);
    bus_.wr32(kGsp + kMailbox0, uint32_t(libos_.address()));
    bus_.wr32(kGsp + kMailbox1, uint32_t(libos_.address() >> 32));
}

void Gsp::dma(uint32_t base, uint64_t source, uint32_t offset, uint32_t to, uint32_t size, bool imem) {
    // 49 address bits: on the Altra most memory lies above 8 TiB, so the high register matters.
    if (source & 0xff || source >> 49) fail("Falcon 0x%x: can't load from 0x%llx", base, (unsigned long long)source);
    bus_.wr32(base + kDmaBase, uint32_t(source >> 8));
    bus_.wr32(base + kDmaBaseHigh, uint32_t(source >> 40));
    const uint32_t command = 6 << 8 | (imem ? 0x14 : 0); // 256 bytes; instructions are marked secure
    for (uint32_t done = 0; done < size; done += 256) {
        bus_.wr32(base + kDmaTo, to + done);
        bus_.wr32(base + kDmaOffset, offset + done);
        bus_.wr32(base + kDmaCommand, command);
        if (!wait(2000000, [&] { return bus_.rd32(base + kDmaCommand) & 2; }))
            fail("Falcon 0x%x: loading stopped at 0x%x of 0x%x bytes. Does DMA from the card reach memory?", base, done, size);
    }
}

// The card's fuses say which of the signatures it accepts.
uint32_t Gsp::pick_signature(const Ucode &u, bool fwsec) {
    uint32_t fuses;
    if (fwsec ? !(u.engine & 0x400) : !(u.engine & 0x405)) fail("%s: unknown engine 0x%x", u.name.c_str(), u.engine);
    if (u.engine & 1) fuses = 0x824140;
    else if (u.engine & 4) fuses = 0x824100;
    else fuses = 0x8241c0;
    const uint32_t version = bits(bus_.rd32(fuses + (u.id - 1) * 4)), count = uint32_t(u.signatures.size() / u.signatureSize);
    uint32_t index;
    if (fwsec) { // a bit per version, a signature per set bit
        if (version > 15 || !(u.fuseVersion >> version & 1)) fail("%s: no signature for fuse version %u (has 0x%x)", u.name.c_str(), version, u.fuseVersion);
        index = uint32_t(__builtin_popcount(u.fuseVersion & ((1u << version) - 1)));
    } else if (version) { // the newest version first
        if (u.fuseVersion < version) fail("%s: made for fuse version %u, the card wants %u", u.name.c_str(), u.fuseVersion, version);
        index = u.fuseVersion - version;
    } else {
        index = count - 1;
    }
    if (index >= count) fail("%s: signature %u of %u", u.name.c_str(), index, count);
    return index;
}

std::pair<uint32_t, uint32_t> Gsp::run(uint32_t base, Ucode &u, Memory &memory, uint32_t mailbox0, const uint32_t *mailbox1) {
    const uint32_t index = pick_signature(u, base == kGsp);
    memcpy(u.image.data() + u.signatureAt, u.signatures.data() + index * u.signatureSize, u.signatureSize);
    if (!memory.cpu) memory = bus_.alloc(u.image.size());
    memcpy(memory.cpu, u.image.data(), u.image.size());
    bus_.sync(memory.cpu, memory.size);

    falcon_reset(base);
    mask(base + kTransferControl, 0x80, 0x80); // physical addresses without a context
    bus_.wr32(base + kDmactl, 0);
    mask(base + kTransfer, 0x10007, 5); // host memory, coherent, physical
    bus_.barrier();
    dma(base, memory.address(), u.imemAt, u.imemBase, u.imemSize, true);
    dma(base, memory.address(u.dmemAt), 0, u.dmemBase, u.dmemSize, false);
    bus_.wr32(base + kParameter, u.dmemSignature);
    bus_.wr32(base + kEngineMask, u.engine);
    bus_.wr32(base + kUcodeId, u.id);
    bus_.wr32(base + kModSel, 1); // RSA-3072
    bus_.wr32(base + kMailbox0, mailbox0);
    if (mailbox1) bus_.wr32(base + kMailbox1, *mailbox1);
    bus_.wr32(base + kBootVector, u.bootVector);
    bus_.wr32(base + kCpuctl, 2);
    const bool halted = wait(2000000, [&] { return bus_.rd32(base + kCpuctl) & 0x10; });
    const std::pair<uint32_t, uint32_t> mailboxes{bus_.rd32(base + kMailbox0), bus_.rd32(base + kMailbox1)};
    if (!halted) fail("%s: still running after 2 s, mailboxes 0x%x 0x%x", u.name.c_str(), mailboxes.first, mailboxes.second);
    if (mailboxes.first) fail("%s: failed with 0x%x 0x%x", u.name.c_str(), mailboxes.first, mailboxes.second);
    return mailboxes;
}

void Gsp::run_fwsec(Fwsec command) {
    Ucode u = fwsec_from_rom(rom_, command, layout_.frts);
    run(kGsp, u, ucodeMemory_[command == Fwsec::Frts ? 0 : 1], 0, nullptr);
    const uint32_t error = command == Fwsec::Frts ? bus_.rd32(0x1400 + 0xe * 4) >> 16 : bus_.rd32(0x1400 + 0x15 * 4) & 0xffff;
    if (error) fail("%s: error 0x%04x", u.name.c_str(), error);
}

void Gsp::start() {
    const Identity chip = identify(bus_);
    if (!chip.name) fail("chip 0x%x is no GA10x, AD10x or GB20x", chip.chipset);
    generation_ = chip.generation;
    wait_booted(bus_);
    const Identity id = identify(bus_);
    if (id.wpr2High) fail("firmware from an earlier start is still loaded (WPR2 at 0x%llx). Reset the card first", (unsigned long long)id.wpr2Low);
    prepare();
    if (generation_ == Generation::Blackwell) start_blackwell();
    else start_ampere();
    wait_for(abi::kInitDone, 20000000);
    say("GSP firmware is ready");
}

void Gsp::queue_first_messages() {
    // The firmware reads these two as soon as it runs.
    abi::SystemInfo info{};
    info.registers = pci_.bar0;
    info.vram = pci_.bar1;
    info.instance = pci_.bar3;
    info.busDevFn = pci_.busDevFn;
    info.maxUserAddress = 0x7ffffffff000;
    info.configMirror = identify(bus_).config();
    info.configMirrorSize = 0x1000;
    info.pciId = pci_.id;
    info.pciSubsystem = pci_.subsystem;
    info.pciRevision = pci_.revision;
    send(abi::kSetSystemInfo, &info, sizeof info, false);
    std::vector<std::pair<const char *, uint32_t>> settings{{"RMSecBusResetEnable", 1}, {"RMForcePcieConfigSave", 1}, {"RMDevidCheckIgnore", 1}};
    if (pci_.pcieGen) {
        // Two bits for each generation from the second on, 1: allowed, 2: not (Nvidia's nvrm_registry.h). The top bit: also while it starts
        uint32_t speeds = 1u << 31;
        for (uint32_t gen = 2; gen <= (generation_ == Generation::Blackwell ? 5u : 4u); gen++) speeds |= (gen <= pci_.pcieGen ? 1u : 2u) << (gen - 2) * 2;
        settings.emplace_back("RMPcieLinkSpeed", speeds);
        say("PCIe up to gen %u (RMPcieLinkSpeed=0x%x)", pci_.pcieGen, speeds);
    }
    std::vector<uint8_t> registry(8 + settings.size() * sizeof(abi::RegistryEntry));
    for (size_t i = 0; i < settings.size(); i++) {
        const auto &[name, value] = settings[i];
        const abi::RegistryEntry e{uint32_t(registry.size()), 1, {}, value, 4};
        memcpy(registry.data() + 8 + i * sizeof e, &e, sizeof e);
        registry.insert(registry.end(), name, name + strlen(name) + 1);
    }
    const uint32_t head[] = {uint32_t(registry.size()), uint32_t(settings.size())};
    memcpy(registry.data(), head, sizeof head);
    send(abi::kSetRegistry, registry.data(), registry.size(), false);
}

void Gsp::start_ampere() {
    say("%s, %llu MiB of VRAM, firmware at 0x%llx to 0x%llx", identify(bus_).name, (unsigned long long)(layout_.vram >> 20),
        (unsigned long long)layout_.wpr2.address, (unsigned long long)layout_.wprEnd);
    // All of them before anything runs: a broken file or a card that refuses it should stop here
    Ucode booter = booter_from_file(firmware_.booterLoad, "booter_load");
    pick_signature(booter, false);
    const Ucode unload = booter_from_file(firmware_.booterUnload, "booter_unload"), sb = fwsec_from_rom(rom_, Fwsec::Sb, {});
    pick_signature(unload, false);
    pick_signature(fwsec_from_rom(rom_, Fwsec::Frts, layout_.frts), true);
    pick_signature(sb, true);
    // stop() must not need more memory: on macOS the kernel may have the rest by then.
    ucodeMemory_[1] = bus_.alloc(sb.image.size());
    ucodeMemory_[3] = bus_.alloc(unload.image.size());
    queue_first_messages();

    touched_ = true;
    run_fwsec(Fwsec::Frts);
    const Identity after = identify(bus_);
    if (!after.wpr2High) fail("FWSEC-FRTS ran, but no part of VRAM is protected");
    say("FWSEC-FRTS done, WPR2 at 0x%llx to 0x%llx", (unsigned long long)after.wpr2Low, (unsigned long long)after.wpr2High);

    gsp_riscv_reset();
    const uint32_t metaHigh = uint32_t(meta_.address() >> 32);
    run(kSec2, booter, ucodeMemory_[2], uint32_t(meta_.address()), &metaHigh);
    say("booter_load done");
    running_ = true;
    bus_.wr32(kGsp + kOs, appVersion_);
    if (!firmware_runs()) fail("the GSP's RISC-V core doesn't run");
}

// ---------------------------------------------------------------------------
// Blackwell: its security processor (FSP) starts the GSP with a signed first program (FMC), which protects the VRAM and loads the rest.
// ---------------------------------------------------------------------------
void Gsp::ask_fsp(const abi::FspBoot &message) {
    if (!wait(1000000, [&] { return bus_.rd32(kFspQueueHead) == bus_.rd32(kFspQueueTail); })) fail("the FSP doesn't take messages");
    uint32_t words[sizeof message / 4];
    memcpy(words, &message, sizeof message);
    bus_.wr32(kFspMemory, 1u << 24); // from the start, the address goes up with each write
    for (const uint32_t w : words) bus_.wr32(kFspMemoryData, w);
    bus_.barrier();
    bus_.wr32(kFspQueueTail, sizeof message - 4); // its last word
    bus_.wr32(kFspQueueHead, 0);
    asked_ = true; // from here on the GSP may run and use host memory, whatever comes back

    uint32_t head = 0, tail = 0;
    if (!wait(5000000, [&] { return (head = bus_.rd32(kFspReplyHead)) != (tail = bus_.rd32(kFspReplyTail)); })) fail("the FSP doesn't answer");
    abi::FspReply reply{};
    if (tail - head + 4 != sizeof reply) fail("the FSP answers with %u bytes", tail - head + 4);
    uint32_t answer[sizeof reply / 4];
    bus_.wr32(kFspMemory, 1u << 25); // the same for reads
    for (uint32_t &w : answer) w = bus_.rd32(kFspMemoryData);
    memcpy(&reply, answer, sizeof reply);
    bus_.wr32(kFspReplyTail, 0);
    bus_.wr32(kFspReplyHead, 0);
    if ((reply.transport & abi::kFspPacket) != abi::kFspPacket || reply.type != (abi::kFspVendor | abi::kFspResponseType << 24) ||
        reply.command != abi::kFspBootType)
        fail("the FSP's answer makes no sense (0x%x 0x%x, to 0x%x)", reply.transport, reply.type, reply.command);
    asked_ = !reply.error;
    if (reply.error) fail("the FSP refuses to start the GSP: error 0x%x", reply.error);
}

// The card reads this page of host memory to be sure that its earlier writes have arrived.
void Gsp::set_flush_page(uint64_t address) {
    bus_.wr32(kFlushPageHigh, uint32_t(address >> 32));
    bus_.wr32(kFlushPageLow, uint32_t(address)); // takes effect with this one
}

void Gsp::start_blackwell() {
    say("%s, %llu MiB of VRAM", identify(bus_).name, (unsigned long long)(layout_.vram >> 20));
    const Fmc fmc = fmc_from_file(firmware_.fmc);
    fmcImage_ = bus_.alloc(fmc.image.size());
    memcpy(fmcImage_.cpu, fmc.image.data(), fmc.image.size());
    fmcArguments_ = bus_.alloc(sizeof(abi::FmcArguments));
    auto &a = *reinterpret_cast<abi::FmcArguments *>(fmcArguments_.cpu);
    a.metaTarget = abi::kCoherentHost;
    a.metaSize = sizeof(abi::WprMeta);
    a.meta = meta_.address();
    a.isRm = 1;
    a.libosTarget = abi::kPlainHost;
    a.libos = libos_.address();
    queue_first_messages();

    abi::FspBoot m{};
    m.transport = abi::kFspPacket;
    m.type = abi::kFspVendor | abi::kFspBootType << 24;
    m.version = 2;
    m.size = sizeof m - 8;
    m.program = fmcImage_.address();
    m.frtsFromEnd = up(kPlainHeap + kPmuReserved, 0x200000);
    m.frtsSize = kFrts;
    memcpy(m.hash, fmc.hash.data(), fmc.hash.size());
    memcpy(m.publicKey, fmc.publicKey.data(), fmc.publicKey.size());
    memcpy(m.signature, fmc.signature.data(), fmc.signature.size());
    m.arguments = fmcArguments_.address();

    flushPage_ = bus_.alloc(kPage);
    oldFlushPage_ = uint64_t(bus_.rd32(kFlushPageHigh)) << 32 | bus_.rd32(kFlushPageLow);
    touched_ = true;
    set_flush_page(flushPage_.address());
    ask_fsp(m);
    say("the FSP has started the GSP");

    // Until the first program is done, the GSP's registers can't be read, or show a lock.
    uint32_t error = 0;
    const bool open = wait(30000000, [&] {
        const uint32_t low = bus_.rd32(kGsp + kMailbox0);
        if ((low & 0xffffff00) == 0xbadf4100) return false;
        if (low && (uint64_t(bus_.rd32(kGsp + kMailbox1)) << 32 | low) != fmcArguments_.address()) {
            error = low;
            return true;
        }
        const uint32_t state = bus_.rd32(kGsp + kHwcfg2);
        return state && (state & 0xffffff00) != 0xbadf4100 && !(state & 0x2000);
    });
    if (error) fail("the GSP's first program failed with 0x%x", error);
    if (!open) fail("the GSP's first program isn't done after 30 s");
    const Identity after = identify(bus_);
    say("the first program is done, WPR2 at 0x%llx to 0x%llx", (unsigned long long)after.wpr2Low, (unsigned long long)after.wpr2High);
    running_ = true;
    bus_.wr32(kGsp + kOs, appVersion_);
    if (!firmware_runs()) fail("the GSP's RISC-V core doesn't run");
}

bool Gsp::stop() {
    if (!touched_) return true;
    bool clean = true;
    const auto attempt = [&](auto step) {
        try {
            step();
        } catch (const Error &e) {
            say("while stopping: %s", e.what());
            clean = false;
        }
    };
    if (running_) {
        attempt([&] {
            const abi::UnloadingDriver u{};
            send(abi::kUnloading, &u, sizeof u, true);
            wait_for(abi::kUnloading, 5000000);
            if (generation_ == Generation::Blackwell) {
                if (!wait(5000000, [&] { return bus_.rd32(kGsp + kRiscvStatus) & 0x10; })) fail("the GSP doesn't halt");
            } else if (!wait(2000000, [&] { return bus_.rd32(kGsp + kMailbox0) == 0x80000000; })) {
                fail("the firmware doesn't say that it has stopped");
            }
        });
        running_ = asked_ = false;
    } else if (asked_) {
        say("while stopping: the GSP's first program can't be stopped");
        clean = false;
    }
    if (generation_ == Generation::Blackwell) { // the GSP can't be reset from here: a halt is all there is
        if (clean) set_flush_page(oldFlushPage_);
    } else {
        attempt([&] { falcon_reset(kGsp); });
        attempt([&] { run_fwsec(Fwsec::Sb); });
        if (bus_.rd32(kWpr2High)) attempt([&] {
            Ucode booter = booter_from_file(firmware_.booterUnload, "booter_unload");
            const uint32_t none = 0xff;
            // Success is 0 in the first mailbox, though 0xff goes in.
            run(kSec2, booter, ucodeMemory_[3], none, &none);
        });
    }
    if (bus_.rd32(kWpr2High)) {
        say("while stopping: part of the VRAM is still protected");
        clean = false;
    }
    touched_ = !clean;
    return clean;
}

// ---------------------------------------------------------------------------
// Messages
// ---------------------------------------------------------------------------
// Queue pointers, which the firmware changes at any time
uint32_t Gsp::load(const uint8_t *p) {
    bus_.sync(p, sizeof(uint32_t));
    return __atomic_load_n(reinterpret_cast<const uint32_t *>(p), __ATOMIC_ACQUIRE);
}
void Gsp::store(uint8_t *p, uint32_t v) {
    __atomic_store_n(reinterpret_cast<uint32_t *>(p), v, __ATOMIC_RELEASE);
    bus_.sync(p, sizeof v);
}

void Gsp::send(uint32_t function, const void *payload, size_t size, bool counted) {
    if (size > kMaxRecord) fail("message %u is too long (0x%zx bytes)", function, size); // it would need continuation records
    constexpr uint32_t kCount = kQueueSize / kPage - 1;
    std::vector<uint8_t> b(up(sizeof(abi::Element) + sizeof(abi::RpcHeader) + size, kPage));
    abi::Element e{};
    e.sequence = elementSequence_++;
    e.count = uint32_t(b.size() / kPage);
    const abi::RpcHeader h{abi::kRpcVersion, abi::kRpcSignature, uint32_t(sizeof h + size), function,
                           0xffffffff, 0xffffffff, counted ? rpcSequence_++ : 0, 0};
    memcpy(b.data(), &e, sizeof e);
    memcpy(b.data() + sizeof e, &h, sizeof h);
    if (size) memcpy(b.data() + sizeof e + sizeof h, payload, size);
    uint64_t sum = 0;
    for (size_t i = 0; i < b.size(); i += 8) sum ^= get<uint64_t>(b, i, "message");
    e.checksum = uint32_t(sum >> 32) ^ uint32_t(sum);
    memcpy(b.data(), &e, sizeof e);

    constexpr size_t kWrite = offsetof(abi::QueueHeader, writePointer), kRead = sizeof(abi::QueueHeader);
    const uint32_t at = load(commands_ + kWrite);
    if (!wait(1000000, [&] { return (load(status_ + kRead) + kCount - at - 1) % kCount >= e.count; }))
        fail("the firmware doesn't take messages any more (function %u)", function);
    for (uint32_t i = 0; i < e.count; i++) {
        uint8_t *const to = commands_ + kPage + (at + i) % kCount * kPage;
        memcpy(to, b.data() + i * kPage, kPage);
        bus_.sync(to, kPage);
    }
    bus_.barrier();
    store(commands_ + kWrite, (at + e.count) % kCount);
    bus_.barrier();
    bus_.wr32(kGsp + kQueueHead, 0);
}

bool Gsp::receive(Message &m) {
    constexpr uint32_t kCount = kQueueSize / kPage - 1;
    constexpr size_t kWrite = offsetof(abi::QueueHeader, writePointer), kRead = sizeof(abi::QueueHeader);
    const uint32_t at = load(commands_ + kRead), end = load(status_ + kWrite);
    if (at == end) return false;
    if (end >= kCount) fail("the firmware's queue is at %u of %u", end, kCount);
    bus_.barrier();
    const uint8_t *const entries = status_ + kPage;
    abi::Element e;
    abi::RpcHeader h;
    bus_.sync(entries + at * kPage, sizeof e + sizeof h);
    memcpy(&e, entries + at * kPage, sizeof e);
    memcpy(&h, entries + at * kPage + sizeof e, sizeof h);
    const uint32_t ready = (end + kCount - at) % kCount;
    if (h.signature != abi::kRpcSignature || h.length < sizeof h || h.length > 16 * kPage - sizeof e)
        fail("a message from the firmware makes no sense (signature 0x%x, length 0x%x)", h.signature, h.length);
    const uint32_t count = uint32_t(up(sizeof e + h.length, kPage) / kPage);
    if (count > ready) return false; // the rest is on its way
    std::vector<uint8_t> b(count * kPage);
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *const from = entries + (at + i) % kCount * kPage;
        bus_.sync(from, kPage);
        memcpy(b.data() + i * kPage, from, kPage);
    }
    bus_.barrier();
    store(commands_ + kRead, (at + count) % kCount);
    m.function = h.function;
    m.result = h.result;
    m.data.assign(b.begin() + sizeof e + sizeof h, b.begin() + long(sizeof e) + h.length);
    return true;
}

void Gsp::handle(const Message &m) {
    switch (m.function) {
    case abi::kSequencer: sequencer(m.data); break;
    case abi::kErrorLog: {
        std::string s;
        for (size_t i = 12; i < m.data.size() && i < 12 + 256 && m.data[i]; i++) s += m.data[i] >= 32 && m.data[i] < 127 ? char(m.data[i]) : '?';
        say("firmware error %u: %s", get<uint32_t>(m.data, 0, "error message"), s.c_str());
        break;
    }
    case abi::kPostEvent: {
        const auto client = get<uint32_t>(m.data, 0, "event"), object = get<uint32_t>(m.data, 4, "event");
        const auto size = get<uint32_t>(m.data, offsetof(rm::PostEvent, size), "event");
        if (m.data.size() < rm::kPostEventData || size > m.data.size() - rm::kPostEventData) fail("event: 0x%x bytes in a message of 0x%zx", size, m.data.size());
        const auto data = m.data.begin() + rm::kPostEventData;
        events_.push_back({client, object, {data, data + size}});
        break;
    }
    case abi::kMmuFault: say("firmware: a page fault on the card"); break;
    case abi::kRcTriggered: {
        const auto f = get<rm::ChannelFault>(m.data, 0, "channel error");
        char text[160];
        snprintf(text, sizeof text, "channel %u failed: error %u, fault type 0x%x at 0x%x%08x", f.channel, f.type, f.faultType, f.addressHigh, f.addressLow);
        channelError_ = text;
        lostChannels_.push_back({f.engine, f.channel});
        say("firmware: %s (engine 0x%x, level %u, scope %u)", text, f.engine, f.level, f.scope);
        break;
    }
    default: say("firmware message 0x%x, %zu bytes, result 0x%x", m.function, m.data.size(), m.result);
    }
}

Gsp::Message Gsp::wait_for(uint32_t function, uint32_t us) {
    Message m;
    bool found = false;
    wait(us, [&] {
        while (!found && receive(m)) {
            if (m.function == function) found = true;
            else handle(m);
        }
        return found;
    });
    if (!found) fail("no answer 0x%x from the firmware after %u s", function, us / 1000000);
    if (m.result) fail("the firmware answers 0x%x with error 0x%x", function, m.result);
    return m;
}

std::vector<uint8_t> Gsp::request(uint32_t function, const std::vector<uint8_t> &payload) {
    send(function, payload.data(), payload.size(), true);
    return wait_for(function, 10000000).data;
}

void Gsp::poll(uint32_t us) {
    wait(us, [&] {
        Message m;
        while (receive(m)) handle(m);
        return false;
    });
}

// The firmware can't do some steps of its own start: it sends them as a small program.
void Gsp::sequencer(const std::vector<uint8_t> &data) {
    const char *const what = "sequencer";
    const uint32_t count = get<uint32_t>(data, 4, what);
    constexpr size_t kProgram = 8 + 8 * 4;
    uint32_t saved[8] = {}, i = 0;
    const auto next = [&] {
        if (i >= count) fail("sequencer: it ends within a command");
        return get<uint32_t>(data, kProgram + 4ull * i++, what);
    };
    say("sequencer: %u words", count);
    while (i < count) {
        const uint32_t op = next();
        if (op >= 5 && generation_ == Generation::Blackwell) fail("sequencer: command %u is for older cards", op);
        switch (op) {
        case 0: { const uint32_t reg = next(); bus_.wr32(reg, next()); break; }
        case 1: { const uint32_t reg = next(), bitsToClear = next(); mask(reg, bitsToClear, next()); break; }
        case 2: {
            const uint32_t reg = next(), select = next(), value = next(), us = next(), error = next();
            if (!wait(us ? us : 4000000, [&] { return (bus_.rd32(reg) & select) == value; }))
                fail("sequencer: 0x%x is 0x%x, want 0x%x in 0x%x (error 0x%x)", reg, bus_.rd32(reg), value, select, error);
            break;
        }
        case 3: bus_.delay_us(next()); break;
        case 4: { const uint32_t reg = next(); saved[next() & 7] = bus_.rd32(reg); break; }
        case 5:
            falcon_reset(kGsp);
            mask(kGsp + kTransferControl, 0x80, 0x80);
            bus_.wr32(kGsp + kDmactl, 0);
            break;
        case 6: falcon_start(kGsp); break;
        case 7:
            if (!wait(2000000, [&] { return bus_.rd32(kGsp + kCpuctl) & 0x10; })) fail("sequencer: the GSP doesn't halt");
            break;
        case 8: {
            gsp_riscv_reset();
            falcon_start(kSec2);
            if (!wait(2000000, [&] { return bus_.rd32(0x1180f8) & 0x04000000; })) fail("sequencer: SEC2 doesn't hand the GSP back");
            if (const uint32_t error = bus_.rd32(kSec2 + kMailbox0)) fail("sequencer: SEC2 failed with 0x%x", error);
            bus_.wr32(kGsp + kOs, appVersion_);
            if (!firmware_runs()) fail("sequencer: the GSP's RISC-V core doesn't run");
            break;
        }
        default: fail("sequencer: unknown command %u", op);
        }
    }
    (void)saved; // only the firmware's own debugging reads them
}

StaticInfo Gsp::static_info() {
    namespace s = abi::static_info;
    const std::vector<uint8_t> none(s::kSize);
    send(abi::kGetStaticInfo, none.data(), none.size(), true);
    const Message m = wait_for(abi::kGetStaticInfo, 5000000);
    const auto u32 = [&](size_t at) { return get<uint32_t>(m.data, at, "static info"); };
    const auto u64 = [&](size_t at) { return get<uint64_t>(m.data, at, "static info"); };
    if (m.data.size() < s::kSize) fail("static info has 0x%zx bytes, want 0x%zx", m.data.size(), s::kSize);
    const auto string = [&](size_t at) {
        const auto *p = reinterpret_cast<const char *>(m.data.data() + at);
        return std::string(p, strnlen(p, s::kNameSize));
    };
    StaticInfo i;
    i.name = string(s::kName);
    i.shortName = string(s::kShortName);
    i.vram = u64(s::kVram);
    i.bar1Root = u64(s::kBar1Root);
    i.client = u32(s::kClient);
    i.device = u32(s::kDevice);
    i.subdevice = u32(s::kSubdevice);
    for (uint32_t r = 0, n = std::min<uint32_t>(u32(s::kRegions), s::kMaxRegions); r < n; r++) {
        const size_t at = s::kRegionList + r * s::kRegionSize;
        const uint64_t base = u64(at), limit = u64(at + 8), reserved = u64(at + 16);
        if (!reserved && !m.data[at + 0x1e] && limit > base) i.usable.push_back({base, limit + 1 - base});
    }
    return i;
}

} // namespace windfall::nvidia

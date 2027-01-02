// SPDX-License-Identifier: MIT
#include "xe2.hpp"

#include "awake.hpp"

#include <bit>
#include <cinttypes>
#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace windfall::intel {

void fail(const char *format, ...) {
    char text[512];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof text, format, args);
    va_end(args);
    throw Error(text);
}

namespace {
// regs/xe_gt_regs.h
constexpr uint32_t kMediaOffset = 0x380000; // MEDIA_GT_GSI_OFFSET
constexpr uint32_t GMD_ID = 0xd8c, RPM_CONFIG0 = 0xd00;
constexpr uint32_t XEHP_TILE_ADDR_RANGE = 0x4900;
constexpr uint32_t XE2_FLAT_CCS_BASE_RANGE_LOWER = 0x8800, XE2_FLAT_CCS_BASE_RANGE_UPPER = 0x8804;
constexpr uint32_t MIRROR_FUSE3 = 0x9118, XELP_EU_ENABLE = 0x9134;
constexpr uint32_t kGeometry[] = {0x913c, 0x9150, 0x9154}; // XELP_GT_GEOMETRY_DSS_ENABLE, XE2_GT_GEOMETRY_DSS_1, _2
constexpr uint32_t kCompute[] = {0x9144, 0x9148, 0x914c};  // XEHP_GT_COMPUTE_DSS_ENABLE, XEHPC_..._EXT, XE2_GT_COMPUTE_DSS_2
// regs/xe_regs.h, regs/xe_guc_regs.h, regs/xe_pcode_regs.h, xe_pcode_api.h
constexpr uint32_t GU_CNTL = 0x101010, LMEM_INIT = 1 << 7;
constexpr uint32_t GSMBASE = 0x108100;
constexpr uint32_t GUC_STATUS = 0xc000;
constexpr uint32_t BMG_VRAM_TEMPERATURE = 0x1382c0, BMG_PACKAGE_TEMPERATURE = 0x138434;
constexpr uint32_t PCODE_SCRATCH0 = 0x138320;
constexpr uint32_t kCriticalFailure = 4, kNonCriticalFailure = 7;

void version(uint32_t gmd, uint32_t &number, uint32_t &step) {
    number = (gmd >> 22) * 100 + (gmd >> 14 & 0xff);
    step = gmd & 0x3f;
}
uint32_t count(Bus &bus, const uint32_t (&registers)[3]) {
    uint32_t n = 0;
    for (const uint32_t r : registers) n += uint32_t(std::popcount(bus.rd32(r)));
    return n;
}
} // namespace

bool is_battlemage(uint16_t device) {
    for (const uint16_t id : {0xe202, 0xe209, 0xe20b, 0xe20c, 0xe20d, 0xe210, 0xe211, 0xe212, 0xe216, 0xe220, 0xe221, 0xe222, 0xe223})
        if (device == id) return true;
    return false;
}
const char *model(uint16_t device) { // Mesa's include/pci_ids/iris_pci_ids.h
    switch (device) {
    case 0xe20b: return "Arc B580";
    case 0xe20c: return "Arc B570";
    case 0xe211: return "Arc Pro B60";
    case 0xe212: return "Arc Pro B50";
    case 0xe223: return "Arc Pro B70"; // seen on the card
    default: return nullptr;
    }
}

Identity identify(Bus &bus) {
    Identity id;
    const uint32_t graphics = bus.rd32(GMD_ID);
    if (graphics == ~0u) fail("the card's registers read as all ones: it's off the bus, or its memory access is off");
    version(graphics, id.graphics, id.graphicsStep);
    version(bus.rd32(kMediaOffset + GMD_ID), id.media, id.mediaStep);
    id.known = (id.graphics == 2001 || id.graphics == 2002) && id.media == 1301; // xe_pci.c, graphics_ips and media_ips
    id.bootStatus = bus.rd32(PCODE_SCRATCH0) >> 1 & 7;
    id.bootFailed = id.bootStatus == kCriticalFailure || id.bootStatus == kNonCriticalFailure;
    id.vramReady = bus.rd32(GU_CNTL) & LMEM_INIT;
    id.vramTemperature = bus.rd32(BMG_VRAM_TEMPERATURE) & 0xff;
    return id;
}

Details details(Bus &bus, const Identity &id) {
    if (!id.known) fail("graphics %u.%02u and media %u.%02u aren't a Battlemage's", id.graphics / 100, id.graphics % 100, id.media / 100, id.media % 100);
    if (id.bootFailed) fail("the card's own firmware reports a failed start (%u)", id.bootStatus);
    if (!id.vramReady) fail("the card's own firmware hasn't started the VRAM");
    const Awake awake(bus);
    Details d;
    const uint32_t fuse3 = bus.rd32(MIRROR_FUSE3);
    d.l3Nodes = uint32_t(std::popcount(fuse3 >> 16)); // XE2_NODE_ENABLE_MASK
    d.geometryCores = count(bus, kGeometry);
    d.computeCores = count(bus, kCompute);
    d.unitsPerCore = uint32_t(std::popcount(bus.rd32(XELP_EU_ENABLE) & 0xff));
    for (uint32_t i = 0; i < 3; i++) d.geometry[i] = bus.rd32(kGeometry[i]), d.compute[i] = bus.rd32(kCompute[i]);
    d.units = bus.rd32(XELP_EU_ENABLE) & 0xff;
    for (uint32_t node = 0; node < 8; node++) // load_l3_bank_mask: XE2_GT_L3_MODE_MASK is the same for each
        if (fuse3 >> (16 + node) & 1) d.l3 |= (fuse3 >> 4 & 15) << node * 4;
    constexpr uint32_t kCrystals[] = {24000000, 19200000, 38400000, 25000000, 0, 0, 0, 0}; // xe_gt_clock_init
    const uint32_t config = bus.rd32(RPM_CONFIG0);
    d.clock = kCrystals[config >> 3 & 7] >> (3 - (config >> 1 & 3));
    d.guc = bus.rd32(GUC_STATUS);
    d.gucInReset = d.guc & 1; // GS_MIA_IN_RESET
    d.packageTemperature = bus.rd32(BMG_PACKAGE_TEMPERATURE);
    d.ggtt = uint64_t(bus.rd32(GSMBASE + 4)) << 32 | bus.rd32(GSMBASE);
    uint32_t range, low, high;
    {
        Steered steered(bus);
        range = steered.rd32(XEHP_TILE_ADDR_RANGE);
        low = steered.rd32(XE2_FLAT_CCS_BASE_RANGE_LOWER);
        high = steered.rd32(XE2_FLAT_CCS_BASE_RANGE_UPPER);
    }
    d.vram = uint64_t(range >> 8 & 0x7f) << 30; // tile_vram_size
    // get_flat_ccs_offset: each L3 node sees its own share of the address
    const uint64_t ccs = (uint64_t(high & 0xff) << 32 | (low & ~0x3fu)) * d.l3Nodes;
    d.usable = (ccs + 0x1ffff) & ~0x1ffffull;
    if (!d.vram || !d.usable || d.ggtt >= d.vram || d.usable != d.ggtt - d.vram / 512)
        fail("the VRAM's layout makes no sense: %" PRIu64 " MiB, compression data at 0x%" PRIx64 ", GGTT at 0x%" PRIx64, d.vram >> 20, d.usable, d.ggtt);
    return d;
}

GucFile parse_guc(const std::vector<uint8_t> &file) {
    constexpr uint32_t kHeader = 128; // struct uc_css_header
    if (file.size() < kHeader) fail("the GuC file has only %zu bytes", file.size());
    const auto word = [&](uint32_t at) {
        uint32_t v;
        memcpy(&v, &file[at], 4);
        return v;
    };
    const uint64_t header = word(4), size = word(24), key = word(28), modulus = word(32), exponent = word(36);
    if (word(16) != 0x8086 || header != kHeader / 4 + key + modulus + exponent || size <= header) fail("this isn't a GuC file");
    GucFile g;
    g.codeAt = kHeader;
    // The key's modulus and exponent may be missing at the end: the card has its own
    if (kHeader + (size - header + key) * 4 > file.size()) fail("the GuC file is cut short");
    g.codeSize = uint32_t(size - header) * 4;
    g.keyAt = g.codeAt + g.codeSize;
    g.keySize = uint32_t(key) * 4;
    const uint32_t release = word(64), submit = word(68);
    g.major = release >> 16 & 0xff, g.minor = release >> 8 & 0xff, g.patch = release & 0xff;
    g.submitMajor = submit >> 16 & 0xff, g.submitMinor = submit >> 8 & 0xff, g.submitPatch = submit & 0xff;
    g.privateSize = word(120);
    if (g.major != 70 || g.minor < 49) fail("GuC %u.%u.%u: Battlemage needs 70.49.4 or a later 70", g.major, g.minor, g.patch); // xe_uc_fw.c
    return g;
}

} // namespace windfall::intel

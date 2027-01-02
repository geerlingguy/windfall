// SPDX-License-Identifier: MIT
#include "guc.hpp"

#include "awake.hpp"

#include <algorithm>
#include <cstddef>
#include <cstring>

namespace windfall::intel {

namespace {
// regs/xe_gt_regs.h
constexpr uint32_t GMD_ID = 0xd8c;
constexpr uint32_t XEHP_GLOBAL_MOCS = 0x4000; // and 15 more
constexpr uint32_t XE2_GAMREQSTRM_CTRL = 0x4194, CG_DIS_CNTLBUS = 1 << 6;
constexpr uint32_t GDRST = 0x941c, GRDOM_GUC = 1 << 3;
constexpr uint32_t RPNSWREQ = 0xa008, RP_CONTROL = 0xa024, RPSWCTL_ENABLE = 2 << 9;
constexpr uint32_t PMINTRMSK = 0xa168, ARAT_EXPIRED_INTRMSK = 1 << 9;
constexpr uint32_t XEHPC_L3CLOS_MASK_3 = 0xb194 + 3 * 8;
// xe_pat.c
constexpr uint32_t PAT_ATS = 0x47fc, PAT_PTA = 0x4820;
constexpr uint32_t pat_register(uint32_t i) { return i < 8 ? 0x4800 + i * 4 : 0x4848 + (i - 8) * 4; }
// regs/xe_guc_regs.h
constexpr uint32_t GUC_STATUS = 0xc000, GUC_HEADER_INFO = 0xc014;
constexpr uint32_t GUC_WOPCM_SIZE = 0xc050, DMA_GUC_WOPCM_OFFSET = 0xc340;
constexpr uint32_t GUC_SHIM_CONTROL = 0xc064;
constexpr uint32_t SOFT_SCRATCH = 0xc180, UOS_RSA_SCRATCH = 0xc200;
constexpr uint32_t DMA_ADDR_0_LOW = 0xc300, DMA_ADDR_0_HIGH = 0xc304, DMA_ADDR_1_LOW = 0xc308, DMA_ADDR_1_HIGH = 0xc30c;
constexpr uint32_t DMA_COPY_SIZE = 0xc310, DMA_CTRL = 0xc314, START_DMA = 1, UOS_MOVE = 1 << 4;
constexpr uint32_t DMA_ADDRESS_SPACE_WOPCM = 7 << 16, DMA_ADDRESS_SPACE_GGTT = 8 << 16;
constexpr uint32_t PVC_GUC_TLB_INV_DESC0 = 0xcf7c, PVC_GUC_TLB_INV_DESC1 = 0xcf80;
constexpr uint32_t GT_PM_CONFIG = 0x13816c, GT_DOORBELL_ENABLE = 1;
constexpr uint32_t GUC_HOST_INTERRUPT = 0x1901f0, VF_CAP_REG = 0x1901f8, VF_SW_FLAG = 0x190240;
// regs/xe_regs.h, regs/xe_gtt_defs.h
constexpr uint32_t MTL_RP_STATE_CAP = 0x138000;
constexpr uint32_t kGgttEntries = 8 << 20; // in BAR0
constexpr uint64_t XE_PAGE_PRESENT = 1, XE_GGTT_PTE_DM = 2, XELPG_GGTT_PTE_PAT1 = 1ull << 53;

constexpr uint32_t kPage = 4096;
constexpr uint32_t align(uint32_t v, uint32_t to) { return (v + to - 1) / to * to; }

// xe_guc_fwif.h
struct RegisterSet {
    uint32_t address;
    uint16_t count, reserved;
};
struct Ads { // guc_ads
    RegisterSet registers[16][32];
    uint32_t reserved0, policies, system, reserved1, control;
    uint32_t goldenContext[16], engineStateSize[16];
    uint32_t privateData, faultQueues;
    uint32_t captureInstance[2][16], captureClass[2][16], captureGlobal[2];
    uint32_t workaroundsLow, workaroundsHigh, workaroundsSize, reserved[11];
};
struct Policies { // guc_policies
    uint32_t queueDepth[16], promoteTime, valid, workItems, flags, reserved[4];
};
struct System { // guc_gt_system_info
    uint8_t engines[16][32];
    uint32_t enabled[16], generic[16];
};
struct Tables { // __guc_ads_blob. Engine usage and the fault queues' parameters follow there; all zero here
    Ads ads;
    Policies policies;
    System system;
    uint32_t usage[16][32][8], faults[32];
};
static_assert(offsetof(Ads, privateData) == 4244 && sizeof(Ads) == 4572 && sizeof(Policies) == 96 && sizeof(System) == 640);

constexpr uint32_t kCrashLog = 16 << 10, kDebugLog = 64 << 10, kCaptureLog = 1 << 20; // xe_guc_log.h
constexpr uint32_t kAnswer = 64 << 10;

// no promotion, compression, L3 class, L3 policy, L4 policy, coherence
constexpr uint32_t pat(uint32_t np, uint32_t comp, uint32_t clos, uint32_t l3, uint32_t l4, uint32_t coh) {
    return np << 10 | comp << 9 | clos << 6 | l3 << 4 | l4 << 2 | coh;
}
constexpr uint32_t kPat[] = { // xe2_pat_table
    pat(0, 0, 0, 0, 3, 0), pat(0, 0, 0, 0, 3, 2), pat(0, 0, 0, 0, 3, 3), pat(0, 0, 0, 3, 3, 0), pat(0, 0, 0, 3, 0, 2), pat(0, 0, 0, 3, 3, 2),
    pat(1, 0, 0, 1, 3, 0), pat(0, 0, 0, 3, 0, 3), pat(0, 0, 0, 3, 0, 0), pat(0, 1, 0, 0, 3, 0), pat(0, 1, 0, 3, 0, 0), pat(1, 1, 0, 1, 3, 0),
    pat(0, 1, 0, 3, 3, 0), pat(0, 0, 0, 0, 0, 0), pat(0, 1, 0, 0, 0, 0), pat(1, 1, 0, 1, 1, 0), 0, 0, 0, 0,
    pat(0, 0, 1, 0, 3, 0), pat(0, 1, 1, 0, 3, 0), pat(0, 0, 1, 0, 3, 2), pat(0, 0, 1, 0, 3, 3), pat(0, 0, 2, 0, 3, 0), pat(0, 1, 2, 0, 3, 0),
    pat(0, 0, 2, 0, 3, 2), pat(0, 0, 2, 0, 3, 3), pat(0, 0, 3, 0, 3, 0), pat(0, 1, 3, 0, 3, 0), pat(0, 0, 3, 0, 3, 2), pat(0, 0, 3, 0, 3, 3)};
static_assert(std::size(kPat) == 32);

// xe2_mocs_table: 3 is uncached, and what the GuC uses. The rest of the 16 are as 4
constexpr uint32_t kMocs[] = {3 << 2, 1 << 8 | 3 << 2, 1 << 8 | 3 << 4, 1 << 8 | 3 << 4 | 3 << 2, 1 << 8};
constexpr uint32_t kUncached = 3;

const char *boot_error(uint32_t code) { // abi/guc_errors_abi.h, xe_bootrom_load_status
    switch (code) {
    case 0x13: return "no key for this file";
    case 0x2b: return "the file isn't for production cards";
    case 0x50: return "the file's signature is wrong";
    case 0x73: return "protected memory check failed";
    case 0x74: return "its own memory (WOPCM) is set up wrong";
    case 0x75: return "the code is in the wrong place";
    case 0x77: return "it could not jump to the code";
    case 0x79: return "its power-saving context is set up wrong";
    case 0x7a: return "its memory map is wrong";
    case 0x7e: return "exception in the boot ROM";
    default: return nullptr;
    }
}
const char *firmware_error(uint32_t code) { // xe_guc_load_status
    switch (code) {
    case 0x02: return "the firmware is for another card";
    case 0x03: return "the firmware is for a pre-production card";
    case 0x04: return "the firmware is of the wrong type for this card";
    case 0x07: return "it could not read the card's features";
    case 0x08: return "the boot ROM has another version";
    case 0x60: return "its internal setup failed";
    case 0x70: return "exception in the firmware";
    case 0x71: return "the tables it was given are wrong";
    case 0x73: return "the memory map it was given is wrong";
    case 0x74: return "a register in the list it was given isn't allowed";
    case 0x75: return "the workarounds it was given are wrong";
    case 0x76: return "a feature flag it was given isn't allowed";
    default: return nullptr;
    }
}
} // namespace

Guc::Guc(Bus &bus, const Identity &id, const Details &details, const std::vector<uint8_t> &file, uint16_t device, uint8_t revision)
    : bus_(bus), file_(parse_guc(file)), bytes_(file), device_(uint32_t(device) << 16 | revision), first_(id.graphics == 2001) {
    if (!first_ && id.graphics != 2002) fail("graphics %u.%02u: only 20.01 and 20.02 are prepared here", id.graphics / 100, id.graphics % 100);
    constexpr uint32_t k64 = 64 << 10;
    tables_ = align(uint32_t(bytes_.size()), k64);
    private_ = tables_ + align(sizeof(Tables), k64);
    log_ = private_ + align(file_.privateSize, k64);
    answer_ = log_ + align(kPage + kCrashLog + kDebugLog + kCaptureLog, k64);
    size_ = answer_ + kAnswer;
    if (kVram + size_ > details.usable) fail("the VRAM is too small for the GuC");
    awake_ = std::make_unique<Awake>(bus_);
}
Guc::~Guc() {
    try {
        stop();
    } catch (const Error &) {} // the card is left without its GuC either way
}

void Guc::reset() { // xe_guc_reset
    bus_.wr32(GDRST, GRDOM_GUC);
    if (!wait(bus_, 5000, [&] { return !(bus_.rd32(GDRST) & GRDOM_GUC); })) fail("the GuC's reset doesn't end");
    const uint32_t s = bus_.rd32(GUC_STATUS);
    if (!(s & 1)) fail("the GuC isn't in reset after its reset (0x%08x)", s);
}

void Guc::caches() { // xe_pat_init, xe_gt_enable_host_l2_vram, xe_mocs_init
    Steered all(bus_);
    for (uint32_t i = 0; i < (first_ ? 28 : std::size(kPat)); i++) all.wr32(pat_register(i), kPat[i]);
    all.wr32(PAT_ATS, pat(0, 0, 0, 0, 3, 3));
    all.wr32(PAT_PTA, pat(0, 0, 0, 0, 3, 0));
    if (first_) { // Wa_16023588340. It also leaves L3 class 3 out of the table above
        all.wr32(XE2_GAMREQSTRM_CTRL, all.rd32(XE2_GAMREQSTRM_CTRL) | CG_DIS_CNTLBUS);
        all.wr32(XEHPC_L3CLOS_MASK_3, 0xf);
    }
    for (uint32_t i = 0; i < 16; i++) all.wr32(XEHP_GLOBAL_MOCS + i * 4, kMocs[std::min(i, 4u)]);
}

// xe_wopcm_init: the part of the card's protected memory that the GuC runs from. It stays as it is until the card's next reset,
// so this takes the same numbers as Linux.
void Guc::reserve() {
    constexpr uint32_t kTotal = 4 << 20, kContexts = 36 << 10, kBase = 16 << 10, kLargest = 8 << 20;
    uint32_t size = bus_.rd32(GUC_WOPCM_SIZE), base = bus_.rd32(DMA_GUC_WOPCM_OFFSET), total = kLargest;
    if (!(size & 1) || !(base & 1)) {
        total = kTotal;
        bus_.wr32(GUC_WOPCM_SIZE, kTotal - kContexts - kBase);
        bus_.wr32(DMA_GUC_WOPCM_OFFSET, kBase);
        size = bus_.rd32(GUC_WOPCM_SIZE), base = bus_.rd32(DMA_GUC_WOPCM_OFFSET);
        if ((size & ~0xffeu) != (kTotal - kContexts - kBase + 1) || (base & ~0x3ffeu) != kBase + 1)
            fail("the GuC's protected memory can't be set up (size 0x%08x, offset 0x%08x)", size, base);
    }
    size &= ~0xfffu, base &= ~0x3fffu;
    if (base < kBase || base >= total - kContexts || size > total - kContexts - base || size < 128 + file_.codeSize + (24 << 10))
        fail("the GuC's protected memory is set to 0x%x bytes at 0x%x, which doesn't fit this file", size, base);
}

void Guc::map(bool on) { // xelpg_ggtt_pte_flags with index 2, xe_ggtt_set_pte_and_flush, xe_ggtt_invalidate
    for (uint32_t at = 0; at < size_; at += kPage) {
        bus_.wr64(kGgttEntries + (kGgtt + at) / kPage * 8, on ? (kVram + at) | XE_PAGE_PRESENT | XE_GGTT_PTE_DM | XELPG_GGTT_PTE_PAT1 : 0);
        if (first_ && at / kPage % 1000 == 999) bus_.wr32(GMD_ID, 0); // Wa_22019338487: waits for the writes before it
    }
    if (first_) bus_.wr32(GMD_ID, 0);
    mapped_ = on;
    bus_.rd32(VF_CAP_REG);
    bus_.wr32(PVC_GUC_TLB_INV_DESC1, 1 << 6);
    bus_.wr32(PVC_GUC_TLB_INV_DESC0, 1);
}

void Guc::put(uint32_t at, const void *data, size_t bytes) {
    for (size_t i = 0; i < bytes; i += 4) {
        uint32_t v = 0;
        memcpy(&v, static_cast<const uint8_t *>(data) + i, std::min<size_t>(4, bytes - i));
        bus_.set_vram32(kVram + at + i, v);
    }
}

void Guc::fill() { // xe_guc_ads_populate_minimal
    put(0, bytes_.data(), bytes_.size());
    for (uint32_t at = tables_; at < size_; at += 4) bus_.set_vram32(kVram + at, 0);
    Tables t{};
    t.policies.promoteTime = 500000; // GLOBAL_POLICY_DEFAULT_DPC_PROMOTE_TIME_US
    t.policies.workItems = 15;       // GLOBAL_POLICY_MAX_NUM_WI
    t.policies.valid = 1;
    memset(t.system.engines, 32, sizeof t.system.engines); // none
    t.ads.policies = kGgtt + tables_ + uint32_t(offsetof(Tables, policies));
    t.ads.system = kGgtt + tables_ + uint32_t(offsetof(Tables, system));
    t.ads.privateData = kGgtt + private_;
    put(tables_, &t, sizeof t);
    for (size_t i = 0; i + 4 <= bytes_.size(); i += 4) {
        uint32_t want;
        memcpy(&want, &bytes_[i], 4);
        const uint32_t got = bus_.vram32(kVram + i);
        if (got != want) fail("the VRAM doesn't keep what is written: 0x%08x instead of 0x%08x at 0x%llx", got, want, (unsigned long long)(kVram + i));
    }
}

void Guc::start() {
    status = 0, startedIn = 0;
    reset();
    caches();
    reserve();
    fill();
    map(true);

    // xe_guc_pc_raise_unslice: at its slowest the start takes much longer. 128 * 50 / 3 MHz is BMG_MERT_FREQ_CAP (Wa_22019338487)
    const uint32_t fastest = std::min(bus_.rd32(MTL_RP_STATE_CAP) & 0x1ff, first_ ? 128u : 0x1ffu);
    bus_.wr32(RP_CONTROL, RPSWCTL_ENABLE);
    bus_.wr32(RPNSWREQ, fastest << 23);
    bus_.delay_us(200);
    bus_.wr32(RP_CONTROL, 0);

    // guc_init_params, guc_write_params
    uint32_t params[15] = {}; // the first stays 0
    params[1] = 1 | 1 << 1 | 1 << 2 | (kCrashLog / kPage - 1) << 4 | (kDebugLog / kPage - 1) << 6 | (kCaptureLog / (1 << 20) - 1) << 10 | (kGgtt + log_);
    params[4] = 1 << 6; // GUC_LOG_DISABLED
    params[5] = (kGgtt + tables_) / kPage << 1;
    params[6] = device_;
    for (uint32_t i = 0; i < std::size(params); i++) bus_.wr32(SOFT_SCRATCH + i * 4, params[i]);

    // guc_prepare_xfer
    bus_.wr32(GUC_SHIM_CONTROL, 1 << 1 | 1 << 9 | 1 << 10 | 1 << 15 | kUncached << 24);
    bus_.wr32(GT_PM_CONFIG, GT_DOORBELL_ENABLE);
    bus_.wr32(PMINTRMSK, bus_.rd32(PMINTRMSK) & ~ARAT_EXPIRED_INTRMSK);

    // guc_xfer_rsa, uc_fw_xfer
    if (file_.keySize <= 256) fail("the GuC file's key has only %u bytes", file_.keySize);
    bus_.wr32(UOS_RSA_SCRATCH, kGgtt + file_.keyAt);
    const uint64_t begin = bus_.now_us();
    bus_.wr32(DMA_ADDR_0_LOW, kGgtt);
    bus_.wr32(DMA_ADDR_0_HIGH, DMA_ADDRESS_SPACE_GGTT);
    bus_.wr32(DMA_ADDR_1_LOW, 0x2000);
    bus_.wr32(DMA_ADDR_1_HIGH, DMA_ADDRESS_SPACE_WOPCM);
    bus_.wr32(DMA_COPY_SIZE, file_.codeAt + file_.codeSize);
    bus_.wr32(DMA_CTRL, (UOS_MOVE | START_DMA) << 16 | UOS_MOVE | START_DMA);
    const bool copied = wait(bus_, 100000, [&] { return !(bus_.rd32(DMA_CTRL) & START_DMA); });
    bus_.wr32(DMA_CTRL, UOS_MOVE << 16);
    if (!copied) fail("the card doesn't finish copying the firmware (status 0x%08x)", bus_.rd32(GUC_STATUS));

    // guc_wait_ucode, guc_load_done
    const char *error = nullptr;
    bool ready = false;
    wait(bus_, 3000000, [&] {
        status = bus_.rd32(GUC_STATUS);
        ready = (status >> 8 & 0xff) == 0xf0; // XE_GUC_LOAD_STATUS_READY
        if (!ready && !(error = firmware_error(status >> 8 & 0xff))) error = boot_error(status >> 1 & 0x7f);
        return ready || error;
    });
    startedIn = bus_.now_us() - begin;
    if (!ready)
        fail("the GuC doesn't start: %s (status 0x%08x, header 0x%08x, scratch 13 0x%08x)", error ? error : "no answer within 3 s", status,
             bus_.rd32(GUC_HEADER_INFO), bus_.rd32(SOFT_SCRATCH + 13 * 4));
}

void Guc::stop() {
    reset();
    if (mapped_) map(false);
}

uint32_t Guc::ask(const std::vector<uint32_t> &request) { // xe_guc_mmio_send_recv
    for (int tries = 0; tries < 10; tries++) {
        for (uint32_t i = 0; i < request.size(); i++) bus_.wr32(VF_SW_FLAG + i * 4, request[i]);
        bus_.rd32(VF_SW_FLAG + 3 * 4);
        bus_.wr32(GUC_HOST_INTERRUPT, 0);
        uint32_t a = 0;
        const auto type = [&] { return a >> 28 & 7; };
        if (!wait(bus_, 50000, [&] { return (a = bus_.rd32(VF_SW_FLAG)) >> 31; })) fail("the GuC doesn't answer request 0x%x (0x%08x)", request[0], a);
        if (type() == 3) // busy
            wait(bus_, 1000000, [&] { a = bus_.rd32(VF_SW_FLAG); return type() != 3; });
        if (!(a >> 31)) fail("the GuC's answer to request 0x%x makes no sense (0x%08x)", request[0], a);
        if (type() == 7) return a & 0xfffffff;
        if (type() == 6) fail("the GuC refuses request 0x%x: error 0x%x, hint 0x%x", request[0], a & 0xffff, a >> 16 & 0xfff);
        if (type() != 5) fail("the GuC's answer to request 0x%x makes no sense (0x%08x)", request[0], a); // 5: try again
    }
    fail("the GuC keeps putting request 0x%x off", request[0]);
}

std::vector<uint32_t> Guc::hardware() { // xe_guc_hwconfig_init
    constexpr uint32_t kGetHwconfig = 0x4100;
    const uint32_t bytes = ask({kGetHwconfig, 0, 0, 0});
    if (!bytes || bytes > kAnswer || bytes % 4) fail("the GuC's table has %u bytes", bytes);
    ask({kGetHwconfig, kGgtt + answer_, 0, bytes});
    std::vector<uint32_t> words(bytes / 4);
    for (size_t i = 0; i < words.size(); i++) words[i] = bus_.vram32(kVram + answer_ + i * 4);
    for (size_t i = 0; i < words.size();) { // whole entries only
        if (i + 2 > words.size() || words[i + 1] > words.size() - i - 2) fail("the GuC's table is cut short or wasn't written");
        i += 2 + words[i + 1];
    }
    if (std::all_of(words.begin(), words.end(), [](uint32_t w) { return !w; })) fail("the GuC's table is empty: it didn't reach the VRAM");
    return words;
}

} // namespace windfall::intel

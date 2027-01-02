// SPDX-License-Identifier: MIT
#include "work.hpp"

#include "awake.hpp"
#include "tables.hpp"

#include "../include/windfall_intel.h"

#include <bit>
#include <cstring>

namespace windfall::intel {

namespace {
constexpr uint32_t kPage = 4096;

// Where things are in the part of the GuC's memory that only jobs need. kExtra in guc.cpp is its size
constexpr uint32_t kRegisters = 0, kNoCapture = 0x1000, kWorkarounds = 0x2000, kGolden = 0x4000;
constexpr uint32_t kSendState = 0x10000, kReceiveState = 0x10800, kSend = 0x11000, kReceive = 0x12000;
static_assert(kSend - kSendState == WF_XE_SEND_QUEUE);
constexpr uint32_t kSendBytes = WF_XE_SEND_DWORDS * 4, kReceiveBytes = 128 << 10;
constexpr uint32_t kFaults = 0x40000, kFaultBytes = 64 << 10;
constexpr uint32_t kHead = 0, kTail = 4, kState = 8; // guc_ct_buffer_desc

constexpr uint32_t GDRST = 0x941c, GRDOM_FULL = 1;
constexpr uint32_t XEHP_FUSE4 = 0x9114, GT_VEBOX_VDBOX_DISABLE = 0x9140;
constexpr uint32_t RCU_MODE = 0x14800, CCS_MODE = 0x14804;
// of an engine
constexpr uint32_t RING_TAIL = 0x30, RING_HEAD = 0x34, RING_PSMI_CTL = 0x50, RING_IPEHR = 0x68, RING_ACTHD = 0x74, RING_HWS_PGA = 0x80;
constexpr uint32_t RING_HWSTAM = 0x98, RING_MI_MODE = 0x9c, RING_IMR = 0xa8, RING_EIR = 0xb0, RING_ESR = 0xb8, RING_CMD_CCTL = 0xc4;
constexpr uint32_t CSFE_CHICKEN1 = 0xd4, RING_MODE = 0x29c, STOP_RING = 1 << 8;

// GuC classes
constexpr uint32_t kRender = 0, kVideo = 1, kEnhance = 2, kCopy = 3, kCompute = 4;

// xe_wa.c and xe_tuning.c. A masked register takes the bits that change in its upper half; others are read first. The steered
// ones exist once per Xe core or L3 bank.
struct Setting {
    uint32_t reg, set, change;
    bool masked, steered;
};
constexpr Setting kGraphics[] = { // gt_tunings
    {0xb158, 0x7f, 0x3ff, false, true},              // XEHP_L3SQCREG5
    {0x8828, 1 << 23, 1 << 23 | 1 << 18, false, true}, // CCCHKNREG1
    {0xb108, 1 << 28, 1 << 28, false, true},         // L3SQCREG3
    {0xb104, 1 << 20, 1 << 20, false, true},         // L3SQCREG2
    {0x4148, 0, 0xf, false, true},                   // STATELESS_COMPRESSION_CTRL
};
constexpr Setting kVideoPart[] = { // and gt_was: 14020316580
    {0x4148, 0, 0xf, false, false},
    {0xa210, 0, 3u << 3 | 3u << 7, false, false}, // POWERGATE_ENABLE: video engines 0 and 2 keep their power
};
constexpr Setting kGraphicsFirst = {0xb0c8, 0x11111 << 12, 0xfffffu << 12, false, true}; // LSN_VC_REG2, Wa_16025250150
constexpr Setting kCores[] = { // engine_was for the first render or compute engine, engine_tunings
    {0x7044, 1 << 10 | 1 << 5, 1 << 10 | 1 << 5, true, true},   // XEHP_PSS_CHICKEN
    {0xe48c, 1 << 9, 1 << 9, true, true},                       // ROW_CHICKEN4
    {0xe49c, 1 << 14, 1 << 14, true, true},                     // ROW_CHICKEN3
    {0xe4c4, 1 << 12 | 1 << 6, 1 << 12 | 1 << 6, true, true},   // TDL_TSL_CHICKEN
    {0xe4f0, 1 << 1, 1 << 1, true, true},                       // ROW_CHICKEN
    {0xe530, 1 << 10, 1 << 10, false, true},                    // RT_CTRL
    {0xe7c8, 1 << 13, 1 << 13, false, true},                    // LSC_CHICKEN_BIT_0
    {0xe7cc, 1 << 15 | 1 << 12, 1 << 15 | 1 << 12, false, true}, // LSC_CHICKEN_BIT_0_UDW
    {0xe194, 1 << 6, 1 << 6, true, true},                       // HALF_SLICE_CHICKEN7
};
constexpr Setting kCoresFirst = {0xe7c8, 1 << 26, 1 << 26, false, true}; // Wa_14019811474

std::vector<Setting> settings(const Engine &e, bool first, uint32_t computeEngines) {
    const uint32_t reads = e.kind == kCompute ? 4 : 3; // MOCS: compute may read through the cache
    if (e.kind == kVideo || e.kind == kEnhance) { // 16021639441, 16023105232, 16021867713, 14019449301
        std::vector<Setting> list = {
            {e.base + RING_CMD_CCTL, 3 << 8 | reads << 1, 0x3f7e, true, false},
            {e.base + CSFE_CHICKEN1, 1 << 15 | 1 << 14, 1 << 15 | 1 << 14, true, false},
            {e.base + RING_PSMI_CTL, 1 << 12, 1 << 12, true, false},
        };
        if (e.kind == kVideo) list.push_back({e.base + 0x3f1c, 1 << 3, 1 << 3, false, false}), list.push_back({e.base + 0x3f08, 1 << 5, 1 << 5, false, false});
        return list;
    }
    std::vector<Setting> list = {
        {e.base + RING_CMD_CCTL, 3 << 8 | reads << 1, 0x3f7e, true, false},
        {e.base + CSFE_CHICKEN1, 1 << 15 | 1 << 14 | 1 << 7, 1 << 15 | 1 << 14 | 1 << 7, true, false},
        {e.base + RING_PSMI_CTL, 1 << 12, 1 << 12, true, false},
    };
    if (e.kind == kRender) {
        for (Setting s : kCores) {
            if (first && s.reg == kCoresFirst.reg) s.set |= kCoresFirst.set, s.change |= kCoresFirst.change;
            list.push_back(s);
        }
        if (computeEngines > 1) list.push_back({RCU_MODE, 2, 2, true, false}); // RCU_MODE_FIXED_SLICE_CCS_MODE
    }
    return list;
}

void apply(Bus &bus, const Setting &s) { // apply_one_mmio
    const auto write = [&](auto &b) { b.wr32(s.reg, s.masked ? s.change << 16 | s.set : (b.rd32(s.reg) & ~s.change) | s.set); };
    if (s.steered) {
        Steered all(bus);
        write(all);
    } else {
        write(bus);
    }
}

const char *name(uint32_t action) {
    switch (action) {
    case 0x1008: return "a job was stopped and its context reset";
    case 0x1009: return "an engine could not be reset";
    case 0x6000: return "a job used an address that isn't mapped";
    case 0x6002: return "page fault";
    case 0x8004: return "the GuC crashed";
    case 0x8005: return "exception in the GuC";
    default: return nullptr;
    }
}

// instructions/xe_mi_commands.h, xe_gpu_commands.h
constexpr uint32_t MI_ARB_CHECK = 0x5 << 23, MI_ARB_ON_OFF = 0x8 << 23, MI_BATCH_BUFFER_END = 0xa << 23, MI_STORE_DATA_IMM = 0x20 << 23;
constexpr uint32_t MI_LOAD_REGISTER_IMM = 0x22 << 23, MI_FLUSH_DW = 0x26 << 23, MI_BATCH_BUFFER_START = 0x31 << 23;

// reg_offsets for Xe2: what a context keeps of an engine's registers, as the list of writes that the engine replays
void registers(std::vector<uint32_t> &image, const Engine &e) {
    size_t at = 1;
    const auto list = [&](std::initializer_list<uint32_t> offsets, bool posted) {
        image[at++] = MI_LOAD_REGISTER_IMM | 1 << 19 | (posted ? 1 << 12 : 0) | (uint32_t(offsets.size()) * 2 - 1);
        for (const uint32_t o : offsets) image[at] = e.base + o, at += 2;
    };
    list({0x244, 0x034, 0x030, 0x038, 0x03c, 0x168, 0x140, 0x110, 0x1c0, 0x1c4, 0x1c8, 0x180, 0x2b4, 0x120, 0x124}, true);
    at++;
    list({0x3a8, 0x3ac, 0x108, 0x284, 0x280, 0x27c, 0x278, 0x274, 0x270}, true);
    if (e.kind == kRender) {
        at += 2;
        list({0x5a8, 0x5ac}, true);
        at += 6;
        list({0x0c8}, false);
    } else if (e.kind == kCopy) {
        at += 13;
        list({0x200, 0x204}, true);
    }
    image[at] = MI_BATCH_BUFFER_END | 1;
}
constexpr uint32_t CTX_CONTEXT_CONTROL = 0x03, CTX_RING_TAIL = 0x07, CTX_RING_START = 0x09, CTX_RING_CTL = 0x0b, CTX_ASID = 0x2f;
constexpr uint32_t CTX_PDP0_UDW = 0x31, CTX_PDP0_LDW = 0x33, CTX_MI_MODE = 0x71;

constexpr uint32_t kRing = WF_XE_RING_BYTES, kDone = 512, kStarted = 520; // the last two in the context's first page
} // namespace

// ---- the GuC ----

void Guc::reset_all() { // do_gt_reset: all engines and the GuC, not the card
    bus_.wr32(GDRST, GRDOM_FULL);
    if (!wait(bus_, 5000, [&] { return !(bus_.rd32(GDRST) & GRDOM_FULL); })) fail("the reset of the graphics part doesn't end");
}

void Guc::work_tables(Tables &t) { // xe_guc_ads_populate
    // engine_infos, read_compute_fuses_from_reg
    engines_.clear();
    computeMask_ = video_ ? 0 : bus_.rd32(XEHP_FUSE4) >> 16 & 0xf;
    if (video_) {
        static constexpr const char *decode[] = {"video 0", "video 1", "video 2", "video 3", "video 4", "video 5", "video 6", "video 7"};
        static constexpr const char *enhance[] = {"video enhancement 0", "video enhancement 1", "video enhancement 2", "video enhancement 3"};
        const uint32_t there = bus_.rd32(GT_VEBOX_VDBOX_DISABLE);
        for (uint32_t i = 0, n = 0; i < 8; i++)
            if (there >> i & 1) engines_.push_back({decode[i], kVideo, i, n++, 0x1c0000 + i / 2 * 0x10000 + i % 2 * 0x4000, 2});
        for (uint32_t i = 0, n = 0; i < 4; i++)
            if (there >> (16 + i) & 1) engines_.push_back({enhance[i], kEnhance, i, n++, 0x1c8000 + i * 0x10000, 2});
        if (engines_.empty() || engines_[0].kind != kVideo) fail("the card has no video engine (0x%08x)", there);
    } else engines_ = {{"render", kRender, 0, 0, 0x2000, 4}, {"copy 0", kCopy, 0, 0, 0x22000, 2}, {"copy 8", kCopy, 8, 1, 0x3ee000, 2}};
    constexpr uint32_t bases[] = {0x1a000, 0x1c000, 0x1e000, 0x26000};
    static constexpr const char *names[] = {"compute 0", "compute 1", "compute 2", "compute 3"};
    uint32_t logical = 0;
    for (uint32_t i = 0; i < 4; i++)
        if (computeMask_ >> i & 1) engines_.push_back({names[i], kCompute, i, logical++, bases[i], 3});

    const uint32_t extra = ggtt() + extra_;
    uint32_t at = extra_ + kRegisters, golden = extra + kGolden;
    for (const Engine &e : engines_) {
        t.system.enabled[e.kind] |= 1u << e.instance;
        t.system.engines[e.kind][e.logical] = uint8_t(e.instance);
        if (!t.ads.goldenContext[e.kind]) { // empty: the GuC needs it only after it stopped a job. Less the first page and the registers
            t.ads.goldenContext[e.kind] = golden;
            t.ads.engineStateSize[e.kind] = e.pages * kPage - kPage - 96 * 4;
            golden += e.pages * kPage;
        }
        // guc_mmio_regset_write: what the GuC puts back when it resets an engine
        auto list = settings(e, first_, logical);
        std::erase_if(list, [&](const Setting &s) { return s.reg == e.base + 0x3f1c || s.reg == e.base + 0x3f08; }); // gt_was: not for the GuC, which refuses them
        for (const uint32_t r : {RING_MODE, RING_HWS_PGA, RING_IMR}) list.push_back({e.base + r, 0, 0, r == RING_MODE, false});
        if (e.kind == kRender) {
            list.push_back({RCU_MODE, 0, 0, true, false});
            if (logical > 1) list.push_back({CCS_MODE, 0, 0, true, false});
        }
        t.ads.registers[e.kind][e.instance] = {ggtt() + at, uint16_t(list.size()), 0};
        for (const Setting &s : list) { // guc_mmio_reg. Core 0 stands for all: group and instance are 0
            const uint32_t entry[4] = {s.reg, 0, uint32_t(s.masked) | uint32_t(s.steered) << 1, 0};
            put(at, entry, sizeof entry);
            at += sizeof entry;
        }
    }
    for (auto &kinds : {t.ads.captureInstance, t.ads.captureClass})
        for (int i = 0; i < 2; i++)
            for (int k = 0; k < 6; k++) kinds[i][k] = extra + kNoCapture; // nothing to record after a hang
    for (uint32_t &g : t.ads.captureGlobal) g = extra + kNoCapture;

    std::vector<uint32_t> keys; // guc_waklv_init
    if (first_ && !video_) keys = {0x9005u << 16, 0x9007u << 16};
    if (!video_) keys.push_back(0x9009u << 16); // GUC_WORKAROUND_KLV_ID_BACK_TO_BACK_RCS_ENGINE_RESET
    keys.push_back(0x900bu << 16); // GUC_WA_KLV_RESET_BB_STACK_PTR_ON_VF_SWITCH
    put(extra_ + kWorkarounds, keys.data(), keys.size() * 4);
    t.ads.workaroundsLow = extra + kWorkarounds;
    t.ads.workaroundsSize = uint32_t(keys.size()) * 4;

    t.faults.timeout = ~0ull; // guc_um_init_params
    for (uint32_t i = 0; i < 3; i++) {
        t.faults.queues[i].vram = vram() + extra_ + kFaults + i * kFaultBytes;
        t.faults.queues[i].ggtt = extra + kFaults + i * kFaultBytes;
        t.faults.queues[i].size = kFaultBytes;
    }
    t.ads.faultQueues = ggtt() + tables_ + uint32_t(offsetof(Tables, faults));
    taken_ = pool_;
}

void Guc::work_engines() { // xe_reg_sr_apply_mmio, xe_hw_engine_enable_ring
    if (video_)
        for (const Setting &s : kVideoPart) apply(bus_, s);
    else
        for (const Setting &s : kGraphics) apply(bus_, s);
    if (first_ && !video_) apply(bus_, kGraphicsFirst);
    for (const Engine &e : engines_) {
        if (e.kind == kCompute) bus_.wr32(RCU_MODE, 1 << 16 | 1); // RCU_MODE_CCS_ENABLE
        bus_.wr32(e.base + RING_HWSTAM, ~0u);
        bus_.wr32(e.base + RING_HWS_PGA, ggtt() + take(kPage));
        bus_.wr32(e.base + RING_MODE, 1 << 19 | 1 << 3); // GFX_DISABLE_LEGACY_MODE
        bus_.wr32(e.base + RING_MI_MODE, STOP_RING << 16);
        bus_.rd32(e.base + RING_MI_MODE);
    }
}

void Guc::work_settings() { // do_gt_restart, __xe_gt_apply_ccs_mode
    const uint32_t count = uint32_t(std::popcount(computeMask_));
    for (const Engine &e : engines_)
        for (const Setting &s : settings(e, first_, count)) apply(bus_, s);
    if (count < 2) return;
    uint32_t mode = 0xfff; // all slices of cores to the first compute engine
    for (uint32_t i = 0; i < 4; i++)
        if (computeMask_ >> i & 1) mode = (mode & ~(7u << i * 3)) | uint32_t(std::countr_zero(computeMask_)) << i * 3;
    bus_.wr32(CCS_MODE, 0xfffu << 16 | mode);
}

void Guc::work_connect() { // xe_guc_ct_enable, xe_guc_self_cfg
    sendTail_ = receiveHead_ = fence_ = 0;
    const uint32_t extra = ggtt() + extra_;
    const auto tell = [&](uint32_t key, uint32_t words, uint32_t value) {
        if (ask({0x508, key << 16 | words, value, 0}) != 1) fail("the GuC doesn't take setting 0x%x", key);
    };
    tell(0x903, 2, extra + kSendState);
    tell(0x902, 2, extra + kSend);
    tell(0x904, 1, kSendBytes);
    tell(0x906, 2, extra + kReceiveState);
    tell(0x905, 2, extra + kReceive);
    tell(0x907, 1, kReceiveBytes);
    if (const uint32_t r = ask({0x4509, 1})) fail("the GuC doesn't open its queues (0x%x)", r);
    connected_ = true;
}

uint32_t Guc::take(uint32_t bytes, uint32_t alignment) {
    const std::lock_guard lock(takeMutex_);
    const uint32_t at = (taken_ + alignment - 1) & ~(alignment - 1);
    bytes = (bytes + 3) & ~3u;
    if (at + uint64_t(bytes) > size_) fail("no room for another %u bytes", bytes);
    taken_ = at + bytes;
    for (uint32_t i = 0; i < bytes; i += 4) set_word(at + i, 0);
    return at;
}

uint32_t Guc::sender() const { return extra_ + kSendState; }
void Guc::take_back() { sendTail_ = word(extra_ + kSendState + kTail); }

void Guc::tell(const std::vector<uint32_t> &action) { // h2g_write
    if (!connected_) fail("the GuC's queues aren't open");
    constexpr uint32_t room = kSendBytes / 4;
    const uint32_t state = extra_ + kSendState, queue = extra_ + kSend, words = uint32_t(action.size()) + 1;
    const auto space = [&] { // one word stays free
        const uint32_t head = word(state + kHead);
        if (head >= room || word(state + kState)) fail("the GuC's queue is broken (head %u, state 0x%x)", head, word(state + kState));
        return (head + room - sendTail_ - 1) % room;
    };
    const auto await_space = [&](uint32_t n) {
        if (!intel::wait(bus_, 1000000, [&] { return space() >= n; })) fail("the GuC doesn't read its queue");
    };
    if (sendTail_ + words > room) { // zeros to the end, then from the start
        await_space(room - sendTail_);
        for (uint32_t i = sendTail_; i < room; i++) set_word(queue + i * 4, 0);
        sendTail_ = 0;
        set_word(state + kTail, 0);
    }
    await_space(words);
    fence_ = (fence_ + 1) & 0x7fff;
    uint32_t start[WF_XE_MESSAGE_DWORDS];
    wf_xe_message(start, fence_, action[0], uint32_t(action.size()) - 1);
    for (uint32_t i = 0; i < WF_XE_MESSAGE_DWORDS; i++) set_word(queue + (sendTail_ + i) * 4, start[i]);
    for (uint32_t i = 1; i < action.size(); i++) set_word(queue + (sendTail_ + 1 + i) * 4, action[i]);
    word(queue + sendTail_ * 4); // all of it has to be there before the tail moves
    sendTail_ = (sendTail_ + words) % room;
    set_word(state + kTail, sendTail_);
    word(state + kTail);
    bus_.wr32(video_ ? MED_GUC_HOST_INTERRUPT : GUC_HOST_INTERRUPT, 0);
}

std::vector<uint32_t> Guc::message() { // g2h_read. Empty: there is none
    constexpr uint32_t room = kReceiveBytes / 4;
    const uint32_t state = extra_ + kReceiveState, queue = extra_ + kReceive, tail = word(state + kTail);
    if (const uint32_t s = word(state + kState); s || tail >= room) fail("the GuC's answers are broken (tail %u, state 0x%x)", tail, s);
    if (tail == receiveHead_) return {};
    const uint32_t available = (tail + room - receiveHead_) % room, words = word(queue + receiveHead_ * 4) & 0xff;
    if (!words || words + 1 > available) fail("the GuC's answer is cut short (%u of %u words)", available, words + 1);
    std::vector<uint32_t> m(words);
    for (uint32_t i = 0; i < words; i++) m[i] = word(queue + (receiveHead_ + 1 + i) % room * 4);
    receiveHead_ = (receiveHead_ + 1 + words) % room;
    set_word(state + kHead, receiveHead_);
    return m;
}

void Guc::judge(const std::vector<uint32_t> &m) {
    const uint32_t type = m[0] >> 28 & 7, action = m[0] & 0xffff;
    if (type == 6) fail("the GuC refuses a message: error 0x%x, hint 0x%x", action, m[0] >> 16 & 0xfff);
    if (type == 1 && (action == 0x1008 || action == 0x6000) && m.size() > 1 && lost && lost(m[1], name(action))) return;
    if (type == 1 && name(action)) {
        std::string data;
        if (action == 0x6002 && m.size() > 4) { // xe_guc_pagefault_desc
            const auto space = spaces.find(m[2] >> 12);
            char text[160];
            snprintf(text, sizeof text, "%s at 0x%llx in %s %u,", (m[3] & 3) == 0 ? "read" : (m[3] & 3) == 1 ? "write" : "atomic", (unsigned long long)((uint64_t(m[4]) << 32 | m[3]) & ~0xfffull),
                     space == spaces.end() ? "an unknown space" : "the space of context", space == spaces.end() ? m[2] >> 12 : space->second);
            data = std::string(" ") + text;
        }
        for (size_t i = 1; i < m.size(); i++) data += " " + std::to_string(m[i]);
        fail("the GuC reports: %s (0x%x,%s)", name(action), action, data.c_str());
    }
}

void Guc::listen() {
    for (std::vector<uint32_t> m; !(m = message()).empty();) judge(m);
}

std::vector<uint32_t> Guc::hear(uint32_t action, uint32_t id, uint32_t us) {
    std::vector<uint32_t> m;
    const bool heard = intel::wait(bus_, us, [&] {
        while (!(m = message()).empty()) {
            judge(m);
            if ((m[0] >> 28 & 7) == 1 && (m[0] & 0xffff) == action && m.size() > 1 && m[1] == id) return true;
        }
        return false;
    });
    if (!heard) fail("the GuC doesn't send 0x%x for context %u", action, id);
    return m;
}

std::string Guc::describe(const Engine &e) {
    const auto r = [&](uint32_t at) { return bus_.rd32(e.base + at); };
    char text[256];
    snprintf(text, sizeof text, "%s engine: head 0x%x, tail 0x%x, at 0x%x, command 0x%08x, errors 0x%x 0x%x, mode 0x%x", e.name, r(RING_HEAD), r(RING_TAIL),
             r(RING_ACTHD), r(RING_IPEHR), r(RING_EIR), r(RING_ESR), r(RING_MI_MODE));
    return text;
}

// ---- addresses ----

namespace {
constexpr uint64_t kPresent = 1 | 1 << 1, kTable = kPresent | 1 << 3 | 1 << 4; // tables are read uncached: index 3 (pde_encode_pat_index)
constexpr uint64_t kInVram = 1 << 11, kAtomics = 1 << 10 /* XE_USM_PPGTT_PTE_AE */, kLarge = 1 << 7, kAddress = 0xffffffffff000;
}
Space::Space(Guc &guc) : guc_(guc), root_(guc.take(kPage)) {}
uint64_t Space::root() const { return (guc_.vram() + root_) | kTable; }

void Space::map(uint64_t address, uint64_t vram, uint64_t bytes, uint32_t cache) { write(address, vram, bytes, cache, false); }
void Space::write(uint64_t address, uint64_t vram, uint64_t bytes, uint32_t cache, bool again) { // xe_pt.c, xelp_pte_encode_addr
    if ((address | vram | bytes) % kPage || !bytes || cache > 31 || address >> 48 || bytes > (1ull << 48) - address)
        fail("can't map 0x%llx bytes at 0x%llx", (unsigned long long)bytes, (unsigned long long)address);
    const auto entry = [&](uint32_t table, uint64_t index) { return table + uint32_t(index & 511) * 8; };
    for (const uint64_t end = address + bytes; address < end;) {
        const bool large = !again && (address | vram) % (2 << 20) == 0 && end - address >= 2 << 20;
        uint32_t table = root_;
        for (int level = 4; level > int(large); level--) {
            const uint32_t at = entry(table, address >> (12 + 9 * level));
            uint64_t v = uint64_t(guc_.word(at + 4)) << 32 | guc_.word(at);
            if (v && v & kLarge && level == 1) fail("0x%llx is mapped already", (unsigned long long)address);
            if (!v) {
                v = (guc_.vram() + guc_.take(kPage)) | kTable;
                guc_.set_word(at + 4, uint32_t(v >> 32));
                guc_.set_word(at, uint32_t(v));
            }
            table = uint32_t((v & kAddress) - guc_.vram());
        }
        const uint32_t at = entry(table, address >> (large ? 21 : 12));
        if (!again && guc_.word(at)) fail("0x%llx is mapped already", (unsigned long long)address);
        uint64_t v = vram | kPresent | (cache == kHost ? 0 : kInVram | kAtomics) | (cache & 3) << 3 | (large ? kLarge | uint64_t(cache >> 2 & 1) << 12 : uint64_t(cache >> 2 & 1) << 7);
        v |= uint64_t(cache >> 3 & 1) << 62 | uint64_t(cache >> 4) << 61; // XELPG_PPGTT_PTE_PAT3, XE2_PPGTT_PTE_PAT4
        guc_.set_word(at + 4, uint32_t(v >> 32));
        guc_.set_word(at, uint32_t(v));
        const uint64_t step = large ? 2 << 20 : kPage;
        address += step, vram += step;
    }
}

// ---- jobs ----

// Wa_14019789679: the drawing state of a context that never sets it stays as the last context on the engine left it, and that can
// hang it. So each starts with zeros: 3DSTATE commands by their sub-opcode, and how long they are (xe_hpg_svg_state in xe_lrc.c)
std::vector<uint32_t> no_drawing() {
    constexpr struct { uint8_t command, dwords; } kAll[] = {
        {0x15, 11}, {0x19, 11}, {0x1a, 11}, {0x16, 11}, {0x09, 69}, {0x55, 5}, {0x4a, 2}, {0x56, 3}, {0x10, 9}, {0x26, 2}, {0x2b, 2}, {0x58, 3}, // constants, vertices, VS
        {0x1e, 5}, {0x60, 8}, {0x61, 8}, {0x62, 8}, {0x63, 8}, {0x12, 4}, {0x6c, 6}, {0x81, 2}, {0x13, 4}, {0x0f, 2}, {0x21, 2}, {0x50, 5}, {0x6e, 4}, {0x52, 6}, {0x0d, 2}, // streams, raster
        {0x1b, 9}, {0x27, 2}, {0x2c, 2}, {0x59, 3}, {0x7c, 3}, {0x7d, 7}, {0x7e, 10}, {0x80, 3}, {0x1c, 5}, {0x79, 2}, {0x1d, 11}, {0x28, 2}, {0x2d, 2}, {0x5a, 3}, // HS, task, DS
        {0x11, 10}, {0x29, 2}, {0x2e, 2}, {0x5b, 3}, {0x77, 3}, {0x7b, 10}, {0x7f, 3}, {0x7a, 8}, {0x00, 4}}; // GS, mesh, DRAWING_RECTANGLE_FAST
    std::vector<uint32_t> w;
    for (const auto &c : kAll) w.push_back(3u << 29 | 3u << 27 | uint32_t(c.command) << 16 | (c.dwords - 2u)), w.resize(w.size() + c.dwords - 1);
    if (w.size() & 1) w.push_back(0);
    return w;
}

Queue::Queue(Guc &guc, const Engine &engine, uint32_t id, const Space &space) : Queue(guc, engine, id, space, guc.take(kRing), guc.take(engine.pages * kPage)) {}
Queue::Queue(Guc &guc, const Engine &engine, uint32_t id, const Space &space, uint32_t ring, uint32_t context)
    : guc_(guc), engine_(engine), id_(id), ring_(ring), context_(context) { // xe_lrc_init, register_exec_queue
    std::vector<uint32_t> image(kPage / 4);
    registers(image, engine_);
    image[CTX_CONTEXT_CONTROL] = 9 << 16 | 9; // INHIBIT_SYN_CTX_SWITCH, and ENGINE_CTX_RESTORE_INHIBIT as the rest of the context is empty
    image[CTX_RING_START] = guc.ggtt() + ring_;
    image[CTX_RING_CTL] = (kRing - kPage) | 1;
    image[CTX_ASID] = space.number();
    image[CTX_PDP0_UDW] = uint32_t(space.root() >> 32);
    image[CTX_PDP0_LDW] = uint32_t(space.root());
    image[CTX_MI_MODE] = STOP_RING << 16;
    for (uint32_t i = 0; i < image.size(); i++) guc_.set_word(context_ + kPage + i * 4, image[i]);
    emit({MI_ARB_ON_OFF | 1, 0});
    // CS_CHICKEN1: another context waits for whole threadgroups. As it starts, threads stop halfway, which needs memory for what they
    // hold that nobody sets up. Mesa does the same for its own (init_common_queue_state), and Metal's jobs have no such first commands
    if (engine_.kind == kRender || engine_.kind == kCompute) set_registers({{engine_.base + 0x580, 6 << 16 | 2}});
    if (engine_.kind == kRender) emit(no_drawing());
    guc_.spaces[space.number()] = id_;

    const uint32_t descriptor = (guc.ggtt() + context_) | 1 | 3 << 3 | 1 << 8; // LRC_VALID, LRC_LEGACY_64B_CONTEXT, LRC_PRIVILEGE: uses the space
    guc_.tell({0x4502, 1, id_, engine_.kind, 1u << engine_.logical, 0, 0, 0, 0, 0, descriptor, 0});
    // init_policies: priority normal, 1 ms at a time, 640 ms to give way, the high clock for short jobs (SLPC_CTX_FREQ_REQ_IS_COMPUTE)
    guc_.tell({0x100b, id_, 0x2003u << 16 | 1, 2, 0x2001u << 16 | 1, 1000, 0x2002u << 16 | 1, 640000, 0x2005u << 16 | 1, 1u << 28});
}

Queue::~Queue() {
    try {
        if (enabled_) {
            guc_.tell({0x1001, id_, 0});
            guc_.hear(0x1002, id_, 1000000);
        }
        guc_.tell({0x4503, id_});
        guc_.hear(0x4600, id_, 1000000);
    } catch (const Error &) {} // after an error only a new start of the GuC helps
}

void Queue::set_registers(const std::vector<std::array<uint32_t, 2>> &all) {
    std::vector<uint32_t> w = {MI_LOAD_REGISTER_IMM | uint32_t(all.size() * 2 - 1)};
    for (const auto &[at, value] : all) w.push_back(at), w.push_back(value);
    if (w.size() & 1) w.push_back(0);
    emit(w);
}

void Queue::emit(const std::vector<uint32_t> &words) {
    const uint32_t bytes = uint32_t(words.size()) * 4;
    if (tail_ + bytes > kRing) { // no commands, which are zeros, to the end
        for (; tail_ < kRing; tail_ += 4) guc_.set_word(ring_ + tail_, 0);
        tail_ = 0;
    }
    for (const uint32_t w : words) guc_.set_word(ring_ + tail_, w), tail_ += 4;
    tail_ %= kRing;
}

void Queue::submit(uint64_t batch) {
    if (count_ - guc_.word(context_ + kDone) >= 64) fail("too many jobs at once"); // of at most 256 bytes each
    const uint32_t done = guc_.ggtt() + context_ + kDone, started = guc_.ggtt() + context_ + kStarted, n = ++count_;
    std::vector<uint32_t> w;
    const auto add = [&](std::initializer_list<uint32_t> more) { w.insert(w.end(), more); };
    const uint32_t low = uint32_t(batch), high = uint32_t(batch >> 32);
    if (engine_.kind != kRender && engine_.kind != kCompute) { // __emit_job_gen12_copy, _video
        add({MI_ARB_CHECK | 1 << 8 | 1});
        add({MI_FLUSH_DW | 1 << 18 | 1 << 14 | 2, started | 1 << 2, 0, n}); // MI_INVALIDATE_TLB
        add({MI_ARB_CHECK | 1 << 8});
        add({MI_BATCH_BUFFER_START | 1 << 8 | 1, low, high});
        add({MI_FLUSH_DW | 1 << 14 | 2, done | 1 << 2, 0, n});
    } else { // __emit_job_gen12_render_compute
        w.resize(WF_XE_JOB_DWORDS);
        w.resize(wf_xe_job(w.data(), engine_.kind == kCompute, 1, batch, started, done, n));
    }
    if (w.size() % 2) w.push_back(0); // the tail is in 8 bytes
    emit(w);
    guc_.word(ring_);
    guc_.set_word(context_ + kPage + CTX_RING_TAIL * 4, tail_);
    guc_.word(context_ + kPage + CTX_RING_TAIL * 4);
    if (other_) {
        if (!enabled_) fail("the queue has to run before others talk to the GuC");
        other_(id_);
    } else if (enabled_) {
        guc_.tell({0x1000, id_});
    } else {
        enabled_ = true;
        guc_.tell({0x1001, id_, 1});
        guc_.hear(0x1002, id_, 1000000);
    }
}

Queue::Place Queue::hand_over() {
    if (!enabled_ || !done()) fail("the queue isn't ready for others");
    constexpr uint32_t slot = WF_XE_JOB_DWORDS * 4;
    for (; tail_ % slot; tail_ += 4) guc_.set_word(ring_ + tail_, 0); // these do nothing, and the card runs them before the next job
    tail_ %= kRing;
    return {ring_, context_ + kPage + CTX_RING_TAIL * 4, tail_ / 4, id_};
}
void Queue::take_back() { tail_ = guc_.word(context_ + kPage + CTX_RING_TAIL * 4); }

bool Queue::done() {
    if (!other_) guc_.listen(); // who talks to it also hears it
    return guc_.word(context_ + kDone) == count_;
}

void Queue::wait(uint32_t us) {
    try {
        if (intel::wait(guc_.bus(), us, [&] { return done(); })) return;
        fail("job %u of %u isn't done", guc_.word(context_ + kDone) + 1, count_);
    } catch (const Error &e) {
        fail("%s. Started %u, done %u of %u. %s", e.what(), guc_.word(context_ + kStarted), guc_.word(context_ + kDone), count_, guc_.describe(engine_).c_str());
    }
}

// ---- clocks ----

constexpr uint32_t MTL_RP_STATE_CAP = 0x138000, MTL_MEDIAP_STATE_CAP = 0x138020, MTL_MIRROR_TARGET_WP1 = 0xc60;
static uint32_t megahertz(uint32_t ratio) { return (ratio * 50 + 1) / 3; } // decode_freq

uint32_t Clocks::now(Bus &bus) { return megahertz(bus.rd32(MTL_MIRROR_TARGET_WP1) & 0x1ff); }

Clocks::Clocks(Guc &guc) { // xe_guc_pc_start
    constexpr uint32_t kBytes = 8192, kState = 4, kFrequencies = 132; // slpc_shared_data
    constexpr uint32_t kReset = 0, kQuery = 5, kSet = 6, kMinimum = 6, kMaximum = 7, kStrategies = 26, kIgnoreEfficient = 28;
    const uint32_t fused = guc.bus().rd32(guc.video() ? MTL_MEDIAP_STATE_CAP : MTL_RP_STATE_CAP), shared = guc.take(kBytes);
    const uint32_t most = megahertz(fused & 0x1ff), least = megahertz(fused >> 16 & 0x1ff);
    if (!least || least > most) fail("the card's clocks make no sense: %u to %u MHz", least, most);
    const auto event = [&](uint32_t id, uint32_t a, uint32_t b) { guc.tell({0x3003, id << 8 | 2, a, b}); };
    const auto until = [&](const char *what, const auto &ready) {
        if (!intel::wait(guc.bus(), 1000000, [&] {
                guc.listen();
                return ready();
            }))
            fail("the GuC doesn't %s (state %u)", what, guc.word(shared + kState));
    };
    guc.set_word(shared, kBytes);
    guc.word(shared);
    event(kReset, guc.ggtt() + shared, 0);
    until("control the clocks", [&] { return guc.word(shared + kState) == 3; });
    event(kQuery, guc.ggtt() + shared, 0);
    until("say its clocks", [&] { return guc.word(shared + kFrequencies) & 0xff; });
    const uint32_t is = guc.word(shared + kFrequencies);
    lowest = megahertz(is >> 8 & 0xff), highest = megahertz(is & 0xff);
    if (highest > most) event(kSet, kMaximum, highest = most); // more would be overclocking
    const uint32_t low = std::min(std::max(lowest, 1200u), most); // Wa_14022085890. Linux 7.0 does it on the B70 too
    if (low != lowest) {
        event(kSet, kIgnoreEfficient, 1);
        event(kSet, kMinimum, lowest = low);
    }
    if (const char *floor = getenv("WINDFALL_CLOCK_FLOOR")) { // MHz, to measure with
        event(kSet, kIgnoreEfficient, 1);
        event(kSet, kMinimum, lowest = std::min(std::max<uint32_t>(strtoul(floor, nullptr, 10), lowest), highest));
    }
    event(kSet, kStrategies, 1); // SLPC_OPTIMIZED_STRATEGY_COMPUTE
}

std::vector<std::string> first_jobs(Guc &guc) {
    constexpr uint64_t kCommands = 0x100000000, kNumbers = 0x200000000, kFrom = 0x300000000, kTo = 0x7f0000000000; // any will do
    constexpr uint32_t kBytes = 1 << 20, kPitch = 4096;
    constexpr uint32_t XY_FAST_COPY_BLT = 2u << 29 | 0x42 << 22, kLinear32 = 3 << 24, kTile4 = 3u << 30, kMocs = 3 << 20;
    Space space(guc);
    const uint32_t commands = guc.take(kPage + Queue::kAhead), numbers = guc.take(kPage), from = guc.take(kBytes), to = guc.take(kBytes);
    space.map(kCommands, guc.vram() + commands, kPage + Queue::kAhead);
    space.map(kNumbers, guc.vram() + numbers, kPage);
    space.map(kFrom, guc.vram() + from, kBytes);
    space.map(kTo, guc.vram() + to, kBytes);
    const auto pattern = [](uint32_t i, uint32_t salt) { return (i + salt) * 0x9e3779b1u; };
    std::vector<std::string> lines;
    for (uint32_t k = 0; k < guc.engines().size(); k++) {
        const Engine &e = guc.engines()[k];
        Queue queue(guc, e, k + 1, space);
        uint64_t first = 0, rest = 0;
        constexpr uint32_t kJobs = 20;
        for (uint32_t job = 0; job < kJobs; job++) {
            const uint32_t slot = (k * kJobs + job) * 4, value = pattern(slot, 7), b = job % 4 * 64;
            const uint64_t address = kNumbers + slot;
            uint32_t at = commands + b;
            for (const uint32_t w : {MI_STORE_DATA_IMM | 2, uint32_t(address), uint32_t(address >> 32), value, MI_BATCH_BUFFER_END, 0u}) guc.set_word(at, w), at += 4;
            const uint64_t begin = guc.bus().now_us();
            queue.submit(kCommands + b);
            queue.wait(2000000);
            (job ? rest : first) += guc.bus().now_us() - begin;
            if (guc.word(numbers + slot) != value) fail("the %s engine wrote 0x%08x instead of 0x%08x", e.name, guc.word(numbers + slot), value);
        }
        std::string line = std::string(e.name) + ": " + std::to_string(kJobs) + " jobs right, the first in " + std::to_string(first) + " us, then " +
                           std::to_string(rest / (kJobs - 1)) + " us each";
        if (e.kind == kCopy) { // emit_copy in xe_migrate.c
            for (uint32_t i = 0; i < kBytes / 4; i++) guc.set_word(from + i * 4, pattern(i, k));
            uint32_t at = commands;
            for (const uint32_t w : {XY_FAST_COPY_BLT | 8, kLinear32 | kPitch | kTile4 | kMocs, 0u, (kBytes / kPitch) << 16 | kPitch / 4, uint32_t(kTo), uint32_t(kTo >> 32), 0u,
                                     kPitch | kMocs, uint32_t(kFrom), uint32_t(kFrom >> 32), MI_BATCH_BUFFER_END, 0u})
                guc.set_word(at, w), at += 4;
            queue.submit(kCommands);
            queue.wait(2000000);
            for (uint32_t i = 0; i < kBytes / 4; i++)
                if (guc.word(to + i * 4) != pattern(i, k)) fail("the %s engine copied 0x%08x instead of 0x%08x at 0x%x", e.name, guc.word(to + i * 4), pattern(i, k), i * 4);
            line += "; 1 MiB copied";
        }
        lines.push_back(line);
    }
    return lines;
}

} // namespace windfall::intel

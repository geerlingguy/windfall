// SPDX-License-Identifier: MIT
// Runs gfx12.cpp against a simulated Navi 48: a register file, 16 GiB of VRAM behind a 256 MiB BAR, and just enough of
// the PSP, SMU, RLC and command processor to answer it. It checks the order of the steps, the addresses and the
// packets; it can't tell whether real hardware agrees. The firmware files are made up.
// Usage: gfx12_sim DIR   (DIR receives the firmware files)
#include "dp_sim.hpp"
#include "desktop.hpp"
#include "displays.hpp"
#include "gfx12.hpp"
#include "stock_mac.hpp"
#include "modes.hpp"
#define VCN5 1
#define VCN2 0
#define NAVI33 0
#include "vcn_sim.hpp"
#include "video_server.hpp"
#include "../video/client.hpp"

#include <algorithm>
#include <bit>
#include <climits>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "asic_reg/dcn/dcn_4_1_0_offset.h"
#include "asic_reg/gc/gc_12_0_0_offset.h"
#include "asic_reg/gc/gc_12_0_0_sh_mask.h"
#include "asic_reg/mmhub/mmhub_4_1_0_offset.h"
#include "asic_reg/mp/mp_14_0_2_offset.h"
#include "asic_reg/nbif/nbif_6_3_1_offset.h"
#include "amdgpu/nvd.h"
#include "amdgpu/psp_gfx_if.h"
#include "pm/swsmu/inc/pmfw_if/smu14_driver_if_v14_0.h"
#include "pm/swsmu/inc/pmfw_if/smu_v14_0_2_ppsmc.h"

extern windfall::amdgpu::VideoBlock *sim_killed;
windfall::amdgpu::VideoBlock *sim_killed; // so that it doesn't count as a leak

namespace {

constexpr uint64_t kBar = 256u << 20, kMem = 16368ull << 20;
constexpr uint64_t kFbMc = 0x8000000000, kFbPa = 0x10000000; // apart, so that mixing them up shows

// Made-up bases, but for NBIO's and the PSP's first ones, which Linux has as constants: the code must use the card's table.
enum { GC, MMHUB, NBIO, MP0, MP1, DMU, VCN, kIps };
struct Block { uint16_t hwid; uint8_t major, minor, rev; std::vector<uint32_t> base; };
const Block kBlocks[kIps] = {
    {11, 12, 0, 1, {0x1270, 0xa100, 0x1c000, 0x2402c00}},
    {34, 4, 1, 0, {0x1a100, 0x2408800}},
    {108, 6, 3, 1, {0, 0x14, 0xd20, 0x10400, 0x241b000}},
    {255, 14, 0, 3, {0x16000, 0xdc0000, 0xe00000, 0xe40000, 0x243fc00}},
    {1, 14, 0, 3, {0x16000, 0xdc0000, 0xe00000, 0xe40000, 0x243fc00}},
    {271, 4, 0, 1, {0x112, 0x1c0, 0x735c0, 0x79100, 0x2403c00}},
    {12, 5, 0, 0, {0x7800, VcnSim::kBase}},
};
#define REG(ip, name) (kBlocks[ip].base[reg##name##_BASE_IDX] + reg##name)
#define DCN41 1
#define NAVI(name) gfx12_##name
#define SCREEN_CALLS kGfx12ScreenCalls

enum Fault { NONE, UNPOSTED, PSP_RUNS, NO_DISCOVERY, OTHER_HUB, REFUSE_DRIVER, REFUSE_FIRMWARE, RLC_STUCK, SHADER_WRONG, NO_FAN,
             REFUSE_POWER, NO_SCPM, OTHER_TABLE, HUGE_RESERVE, WIDE_TABLE, NO_POLL, NO_QUEUES, QUEUE_SHADER, kFaults };
const char *const kFaultNames[] = {"a good card", "a card that is not posted", "a PSP that already runs", "no discovery table",
                                   "an unknown memory hub", "a refused PSP driver", "a refused image",
                                   "an RLC that never finishes", "a shader with one wrong result",
                                   "a fan control that stays off", "a refused start of the SMU's features", "a card that wants its power table from the driver",
                                   "a power table that is too short",
                                   "firmware memory that reaches too low", "a discovery table with 64-bit addresses",
                                   "compute queues that don't poll", "compute queues that never run", "a compute queue that can't run shaders"};
// What the PSP says it took at boot: the end of VRAM, and a piece below that
constexpr uint32_t kReserved = 5u << 20, kReservedMore = 0xa700000;
constexpr uint64_t kReservedMoreAt = 16000ull << 20;
constexpr uint32_t kPfpStart = 0x3000, kMeStart = 0x4000, kMecStart = 0x5000, kStartHi = 5;

struct Card {
    Fault fault = NONE;
    std::vector<uint32_t> vram = std::vector<uint32_t>(kBar / 4, 0xa5a5a5a5);
    std::map<uint64_t, uint32_t> high; // VRAM past the BAR
    std::map<uint32_t, uint32_t> reg;
    std::vector<uint32_t> boot, loaded; // bootloader commands and firmware types, in order
    uint64_t rptr = 0;
    unsigned problems = 0, dispatches = 0, copies = 0;
    bool toc = false, smu = false, autoload = false, regList = false, tables = false, btc = false, powered = false, reset = false;
    uint64_t features = 0, driver = 0, highest = 0;
    uint32_t memory = 0, watts = 0; // the clock it is held at, the power limit
    unsigned asked = 0;             // for the reserved memory
    uint32_t started[3] = {};       // where PFP, ME and MEC begin, latched by a reset

#define CARD_PART
#include "navi_video_sim.inc"
#undef CARD_PART
    Card(const Card &) = delete;
    void power_on(const std::map<uint32_t, uint32_t> &regs, const std::vector<uint32_t> &bar, const std::map<uint64_t, uint32_t> &rest) {
        reg = regs, vram = bar, high = rest;
        boot.clear(), loaded.clear(), rptr = 0, features = driver = 0, dispatches = copies = 0;
        toc = smu = autoload = regList = tables = btc = powered = reset = false;
    }

    void bad(const char *what, uint64_t v) {
        ++problems;
        printf("SIM: %s (0x%llx)\n", what, (unsigned long long)v);
    }
    uint32_t *at(uint64_t mc) { // dword at an MC address; only VRAM exists
        if (mc < kFbMc || mc - kFbMc + 4 > kMem || mc & 3) {
            bad("the card was given an address outside its VRAM", mc);
            static uint32_t sink;
            return &sink;
        }
        return mc - kFbMc < kBar ? &vram[(mc - kFbMc) / 4] : &high[mc - kFbMc];
    }
    // Dword at a GPU address: VMID 0 sees VRAM directly, VMID 1 through one level of 2 MiB pages.
    uint32_t *virt(uint32_t vmid, uint64_t va) {
        if (!vmid) return at(va);
        const uint32_t lo = REG(GC, GCVM_CONTEXT1_PAGE_TABLE_BASE_ADDR_LO32), cntl = reg[REG(GC, GCVM_CONTEXT1_CNTL)];
        const uint64_t table = (uint64_t(reg[lo + 1]) << 32 | reg[lo]) & ~0xfffull;
        if (!(cntl & 1) || va >> 12 > (uint64_t(reg[REG(GC, GCVM_CONTEXT1_PAGE_TABLE_END_ADDR_HI32)]) << 32 |
                                       reg[REG(GC, GCVM_CONTEXT1_PAGE_TABLE_END_ADDR_LO32)]))
            return bad("page fault: no page table here", va), at(kFbMc);
        if ((cntl >> GCVM_CONTEXT1_CNTL__PAGE_TABLE_DEPTH__SHIFT & 3) != 1) bad("wrong page table depth", cntl);
        const uint32_t *e = at(table - kFbPa + kFbMc + (va >> 21) * 8);
        const uint64_t pte = uint64_t(e[1]) << 32 | e[0];
        if ((pte & 0x71) != 0x71 || !(pte >> 63) || (pte >> 48 & 0x7fff)) // MTYPE_NC, and none of GFX11's bits
            return bad("page fault: not a 2 MiB page with all rights", va), at(kFbMc);
        return at((pte & 0xfffffffff000ull) - kFbPa + kFbMc + (va & 0x1fffff));
    }

    void bootloader(uint32_t cmd) {
        const uint64_t buf = uint64_t(reg[REG(MP0, MPASP_SMN_C2PMSG_36)]) << 20;
        boot.push_back(cmd);
        if (cmd == 0x100000) { // long training
            if (buf + (1u << 20) > kMem || buf < kMem - (8u << 20)) bad("training data is not at the end of VRAM", buf);
            high[kMem - 0x8000] = 0x54534942;
        } else {
            const uint32_t *image = at(buf);
            if (image[0] != 0x1a6e0000u + boot.size() - 1) bad("the bootloader got the wrong image", image[0]);
        }
        reg[REG(MP0, MPASP_SMN_C2PMSG_35)] = fault == REFUSE_DRIVER && cmd == 0xb0000 ? 0x80000012 : 0x80000000;
        if (cmd == 0x20000) {
            const std::vector<uint32_t> want{0x100000, 0x80000, 0x10000000, 0x10000, 0xb0000, 0xd0000, 0xc0000, 0xe0000, 0xf0000, 0x20000};
            if (boot != want) bad("bootloader steps out of order", boot.size());
            reg[REG(MP0, MPASP_SMN_C2PMSG_81)] = 0x1234;
            reg[REG(MP0, MPASP_SMN_C2PMSG_64)] = 0x80000000;
        }
    }

    void psp_ring(uint32_t wptr) {
        const uint64_t ring = uint64_t(reg[REG(MP0, MPASP_SMN_C2PMSG_70)]) << 32 | reg[REG(MP0, MPASP_SMN_C2PMSG_69)];
        psp_gfx_rb_frame f;
        memcpy(&f, at(ring + (wptr * 4 + 0x1000 - sizeof f) % 0x1000), sizeof f);
        auto *cmd = reinterpret_cast<psp_gfx_cmd_resp *>(at(uint64_t(f.cmd_buf_addr_hi) << 32 | f.cmd_buf_addr_lo));
        uint32_t status = 0;
        switch (cmd->cmd_id) {
        case GFX_CMD_ID_LOAD_TOC:
            toc = true;
            if (asked != 3) bad("the TOC before the reserved memory is known", asked);
            break;
        case GFX_CMD_ID_SETUP_TMR: bad("this PSP has its trusted memory already", cmd->cmd_id); break;
        case GFX_CMD_ID_FB_FW_RESERV_ADDR:
        case GFX_CMD_ID_FB_FW_RESERV_EXT_ADDR: {
            const bool more = cmd->cmd_id == GFX_CMD_ID_FB_FW_RESERV_EXT_ADDR;
            const uint64_t where = !more ? kMem - kReserved : fault == HUGE_RESERVE ? 300u << 20 : kReservedMoreAt;
            auto &i = cmd->resp.uresp.fw_reserve_info;
            i.reserve_base_address_hi = uint32_t(where >> 32), i.reserve_base_address_lo = uint32_t(where);
            i.reserve_size = more ? kReservedMore : kReserved;
            asked |= more ? 2 : 1;
            break;
        }
        case GFX_CMD_ID_LOAD_IP_FW: {
            const auto &l = cmd->cmd.cmd_load_ip_fw;
            const uint32_t *image = at(uint64_t(l.fw_phy_addr_hi) << 32 | l.fw_phy_addr_lo);
            if (l.fw_type == GFX_FW_TYPE_VCN0_RAM) {
                video.load(image, l.fw_size);
                break;
            }
            if (!toc) bad("firmware loaded before the TOC", l.fw_type);
            if (l.fw_type == GFX_FW_TYPE_SMU) smu = true;
            else if (!smu) bad("the SMU's firmware must be first", l.fw_type);
            const bool stack = l.fw_type >= GFX_FW_TYPE_RS64_PFP_P0_STACK && l.fw_type <= GFX_FW_TYPE_RS64_MEC_P3_STACK;
            const uint32_t same = l.fw_type == GFX_FW_TYPE_CP_MES_KIQ      ? uint32_t(GFX_FW_TYPE_CP_MES)
                                  : l.fw_type == GFX_FW_TYPE_MES_KIQ_STACK ? uint32_t(GFX_FW_TYPE_MES_STACK) // one file, both pipes
                                                                           : uint32_t(l.fw_type);
            if (image[0] != 0x1a6e0000u + (stack ? uint32_t(GFX_FW_TYPE_RS64_PFP_P0_STACK) : same)) bad("an image under another image's type", image[0]);
            if (l.fw_type == GFX_FW_TYPE_VCN) {
                video.firmware = true;
                break;
            }
            if (fault == REFUSE_FIRMWARE && l.fw_type == GFX_FW_TYPE_RS64_ME) status = 0xffff000d;
            if (l.fw_type == GFX_FW_TYPE_REG_LIST) {
                if (!autoload) bad("the register list before the autoload", l.fw_type);
                regList = true;
                break;
            }
            if (l.fw_type == GFX_FW_TYPE_DMUB && (!autoload || features)) bad("the display controller's firmware belongs between the autoload and the SMU's features", features);
            loaded.push_back(l.fw_type);
            break;
        }
        case GFX_CMD_ID_AUTOLOAD_RLC: {
            const std::vector<uint32_t> want{ // AMDGPU_UCODE_ID's order
                GFX_FW_TYPE_SMU, GFX_FW_TYPE_SDMA_UCODE_TH0, GFX_FW_TYPE_RS64_PFP, GFX_FW_TYPE_RS64_ME, GFX_FW_TYPE_RS64_MEC,
                GFX_FW_TYPE_RS64_PFP_P0_STACK, GFX_FW_TYPE_RS64_ME_P0_STACK, GFX_FW_TYPE_RS64_MEC_P0_STACK,
                GFX_FW_TYPE_RS64_MEC_P1_STACK, GFX_FW_TYPE_CP_MES, GFX_FW_TYPE_MES_STACK, GFX_FW_TYPE_CP_MES_KIQ,
                GFX_FW_TYPE_MES_KIQ_STACK, GFX_FW_TYPE_IMU_I, GFX_FW_TYPE_IMU_D, GFX_FW_TYPE_RLC_RESTORE_LIST_GPM_MEM,
                GFX_FW_TYPE_RLC_RESTORE_LIST_SRM_MEM, GFX_FW_TYPE_RLC_IRAM, GFX_FW_TYPE_RLC_DRAM_BOOT, GFX_FW_TYPE_RLC_G};
            if (loaded != want) bad("firmware missing or out of order", loaded.size());
            autoload = true;
            break;
        }
        default: bad("unknown PSP command", cmd->cmd_id);
        }
        cmd->resp.status = status;
        *at(uint64_t(f.fence_addr_hi) << 32 | f.fence_addr_lo) = f.fence_value;
    }

    void dispatch(uint32_t vmid, uint32_t groups, uint32_t initiator) {
        ++dispatches;
        if (!vmid) return bad("a shader in VMID 0", 0);
        const auto sh = [&](uint32_t r) { return reg[r]; };
        const uint64_t code = uint64_t(sh(REG(GC, COMPUTE_PGM_HI))) << 40 | uint64_t(sh(REG(GC, COMPUTE_PGM_LO))) << 8;
        const uint64_t out = uint64_t(sh(REG(GC, COMPUTE_USER_DATA_1))) << 32 | sh(REG(GC, COMPUTE_USER_DATA_0));
        const uint32_t threads = sh(REG(GC, COMPUTE_NUM_THREAD_X));
        uint32_t i = 0;
        while (i < 256 && *virt(vmid, code + i * 4) != 0xbfb00000) ++i; // GFX12's s_endpgm
        if (i == 256) return bad("no GFX12 shader at COMPUTE_PGM", code);
        if (!(initiator & 1) || !(initiator & COMPUTE_DISPATCH_INITIATOR__CS_W32_EN_MASK)) bad("odd dispatch", initiator);
        for (const uint32_t r : {REG(GC, COMPUTE_STATIC_THREAD_MGMT_SE0), REG(GC, COMPUTE_STATIC_THREAD_MGMT_SE1),
                                 REG(GC, COMPUTE_STATIC_THREAD_MGMT_SE2), REG(GC, COMPUTE_STATIC_THREAD_MGMT_SE3)})
            if (!sh(r)) bad("a shader engine may not run the shader", r);
        if (*virt(vmid, code) != 0x84038675) bad("the group's number is in ttmp9 on GFX12", *virt(vmid, code));
        highest = std::max(highest, out + groups * threads * 4 - kFbMc);
        for (i = 0; i < groups * threads; ++i) *virt(vmid, out + i * 4) = 0xc0de0000 | i;
        queueShaders += onQueue;
        if (fault == SHADER_WRONG || (fault == QUEUE_SHADER && onQueue)) *virt(vmid, out + 400) = 0;
    }

    void packets(uint32_t vmid, uint64_t &left, const std::function<uint32_t()> &next) {
        while (left) {
            const uint32_t h = next(), op = h >> 8 & 0xff;
            uint32_t n = (h >> 16 & 0x3fff) + 1;
            if (h >> 30 != 3) return bad("not a type 3 packet", h);
            if (op == PACKET3_NOP && n == 0x4000) continue;
            if (n > left) return bad("a packet runs past the end of its buffer", h);
            std::vector<uint32_t> b(n);
            for (uint32_t &v : b) v = next();
            const auto set = [&](uint32_t base) {
                for (uint32_t i = 1; i < n; ++i) reg[base + (b[0] & 0xffff) + i - 1] = b[i];
            };
            switch (op) {
            case PACKET3_SET_UCONFIG_REG: set(PACKET3_SET_UCONFIG_REG_START); break;
            case PACKET3_SET_SH_REG: set(PACKET3_SET_SH_REG_START); break;
            case PACKET3_SET_CONTEXT_REG: set(PACKET3_SET_CONTEXT_REG_START); break;
            case PACKET3_DISPATCH_DIRECT: dispatch(vmid, b[0] * b[1] * b[2], b[3]); break;
            case PACKET3_RELEASE_MEM:
                if (n != 7) bad("RELEASE_MEM has the wrong length", n);
                else if (b[0] & (PACKET3_RELEASE_MEM_GCR_GLM_WB | PACKET3_RELEASE_MEM_GCR_GLM_INV)) bad("RELEASE_MEM for a cache that GFX12 lacks", b[0]);
                else *virt(vmid, uint64_t(b[3]) << 32 | b[2]) = b[4];
                break;
            case PACKET3_ACQUIRE_MEM:
                if (n != 7) bad("ACQUIRE_MEM has the wrong length", n);
                break;
            case PACKET3_INDIRECT_BUFFER: {
                uint64_t va = uint64_t(b[1]) << 32 | b[0];
                const uint32_t in = b[2] >> 24 & 0xf;
                if (vmid) bad("a command buffer inside a command buffer", va);
                if (onQueue != bool(b[2] & INDIRECT_BUFFER_VALID)) bad("INDIRECT_BUFFER_VALID belongs on compute queues", b[2]);
                uint64_t rest = b[2] & 0xfffff;
                packets(in, rest, [&] { --rest; return *virt(in, (va += 4) - 4); });
                break;
            }
            case PACKET3_EVENT_WRITE: break;
            default: bad("unknown packet", h);
            }
        }
    }

    void clear_state() { // what the RLC reads: a count, then each run's length, first register and values
        const uint64_t list = uint64_t(reg[REG(GC, RLC_CSIB_ADDR_HI)]) << 32 | reg[REG(GC, RLC_CSIB_ADDR_LO)];
        uint32_t i = 1;
        for (uint32_t run = 0; run < *at(list) && i < 1000; ++run) {
            const uint32_t n = *at(list + i * 4), first = *at(list + i * 4 + 4);
            if (first < PACKET3_SET_CONTEXT_REG_START || first + n > PACKET3_SET_CONTEXT_REG_END) bad("not a context register", first);
            i += 2 + n;
        }
        if (i < 2 || i != reg[REG(GC, RLC_CSIB_LENGTH)]) bad("the clear state's length is wrong", i);
    }

    void command_processor(uint32_t wptr) {
        const uint32_t mec = reg[REG(GC, CP_MEC_RS64_CNTL)];
        if (mec & CP_MEC_RS64_CNTL__MEC_HALT_MASK || !(mec & CP_MEC_RS64_CNTL__MEC_PIPE0_ACTIVE_MASK)) return;
        if (!powered || reg[REG(GC, CP_ME_CNTL)] & (CP_ME_CNTL__ME_HALT_MASK | CP_ME_CNTL__PFP_HALT_MASK)) return;
        const uint32_t want[3] = {kStartHi << 30 | kPfpStart >> 2, kStartHi << 30 | kMeStart >> 2, kStartHi << 30 | kMecStart >> 2};
        for (int i = 0; i < 3; ++i)
            if (started[i] != want[i]) return bad("a core of the command processor starts at the wrong address", started[i]);
        if (!(reg[REG(GC, GCVM_CONTEXT0_CNTL)] & 1)) return bad("the ring runs before the memory hub", 0);
        clear_state();
        const uint64_t mqd = uint64_t(reg[REG(GC, CP_GFX_MQD_BASE_ADDR_HI)]) << 32 | reg[REG(GC, CP_GFX_MQD_BASE_ADDR)];
        if (!mqd || mqd & 0xff || *at(mqd)) return bad("the graphics queue has no empty descriptor", mqd);
        const uint64_t ring = (uint64_t(reg[REG(GC, CP_RB0_BASE_HI)]) << 32 | reg[REG(GC, CP_RB0_BASE)]) << 8;
        const uint32_t dwords = 2u << (reg[REG(GC, CP_RB0_CNTL)] & CP_RB0_CNTL__RB_BUFSZ_MASK);
        uint64_t left = wptr - rptr;
        packets(0, left, [&] { --left; return *at(ring + (rptr++ % dwords) * 4); });
    }

    // The compute queues' registers exist once for each queue, behind GRBM_GFX_CNTL.
    struct Queue { std::map<uint32_t, uint32_t> reg; uint64_t rptr = 0; };
    Queue queue[8];
    bool onQueue = false;
    unsigned queueShaders = 0;
    static bool banked(uint32_t r) {
        return (r >= REG(GC, CP_MQD_BASE_ADDR) && r <= REG(GC, CP_HQD_PQ_WPTR_HI)) || r == REG(GC, CP_HQD_ACTIVE);
    }
    Queue *selected() {
        const uint32_t v = reg[REG(GC, GRBM_GFX_CNTL)], me = v >> 2 & 3, pipe = v & 3, q = v >> 8 & 7;
        if (me != 1 || pipe > 1 || q > 3 || v >> 4 & 15) return bad("a compute queue's register without a queue in VMID 0", v), nullptr;
        return &queue[pipe * 4 + q];
    }
    void compute(uint32_t i, uint64_t wptr) {
        Queue &q = queue[i];
        const auto v = [&](uint32_t r) { return q.reg[r]; };
        const auto pair = [&](uint32_t lo) { return uint64_t(q.reg[lo + 1]) << 32 | q.reg[lo]; };
        if (fault == NO_QUEUES || !(v(REG(GC, CP_HQD_ACTIVE)) & 1)) return;
        const uint32_t control = v(REG(GC, CP_HQD_PQ_CONTROL)), dwords = 2u << (control & CP_HQD_PQ_CONTROL__QUEUE_SIZE_MASK);
        const uint64_t mqd = pair(REG(GC, CP_MQD_BASE_ADDR)), ring = pair(REG(GC, CP_HQD_PQ_BASE)) << 8;
        if (dwords != 1024 || !(control >> 30 & 1) || !(control >> 31)) return bad("a compute queue's PQ_CONTROL", control);
        if (*at(mqd) != 0xc0310800 || *at(mqd + 136 * 4) != ring >> 8) return bad("a compute queue without its descriptor", mqd);
        if (!pair(REG(GC, CP_HQD_EOP_BASE_ADDR)) || !(v(REG(GC, CP_HQD_EOP_RPTR)) >> 31)) return bad("a compute queue without an end-of-pipe buffer", i);
        if (v(REG(GC, CP_HQD_VMID))) return bad("a compute queue outside VMID 0", v(REG(GC, CP_HQD_VMID)));
        if (wptr < q.rptr || wptr - q.rptr > dwords) return bad("a compute queue's write pointer", wptr);
        uint64_t left = wptr - q.rptr;
        onQueue = true;
        packets(0, left, [&] { --left; return *at(ring + (q.rptr++ % dwords) * 4); });
        onQueue = false;
        *at(pair(REG(GC, CP_HQD_PQ_RPTR_REPORT_ADDR))) = uint32_t(q.rptr);
    }

    void sdma(uint32_t i, uint32_t bytes) { // sdma_v7_0.c's offsets: 0x600 between the queues, 0x20 for MCU_CNTL
        const auto q = [&](uint32_t r) { return reg[r + 0x600 * i]; };
        if (reg[REG(GC, SDMA0_MCU_CNTL) + 0x20 * i] & 3 || !(q(REG(GC, SDMA0_QUEUE0_RB_CNTL)) & 1)) return;
        const uint64_t ring = (uint64_t(q(REG(GC, SDMA0_QUEUE0_RB_BASE_HI))) << 32 | q(REG(GC, SDMA0_QUEUE0_RB_BASE))) << 8;
        const uint64_t poll = uint64_t(q(REG(GC, SDMA0_QUEUE0_RB_WPTR_POLL_ADDR_HI))) << 32 | q(REG(GC, SDMA0_QUEUE0_RB_WPTR_POLL_ADDR_LO));
        if (!(q(REG(GC, SDMA0_QUEUE0_RB_CNTL)) & SDMA0_QUEUE0_RB_CNTL__MCU_WPTR_POLL_ENABLE_MASK) || *at(poll) != bytes)
            return bad("a copy engine that does not poll its write pointer", *at(poll));
        if ((q(REG(GC, SDMA0_DCC_CNTL)) & 0x1fffe) != 0xaaaa) return bad("a copy engine that takes VRAM for compressed", q(REG(GC, SDMA0_DCC_CNTL)));
        const uint32_t *p = at(ring);
        if (bytes != 64 || p[0] != 2 || p[3] != 7) return bad("not an eight-dword write for the copy engine", p[0]);
        if (p[12] != (5 | 3u << 16)) return bad("not a fence for the copy engine", p[12]);
        for (uint32_t k = 0; k < 8; ++k) *at((uint64_t(p[2]) << 32 | p[1]) + 4 * k) = p[4 + k];
        *at(uint64_t(p[14]) << 32 | p[13]) = p[15];
        ++copies;
    }

#define CARD_PART
#include "navi_display_sim.inc"
#undef CARD_PART

    // On the real card a register of an engine that is off may never answer.
    void check_gfx(uint32_t r) {
        if (!powered && ((r >= kBlocks[GC].base[0] && r < 0x3200) || (r >= kBlocks[GC].base[1] && r < 0x10000)))
            bad("a graphics register before the graphics engine runs", r);
    }
    uint32_t rd(uint32_t r) {
        check_gfx(r), video.check(r);
        if (r == 1) { // MM_DATA
            const uint64_t off = uint64_t(reg[6]) << 31 | (reg[0] & 0x7fffffff);
            if (!(reg[0] >> 31)) bad("MM_INDEX without its VRAM bit", reg[0]);
            return off < kBar ? vram[off / 4] : high.count(off) ? high[off] : 0;
        }
        if (r == aux().data) return dp.readData();
        if (r == REG(DMU, AZF0ENDPOINT0_AZALIA_F0_CODEC_ENDPOINT_DATA)) return sound[reg[REG(DMU, AZF0ENDPOINT0_AZALIA_F0_CODEC_ENDPOINT_INDEX)]];
        if (r == REG(DMU, DC_I2C_DATA)) return i2cAt < i2c.size() ? uint32_t(i2c[i2cAt++]) << 8 : 0;
        if (r == REG(NBIO, BIF_BX_PF0_RSMU_DATA)) return reg[REG(NBIO, BIF_BX_PF0_RSMU_INDEX)] == (0x03b00000 | 0x3010024) ? smu : 0;
        if (banked(r)) {
            Queue *q = selected();
            return q ? q->reg[r] : 0;
        }
        return reg[r];
    }
    void wr(uint32_t r, uint32_t v) {
        check_gfx(r);
        if (banked(r)) {
            Queue *q = selected();
            if (!q) return;
            q->reg[r] = v;
            if (r == REG(GC, CP_HQD_PQ_RPTR)) q->rptr = v;
            if (r == REG(GC, CP_HQD_DEQUEUE_REQUEST) && v) q->reg[REG(GC, CP_HQD_ACTIVE)] = 0;
            if (r == REG(GC, CP_HQD_PQ_WPTR_HI)) compute(uint32_t(q - queue), uint64_t(v) << 32 | q->reg[REG(GC, CP_HQD_PQ_WPTR_LO)]);
            return;
        }
        if (r == REG(GC, CP_PQ_WPTR_POLL_CNTL1) && fault != NO_POLL)
            for (uint32_t i = 0; i < 8; ++i)
                if (v >> i & 1) {
                    const uint64_t from = uint64_t(queue[i].reg[REG(GC, CP_HQD_PQ_WPTR_POLL_ADDR_HI)]) << 32 | queue[i].reg[REG(GC, CP_HQD_PQ_WPTR_POLL_ADDR)];
                    compute(i, uint64_t(*at(from + 4)) << 32 | *at(from));
                }
        const uint32_t before = reg[r];
        reg[r] = v;
        video.write(r, before, v);
        display_engine(r, v);
        const uint32_t gcEng = regGCVM_INVALIDATE_ENG1_REQ - regGCVM_INVALIDATE_ENG0_REQ;
        const uint32_t mmEng = regMMVM_INVALIDATE_ENG1_REQ - regMMVM_INVALIDATE_ENG0_REQ;
        if (r == REG(GC, GCVM_INVALIDATE_ENG0_REQ) + 17 * gcEng) reg[REG(GC, GCVM_INVALIDATE_ENG0_ACK) + 17 * gcEng] = 1;
        if (r == REG(MMHUB, MMVM_INVALIDATE_ENG0_REQ) + 17 * mmEng) reg[REG(MMHUB, MMVM_INVALIDATE_ENG0_ACK) + 17 * mmEng] = 1;
        if (r == REG(MP0, MPASP_SMN_C2PMSG_35)) bootloader(v);
        if (r == REG(MP0, MPASP_SMN_C2PMSG_64)) reg[r] = 0x80000000;
        if (r == REG(MP0, MPASP_SMN_C2PMSG_67)) psp_ring(v);
        if (r == REG(MP1, MP1_SMN_C2PMSG_66))
            reg[REG(MP1, MP1_SMN_C2PMSG_90)] = smu_message(v, reg[REG(MP1, MP1_SMN_C2PMSG_82)], reg[REG(MP1, MP1_SMN_C2PMSG_82)]);
        if (r == REG(MP1, MP1_SMN_C2PMSG_75)) {
            if (v != 2 || !smu) bad("not the reset message", v);
            reset = true, reg[REG(MP1, MP1_SMN_C2PMSG_54)] = PPSMC_Result_OK;
        }
        if (r == REG(GC, CP_ME_CNTL)) {
            if (v & CP_ME_CNTL__PFP_PIPE0_RESET_MASK) started[0] = reg[REG(GC, CP_PFP_PRGRM_CNTR_START)];
            if (v & CP_ME_CNTL__ME_PIPE0_RESET_MASK) started[1] = reg[REG(GC, CP_ME_PRGRM_CNTR_START)];
        }
        if (r == REG(GC, CP_MEC_RS64_CNTL) && v & CP_MEC_RS64_CNTL__MEC_PIPE0_RESET_MASK)
            started[2] = reg[REG(GC, CP_MEC_RS64_PRGRM_CNTR_START)];
        if (r == REG(GC, CP_RB0_WPTR) && v) command_processor(v);
        for (uint32_t i = 0; i < 2; ++i)
            if (r == REG(GC, SDMA0_QUEUE0_RB_WPTR) + 0x600 * i && v) sdma(i, v);
        if (r == REG(GC, RLC_SAFE_MODE) && v == 3) reg[r] = 2;
        if (r == REG(GC, RLC_CGCG_CGLS_CTRL) && v & 3 && !(copies == 2)) bad("clock gating before the copy engines run", v);
    }

    uint32_t smu_message(uint32_t msg, uint32_t arg, uint32_t &answer) { // smu_v14_0_2_ppt.c's side of it
        if (!smu) return PPSMC_Result_Failed;
        const auto half = [arg](uint64_t &v, bool high) { v = high ? (v & 0xffffffff) | uint64_t(arg) << 32 : v >> 32 << 32 | arg; };
        switch (msg) {
        case PPSMC_MSG_GetSmuVersion: answer = 0x00505500; break;
        case PPSMC_MSG_GetDriverIfVersion: answer = 0x2e; break;
        case PPSMC_MSG_SetDriverDramAddrHigh: half(driver, true); break;
        case PPSMC_MSG_SetDriverDramAddrLow: half(driver, false); break;
        case PPSMC_MSG_SetToolsDramAddrHigh: case PPSMC_MSG_SetToolsDramAddrLow: tables = true; break;
        case PPSMC_MSG_TransferTableSmu2Dram: {
            uint32_t *to = at(driver);
            if (arg == TABLE_COMBO_PPTABLE) {
                memset(to, 0, 1344 + sizeof(PPTable_t));
                to[0] = uint32_t(1344 + sizeof(PPTable_t)) + (fault == OTHER_TABLE ? -4 : 16);
                auto *t = reinterpret_cast<PPTable_t *>(to + 1344 / 4);
                t->CustomSkuTable.SocketPowerLimitAc[0] = 190;
            } else if (arg == TABLE_SMU_METRICS) {
                auto *m = reinterpret_cast<SmuMetricsExternal_t *>(to);
                memset(m, 0, sizeof *m);
                m->SmuMetrics.CurrClock[PPCLK_GFXCLK] = 2400, m->SmuMetrics.AverageSocketPower = 150;
            } else bad("a table the SMU does not have", arg);
            break;
        }
        case PPSMC_MSG_RunDcBtc: btc = true; break;
        case PPSMC_MSG_EnableAllSmuFeatures:
            if (!btc || !tables) bad("features before calibration or the tables' address", btc);
            if (fault == REFUSE_POWER) return PPSMC_Result_Failed;
            features = ~0ull;
            if (fault == NO_FAN) features &= ~(1ull << FEATURE_FAN_CONTROL_BIT);
            powered = true; // the graphics engine gets its power only now
            reg[REG(GC, SDMA0_MCU_CNTL)] = reg[REG(GC, SDMA1_MCU_CNTL)] = 3;
            reg[REG(GC, SDMA0_DCC_CNTL)] = reg[REG(GC, SDMA1_DCC_CNTL)] = 0x1fffe; // made up, to see it cleared
            if (autoload && fault != RLC_STUCK) reg[REG(GC, RLC_RLCS_BOOTLOAD_STATUS)] = RLC_RLCS_BOOTLOAD_STATUS__BOOTLOAD_COMPLETE_MASK;
            break;
        case PPSMC_MSG_DisableAllSmuFeatures: features = 0; break;
        case PPSMC_MSG_GetRunningSmuFeaturesLow: answer = uint32_t(features); break;
        case PPSMC_MSG_GetRunningSmuFeaturesHigh: answer = uint32_t(features >> 32); break;
        case PPSMC_MSG_GetMinDpmFreq: answer = arg >> 16 == PPCLK_UCLK ? 96 : 500; break;
        case PPSMC_MSG_GetMaxDpmFreq: answer = arg >> 16 == PPCLK_UCLK ? 1124 : 2600; break;
        case PPSMC_MSG_SetHardMinByFreq:
            if (arg >> 16 != PPCLK_UCLK || !(features >> FEATURE_DPM_UCLK_BIT & 1)) return PPSMC_Result_Failed;
            memory = arg & 0xffff;
            break;
        case PPSMC_MSG_SetSoftMaxByFreq:
            if (arg != (uint32_t(PPCLK_GFXCLK) << 16 | 2000) && arg != (uint32_t(PPCLK_GFXCLK) << 16 | 500)) bad("odd clock limit", arg);
            break;
        case PPSMC_MSG_PowerUpVcn: video.power(true, arg); break;
        case PPSMC_MSG_PowerDownVcn: video.power(false, arg); break;
        case PPSMC_MSG_SetPptLimit: watts = arg; break;
        default: bad("unknown SMU message", msg); return PPSMC_Result_UnknownCmd;
        }
        return PPSMC_Result_OK;
    }

    void put_discovery() {
        std::vector<uint8_t> t(10240);
        const auto p16 = [&](size_t o, uint32_t v) { t[o] = uint8_t(v), t[o + 1] = uint8_t(v >> 8); };
        const auto p32 = [&](size_t o, uint32_t v) { p16(o, v & 0xffff), p16(o + 2, v >> 16); };
        const uint32_t ip = 64, die = ip + 80;
        p32(0, 0x28211407), p16(12, ip);
        p32(ip, 0x53445049), p16(ip + 4, fault == WIDE_TABLE ? 4 : 3), t[ip + 78] = fault == WIDE_TABLE, p16(ip + 12, 1), p16(ip + 16, die);
        p16(die + 2, kIps + 16);
        uint32_t o = die + 4;
        for (const Block &b : kBlocks) {
            const uint8_t rev = fault == OTHER_HUB && b.hwid == 34 ? 2 : b.rev;
            p16(o, b.hwid), t[o + 3] = uint8_t(b.base.size()), t[o + 4] = b.major, t[o + 5] = b.minor, t[o + 6] = rev;
            const uint32_t wide = fault == WIDE_TABLE ? 8 : 4;
            for (size_t k = 0; k < b.base.size(); ++k) p32(o + 8 + wide * k, b.base[k]);
            o += 8 + wide * uint32_t(b.base.size());
        }
        for (uint32_t i = 0; i < 16; ++i, o += 8) p16(o, 150), t[o + 2] = uint8_t(i), t[o + 4] = 8; // memory controllers
        p16(20, o);
        p32(o, 0x4347), p16(o + 4, 1), p16(o + 6, 2);
        const uint32_t gc[] = {4, 4, 0, 4}; // four engines of eight WGPs; the rest is left out
        for (uint32_t i = 0; i < 4; ++i) p32(o + 12 + 4 * i, gc[i]);
        p32(o + 12 + 4 * 16, 2);
        const uint32_t caches[] = {32, 1, 32, 16, 1, 256, 8192}; // KiB where they are sizes
        for (uint32_t i = 0; i < 7; ++i) p32(o + 12 + 4 * (23 + i), caches[i]);
        o += 12 + 30 * 4;
        p16(44, o);
        p32(o, 0x4c4c414d), p16(o + 4, 1), p32(o + 12, 0x400000);
        o += 48;
        p16(10, o);
        uint32_t sum = 0;
        for (uint32_t i = 10; i < o; ++i) sum += t[i];
        p16(8, sum & 0xffff);
        for (size_t i = 0; i < t.size(); i += 4) memcpy(&high[kMem - 0x10000 + i], &t[i], 4);
    }
    explicit Card(Fault f) : fault(f) {
        reg[0xde3] = f == UNPOSTED ? 0 : uint32_t(kMem >> 20);
        reg[REG(MMHUB, MMMC_VM_FB_LOCATION_BASE)] = uint32_t(kFbMc >> 24);
        reg[REG(MMHUB, MMMC_VM_FB_OFFSET)] = uint32_t(kFbPa >> 24);
        reg[REG(GC, CP_ME_CNTL)] = CP_ME_CNTL__ME_HALT_MASK | CP_ME_CNTL__PFP_HALT_MASK;
        reg[REG(GC, CP_MEC_RS64_CNTL)] = CP_MEC_RS64_CNTL__MEC_HALT_MASK;
        reg[REG(MP0, MPASP_SMN_C2PMSG_33)] = reg[REG(MP0, MPASP_SMN_C2PMSG_35)] = 0x80000000;
        reg[REG(DMU, HPD3_DC_HPD_INT_STATUS)] = 0x12; reg[REG(DMU, VPG3_VPG_MEM_PWR)] = 0x200;
        reg[REG(DMU, DMCUB_CNTL2)] = 1, reg[REG(DMU, DCHUBBUB_GLOBAL_TIMER_CNTL)] = 0x1002;
        reg[REG(DMU, DC_GPIO_DDC4_MASK)] = 0xcf410101, reg[REG(DMU, DC_GPIO_DDC4_Y)] = 0x101; // the adapter's pull-ups
        if (f == PSP_RUNS) reg[REG(MP0, MPASP_SMN_C2PMSG_81)] = 1;
        if (f != NO_DISCOVERY) put_discovery();
        // PSP_RUNTIME_DB: a boot configuration entry, then the SCPM one
        const uint64_t db = kMem - 0x100000;
        high[db] = 0x01000ed5, high[db + 4] = 2, high[db + 8] = 5, high[db + 12] = 8u << 16 | 0x100;
        high[db + 16] = 6, high[db + 20] = 4u << 16 | 0x200, high[db + 0x200] = f != NO_SCPM;
    }
};

// Files with amdgpu's headers; each image holds only its number: the bootloader's step or the PSP's type for it.
struct File {
    std::vector<uint32_t> w = std::vector<uint32_t>(128); // header area, 512 bytes
    uint32_t image(uint32_t id, uint32_t bytes) {
        const uint32_t at = uint32_t(w.size()) * 4;
        w.resize(w.size() + bytes / 4);
        w[at / 4] = 0x1a6e0000 + id;
        return at;
    }
    void save(const std::string &dir, const char *name, uint32_t major, uint32_t minor) {
        w[0] = uint32_t(w.size()) * 4;
        w[2] = major | minor << 16;
        FILE *f = fopen((dir + "/" + name + ".bin").c_str(), "wb");
        if (!f || fwrite(w.data(), 4, w.size(), f) != w.size()) exit((perror(dir.c_str()), 1));
        fclose(f);
    }
};
void make_firmware(const std::string &dir) {
    File s;
    const uint32_t boot[][2] = {{3, 1}, {2, 3}, {1, 9}, {7, 4}, {8, 5}, {9, 6}, {4, 99},
                               {11, 8}, {5, 2}, {10, 7}, {6, GFX_FW_TYPE_REG_LIST}}; // type, step
    s.w[6] = 512, s.w[8] = 11;
    for (uint32_t i = 0; i < 11; ++i) {
        const uint32_t at = s.image(boot[i][1], 4096), d = 9 + 4 * i;
        s.w[d] = boot[i][0], s.w[d + 2] = at - 512, s.w[d + 3] = 4096;
    }
    s.save(dir, "psp_14_0_3_sos", 2, 0);
    File m;
    m.w[6] = m.image(GFX_FW_TYPE_SMU, 8192), m.w[5] = 8192;
    m.save(dir, "smu_14_0_3", 2, 0);
    File d;
    d.w[9] = d.image(GFX_FW_TYPE_SDMA_UCODE_TH0, 4096), d.w[10] = 4096;
    d.save(dir, "sdma_7_0_1", 3, 0);
    const struct { const char *name; uint32_t type, start; } cores[] = {
        {"gc_12_0_1_pfp", GFX_FW_TYPE_RS64_PFP, kPfpStart}, {"gc_12_0_1_me", GFX_FW_TYPE_RS64_ME, kMeStart},
        {"gc_12_0_1_mec", GFX_FW_TYPE_RS64_MEC, kMecStart}};
    for (const auto &c : cores) {
        File f;
        f.w[6] = f.image(c.type, 8192), f.w[9] = 8192;
        f.w[12] = f.image(GFX_FW_TYPE_RS64_PFP_P0_STACK, 4096), f.w[11] = 4096; // the core's pipes share one stack image
        f.w[13] = c.start, f.w[14] = kStartHi;
        f.save(dir, c.name, 2, 0);
    }
    File e;
    e.w[10] = e.image(GFX_FW_TYPE_CP_MES, 4096), e.w[9] = 4096;
    e.w[13] = e.image(GFX_FW_TYPE_MES_STACK, 4096), e.w[12] = 4096;
    e.save(dir, "gc_12_0_1_uni_mes", 1, 0);
    File i;
    i.w[6] = i.image(GFX_FW_TYPE_IMU_I, 4096), i.w[8] = 4096;
    i.image(GFX_FW_TYPE_IMU_D, 4096), i.w[10] = 4096;
    i.save(dir, "gc_12_0_1_imu", 1, 0);
    File r;
    r.w[6] = r.image(GFX_FW_TYPE_RLC_G, 8192), r.w[5] = 8192;
    const uint32_t parts[][2] = {{33, GFX_FW_TYPE_RLC_RESTORE_LIST_GPM_MEM}, {37, GFX_FW_TYPE_RLC_RESTORE_LIST_SRM_MEM},
                                 {39, GFX_FW_TYPE_RLC_IRAM}, {41, GFX_FW_TYPE_RLC_DRAM_BOOT}}; // the dword with the size; the offset follows
    for (const auto &p : parts) r.w[p[0] + 1] = r.image(p[1], 512), r.w[p[0]] = 512;
    r.save(dir, "gc_12_0_1_rlc", 2, 2);
    File u;
    u.w[6] = u.image(GFX_FW_TYPE_DMUB, 8192), u.w[8] = 8192;
    u.save(dir, "dcn_4_0_1_dmcub", 1, 0);
    File v;
    v.w[6] = v.image(GFX_FW_TYPE_VCN, VcnSim::kFirmware), v.w[5] = VcnSim::kFirmware, v.w[4] = VcnSim::kVersion;
    v.save(dir, "vcn_5_0_0", 1, 0);
}

#include "navi_display_sim.inc"
#include "navi_video_sim.inc"

uint32_t card_rd(void *c, uint32_t r) { return static_cast<Card *>(c)->rd(r); }
void card_wr(void *c, uint32_t r, uint32_t v) { static_cast<Card *>(c)->wr(r, v); }

} // namespace

// In place of gfx8.cpp's: nothing here compiles kernels, so this only sends an empty command buffer.
namespace windfall::amdgpu {
int gfx_client_run_kernel(const Bus &bus, const char *, const char *) {
    if (!bus.gfx10 || !bus.gfx12 || bus.rd || bus.wr) return 1;
    auto *ib = reinterpret_cast<volatile uint32_t *>(bus.vram + bus.area);
    for (uint32_t i = 0; i < 8; ++i) ib[i] = 0xffff1000; // PACKET3_NOP, one dword
    const uint32_t fence = bus.submit(bus.cookie, bus.fbMc + bus.area, 8);
    return fence && bus.wait(bus.cookie, fence) ? 0 : 1;
}
} // namespace windfall::amdgpu

int main(int argc, char **argv) {
    if (argc != 2) return fprintf(stderr, "usage: gfx12_sim DIR\n"), 2;
    make_firmware(argv[1]);
    if (windfall::amdgpu::gfx12_firmware_check(argv[1])) return printf("SIM FAIL: the firmware files\n"), 1;
    windfall::amdgpu::Gfx10Vbios vbios{};
    vbios.capability = 0x400;
    int failed = 0;
    const auto check = [&](const char *name, bool pass) {
        printf("SIM %s: %s\n\n", pass ? "PASS" : "FAIL", name);
        failed += !pass;
    };
    for (int f = 0; f < kFaults; ++f) {
        Card card{Fault(f)};
        const windfall::amdgpu::Bus bus{&card, card_rd, card_wr, reinterpret_cast<volatile uint8_t *>(card.vram.data()), kBar, 0x7550, 0};
        printf("--- %s\n", kFaultNames[f]);
        const int r = windfall::amdgpu::gfx12_ring_test(bus, argv[1], vbios, {false, 150, 2000, 0});
        bool pass = !card.problems && (r == 0) == (f == NONE || f >= WIDE_TABLE);
        const unsigned onQueues = f == NO_QUEUES ? 0 : f == QUEUE_SHADER ? 1 : 8;
        if (!r) pass = pass && card.queueShaders == onQueues && card.dispatches == 3 + onQueues + (f == QUEUE_SHADER) && card.copies == 2 && card.regList && card.highest <= kReservedMoreAt;
        if (f == NONE)
            pass = pass && card.memory == 96 && card.watts == 150 && !windfall::amdgpu::gfx12_status(bus) &&
                   !windfall::amdgpu::gfx12_clocks(bus, -1, INT_MAX, -1) && card.memory == 1124 && !card.problems &&
                   !windfall::amdgpu::gfx12_reset(bus) && card.reset;
        if (f >= NO_FAN && r) pass = pass && !card.features; // no clocks above the boot clocks without every limit
        check(kFaultNames[f], pass);
    }
    { // On a stock Mac: started, stopped before the Mac sleeps, and started again
        Card card{NONE};
        const windfall::amdgpu::Bus bus{&card, card_rd, card_wr, reinterpret_cast<volatile uint8_t *>(card.vram.data()), kBar, 0x7550, 0};
        const auto regs = card.reg;
        const auto vram = card.vram;
        const auto high = card.high;
        bool pass = !windfall::amdgpu::gfx12_started(bus) && !windfall::amdgpu::gfx12_ring_test(bus, argv[1], vbios, {false, 150, 2000, 0}) &&
                    windfall::amdgpu::gfx12_started(bus) && windfall::amdgpu::gfx12_ring_test(bus, argv[1], vbios); // no second start
        std::vector<uint64_t> asked;
        const auto ask = [&](uint64_t how) {
            asked.push_back(how);
            if (how != WF_RESET_RESTORE) return how == WF_RESET_STOP;
            if (!card.reset) return false;
            card.power_on(regs, vram, high);
            return true;
        };
        pass = pass && windfall::amdgpu::to_power_on(bus, {ask, windfall::amdgpu::gfx12_started, windfall::amdgpu::gfx12_wait_boot, windfall::amdgpu::gfx12_reset}) && asked == std::vector<uint64_t>{WF_RESET_STOP, WF_RESET_RESTORE};
        pass = pass && !windfall::amdgpu::gfx12_started(bus) && !windfall::amdgpu::gfx12_ring_test(bus, argv[1], vbios, {false, 150, 2000, 0});
        pass = pass && !windfall::amdgpu::to_power_on(bus, {[](uint64_t how) { return how == WF_RESET_STOP; }, windfall::amdgpu::gfx12_started, windfall::amdgpu::gfx12_wait_boot, windfall::amdgpu::gfx12_reset}); // no configuration back
        check("stopped and started again", pass && !card.problems);
    }
    {
        Card card{NONE};
        const windfall::amdgpu::Bus bus{&card, card_rd, card_wr, reinterpret_cast<volatile uint8_t *>(card.vram.data()), kBar, 0x7550, 0};
        check("a client's command buffer", !windfall::amdgpu::gfx12_run_kernel(bus, argv[1], vbios, "", "") && !card.problems);
    }
    { // What the kernel and radeonsi get
        Card card{NONE};
        windfall::amdgpu::Bus bus{&card, card_rd, card_wr, reinterpret_cast<volatile uint8_t *>(card.vram.data()), kBar, 0x7550, 0};
        bus.hostBus = 0xa4c00000, bus.hostBytes = 768ull << 20;
        windfall::amdgpu::Handoff h{};
        const std::string path = std::string(argv[1]) + "/card";
        vbios.refClock = 10000;
        bool pass = !windfall::amdgpu::gfx12_init(bus, argv[1], vbios, {}, h) && h.gfx == 12 && h.fbMc == kFbMc &&
                    h.clientOffset + h.clientBytes <= kBar && *card.at(kFbMc + h.fenceOffset) == h.fence;
        pass = pass && h.queues == WF_QUEUES(8, WF_KICK_POLL, REG(GC, CP_PQ_WPTR_POLL_CNTL1), 0) && h.queuesOffset % 4096 == 0 &&
               h.queuesOffset + 8 * WF_QUEUE_BYTES <= h.clientOffset;
        pass = pass && uint64_t(h.vramMiB) << 20 <= kReservedMoreAt; // the kernel gives out VRAM up to there
        // Shaders reach the start of VRAM at its offset too, and the host window at its bus address, snooped.
        pass = pass && card.virt(1, 512ull << 20) == card.at(kFbMc + (512ull << 20));
        const uint32_t lo = REG(GC, GCVM_CONTEXT1_PAGE_TABLE_BASE_ADDR_LO32);
        const uint64_t entry = ((uint64_t(card.reg[lo + 1]) << 32 | card.reg[lo]) & ~0xfffull) - kFbPa + kFbMc + (bus.hostBus >> 21) * 8;
        pass = pass && (*card.at(entry) & ~0xf80u) == (uint32_t(bus.hostBus) | 0x77) && *card.at(entry + 4) == 1u << 31;
        // Array 3 is off, and with it its two render backends
        card.reg[REG(GC, GRBM_CC_GC_SA_UNIT_DISABLE)] = 1u << 3 << GRBM_CC_GC_SA_UNIT_DISABLE__SA_DISABLE__SHIFT;
        pass = pass && windfall::amdgpu::gfx12_write_card(bus, argv[1], vbios, path.c_str()) && !card.problems;
        std::string text;
        if (FILE *in = fopen(path.c_str(), "r")) {
            for (int c; (c = fgetc(in)) != EOF;) text += char(c);
            fclose(in);
        }
        for (const char *line : {"gc_version 12 0 1\n", "gl2c_kib 8192\n", "l3_mib 64\n", "vram_mib 16368\n", "low_vram_mib 2636\n",
                                 "wgps 1 0 0xf\n", "wgps 1 1 0x0\n", "wgps 3 1 0xf\n", "rb_mask 0xff3f\n", "clocks_10khz 10000 0 0\n", "fw_mec "})
            if (text.find(line) == std::string::npos) card.bad((std::string("the card's description lacks ") + line).c_str(), 0);
        check("the hand-over to the kernel", pass && !card.problems);
        check("the video encoder", check_video(card, bus, argv[1]) && !card.problems);
        check("the video service", check_video_server(card, bus, argv[1]) && !card.problems);
        put_connectors(vbios);
        check("a monitor on a DisplayPort adapter", check_display(card, bus, argv[1], vbios) && !card.problems);
        check("a DisplayPort monitor", check_displayport(card, bus, argv[1], vbios) && !card.problems);
        check("several monitors", check_heads(card, bus, argv[1], vbios) && !card.problems);
        check("the desktop on several monitors", check_desktop(card, bus, argv[1], vbios) && !card.problems);
    }
    { // Looking at a card that is only posted must not touch its graphics engine.
        Card card{NONE};
        const windfall::amdgpu::Bus bus{&card, card_rd, card_wr, reinterpret_cast<volatile uint8_t *>(card.vram.data()), kBar, 0x7550, 0};
        check("the state of a card that is only posted", !windfall::amdgpu::gfx12_status(bus) && !card.problems);
        const int r = windfall::amdgpu::gfx12_ring_test(bus, argv[1], vbios, {true, 0, 0, 0});
        check("a refused start without power management", r && !card.problems && !card.features && !card.dispatches);
    }
    printf("%s\n", failed ? "SIMULATION FAILED" : "all simulated cards behaved as expected");
    return failed ? 1 : 0;
}

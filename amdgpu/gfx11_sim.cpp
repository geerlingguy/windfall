// SPDX-License-Identifier: MIT
// Runs gfx11.cpp against a simulated Navi 32, or with NAVI33=1 (both files) a Navi 33: a register file, 16 GiB of VRAM behind a 256 MiB BAR, and just enough of
// the PSP, SMU, RLC and command processor to answer it. It checks the order of the steps, the addresses and the
// packets; it can't tell whether real hardware agrees. The firmware files are made up.
// Usage: gfx11_sim DIR   (DIR receives the firmware files)
#ifndef NAVI33
#define NAVI33 0
#endif
#include "dp_sim.hpp"
#include "desktop.hpp"
#include "displays.hpp"
#include "gfx11.hpp"
#include "stock_mac.hpp"
#include "modes.hpp"
#define VCN5 0
#define VCN2 0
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
#include <unistd.h>
#include <utility>
#include <vector>

#if NAVI33
#include "asic_reg/dcn/dcn_3_2_1_offset.h"
#include "asic_reg/gc/gc_11_0_0_offset.h"
#include "asic_reg/gc/gc_11_0_0_sh_mask.h"
#include "asic_reg/mmhub/mmhub_3_0_2_offset.h"
#else
#include "asic_reg/dcn/dcn_3_2_0_offset.h"
#include "asic_reg/gc/gc_11_0_3_offset.h"
#include "asic_reg/gc/gc_11_0_3_sh_mask.h"
#include "asic_reg/mmhub/mmhub_3_0_0_offset.h"
#endif
#include "asic_reg/mp/mp_13_0_0_offset.h"
#include "asic_reg/nbio/nbio_4_3_0_offset.h"
#include "amdgpu/nvd.h"
#include "amdgpu/psp_gfx_if.h"
#if NAVI33
#include "pm/swsmu/inc/pmfw_if/smu13_driver_if_v13_0_7.h"
#include "pm/swsmu/inc/pmfw_if/smu_v13_0_7_ppsmc.h"
#define NAVI(name) navi33::gfx11_##name
#define SCREEN_CALLS navi33::kGfx11ScreenCalls
#define GC_FILE(name) "gc_11_0_2_" name
#else
#include "pm/swsmu/inc/pmfw_if/smu13_driver_if_v13_0_0.h"
#include "pm/swsmu/inc/pmfw_if/smu_v13_0_0_ppsmc.h"
#define NAVI(name) gfx11_##name
#define SCREEN_CALLS kGfx11ScreenCalls
#define GC_FILE(name) "gc_11_0_3_" name
#endif

namespace windfall::amdgpu {
int gfx_client_run_kernel(const Bus &, const char *, const char *) { return 1; } // gfx8.cpp's; nothing here compiles kernels
}

extern windfall::amdgpu::VideoBlock *sim_killed;
windfall::amdgpu::VideoBlock *sim_killed; // so that it doesn't count as a leak

namespace {

constexpr uint64_t kBar = 256u << 20, kMem = (NAVI33 ? 8176ull : 16368ull) << 20;
constexpr uint32_t kTmrBytes = NAVI33 ? 0x1300000 : 0xa700000; // what the PSP wants for itself
constexpr uint16_t kDevice = NAVI33 ? 0x7480 : 0x7470;
constexpr uint64_t kFbMc = 0x8000000000, kFbPa = 0x10000000; // apart, so that mixing them up shows

// Made-up bases, but for NBIO's and the PSP's first ones, which Linux has as constants: the code must use the card's table.
enum { GC, MMHUB, NBIO, MP0, MP1, DMU, VCN0, kIps = VCN0 + 2 - NAVI33 };
struct Block { uint16_t hwid; uint8_t major, minor, rev; std::vector<uint32_t> base; uint8_t inst = 0; };
const Block kBlocks[kIps] = {
    {11, 11, 0, 3 - NAVI33, {0x1270, 0xa100, 0x1c000, 0x2402c00}},
    {34, 3, 0, 2 * NAVI33, {0x1a100, 0x2408800}},
    {108, 4, 3, 0, {0, 0x14, 0xd20, 0x10400, 0x241b000}},
    {255, 13, 0, NAVI33 ? 7 : 10, {0x16000, 0xdc0000, 0xe00000, 0xe40000, 0x243fc00}},
    {1, 13, 0, NAVI33 ? 7 : 10, {0x16000, 0xdc0000, 0xe00000, 0xe40000, 0x243fc00}},
    {271, 3, 2, NAVI33, {0x112, 0x1c0, 0x735c0, 0x79100, 0x2403c00}},
#if NAVI33 // one video block
    {12, 4, 0, 0x04, {0x7800, VcnSim::kBase}},
#else
    {12, 4, 0, 0x80, {0x7000, 0x7400}}, // can't encode
    {12, 4, 0, 0x40, {0x7800, VcnSim::kBase}, 1},
#endif
};
#define REG(ip, name) (kBlocks[ip].base[reg##name##_BASE_IDX] + reg##name)
#define DCN41 0

enum Fault { NONE, UNPOSTED, PSP_RUNS, NO_DISCOVERY, OTHER_HUB, REFUSE_DRIVER, REFUSE_FIRMWARE, RLC_STUCK, SHADER_WRONG, NO_FAN,
             REFUSE_POWER, NO_SCPM, OTHER_TABLE, kFaults };
const char *const kFaultNames[] = {"a good card", "a card that is not posted", "a PSP that already runs", "no discovery table",
                                   "an unknown memory hub", "a refused PSP driver", "a refused image",
                                   "an RLC that never finishes", "a shader with one wrong result",
                                   "a fan control that stays off", "a refused start of the SMU's features", "a card that wants its power table from the driver",
                                   "a power table that is too short"};
constexpr uint32_t kPfpStart = 0x3000, kMeStart = 0x4000, kMecStart = 0x5000, kStartHi = 5;

struct Card {
    Fault fault = NONE;
    const uint64_t memBytes;
    std::vector<uint32_t> vram = std::vector<uint32_t>(kBar / 4, 0xa5a5a5a5);
    std::map<uint64_t, uint32_t> high; // VRAM past the BAR
    std::map<uint32_t, uint32_t> reg;
    std::vector<uint32_t> boot, loaded; // bootloader commands and firmware types, in order
    uint64_t rptr = 0;
    unsigned problems = 0, dispatches = 0, copies = 0;
    bool toc = false, tmr = false, smu = false, autoload = false, tables = false, btc = false, powered = false, reset = false;
    uint64_t features = 0, driver = 0, tmrAt = 0;
    uint32_t memory = 0, watts = 0; // the clock it is held at, the power limit
    uint32_t started[3] = {};       // where PFP, ME and MEC begin, latched by a reset

#define CARD_PART
#include "navi_video_sim.inc"
#undef CARD_PART
    Card(const Card &) = delete;
    void power_on(const std::map<uint32_t, uint32_t> &regs, const std::vector<uint32_t> &bar, const std::map<uint64_t, uint32_t> &rest) {
        reg = regs, vram = bar, high = rest;
        boot.clear(), loaded.clear(), rptr = 0, features = driver = 0, dispatches = copies = 0;
        toc = tmr = smu = autoload = tables = btc = powered = reset = false;
    }

    void bad(const char *what, uint64_t v) {
        ++problems;
        printf("SIM: %s (0x%llx)\n", what, (unsigned long long)v);
    }
    uint32_t *at(uint64_t mc) { // dword at an MC address; only VRAM exists
        if (mc < kFbMc || mc - kFbMc + 4 > memBytes || mc & 3) {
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
        if ((pte & 0x71) != 0x71 || !(pte >> 54 & 1)) return bad("page fault: not a 2 MiB page with all rights", va), at(kFbMc);
        return at((pte & 0xfffffffff000ull) - kFbPa + kFbMc + (va & 0x1fffff));
    }

    void bootloader(uint32_t cmd) {
        const uint64_t buf = uint64_t(reg[REG(MP0, MP0_SMN_C2PMSG_36)]) << 20;
        boot.push_back(cmd);
        if (cmd == 0x100000) { // long training
            if (buf + (1u << 20) > memBytes || buf < memBytes - (8u << 20)) bad("training data is not at the end of VRAM", buf);
            high[memBytes - 0x8000] = 0x54534942;
        } else {
            const uint32_t *image = at(buf);
            if (image[0] != 0x1a6e0000u + (cmd == 0x10000000 ? 1 : boot.size() - 1)) bad("the bootloader got the wrong image", image[0]);
        }
        reg[REG(MP0, MP0_SMN_C2PMSG_35)] = fault == REFUSE_DRIVER && cmd == (NAVI33 ? 0x10000 : 0xb0000) ? 0x80000012 : 0x80000000;
        if (cmd == 0x20000) {
            const std::vector<uint32_t> want = NAVI33 ? std::vector<uint32_t>{0x100000, 0x80000, 0x10000000, 0x10000, 0x20000} : std::vector<uint32_t>{0x100000, 0x80000, 0x10000, 0xb0000, 0xd0000, 0xc0000, 0xe0000, 0x20000};
            if (boot != want) bad("bootloader steps out of order", boot.size());
            reg[REG(MP0, MP0_SMN_C2PMSG_81)] = 0x1234;
            reg[REG(MP0, MP0_SMN_C2PMSG_64)] = 0x80000000;
        }
    }

    void psp_ring(uint32_t wptr) {
        const uint64_t ring = uint64_t(reg[REG(MP0, MP0_SMN_C2PMSG_70)]) << 32 | reg[REG(MP0, MP0_SMN_C2PMSG_69)];
        psp_gfx_rb_frame f;
        memcpy(&f, at(ring + (wptr * 4 + 0x1000 - sizeof f) % 0x1000), sizeof f);
        auto *cmd = reinterpret_cast<psp_gfx_cmd_resp *>(at(uint64_t(f.cmd_buf_addr_hi) << 32 | f.cmd_buf_addr_lo));
        uint32_t status = 0;
        switch (cmd->cmd_id) {
        case GFX_CMD_ID_LOAD_TOC:
            toc = true;
            cmd->resp.tmr_size = kTmrBytes;
            break;
        case GFX_CMD_ID_SETUP_TMR: {
            const auto &t = cmd->cmd.cmd_setup_tmr;
            const uint64_t mc = uint64_t(t.buf_phy_addr_hi) << 32 | t.buf_phy_addr_lo;
            const uint64_t pa = uint64_t(t.system_phy_addr_hi) << 32 | t.system_phy_addr_lo;
            at(mc), at(mc + t.buf_size - 4);
            if (!toc || smu) bad("trusted memory belongs between the TOC and the SMU", cmd->cmd_id);
            if (mc & 0xfffff || t.buf_size != kTmrBytes) bad("trusted memory misplaced", mc);
            if (pa - kFbPa != mc - kFbMc) bad("trusted memory's physical address is wrong", pa);
            tmr = true, tmrAt = mc - kFbMc;
            break;
        }
        case GFX_CMD_ID_LOAD_IP_FW: {
            const auto &l = cmd->cmd.cmd_load_ip_fw;
            const uint32_t *image = at(uint64_t(l.fw_phy_addr_hi) << 32 | l.fw_phy_addr_lo);
            if (l.fw_type == (NAVI33 ? GFX_FW_TYPE_VCN0_RAM : GFX_FW_TYPE_VCN1_RAM)) {
                video.load(image, l.fw_size);
                break;
            }
            if (!tmr) bad("firmware loaded before the trusted memory exists", l.fw_type);
            if (l.fw_type == GFX_FW_TYPE_SMU) smu = true;
            else if (!smu) bad("the SMU's firmware must be first", l.fw_type);
            const bool stack = l.fw_type >= GFX_FW_TYPE_RS64_PFP_P0_STACK && l.fw_type <= GFX_FW_TYPE_RS64_MEC_P3_STACK;
            if (image[0] != 0x1a6e0000u + (stack ? uint32_t(GFX_FW_TYPE_RS64_PFP_P0_STACK) : uint32_t(l.fw_type))) bad("an image under another image's type", image[0]);
            if (fault == REFUSE_FIRMWARE && l.fw_type == GFX_FW_TYPE_RS64_ME) status = 0xffff000d;
            loaded.push_back(l.fw_type);
            if (l.fw_type == (NAVI33 ? GFX_FW_TYPE_VCN : GFX_FW_TYPE_VCN1)) video.firmware = true;
            break;
        }
        case GFX_CMD_ID_AUTOLOAD_RLC: {
            const std::vector<uint32_t> want{ // AMDGPU_UCODE_ID's order
                GFX_FW_TYPE_SMU, GFX_FW_TYPE_SDMA_UCODE_TH0, GFX_FW_TYPE_SDMA_UCODE_TH1, GFX_FW_TYPE_RS64_PFP, GFX_FW_TYPE_RS64_ME,
                GFX_FW_TYPE_RS64_MEC, GFX_FW_TYPE_RS64_PFP_P0_STACK, GFX_FW_TYPE_RS64_PFP_P1_STACK, GFX_FW_TYPE_RS64_ME_P0_STACK,
                GFX_FW_TYPE_RS64_ME_P1_STACK, GFX_FW_TYPE_RS64_MEC_P0_STACK, GFX_FW_TYPE_RS64_MEC_P1_STACK,
                GFX_FW_TYPE_RS64_MEC_P2_STACK, GFX_FW_TYPE_RS64_MEC_P3_STACK, GFX_FW_TYPE_CP_MES, GFX_FW_TYPE_MES_STACK,
                GFX_FW_TYPE_CP_MES_KIQ, GFX_FW_TYPE_MES_KIQ_STACK, GFX_FW_TYPE_IMU_I, GFX_FW_TYPE_IMU_D,
                GFX_FW_TYPE_RLC_RESTORE_LIST_GPM_MEM, GFX_FW_TYPE_RLC_RESTORE_LIST_SRM_MEM, GFX_FW_TYPE_RLC_IRAM,
                GFX_FW_TYPE_RLC_DRAM_BOOT, GFX_FW_TYPE_RLC_P, GFX_FW_TYPE_RLC_V, GFX_FW_TYPE_RLC_G};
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
        while (i < 256 && *virt(vmid, code + i * 4) != 0xbfb00000) ++i; // GFX11's s_endpgm
        if (i == 256) return bad("no GFX11 shader at COMPUTE_PGM", code);
        if (!(initiator & 1) || !(initiator & COMPUTE_DISPATCH_INITIATOR__CS_W32_EN_MASK)) bad("odd dispatch", initiator);
        for (const uint32_t r : {REG(GC, COMPUTE_STATIC_THREAD_MGMT_SE0), REG(GC, COMPUTE_STATIC_THREAD_MGMT_SE1),
                                 REG(GC, COMPUTE_STATIC_THREAD_MGMT_SE2)})
            if (!sh(r)) bad("a shader engine may not run the shader", r);
        for (i = 0; i < groups * threads; ++i) *virt(vmid, out + i * 4) = 0xc0de0000 | i;
        if (fault == SHADER_WRONG) *virt(vmid, out + 400) = 0;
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
                else *virt(vmid, uint64_t(b[3]) << 32 | b[2]) = b[4];
                break;
            case PACKET3_ACQUIRE_MEM:
                if (n != 7) bad("ACQUIRE_MEM has the wrong length", n);
                break;
            case PACKET3_INDIRECT_BUFFER: {
                uint64_t va = uint64_t(b[1]) << 32 | b[0];
                const uint32_t in = b[2] >> 24 & 0xf;
                if (vmid) bad("a command buffer inside a command buffer", va);
                uint64_t rest = b[2] & 0xfffff;
                packets(in, rest, [&] { --rest; return *virt(in, (va += 4) - 4); });
                break;
            }
            case PACKET3_PREAMBLE_CNTL: case PACKET3_CONTEXT_CONTROL: case PACKET3_CLEAR_STATE: case PACKET3_EVENT_WRITE: break;
            default: bad("unknown packet", h);
            }
        }
    }

    void command_processor(uint32_t wptr) {
        const uint32_t mec = reg[REG(GC, CP_MEC_RS64_CNTL)];
        if (mec & CP_MEC_RS64_CNTL__MEC_HALT_MASK || !(mec & CP_MEC_RS64_CNTL__MEC_PIPE0_ACTIVE_MASK)) return;
        if (!powered || reg[REG(GC, CP_ME_CNTL)] & (CP_ME_CNTL__ME_HALT_MASK | CP_ME_CNTL__PFP_HALT_MASK)) return;
        const uint32_t want[3] = {kStartHi << 30 | kPfpStart >> 2, kStartHi << 30 | kMeStart >> 2, kStartHi << 30 | kMecStart >> 2};
        for (int i = 0; i < 3; ++i)
            if (started[i] != want[i]) return bad("a core of the command processor starts at the wrong address", started[i]);
        if (!(reg[REG(GC, GCVM_CONTEXT0_CNTL)] & 1)) return bad("the ring runs before the memory hub", 0);
        const uint64_t mqd = uint64_t(reg[REG(GC, CP_GFX_MQD_BASE_ADDR_HI)]) << 32 | reg[REG(GC, CP_GFX_MQD_BASE_ADDR)];
        if (!mqd || mqd & 0xff || *at(mqd)) return bad("the graphics queue has no empty descriptor", mqd);
        const uint64_t ring = (uint64_t(reg[REG(GC, CP_RB0_BASE_HI)]) << 32 | reg[REG(GC, CP_RB0_BASE)]) << 8;
        const uint32_t dwords = 2u << (reg[REG(GC, CP_RB0_CNTL)] & CP_RB0_CNTL__RB_BUFSZ_MASK);
        uint64_t left = wptr - rptr;
        packets(0, left, [&] { --left; return *at(ring + (rptr++ % dwords) * 4); });
    }

    void sdma(uint32_t i, uint32_t bytes) { // sdma_v6_0.c's offsets: 0x600 between the queues, 0x20 for F32_CNTL
        const auto q = [&](uint32_t r) { return reg[r + 0x600 * i]; };
        if (reg[REG(GC, SDMA0_F32_CNTL) + 0x20 * i] & 0x2001 || !(q(REG(GC, SDMA0_QUEUE0_RB_CNTL)) & 1)) return;
        const uint64_t ring = (uint64_t(q(REG(GC, SDMA0_QUEUE0_RB_BASE_HI))) << 32 | q(REG(GC, SDMA0_QUEUE0_RB_BASE))) << 8;
        const uint32_t *p = at(ring);
        if (bytes != 20 || p[0] != 2 || p[3]) return bad("not a one-dword write for the copy engine", p[0]);
        *at(uint64_t(p[2]) << 32 | p[1]) = p[4];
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
    std::map<uint32_t, unsigned> flushes; // ACK registers of TLB flushes under way, and how often each was read
    uint32_t rd(uint32_t r) {
        check_gfx(r), video.check(r);
        if (const auto f = flushes.find(r); f != flushes.end()) return f->second++ ? 3 : 1; // VMID 1 is done later
        if (r == 1) { // MM_DATA
            const uint64_t off = uint64_t(reg[6]) << 31 | (reg[0] & 0x7fffffff);
            if (!(reg[0] >> 31)) bad("MM_INDEX without its VRAM bit", reg[0]);
            return off < kBar ? vram[off / 4] : high.count(off) ? high[off] : 0;
        }
        if (r == aux().data) return dp.readData();
        if (r == REG(DMU, AZF0ENDPOINT0_AZALIA_F0_CODEC_ENDPOINT_DATA)) return sound[reg[REG(DMU, AZF0ENDPOINT0_AZALIA_F0_CODEC_ENDPOINT_INDEX)]];
        if (r == REG(DMU, DC_I2C_DATA)) return i2cAt < i2c.size() ? uint32_t(i2c[i2cAt++]) << 8 : 0;
        if (r == REG(NBIO, BIF_BX_PF0_RSMU_DATA)) return reg[REG(NBIO, BIF_BX_PF0_RSMU_INDEX)] == (NAVI33 ? 0x3b10028 : 0x3b10024) ? smu : 0;
        return reg[r];
    }
    void wr(uint32_t r, uint32_t v) {
        check_gfx(r);
        for (const auto &[ack, looks] : flushes)
            if (looks < 2) bad("goes on before both VMIDs' TLB flush is done", ack);
        flushes.clear();
        const uint32_t before = std::exchange(reg[r], v);
        display_engine(r, v);
        video.write(r, before, v);
        const uint32_t gcEng = regGCVM_INVALIDATE_ENG1_REQ - regGCVM_INVALIDATE_ENG0_REQ;
        const uint32_t mmEng = regMMVM_INVALIDATE_ENG1_REQ - regMMVM_INVALIDATE_ENG0_REQ;
        if (r == REG(GC, GCVM_INVALIDATE_ENG0_REQ) + 17 * gcEng) flushes[REG(GC, GCVM_INVALIDATE_ENG0_ACK) + 17 * gcEng] = 0;
        if (r == REG(MMHUB, MMVM_INVALIDATE_ENG0_REQ) + 17 * mmEng) flushes[REG(MMHUB, MMVM_INVALIDATE_ENG0_ACK) + 17 * mmEng] = 0;
        if (r == REG(MP0, MP0_SMN_C2PMSG_35)) bootloader(v);
        if (r == REG(MP0, MP0_SMN_C2PMSG_64)) reg[r] = 0x80000000;
        if (r == REG(MP0, MP0_SMN_C2PMSG_67)) psp_ring(v);
        if (r == REG(MP1, MP1_SMN_C2PMSG_66))
            reg[REG(MP1, MP1_SMN_C2PMSG_90)] = smu_message(v, reg[REG(MP1, MP1_SMN_C2PMSG_82)], reg[REG(MP1, MP1_SMN_C2PMSG_82)]);
        if (r == REG(MP1, MP1_SMN_C2PMSG_75)) {
            if (v != 2 || !smu || NAVI33) bad("not the reset message", v);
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

    uint32_t smu_message(uint32_t msg, uint32_t arg, uint32_t &answer) { // smu_v13_0_0_ppt.c's side of it
        if (!smu) return PPSMC_Result_Failed;
        const auto half = [arg](uint64_t &v, bool high) { v = high ? (v & 0xffffffff) | uint64_t(arg) << 32 : v >> 32 << 32 | arg; };
        switch (msg) {
#if NAVI33
        case PPSMC_MSG_Mode1Reset: reset = true; break;
#endif
        case PPSMC_MSG_GetSmuVersion: answer = 0x00505500; break;
        case PPSMC_MSG_GetDriverIfVersion: answer = 0x35; break; // it is only printed
        case PPSMC_MSG_SetDriverDramAddrHigh: half(driver, true); break;
        case PPSMC_MSG_SetDriverDramAddrLow: half(driver, false); break;
        case PPSMC_MSG_SetToolsDramAddrHigh: case PPSMC_MSG_SetToolsDramAddrLow: tables = true; break;
        case PPSMC_MSG_TransferTableSmu2Dram: {
            uint32_t *to = at(driver);
            if (arg == TABLE_COMBO_PPTABLE) {
                memset(to, 0, 832 + sizeof(PPTable_t));
                to[0] = uint32_t(832 + sizeof(PPTable_t)) + (fault == OTHER_TABLE ? -4 : 16);
                auto *t = reinterpret_cast<PPTable_t *>(to + 832 / 4);
                t->SkuTable.SocketPowerLimitAc[0] = 190;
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
            reg[REG(GC, SDMA0_F32_CNTL)] = reg[REG(GC, SDMA1_F32_CNTL)] = 0x2001;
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
            if (arg != (uint32_t(PPCLK_GFXCLK) << 16 | 2000)) bad("odd clock limit", arg);
            break;
        case PPSMC_MSG_SetPptLimit: watts = arg; break;
        case PPSMC_MSG_PowerUpVcn: video.power(true, arg); break;
        case PPSMC_MSG_PowerDownVcn: video.power(false, arg); break;
        default: bad("unknown SMU message", msg); return PPSMC_Result_UnknownCmd;
        }
        return PPSMC_Result_OK;
    }

    void put_discovery() {
        std::vector<uint8_t> t(10240);
        const auto p16 = [&](size_t o, uint32_t v) { t[o] = uint8_t(v), t[o + 1] = uint8_t(v >> 8); };
        const auto p32 = [&](size_t o, uint32_t v) { p16(o, v & 0xffff), p16(o + 2, v >> 16); };
        constexpr uint32_t kChannels = NAVI33 ? 8 : 16;
        const uint32_t ip = 64, die = ip + 80;
        p32(0, 0x28211407), p16(12, ip);
        p32(ip, 0x53445049), p16(ip + 4, 3), p16(ip + 12, 1), p16(ip + 16, die);
        p16(die + 2, kIps + kChannels);
        uint32_t o = die + 4;
        for (const Block &b : kBlocks) {
            const uint8_t rev = fault == OTHER_HUB && b.hwid == 34 ? 2 - NAVI33 : b.rev;
            p16(o, b.hwid), t[o + 2] = b.inst, t[o + 3] = uint8_t(b.base.size()), t[o + 4] = b.major, t[o + 5] = b.minor, t[o + 6] = rev;
            for (size_t k = 0; k < b.base.size(); ++k) p32(o + 8 + 4 * k, b.base[k]);
            o += 8 + 4 * uint32_t(b.base.size());
        }
        for (uint32_t i = 0; i < kChannels; ++i, o += 8) p16(o, 150), t[o + 2] = uint8_t(i), t[o + 4] = 8; // memory controllers
        p16(20, o);
        p32(o, 0x4347), p16(o + 4, 1), p16(o + 6, 2);
        const uint32_t gc[] = {3 - NAVI33, 5 - NAVI33, 0, 4}; // the W7700 has 24 WGPs in three engines, an RX 7600 16 in two; the rest is left out
        for (uint32_t i = 0; i < 4; ++i) p32(o + 12 + 4 * i, gc[i]);
        p32(o + 12 + 4 * 16, 2);
        const uint32_t caches[] = {32, 1, 32, 16, 1, 256, NAVI33 ? 2048 : 4096}; // KiB where they are sizes
        for (uint32_t i = 0; i < 7; ++i) p32(o + 12 + 4 * (23 + i), caches[i]);
        o += 12 + 30 * 4;
        p16(44, o);
        p32(o, 0x4c4c414d), p16(o + 4, 1), p32(o + 12, 0x400000);
        o += 48;
        p16(10, o);
        uint32_t sum = 0;
        for (uint32_t i = 10; i < o; ++i) sum += t[i];
        p16(8, sum & 0xffff);
        for (size_t i = 0; i < t.size(); i += 4) memcpy(&high[memBytes - 0x10000 + i], &t[i], 4);
    }
    explicit Card(Fault f, uint64_t memoryBytes = kMem) : fault(f), memBytes(memoryBytes) {
        reg[0xde3] = f == UNPOSTED ? 0 : uint32_t(memBytes >> 20);
        reg[REG(MMHUB, MMMC_VM_FB_LOCATION_BASE)] = uint32_t(kFbMc >> 24);
        reg[REG(MMHUB, MMMC_VM_FB_OFFSET)] = uint32_t(kFbPa >> 24);
        reg[REG(GC, CP_ME_CNTL)] = CP_ME_CNTL__ME_HALT_MASK | CP_ME_CNTL__PFP_HALT_MASK;
        reg[REG(GC, CP_MEC_RS64_CNTL)] = CP_MEC_RS64_CNTL__MEC_HALT_MASK;
        reg[REG(GC, RLC_CGTT_MGCG_OVERRIDE)] = ~0u;
        reg[REG(MP0, MP0_SMN_C2PMSG_33)] = reg[REG(MP0, MP0_SMN_C2PMSG_35)] = 0x80000000;
        reg[REG(DMU, HPD3_DC_HPD_INT_STATUS)] = 0x12, reg[REG(DMU, DC_I2C_ARBITRATION)] = 1;
        reg[REG(DMU, DMCUB_CNTL2)] = 1, reg[REG(DMU, DCHUBBUB_GLOBAL_TIMER_CNTL)] = 0x1002;
        reg[REG(DMU, DCN_VM_FB_LOCATION_BASE)] = uint32_t(kFbMc >> 24); // as UEFI leaves it
        reg[REG(DMU, DC_GPIO_DDC4_MASK)] = 0xcf410101, reg[REG(DMU, DC_GPIO_DDC4_Y)] = 0x101; // the adapter's pull-ups
        if (f == PSP_RUNS) reg[REG(MP0, MP0_SMN_C2PMSG_81)] = 1;
        if (f != NO_DISCOVERY) put_discovery();
        // PSP_RUNTIME_DB: a boot configuration entry, then the SCPM one
        const uint64_t db = memBytes - 0x100000;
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
#if NAVI33 // the real file's types
    const uint32_t boot[][2] = {{2, 3}, {1, 4}, {4, 99}, {3, 1}, {5, 98}}; // type, step
#else
    const uint32_t boot[][2] = {{3, 1}, {2, 2}, {1, 7}, {7, 3}, {8, 4}, {9, 5}, {4, 99}, {10, 6}}; // type, step
#endif
    s.w[6] = 512, s.w[8] = uint32_t(std::size(boot));
    for (uint32_t i = 0; i < std::size(boot); ++i) {
        const uint32_t at = s.image(boot[i][1], 4096), d = 9 + 4 * i;
        s.w[d] = boot[i][0], s.w[d + 2] = at - 512, s.w[d + 3] = 4096;
    }
    s.save(dir, NAVI33 ? "psp_13_0_7_sos" : "psp_13_0_10_sos", 2, 0);
    File m;
    m.w[6] = m.image(GFX_FW_TYPE_SMU, 8192), m.w[5] = 8192;
    m.save(dir, NAVI33 ? "smu_13_0_7" : "smu_13_0_10", 2, 1);
    File d;
    d.w[6] = d.image(GFX_FW_TYPE_SDMA_UCODE_TH0, 4096), d.w[9] = 4096;
    d.w[12] = d.image(GFX_FW_TYPE_SDMA_UCODE_TH1, 4096), d.w[13] = 4096;
    d.save(dir, NAVI33 ? "sdma_6_0_2" : "sdma_6_0_3", 2, 0);
    const struct { const char *name; uint32_t type, start; } cores[] = {
        {GC_FILE("pfp"), GFX_FW_TYPE_RS64_PFP, kPfpStart}, {GC_FILE("me"), GFX_FW_TYPE_RS64_ME, kMeStart},
        {GC_FILE("mec"), GFX_FW_TYPE_RS64_MEC, kMecStart}};
    for (const auto &c : cores) {
        File f;
        f.w[6] = f.image(c.type, 8192), f.w[9] = 8192;
        f.w[12] = f.image(GFX_FW_TYPE_RS64_PFP_P0_STACK, 4096), f.w[11] = 4096; // the core's pipes share one stack image
        f.w[13] = c.start, f.w[14] = kStartHi;
        f.save(dir, c.name, 2, 0);
    }
    for (const bool kiq : {false, true}) {
        File f;
        f.w[10] = f.image(kiq ? GFX_FW_TYPE_CP_MES_KIQ : GFX_FW_TYPE_CP_MES, 4096), f.w[9] = 4096;
        f.w[13] = f.image(kiq ? GFX_FW_TYPE_MES_KIQ_STACK : GFX_FW_TYPE_MES_STACK, 4096), f.w[12] = 4096;
        f.save(dir, kiq ? GC_FILE("mes1") : GC_FILE("mes_2"), 1, 0);
    }
    File i;
    i.w[6] = i.image(GFX_FW_TYPE_IMU_I, 4096), i.w[8] = 4096;
    i.image(GFX_FW_TYPE_IMU_D, 4096), i.w[10] = 4096;
    i.save(dir, GC_FILE("imu"), 1, 0);
    File r;
    r.w[6] = r.image(GFX_FW_TYPE_RLC_G, 8192), r.w[5] = 8192;
    const uint32_t parts[][2] = {{33, GFX_FW_TYPE_RLC_RESTORE_LIST_GPM_MEM}, {37, GFX_FW_TYPE_RLC_RESTORE_LIST_SRM_MEM},
                                 {39, GFX_FW_TYPE_RLC_IRAM}, {41, GFX_FW_TYPE_RLC_DRAM_BOOT}, {45, GFX_FW_TYPE_RLC_P},
                                 {49, GFX_FW_TYPE_RLC_V}}; // the dword with the size; the offset follows
    for (const auto &p : parts) r.w[p[0] + 1] = r.image(p[1], 512), r.w[p[0]] = 512;
    r.save(dir, GC_FILE("rlc"), 2, 3);
    File u;
    u.w[6] = u.image(GFX_FW_TYPE_DMUB, 8192), u.w[8] = 8192;
    u.save(dir, NAVI33 ? "dcn_3_2_1_dmcub" : "dcn_3_2_0_dmcub", 1, 0);
    File v;
    v.w[6] = v.image(NAVI33 ? GFX_FW_TYPE_VCN : GFX_FW_TYPE_VCN1, VcnSim::kFirmware), v.w[5] = VcnSim::kFirmware, v.w[4] = VcnSim::kVersion;
    v.save(dir, NAVI33 ? "vcn_4_0_4" : "vcn_4_0_0", 1, 0);
}

#include "navi_display_sim.inc"

#include "navi_video_sim.inc"

uint32_t card_rd(void *c, uint32_t r) { return static_cast<Card *>(c)->rd(r); }
void card_wr(void *c, uint32_t r, uint32_t v) { static_cast<Card *>(c)->wr(r, v); }

} // namespace

int main(int argc, char **argv) {
    if (argc != 2) return fprintf(stderr, "usage: gfx11_sim DIR\n"), 2;
    make_firmware(argv[1]);
    if (windfall::amdgpu::NAVI(firmware_check)(argv[1])) return printf("SIM FAIL: the firmware files\n"), 1;
    windfall::amdgpu::Gfx10Vbios vbios{};
    vbios.capability = 0x400;
    int failed = 0;
    const auto check = [&](const char *name, bool pass) {
        printf("SIM %s: %s\n\n", pass ? "PASS" : "FAIL", name);
        failed += !pass;
    };
    for (int f = 0; f < kFaults; ++f) {
        Card card{Fault(f)};
        const windfall::amdgpu::Bus bus{&card, card_rd, card_wr, reinterpret_cast<volatile uint8_t *>(card.vram.data()), kBar, kDevice, 0};
        printf("--- %s\n", kFaultNames[f]);
        const int r = windfall::amdgpu::NAVI(ring_test)(bus, argv[1], vbios, {false, 150, 2000, 0});
        bool pass = !card.problems && (r == 0) == (f == NONE);
        if (f == NONE) pass = pass && card.dispatches == 3 && card.copies == 2;
        if (f == NONE)
            pass = pass && card.memory == 96 && card.watts == 150 && !windfall::amdgpu::NAVI(status)(bus) &&
                   !windfall::amdgpu::NAVI(clocks)(bus, -1, INT_MAX, -1) && card.memory == 1124 && !card.problems &&
                   !windfall::amdgpu::NAVI(reset)(bus) && card.reset;
        if (f == NONE) { // what soc21.c has the chip gate, and gfxhub_v3_0.c's bit
            const uint32_t over = card.reg[REG(GC, RLC_CGTT_MGCG_OVERRIDE)];
            pass = pass && !(over & RLC_CGTT_MGCG_OVERRIDE__GFXIP_CGCG_OVERRIDE_MASK) &&
                   !(over & RLC_CGTT_MGCG_OVERRIDE__GFXIP_MGCG_OVERRIDE_MASK) == !NAVI33 &&
                   !(card.reg[REG(GC, CP_DEBUG)] & CP_DEBUG__CPG_UTCL1_ERROR_HALT_DISABLE_MASK) == !NAVI33;
        }
        if (f >= NO_FAN) pass = pass && !card.features; // no clocks above the boot clocks without every limit
        check(kFaultNames[f], pass);
    }
    using windfall::amdgpu::is_navi32;
    static_assert(is_navi32(0x7470, 0) && is_navi32(0x747e, 0xff));
    static_assert(!is_navi32(0x747e, 0xc8) && !is_navi32(0x747e, 0xd8) && !is_navi32(0x747e, 0xdb));
    for (bool rx : {false, true}) { // On a stock Mac: started, stopped before the Mac sleeps, and started again
        if (NAVI33 && rx) break; // Navi 32's
        Card card{NONE, rx ? 12272ull << 20 : kMem};
        const windfall::amdgpu::Bus bus{&card, card_rd, card_wr, reinterpret_cast<volatile uint8_t *>(card.vram.data()), kBar,
                                         uint16_t(rx ? 0x747e : kDevice), uint8_t(rx ? 0xff : 0)};
        const auto regs = card.reg;
        const auto vram = card.vram;
        const auto high = card.high;
        bool pass = !windfall::amdgpu::NAVI(started)(bus) && !windfall::amdgpu::NAVI(ring_test)(bus, argv[1], vbios, {false, 150, 2000, 0}) &&
                    windfall::amdgpu::NAVI(started)(bus) && windfall::amdgpu::NAVI(ring_test)(bus, argv[1], vbios); // no second start
        std::vector<uint64_t> asked;
        const auto ask = [&](uint64_t how) {
            asked.push_back(how);
            if (how != WF_RESET_RESTORE) return how == WF_RESET_STOP;
            if (!card.reset) return false;
            card.power_on(regs, vram, high);
            return true;
        };
        pass = pass && windfall::amdgpu::to_power_on(bus, {ask, windfall::amdgpu::NAVI(started), windfall::amdgpu::NAVI(wait_boot), windfall::amdgpu::NAVI(reset)}) && asked == std::vector<uint64_t>{WF_RESET_STOP, WF_RESET_RESTORE};
        pass = pass && !windfall::amdgpu::NAVI(started)(bus) && !windfall::amdgpu::NAVI(ring_test)(bus, argv[1], vbios, {false, 150, 2000, 0});
        pass = pass && !windfall::amdgpu::to_power_on(bus, {[](uint64_t how) { return how == WF_RESET_STOP; }, windfall::amdgpu::NAVI(started), windfall::amdgpu::NAVI(wait_boot), windfall::amdgpu::NAVI(reset)}); // no configuration back
        check(rx ? "RX 7700 XT stopped and started again" : NAVI33 ? "stopped and started again" : "W7700 stopped and started again",
              pass && !card.problems && windfall::amdgpu::NAVI(memsize)(bus) == card.memBytes >> 20);
    }
    { // Looking at a card that is only posted must not touch its graphics engine.
        Card card{NONE};
        const windfall::amdgpu::Bus bus{&card, card_rd, card_wr, reinterpret_cast<volatile uint8_t *>(card.vram.data()), kBar, kDevice, 0};
        check("the state of a card that is only posted", !windfall::amdgpu::NAVI(status)(bus) && !card.problems);
        const int r = windfall::amdgpu::NAVI(ring_test)(bus, argv[1], vbios, {true, 0, 0, 0});
        check("a refused start without power management", r && !card.problems && !card.features && !card.dispatches);
    }
    { // What the kernel and radeonsi get
        Card card{NONE};
        windfall::amdgpu::Bus bus{&card, card_rd, card_wr, reinterpret_cast<volatile uint8_t *>(card.vram.data()), kBar, kDevice, 0};
        bus.hostBus = 0xa4c00000, bus.hostBytes = 768ull << 20;
        windfall::amdgpu::Handoff h{};
        const std::string path = std::string(argv[1]) + "/card";
        vbios.refClock = 10000;
        bool pass = !windfall::amdgpu::NAVI(init)(bus, argv[1], vbios, {}, h) && h.gfx == (NAVI33 ? WF_HANDOFF_NAVI33 : 11u) && h.fbMc == kFbMc &&
                    h.clientOffset + h.clientBytes <= std::min(kBar, card.tmrAt) && h.vramMiB == kMem >> 20 &&
                    h.keptOffset == card.tmrAt && h.kept == kTmrBytes && !h.queues &&
                    *card.at(kFbMc + h.fenceOffset) == h.fence;
        // Shaders reach the start of VRAM at its offset too, and the host window at its bus address, snooped.
        pass = pass && card.virt(1, 512ull << 20) == card.at(kFbMc + (512ull << 20));
        const uint64_t table = (uint64_t(card.reg[REG(GC, GCVM_CONTEXT1_PAGE_TABLE_BASE_ADDR_HI32)]) << 32 |
                                card.reg[REG(GC, GCVM_CONTEXT1_PAGE_TABLE_BASE_ADDR_LO32)]) - 1 - kFbPa + kFbMc;
        pass = pass && (*card.at(table + (bus.hostBus >> 21) * 8) & ~0xf80u) == (uint32_t(bus.hostBus) | 0x77);
        // Array 3 is off, and with it its two render backends
        card.reg[REG(GC, CC_GC_SA_UNIT_DISABLE)] = 1u << 3 << CC_GC_SA_UNIT_DISABLE__SA_DISABLE__SHIFT;
        pass = pass && windfall::amdgpu::NAVI(write_card)(bus, argv[1], vbios, path.c_str()) && !card.problems;
        std::string text;
        if (FILE *in = fopen(path.c_str(), "r")) {
            for (int c; (c = fgetc(in)) != EOF;) text += char(c);
            fclose(in);
        }
#if NAVI33
        for (const char *line : {"gc_version 11 0 2\n", "gl1c_kib 256\n", "gl2c_kib 2048\n", "l3_mib 32\n", "vram_mib 8176\n", "low_vram_mib 2636\n", "wgps 1 0 0xf\n", "wgps 1 1 0x0\n",
                                 "rb_mask 0x3f\n", "clocks_10khz 10000 0 0\n", "fw_mec "})
#else
        for (const char *line : {"gc_version 11 0 3\n", "gl1c_kib 256\n", "gl2c_kib 4096\n", "l3_mib 64\n", "vram_mib 16368\n", "low_vram_mib 2636\n", "wgps 1 0 0x1f\n", "wgps 1 1 0x0\n",
                                 "rb_mask 0xf3f\n", "clocks_10khz 10000 0 0\n", "fw_mec "})
#endif
            if (text.find(line) == std::string::npos) card.bad((std::string("the card's description lacks ") + line).c_str(), 0);
        check("the hand-over to the kernel", pass && !card.problems);
        Card pi{NONE}; // the Pi 5's RAM: 16 GiB from 64 GiB on the bus, so more of VRAM has 32-bit addresses
        windfall::amdgpu::Bus piBus = bus;
        piBus.cookie = &pi, piBus.vram = reinterpret_cast<volatile uint8_t *>(pi.vram.data());
        piBus.hostBus = 1ull << 36, piBus.hostBytes = 16ull << 30;
        pass = !windfall::amdgpu::NAVI(init)(piBus, argv[1], vbios, {}, h) && !pi.problems &&
               pi.virt(1, 3ull << 30) == pi.at(kFbMc + (3ull << 30));
        for (const uint64_t at : {piBus.hostBus, piBus.hostBus + piBus.hostBytes - (2u << 20)})
            pass = pass && (*pi.at(table + (at >> 21) * 8) & ~0xf80u) == (uint32_t(at) | 0x77) && 
                   *pi.at(table + (at >> 21) * 8 + 4) == (uint32_t(at >> 32) | 1u << 22);
        check("the hand-over on the Pi 5", pass);
        put_connectors(vbios);
        check("a monitor on a DisplayPort adapter", check_display(card, bus, argv[1], vbios) && !card.problems);
        check("a DisplayPort monitor", check_displayport(card, bus, argv[1], vbios) && !card.problems);
        check("several monitors", check_heads(card, bus, argv[1], vbios) && !card.problems);
        check("the desktop on several monitors", check_desktop(card, bus, argv[1], vbios) && !card.problems);
        check("the video encoder", check_video(card, bus, argv[1]) && !card.problems);
        check("the video service", check_video_server(card, bus, argv[1]) && !card.problems);
    }
    printf("%s\n", failed ? "SIMULATION FAILED" : "all simulated cards behaved as expected");
    return failed ? 1 : 0;
}

// SPDX-License-Identifier: MIT
// Runs gfx11.cpp against a simulated Navi 32: a register file, 16 GiB of VRAM behind a 256 MiB BAR, and just enough of
// the PSP, SMU, RLC and command processor to answer it. It checks the order of the steps, the addresses and the
// packets; it can't tell whether real hardware agrees. The firmware files are made up.
// Usage: gfx11_sim DIR   (DIR receives the firmware files)
#include "dp_sim.hpp"
#include "gfx11.hpp"
#include "modes.hpp"
#include "vcn_sim.hpp"
#include "video_server.hpp"
#include "../video/client.hpp"

#include <algorithm>
#include <climits>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "asic_reg/dcn/dcn_3_2_0_offset.h"
#include "asic_reg/gc/gc_11_0_3_offset.h"
#include "asic_reg/gc/gc_11_0_3_sh_mask.h"
#include "asic_reg/mmhub/mmhub_3_0_0_offset.h"
#include "asic_reg/mp/mp_13_0_0_offset.h"
#include "asic_reg/nbio/nbio_4_3_0_offset.h"
#include "amdgpu/nvd.h"
#include "amdgpu/psp_gfx_if.h"
#include "pm/swsmu/inc/pmfw_if/smu13_driver_if_v13_0_0.h"
#include "pm/swsmu/inc/pmfw_if/smu_v13_0_0_ppsmc.h"

namespace windfall::amdgpu {
int gfx_client_run_kernel(const Bus &, const char *, const char *) { return 1; } // gfx8.cpp's; nothing here compiles kernels
}

extern windfall::amdgpu::VideoBlock *gfx11_sim_killed;
windfall::amdgpu::VideoBlock *gfx11_sim_killed; // so that it doesn't count as a leak

namespace {

constexpr uint64_t kBar = 256u << 20, kMem = 16368ull << 20;
constexpr uint64_t kFbMc = 0x8000000000, kFbPa = 0x10000000; // apart, so that mixing them up shows

// Made-up bases, but for NBIO's and the PSP's first ones, which Linux has as constants: the code must use the card's table.
enum { GC, MMHUB, NBIO, MP0, MP1, DMU, VCN0, VCN1, kIps };
struct Block { uint16_t hwid; uint8_t major, minor, rev; std::vector<uint32_t> base; uint8_t inst = 0; };
const Block kBlocks[kIps] = {
    {11, 11, 0, 3, {0x1270, 0xa100, 0x1c000, 0x2402c00}},
    {34, 3, 0, 0, {0x1a100, 0x2408800}},
    {108, 4, 3, 0, {0, 0x14, 0xd20, 0x10400, 0x241b000}},
    {255, 13, 0, 10, {0x16000, 0xdc0000, 0xe00000, 0xe40000, 0x243fc00}},
    {1, 13, 0, 10, {0x16000, 0xdc0000, 0xe00000, 0xe40000, 0x243fc00}},
    {271, 3, 2, 0, {0x112, 0x1c0, 0x735c0, 0x79100, 0x2403c00}},
    {12, 4, 0, 0x80, {0x7000, 0x7400}}, // can't encode
    {12, 4, 0, 0x40, {0x7800, VcnSim::kBase}, 1},
};
#define REG(ip, name) (kBlocks[ip].base[reg##name##_BASE_IDX] + reg##name)
#define DCN41 0
#define NAVI(name) gfx11_##name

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

    // RAM that the video block may write, at a bus address above 64 GiB, and what the MM hub's VMID 0 makes of an address
    static constexpr uint64_t kRam = (1ull << 36) + (3ull << 20);
    std::vector<uint32_t> ram = std::vector<uint32_t>((8u << 20) / 4);
    uint64_t gart(uint32_t page) {
        const uint32_t lo = REG(MMHUB, MMVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32);
        const uint32_t *e = at(((uint64_t(reg[lo + 1]) << 32 | reg[lo]) & ~0xfffull) - kFbPa + kFbMc + uint64_t(page) * 8);
        return uint64_t(e[1]) << 32 | e[0];
    }
    uint32_t *video_at(uint64_t mc) {
        if (mc >= 64u << 20) return at(mc);
        const uint64_t pte = gart(uint32_t(mc >> 12)), to = (pte & 0xfffffffff000ull) + (mc & 0xffc);
        if ((pte & 0x67) == 0x67 && to >= kRam && to - kRam < ram.size() * 4) return &ram[(to - kRam) / 4];
        return bad("the video block misses its RAM", mc), at(kFbMc);
    }
    VcnSim video{reg, [this](uint64_t mc) { return video_at(mc); }, [this](const char *what, uint64_t v) { bad(what, v); }};
    Card(const Card &) = delete;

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
        if ((pte & 0x71) != 0x71 || !(pte >> 54 & 1)) return bad("page fault: not a 2 MiB page with all rights", va), at(kFbMc);
        return at((pte & 0xfffffffff000ull) - kFbPa + kFbMc + (va & 0x1fffff));
    }

    void bootloader(uint32_t cmd) {
        const uint64_t buf = uint64_t(reg[REG(MP0, MP0_SMN_C2PMSG_36)]) << 20;
        boot.push_back(cmd);
        if (cmd == 0x100000) { // long training
            if (buf + (1u << 20) > kMem || buf < kMem - (8u << 20)) bad("training data is not at the end of VRAM", buf);
            high[kMem - 0x8000] = 0x54534942;
        } else {
            const uint32_t *image = at(buf);
            if (image[0] != 0x1a6e0000u + boot.size() - 1) bad("the bootloader got the wrong image", image[0]);
        }
        reg[REG(MP0, MP0_SMN_C2PMSG_35)] = fault == REFUSE_DRIVER && cmd == 0xb0000 ? 0x80000012 : 0x80000000;
        if (cmd == 0x20000) {
            const std::vector<uint32_t> want{0x100000, 0x80000, 0x10000, 0xb0000, 0xd0000, 0xc0000, 0xe0000, 0x20000};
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
            cmd->resp.tmr_size = 0xa700000;
            break;
        case GFX_CMD_ID_SETUP_TMR: {
            const auto &t = cmd->cmd.cmd_setup_tmr;
            const uint64_t mc = uint64_t(t.buf_phy_addr_hi) << 32 | t.buf_phy_addr_lo;
            const uint64_t pa = uint64_t(t.system_phy_addr_hi) << 32 | t.system_phy_addr_lo;
            at(mc), at(mc + t.buf_size - 4);
            if (!toc || smu) bad("trusted memory belongs between the TOC and the SMU", cmd->cmd_id);
            if (mc & 0xfffff || t.buf_size != 0xa700000) bad("trusted memory misplaced", mc);
            if (pa - kFbPa != mc - kFbMc) bad("trusted memory's physical address is wrong", pa);
            tmr = true, tmrAt = mc - kFbMc;
            break;
        }
        case GFX_CMD_ID_LOAD_IP_FW: {
            const auto &l = cmd->cmd.cmd_load_ip_fw;
            const uint32_t *image = at(uint64_t(l.fw_phy_addr_hi) << 32 | l.fw_phy_addr_lo);
            if (l.fw_type == GFX_FW_TYPE_VCN1_RAM) {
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
            if (l.fw_type == GFX_FW_TYPE_VCN1) video.firmware = true;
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
        return reg[r];
    }
    void wr(uint32_t r, uint32_t v) {
        check_gfx(r);
        const uint32_t before = std::exchange(reg[r], v);
        display_engine(r, v);
        video.write(r, before, v);
        const uint32_t gcEng = regGCVM_INVALIDATE_ENG1_REQ - regGCVM_INVALIDATE_ENG0_REQ;
        const uint32_t mmEng = regMMVM_INVALIDATE_ENG1_REQ - regMMVM_INVALIDATE_ENG0_REQ;
        if (r == REG(GC, GCVM_INVALIDATE_ENG0_REQ) + 17 * gcEng) reg[REG(GC, GCVM_INVALIDATE_ENG0_ACK) + 17 * gcEng] = 1;
        if (r == REG(MMHUB, MMVM_INVALIDATE_ENG0_REQ) + 17 * mmEng) reg[REG(MMHUB, MMVM_INVALIDATE_ENG0_ACK) + 17 * mmEng] = 1;
        if (r == REG(MP0, MP0_SMN_C2PMSG_35)) bootloader(v);
        if (r == REG(MP0, MP0_SMN_C2PMSG_64)) reg[r] = 0x80000000;
        if (r == REG(MP0, MP0_SMN_C2PMSG_67)) psp_ring(v);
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

    uint32_t smu_message(uint32_t msg, uint32_t arg, uint32_t &answer) { // smu_v13_0_0_ppt.c's side of it
        if (!smu) return PPSMC_Result_Failed;
        const auto half = [arg](uint64_t &v, bool high) { v = high ? (v & 0xffffffff) | uint64_t(arg) << 32 : v >> 32 << 32 | arg; };
        switch (msg) {
        case PPSMC_MSG_GetSmuVersion: answer = 0x00505500; break;
        case PPSMC_MSG_GetDriverIfVersion: answer = SMU13_0_0_DRIVER_IF_VERSION; break;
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
        const uint32_t ip = 64, die = ip + 80;
        p32(0, 0x28211407), p16(12, ip);
        p32(ip, 0x53445049), p16(ip + 4, 3), p16(ip + 12, 1), p16(ip + 16, die);
        p16(die + 2, kIps + 16);
        uint32_t o = die + 4;
        for (const Block &b : kBlocks) {
            const uint8_t rev = fault == OTHER_HUB && b.hwid == 34 ? 2 : b.rev;
            p16(o, b.hwid), t[o + 2] = b.inst, t[o + 3] = uint8_t(b.base.size()), t[o + 4] = b.major, t[o + 5] = b.minor, t[o + 6] = rev;
            for (size_t k = 0; k < b.base.size(); ++k) p32(o + 8 + 4 * k, b.base[k]);
            o += 8 + 4 * uint32_t(b.base.size());
        }
        for (uint32_t i = 0; i < 16; ++i, o += 8) p16(o, 150), t[o + 2] = uint8_t(i), t[o + 4] = 8; // memory controllers
        p16(20, o);
        p32(o, 0x4347), p16(o + 4, 1), p16(o + 6, 2);
        const uint32_t gc[] = {3, 5, 0, 4}; // the W7700 has 24 WGPs in three engines; the rest is left out
        for (uint32_t i = 0; i < 4; ++i) p32(o + 12 + 4 * i, gc[i]);
        p32(o + 12 + 4 * 16, 2);
        const uint32_t caches[] = {32, 1, 32, 16, 1, 256, 4096}; // KiB where they are sizes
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
        reg[REG(MP0, MP0_SMN_C2PMSG_35)] = 0x80000000;
        reg[REG(DMU, HPD3_DC_HPD_INT_STATUS)] = 0x12, reg[REG(DMU, DC_I2C_ARBITRATION)] = 1;
        reg[REG(DMU, DMCUB_CNTL2)] = 1, reg[REG(DMU, DCHUBBUB_GLOBAL_TIMER_CNTL)] = 0x1002;
        reg[REG(DMU, DCN_VM_FB_LOCATION_BASE)] = uint32_t(kFbMc >> 24); // as UEFI leaves it
        reg[REG(DMU, DC_GPIO_DDC4_MASK)] = 0xcf410101, reg[REG(DMU, DC_GPIO_DDC4_Y)] = 0x101; // the adapter's pull-ups
        if (f == PSP_RUNS) reg[REG(MP0, MP0_SMN_C2PMSG_81)] = 1;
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
    const uint32_t boot[][2] = {{3, 1}, {2, 2}, {1, 7}, {7, 3}, {8, 4}, {9, 5}, {4, 99}, {10, 6}}; // type, step
    s.w[6] = 512, s.w[8] = 8;
    for (uint32_t i = 0; i < 8; ++i) {
        const uint32_t at = s.image(boot[i][1], 4096), d = 9 + 4 * i;
        s.w[d] = boot[i][0], s.w[d + 2] = at - 512, s.w[d + 3] = 4096;
    }
    s.save(dir, "psp_13_0_10_sos", 2, 0);
    File m;
    m.w[6] = m.image(GFX_FW_TYPE_SMU, 8192), m.w[5] = 8192;
    m.save(dir, "smu_13_0_10", 2, 1);
    File d;
    d.w[6] = d.image(GFX_FW_TYPE_SDMA_UCODE_TH0, 4096), d.w[9] = 4096;
    d.w[12] = d.image(GFX_FW_TYPE_SDMA_UCODE_TH1, 4096), d.w[13] = 4096;
    d.save(dir, "sdma_6_0_3", 2, 0);
    const struct { const char *name; uint32_t type, start; } cores[] = {
        {"gc_11_0_3_pfp", GFX_FW_TYPE_RS64_PFP, kPfpStart}, {"gc_11_0_3_me", GFX_FW_TYPE_RS64_ME, kMeStart},
        {"gc_11_0_3_mec", GFX_FW_TYPE_RS64_MEC, kMecStart}};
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
        f.save(dir, kiq ? "gc_11_0_3_mes1" : "gc_11_0_3_mes_2", 1, 0);
    }
    File i;
    i.w[6] = i.image(GFX_FW_TYPE_IMU_I, 4096), i.w[8] = 4096;
    i.image(GFX_FW_TYPE_IMU_D, 4096), i.w[10] = 4096;
    i.save(dir, "gc_11_0_3_imu", 1, 0);
    File r;
    r.w[6] = r.image(GFX_FW_TYPE_RLC_G, 8192), r.w[5] = 8192;
    const uint32_t parts[][2] = {{33, GFX_FW_TYPE_RLC_RESTORE_LIST_GPM_MEM}, {37, GFX_FW_TYPE_RLC_RESTORE_LIST_SRM_MEM},
                                 {39, GFX_FW_TYPE_RLC_IRAM}, {41, GFX_FW_TYPE_RLC_DRAM_BOOT}, {45, GFX_FW_TYPE_RLC_P},
                                 {49, GFX_FW_TYPE_RLC_V}}; // the dword with the size; the offset follows
    for (const auto &p : parts) r.w[p[0] + 1] = r.image(p[1], 512), r.w[p[0]] = 512;
    r.save(dir, "gc_11_0_3_rlc", 2, 3);
    File u;
    u.w[6] = u.image(GFX_FW_TYPE_DMUB, 8192), u.w[8] = 8192;
    u.save(dir, "dcn_3_2_0_dmcub", 1, 0);
    File v;
    v.w[6] = v.image(GFX_FW_TYPE_VCN1, VcnSim::kFirmware), v.w[5] = VcnSim::kFirmware, v.w[4] = 0x09118037;
    v.save(dir, "vcn_4_0_0", 1, 0);
}

#include "navi_display_sim.inc"

// Two sessions at once, whose streams ci/gfx11_sim.sh decodes; then a block that hangs, and a process that was killed.
bool check_video(Card &c, const windfall::amdgpu::Bus &bus, const std::string &dir) {
    using namespace windfall::vcn;
    const auto fail = [](const char *what) { return printf("SIM: video: %s\n", what), false; };
    struct Stream { const char *name; Format f; std::unique_ptr<Encoder> encoder; Encoder::Buffers b; std::vector<uint8_t> out; uint64_t base; };
    std::vector<Stream> streams;
    const auto add = [&](const char *name, Format f) { streams.push_back({name, f, nullptr, {}, headers(f), 0}); };
    Format f;
    f.width = 330, f.height = 242, f.profile = 66, f.keyInterval = 4;
    add("baseline.h264", f);
    f.width = 1280, f.height = 720, f.profile = 100, f.bitrate = 5000000, f.primaries = f.transfer = f.matrix = 1;
    add("high.h264", f);
    f.hevc = 1, f.fpsNum = 30000, f.fpsDen = 1001, f.height = 714;
    add("main.hevc", f);
    auto v = windfall::amdgpu::gfx11_video(bus, dir.c_str());
    if (!v || !c.video.running || v->interface() != 24) return fail("it does not start");
    const auto put = [&](uint64_t at, uint32_t x) { c.vram[at / 4] = x; };
    uint64_t next = 224u << 20;
    for (Stream &s : streams) {
        const Layout l(s.f);
        s.encoder = std::make_unique<Encoder>(s.f, v->interface()), s.base = next;
        s.b.session = v->address(next), next += kSessionBytes;
        s.b.references = v->address(next), next += l.references;
        s.b.feedback = v->address(next), next += kFeedbackBytes;
        s.b.input = v->address(next), next += l.input;
        s.b.bitstream = v->address(next), next += l.bitstream, s.b.offset = 0;
        if (next > kBar || !v->run(s.encoder->begin(s.b))) return fail("a session does not begin");
    }
    if (c.video.sessions != streams.size()) return fail("the sessions mix");
    FILE *raw = fopen((dir + "/baseline.nv12").c_str(), "wb");
    if (!raw) return fail("no file");
    std::vector<uint8_t> shown;
    for (unsigned n = 0; n < 9; ++n)
        for (Stream &s : streams) {
            const Layout l(s.f);
            const bool key = s.encoder->next_is_key();
            const uint64_t in = s.b.input - v->address(0), out = s.b.bitstream - v->address(0), back = s.b.feedback - v->address(0);
            for (uint32_t i = 0; i < l.input; i += 4) put(in + i, (i * 2654435761u + n) & (i % 1024 < 960 ? ~0u : 0)); // zeros too
            put(back + 4, 0);
            if (!v->run(s.encoder->frame(s.b))) return fail("a frame fails");
            const uint32_t bytes = coded_bytes([&](unsigned i) { return c.vram[(back + 4 * i) / 4]; });
            if (!bytes || bytes > l.bitstream) return fail("a frame has no size");
            const auto *p = reinterpret_cast<const uint8_t *>(&c.vram[out / 4]);
            s.out.insert(s.out.end(), p, p + bytes);
            if (&s != &streams[0]) continue;
            if (key) { // what a decoder shows of it, until the next key frame
                shown.clear();
                const auto *q = reinterpret_cast<const uint8_t *>(&c.vram[in / 4]);
                for (uint32_t i = 0; i < s.f.height * 3 / 2; ++i) {
                    const uint8_t *row = q + (i < s.f.height ? i : l.height + i - s.f.height) * l.pitch;
                    shown.insert(shown.end(), row, row + s.f.width);
                }
            }
            fwrite(shown.data(), 1, shown.size(), raw);
        }
    fclose(raw);
    for (Stream &s : streams) {
        if (!v->run(s.encoder->end(s.b))) return fail("a session does not end");
        FILE *file = fopen((dir + "/" + s.name).c_str(), "wb");
        if (!file) return fail("no file");
        fwrite(s.out.data(), 1, s.out.size(), file), fclose(file);
    }
    v.reset();
    if (c.video.sessions || c.video.powered || c.video.frames != 27) return fail("it does not stop");
    if (!(v = windfall::amdgpu::gfx11_video(bus, dir.c_str()))) return fail("it does not start again");
    c.video.hang = true;
    if (v->run({0}) || v->run({0})) return fail("a hang is not noticed");
    v.reset();
    if (c.video.powered) return fail("a stuck block keeps its power");
    c.video.hang = false;
    // Killed: nobody has stopped it
    if (!(v = windfall::amdgpu::gfx11_video(bus, dir.c_str()))) return fail("it does not start after a hang");
    auto second = windfall::amdgpu::gfx11_video(bus, dir.c_str());
    const bool ok = second && c.video.powered;
    second.reset(), gfx11_sim_killed = v.release(); // its owner never stops it
    return ok && !c.video.powered;
}

// `windfall-amdgpu video` with two programs at once, one that goes away in the middle, and a block that hangs.
bool check_video_server(Card &c, const windfall::amdgpu::Bus &bus, const std::string &dir) {
    using namespace windfall;
    const auto fail = [](const char *what) { return printf("SIM: video service: %s\n", what), false; };
    const std::string path = dir + "/video.sock";
    std::map<uint64_t, uint64_t> taken; // offset, bytes
    int starts = 0, result = -1;
    VideoHost host;
    host.vram = bus.vram, host.idleMs = 700;
    host.start = [&] { return ++starts, windfall::amdgpu::gfx11_video(bus, dir.c_str()); };
    host.allocate = [&](uint64_t bytes, bool, uint64_t &offset) {
        offset = 224u << 20;
        for (const auto &[at, size] : taken) {
            if (offset + bytes <= at) break;
            offset = (at + size + 4095) & ~4095ull;
        }
        if (offset + bytes > kBar || !taken.emplace(offset, bytes).second) return false;
        memset(const_cast<uint8_t *>(bus.vram) + offset, 0xdb, bytes); // what others leave there
        return true;
    };
    host.clear = [&](uint64_t offset, uint64_t bytes) { return memset(const_cast<uint8_t *>(bus.vram) + offset, 0, bytes), true; };
    host.memory = [&](uint64_t bytes, windfall::amdgpu::HostMemory &m) {
        static uint64_t given = 0; // small pieces that don't follow each other
        const uint64_t at = given += 128u << 10;
        bytes = 64u << 10;
        if (at + bytes > c.ram.size() * 4) return false;
        m = {Card::kRam + at, bytes, reinterpret_cast<volatile uint8_t *>(c.ram.data()) + at};
        return true;
    };
    host.release = [&](uint64_t offset) { if (!taken.erase(offset)) c.bad("VRAM is given back twice", offset); };
    std::thread server([&] { result = serve_video(host, path.c_str()); });
    const auto wait = [](const std::function<bool()> &what) {
        for (int i = 0; i < 300; ++i, usleep(10000))
            if (what()) return true;
        return false;
    };
    const auto program = [&](uint32_t seed, unsigned frames, bool leaves) {
        vcn::Format f;
        f.width = 330, f.height = 242, f.profile = 66;
        video::Client client(bus.vram, kBar);
        if (!client.open(f, path.c_str())) return false;
        std::vector<uint8_t> stream = vcn::headers(f), one, shown, last;
        std::vector<uint8_t> luma(340 * 242), chroma(336 * 121);
        for (unsigned n = 0; n < frames; ++n) {
            for (size_t i = 0; i < luma.size(); ++i) luma[i] = uint8_t(i * seed + n + 1);
            for (size_t i = 0; i < chroma.size(); ++i) chroma[i] = uint8_t(i * seed / 3 + n + 1);
            client.put(n % video::kSlots, luma.data(), 340, chroma.data(), 336);
            bool key = false;
            if (!client.encode(n % video::kSlots, n == 5, one, key) || key != (n == 0 || n == 5)) return false;
            if (vcn::nal_units(one.data(), one.size()).size() != 1) return false;
            stream.insert(stream.end(), one.begin(), one.end());
            if (key) {
                last.clear();
                for (size_t y = 0; y < 242; ++y) last.insert(last.end(), &luma[y * 340], &luma[y * 340] + 330);
                for (size_t y = 0; y < 121; ++y) last.insert(last.end(), &chroma[y * 336], &chroma[y * 336] + 330);
            }
            shown.insert(shown.end(), last.begin(), last.end());
        }
        if (leaves) return true;
        // And back
        video::AvcStream reader;
        video::DecoderClient decoder(bus.vram, kBar);
        std::vector<uint8_t> slices, seen;
        uint32_t n = 0;
        for (const auto &units : video::pictures(stream, false)) {
            vcn::Picture p;
            vcn::CodedFormat coded;
            video::Crop crop;
            if (reader.picture(units, p, slices) != video::Stream::READY || !reader.format(coded, crop) || reader.order() != int32_t(n % 5 * 2)) return false;
            if (!n && !decoder.open(coded, path.c_str())) return false;
            const uint32_t slot = n++ % video::kSlots;
            if (!decoder.put(slot, slices) || !decoder.decode(slot, p)) return false;
            const size_t at = seen.size();
            seen.resize(at + 330 * 363);
            decoder.get(slot, crop, &seen[at], 330, &seen[at + 330 * 242], 330);
        }
        if (n != frames || seen != shown) return false;
        const std::string name = dir + "/service" + std::to_string(seed);
        for (const auto &[suffix, data] : {std::pair{".h264", &stream}, std::pair{".nv12", &shown}}) {
            FILE *file = fopen((name + suffix).c_str(), "wb");
            if (!file) return false;
            fwrite(data->data(), 1, data->size(), file), fclose(file);
        }
        return true;
    };
    bool ok[3] = {};
    const bool up = wait([&] { const int fd = video::connect_to(path.c_str()); return fd >= 0 && !close(fd); });
    if (up) {
        std::thread a([&] { ok[0] = program(7, 8, false); }), b([&] { ok[1] = program(11, 8, false); });
        ok[2] = program(13, 2, true);
        a.join(), b.join();
    }
    const bool off = wait([&] { return !c.video.powered; });
    vcn::Format bad;
    bad.width = 100;
    video::Client refused(bus.vram, kBar);
    const bool strict = !refused.open(bad, path.c_str());
    const bool again = program(17, 1, true);
    kill(getpid(), SIGTERM), server.join();
    if (!up || !ok[0] || !ok[1] || !ok[2]) return fail("a stream fails");
    if (std::all_of(c.ram.begin(), c.ram.end(), [](uint32_t v) { return !v; })) return fail("no picture came through RAM");
    if (c.gart((32u << 20) >> 12) & 2) return fail("the block keeps its way to RAM");
    if (!off || !strict || !again || starts != 2 || result || c.video.powered || !taken.empty()) return fail("it does not clean up");
    host.memory = nullptr; // now they stay in VRAM
    server = std::thread([&] { result = serve_video(host, path.c_str()); });
    if (!wait([&] { const int fd = video::connect_to(path.c_str()); return fd >= 0 && !close(fd); }) || !program(19, 8, false)) return fail("a stream without shared RAM fails");
    vcn::Format f;
    f.width = 640, f.height = 360, f.hevc = 1;
    bool key = false;
    std::vector<uint8_t> one;
    bool hangs = false;
    {
        video::Client client(bus.vram, kBar);
        hangs = wait([&] { const int fd = video::connect_to(path.c_str()); return fd >= 0 && !close(fd); }) && client.open(f, path.c_str()) &&
                client.encode(0, false, one, key);
        c.video.hang = true;
        hangs = hangs && !client.encode(1, false, one, key);
    }
    server.join();
    c.video.hang = false;
    return hangs && result == 1 ? true : fail("a hang does not end it");
}

uint32_t card_rd(void *c, uint32_t r) { return static_cast<Card *>(c)->rd(r); }
void card_wr(void *c, uint32_t r, uint32_t v) { static_cast<Card *>(c)->wr(r, v); }

} // namespace

int main(int argc, char **argv) {
    if (argc != 2) return fprintf(stderr, "usage: gfx11_sim DIR\n"), 2;
    make_firmware(argv[1]);
    if (windfall::amdgpu::gfx11_firmware_check(argv[1])) return printf("SIM FAIL: the firmware files\n"), 1;
    windfall::amdgpu::Gfx10Vbios vbios{};
    vbios.capability = 0x400;
    int failed = 0;
    const auto check = [&](const char *name, bool pass) {
        printf("SIM %s: %s\n\n", pass ? "PASS" : "FAIL", name);
        failed += !pass;
    };
    for (int f = 0; f < kFaults; ++f) {
        Card card{Fault(f)};
        const windfall::amdgpu::Bus bus{&card, card_rd, card_wr, reinterpret_cast<volatile uint8_t *>(card.vram.data()), kBar, 0x7470, 0};
        printf("--- %s\n", kFaultNames[f]);
        const int r = windfall::amdgpu::gfx11_ring_test(bus, argv[1], vbios, {false, 150, 2000, 0});
        bool pass = !card.problems && (r == 0) == (f == NONE);
        if (f == NONE) pass = pass && card.dispatches == 3 && card.copies == 2;
        if (f == NONE)
            pass = pass && card.memory == 96 && card.watts == 150 && !windfall::amdgpu::gfx11_status(bus) &&
                   !windfall::amdgpu::gfx11_clocks(bus, -1, INT_MAX, -1) && card.memory == 1124 && !card.problems &&
                   !windfall::amdgpu::gfx11_reset(bus) && card.reset;
        if (f >= NO_FAN) pass = pass && !card.features; // no clocks above the boot clocks without every limit
        check(kFaultNames[f], pass);
    }
    { // Looking at a card that is only posted must not touch its graphics engine.
        Card card{NONE};
        const windfall::amdgpu::Bus bus{&card, card_rd, card_wr, reinterpret_cast<volatile uint8_t *>(card.vram.data()), kBar, 0x7470, 0};
        check("the state of a card that is only posted", !windfall::amdgpu::gfx11_status(bus) && !card.problems);
        const int r = windfall::amdgpu::gfx11_ring_test(bus, argv[1], vbios, {true, 0, 0, 0});
        check("a refused start without power management", r && !card.problems && !card.features && !card.dispatches);
    }
    { // What the kernel and radeonsi get
        Card card{NONE};
        windfall::amdgpu::Bus bus{&card, card_rd, card_wr, reinterpret_cast<volatile uint8_t *>(card.vram.data()), kBar, 0x7470, 0};
        bus.hostBus = 0xa4c00000, bus.hostBytes = 768ull << 20;
        windfall::amdgpu::Handoff h{};
        const std::string path = std::string(argv[1]) + "/card";
        vbios.refClock = 10000;
        bool pass = !windfall::amdgpu::gfx11_init(bus, argv[1], vbios, {}, h) && h.gfx == 11 && h.fbMc == kFbMc &&
                    h.clientOffset + h.clientBytes <= std::min(kBar, card.tmrAt) && h.vramMiB == kMem >> 20 &&
                    *card.at(kFbMc + h.fenceOffset) == h.fence;
        // Shaders reach the start of VRAM at its offset too, and the host window at its bus address, snooped.
        pass = pass && card.virt(1, 512ull << 20) == card.at(kFbMc + (512ull << 20));
        const uint64_t table = (uint64_t(card.reg[REG(GC, GCVM_CONTEXT1_PAGE_TABLE_BASE_ADDR_HI32)]) << 32 |
                                card.reg[REG(GC, GCVM_CONTEXT1_PAGE_TABLE_BASE_ADDR_LO32)]) - 1 - kFbPa + kFbMc;
        pass = pass && (*card.at(table + (bus.hostBus >> 21) * 8) & ~0xf80u) == (uint32_t(bus.hostBus) | 0x77);
        // Array 3 is off, and with it its two render backends
        card.reg[REG(GC, CC_GC_SA_UNIT_DISABLE)] = 1u << 3 << CC_GC_SA_UNIT_DISABLE__SA_DISABLE__SHIFT;
        pass = pass && windfall::amdgpu::gfx11_write_card(bus, argv[1], vbios, path.c_str()) && !card.problems;
        std::string text;
        if (FILE *in = fopen(path.c_str(), "r")) {
            for (int c; (c = fgetc(in)) != EOF;) text += char(c);
            fclose(in);
        }
        for (const char *line : {"gc_version 11 0 3\n", "gl1c_kib 256\n", "gl2c_kib 4096\n", "l3_mib 64\n", "vram_mib 16368\n", "low_vram_mib 2636\n", "wgps 1 0 0x1f\n", "wgps 1 1 0x0\n",
                                 "rb_mask 0xf3f\n", "clocks_10khz 10000 0 0\n", "fw_mec "})
            if (text.find(line) == std::string::npos) card.bad((std::string("the card's description lacks ") + line).c_str(), 0);
        check("the hand-over to the kernel", pass && !card.problems);
        Card pi{NONE}; // the Pi 5's RAM: 16 GiB from 64 GiB on the bus, so more of VRAM has 32-bit addresses
        windfall::amdgpu::Bus piBus = bus;
        piBus.cookie = &pi, piBus.vram = reinterpret_cast<volatile uint8_t *>(pi.vram.data());
        piBus.hostBus = 1ull << 36, piBus.hostBytes = 16ull << 30;
        pass = !windfall::amdgpu::gfx11_init(piBus, argv[1], vbios, {}, h) && !pi.problems &&
               pi.virt(1, 3ull << 30) == pi.at(kFbMc + (3ull << 30));
        for (const uint64_t at : {piBus.hostBus, piBus.hostBus + piBus.hostBytes - (2u << 20)})
            pass = pass && (*pi.at(table + (at >> 21) * 8) & ~0xf80u) == (uint32_t(at) | 0x77) && 
                   *pi.at(table + (at >> 21) * 8 + 4) == (uint32_t(at >> 32) | 1u << 22);
        check("the hand-over on the Pi 5", pass);
        put_connectors(vbios);
        check("a monitor on a DisplayPort adapter", check_display(card, bus, argv[1], vbios) && !card.problems);
        check("a DisplayPort monitor", check_displayport(card, bus, argv[1], vbios) && !card.problems);
        check("the video encoder", check_video(card, bus, argv[1]) && !card.problems);
        check("the video service", check_video_server(card, bus, argv[1]) && !card.problems);
    }
    printf("%s\n", failed ? "SIMULATION FAILED" : "all simulated cards behaved as expected");
    return failed ? 1 : 0;
}

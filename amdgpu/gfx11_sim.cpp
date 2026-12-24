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

namespace pectin::amdgpu {
int gfx_client_run_kernel(const Bus &, const char *, const char *) { return 1; } // gfx8.cpp's; nothing here compiles kernels
}

extern pectin::amdgpu::VideoBlock *gfx11_sim_killed;
pectin::amdgpu::VideoBlock *gfx11_sim_killed; // so that it doesn't count as a leak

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
    std::vector<uint32_t> display; // the display firmware's commands: sub type, size, then the first payload dwords
    std::vector<uint8_t> i2c;
    size_t i2cAt = 0;
    uint32_t held[PPCLK_COUNT] = {}; // the display's clocks
    uint64_t rptr = 0;
    unsigned problems = 0, dispatches = 0, copies = 0;
    bool toc = false, tmr = false, smu = false, autoload = false, tables = false, btc = false, powered = false, reset = false;
    uint64_t features = 0, driver = 0, tmrAt = 0;
    uint32_t memory = 0, watts = 0; // the clock it is held at, the power limit
    uint32_t started[3] = {};       // where PFP, ME and MEC begin, latched by a reset

    VcnSim video{reg, [this](uint64_t mc) { return at(mc); }, [this](const char *what, uint64_t v) { bad(what, v); }};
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
            if (!tmr) bad("firmware loaded before the trusted memory exists", l.fw_type);
            if (l.fw_type == GFX_FW_TYPE_SMU) smu = true;
            else if (!smu) bad("the SMU's firmware must be first", l.fw_type);
            const bool stack = l.fw_type >= GFX_FW_TYPE_RS64_PFP_P0_STACK && l.fw_type <= GFX_FW_TYPE_RS64_MEC_P3_STACK;
            if (image[0] != 0x1a6e0000u + (stack ? uint32_t(GFX_FW_TYPE_RS64_PFP_P0_STACK) : uint32_t(l.fw_type))) bad("an image under another image's type", image[0]);
            if (fault == REFUSE_FIRMWARE && l.fw_type == GFX_FW_TYPE_RS64_ME) status = 0xffff000d;
            loaded.push_back(l.fw_type);
            if (l.fw_type == GFX_FW_TYPE_VCN1) {
                video.firmware = kFbMc + tmrAt + (5u << 20);
                cmd->resp.fw_addr_lo = uint32_t(video.firmware), cmd->resp.fw_addr_hi = uint32_t(video.firmware >> 32);
            }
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

    // A monitor with 1920x1080 at 60 Hz and 1280x720 behind a passive adapter in the DisplayPort connector on DDC4
    static std::vector<uint8_t> edid() {
        std::vector<uint8_t> e(256);
        const auto put = [&](size_t at, std::initializer_list<int> v) { for (const int x : v) e[at++] = uint8_t(x); };
        put(0, {0, 255, 255, 255, 255, 255, 255, 0, 0x5c, 0x85, 1, 0});
        for (unsigned i = 38; i < 54; ++i) e[i] = 1;
        put(54, {0x02, 0x3a, 0x80, 0x18, 0x71, 0x38, 0x2d, 0x40, 0x58, 0x2c, 0x45, 0, 0, 0, 0, 0, 0, 0x1e});
        put(72, {0x56, 0x5e, 0x00, 0xa0, 0xa0, 0xa0, 0x29, 0x50, 0x30, 0x20, 0x35, 0, 0, 0, 0, 0, 0, 0x1a}); // too fast for the adapter
        put(90, {0x01, 0x1d, 0x00, 0x72, 0x51, 0xd0, 0x1e, 0x20, 0x6e, 0x28, 0x55, 0, 0, 0, 0, 0, 0, 0x1e});
        put(90 + 18, {0, 0, 0, 0xfc, 0, 'S', 'i', 'm', '\n', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' '});
        put(126, {1});
        // Sound: PCM at 48 kHz with 16 and 24 bits, AC-3; front speakers; HDMI 1.4b
        put(128, {2, 3, 4 + 7 + 4 + 6, 0, 0x26, 0x09, 0x04, 0x05, 0x15, 0x07, 0x50, 0x83, 1, 0, 0, 0x65, 0x03, 0x0c, 0, 0x10, 0});
        for (const size_t b : {0, 128}) {
            uint8_t sum = 0;
            for (unsigned i = 0; i < 127; ++i) sum = uint8_t(sum + e[b + i]);
            e[b + 127] = uint8_t(-sum);
        }
        return e;
    }
    std::map<uint32_t, uint32_t> sound; // the first endpoint's registers
    bool announced() const { return sound.count(0x54) && sound.at(0x54) >> 31; }
    bool i2cStuck = false; // until a SOFT_RESET
    void i2c_transfer(uint32_t control) {
        const uint32_t first = reg[REG(DMU, DC_I2C_TRANSACTION0)], second = reg[REG(DMU, DC_I2C_TRANSACTION1)];
        if ((control >> 8 & 7) != 3 || !(reg[REG(DMU, DC_I2C_DDC4_SETUP)] >> 6 & 1)) bad("I2C on a line without a monitor", control);
        if (!(reg[REG(DMU, DC_GPIO_AUX_CTRL_5)] >> 15 & 1) || reg[REG(DMU, DC_GPIO_DDC4_MASK)] & 0x10101 ||
            (reg[REG(DMU, PHY_AUX_CNTL)] >> 16 & 3) != 1)
            bad("I2C on pins that are an AUX channel", control);
        if (first != 0x11100 || (second & 0xffff) != 0x3101 || i2c[2] != (i2c[0] | 1)) bad("odd I2C transactions", first);
        const uint8_t to = i2c[0] >> 1;
        reg[REG(DMU, DC_I2C_SW_STATUS)] = to == 0x50 ? 4 : 0x100; // this adapter doesn't say what it is
        for (uint32_t i = 0; to == 0x50 && i < second >> 16; ++i) i2c[3 + i] = edid()[(i2c[1] + i) % 256];
    }
    // A DisplayPort monitor on DDC5, and what link 4 sends it
    DpMonitor dp;
    static DpMonitor::Block aux() {
        return {REG(DMU, DP_AUX4_AUX_CONTROL), REG(DMU, DP_AUX4_AUX_SW_CONTROL), REG(DMU, DP_AUX4_AUX_ARB_CONTROL),
                REG(DMU, DP_AUX4_AUX_INTERRUPT_CONTROL), REG(DMU, DP_AUX4_AUX_SW_STATUS), REG(DMU, DP_AUX4_AUX_SW_DATA)};
    }
    void dp_link(uint32_t r, uint32_t v) {
        if (r == aux().softwareControl && v & 1 && (!(reg[REG(DMU, DC_GPIO_DDC5_MASK)] >> 16 & 1) || reg[REG(DMU, DC_GPIO_AUX_CTRL_5)] >> 16 & 1))
            bad("an AUX request on pins that are DDC lines", v);
        const uint32_t back = reg[REG(DMU, DIG4_DIG_BE_CNTL)];
        dp.fed = back >> 8 & 1 && !(back >> 16 & 7);
        dp.pattern = reg[REG(DMU, DP4_DP_LINK_CNTL)] >> 4 & 1 ? 0 : uint8_t(reg[REG(DMU, DP4_DP_DPHY_TRAINING_PATTERN_SEL)] + 1);
        dp.write(aux(), reg, r, v);
        if (r == REG(DMU, DP0_DP_VID_STREAM_CNTL)) reg[r] = (v & ~(1u << 16)) | (v & 1) << 16;
    }
    void dp_command(const uint32_t *c) { // the display firmware's transmitter command
        const uint8_t link = c[1] & 0xff, action = c[1] >> 8 & 0xff, what = c[1] >> 16 & 0xff, lanes = uint8_t(c[1] >> 24);
        if (link != 4) return;
        if (action == 11) dp.drive = what;
        else dp.on = action && !what, dp.lanes = lanes, dp.rate = uint8_t(c[2] / 2700), dp.drive = 0;
        if (dp.on && lanes != reg[REG(DMU, DP4_DP_CONFIG)] + 1) bad("the link has another number of lanes", lanes);
    }
    void display_engine(uint32_t r, uint32_t v) {
        dp_link(r, v);
        if (r == REG(DMU, DC_I2C_ARBITRATION)) reg[r] = v >> 21 & 1 ? 1 : v >> 20 & 1 ? 5 : reg[r];
        if (r == REG(DMU, DC_I2C_DATA)) {
            if (v >> 31) i2cAt = v >> 16 & 0x3ff;
            if (v & 1) return;
            i2c.resize(300), i2c[i2cAt++] = uint8_t(v >> 8);
        }
        if (r == REG(DMU, DC_I2C_CONTROL)) {
            if (v & 2) i2cStuck = false;
            if (v & 1 && i2cStuck) reg[REG(DMU, DC_I2C_SW_STATUS)] = 1;
            else if (v & 1) i2c_transfer(v);
        }
        if (r == REG(DMU, DIG0_AFMT_CNTL)) reg[r] = (v & ~0x100u) | (v & 1) << 8;
        if (r == REG(DMU, AZF0ENDPOINT0_AZALIA_F0_CODEC_ENDPOINT_DATA)) {
            const uint32_t index = reg[REG(DMU, AZF0ENDPOINT0_AZALIA_F0_CODEC_ENDPOINT_INDEX)];
            if (index != 0x54 && !(sound[0x54] & 1)) bad("a sound register while its clock may be off", index);
            sound[index] = v;
        }
        if (r == REG(DMU, DOMAIN0_PG_CONFIG)) {
            if (!(reg[REG(DMU, DC_IP_REQUEST_CNTL)] & 1)) bad("a pipe's power switched without asking", v);
            reg[REG(DMU, DOMAIN0_PG_STATUS)] = v >> 8 & 1 ? 2u << 30 : 0;
        }
        if (r == REG(DMU, DENTIST_DISPCLK_CNTL)) reg[r] = v | 3u << 19;
        if (r == REG(DMU, OTG0_OTG_CLOCK_CONTROL)) reg[r] = v | (v & 1) << 8;
        if (r == REG(DMU, OTG0_OTG_CONTROL)) reg[r] = (v & ~(1u << 16)) | (v & 1) << 16;
        if (r == REG(DMU, OTG0_OTG_MASTER_UPDATE_LOCK)) reg[r] = v | (v & 1) << 8;
        if (r == REG(DMU, DIG0_DIG_FIFO_CTRL0)) reg[r] = v | (v >> 1 & 1) << 20;
        if (r == REG(DMU, DMCUB_CNTL2) && !(v & 1) && reg[REG(DMU, DMCUB_CNTL)] >> 16 & 1) {
            if (loaded.empty() || loaded.back() != GFX_FW_TYPE_DMUB) bad("the display controller starts without its firmware", v);
            if (reg[REG(DMU, MMHUBBUB_SOFT_RESET)] & 1u << 8) bad("the display controller's memory is in reset", v);
            reg[REG(DMU, DMCUB_SCRATCH0)] = 3;
            reg[REG(DMU, DCHUBBUB_GLOBAL_TIMER_CNTL)] = 0x1002; // the firmware does that
        }
        if (r == REG(DMU, DMCUB_INBOX1_WPTR) && v) {
            const uint64_t box = uint64_t(reg[REG(DMU, DMCUB_REGION3_CW4_OFFSET_HIGH)]) << 32 | reg[REG(DMU, DMCUB_REGION3_CW4_OFFSET)];
            const uint32_t *c = at(box + v - 64);
            if (reg[REG(DMU, DMCUB_SCRATCH0)] != 3 || (c[0] & 0xff) != 128) bad("odd display command", c[0]);
            for (const uint32_t d : {c[0] >> 8 & 0xff, c[0] >> 24, c[1], c[2], c[3]}) display.push_back(d);
            if ((c[0] >> 8 & 0xff) == 1) dp_command(c);
            if ((c[0] >> 8 & 0xff) == 1) reg[c[1] & 0xff ? REG(DMU, DIG4_DIG_BE_CNTL) : REG(DMU, DIG0_DIG_BE_CNTL)] &= ~0x100u; // as the card did
            reg[REG(DMU, DMCUB_INBOX1_RPTR)] = v;
        }
        if (r == REG(MP1, MP1_SMN_C2PMSG_74)) { // the display driver's mailbox
            const uint32_t arg = reg[REG(MP1, MP1_SMN_C2PMSG_51)], clk = arg >> 16;
            if (v == 9 && (clk == PPCLK_DCFCLK || clk == PPCLK_DISPCLK || clk == PPCLK_DPPCLK)) held[clk] = arg & 0xffff;
            else if ((v != 0xe && v != 0x14 && v != 0x15) || arg) bad("odd display clock message", v << 24 | clk);
            reg[REG(MP1, MP1_SMN_C2PMSG_51)] = (arg & 0xffff) * 1000;
            reg[REG(MP1, MP1_SMN_C2PMSG_52)] = smu ? 1 : 0xff;
        }
    }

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
        reg[r] = v;
        display_engine(r, v);
        video.write(r, v);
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

// Two DisplayPort connectors as the VBIOS lists them, the second with the adapter.
void put_connectors(pectin::amdgpu::Gfx10Vbios &vbios) {
    static std::vector<uint8_t> objects(58), pins(4 + 4 * 8);
    objects[0] = 58, objects[2] = 1, objects[3] = 5, objects[6] = 2;
    const uint16_t paths[] = {0x3213, 40, 0x2121, 0, 0, 0, 0x400, 0, 0x3113, 49, 0x211e, 0, 0, 0, 0x400, 0};
    const uint8_t records[] = {1, 4, 0x94, 0, 2, 4, 1, 0, 0xff, 1, 4, 0x93, 0, 2, 4, 4, 0, 0xff};
    memcpy(&objects[8], paths, sizeof paths), memcpy(&objects[40], records, sizeof records);
    const auto pin = [&](unsigned i, uint32_t r, uint8_t shift, uint8_t id) {
        memcpy(&pins[4 + 8 * i], &r, 4), pins[8 + 8 * i] = shift, pins[10 + 8 * i] = id;
    };
    pins[0] = uint8_t(pins.size());
    pin(0, REG(DMU, DC_GPIO_HPD_A), 0, 1), pin(1, REG(DMU, DC_GPIO_HPD_A), 24, 4);
    pin(2, REG(DMU, DC_GPIO_DDC4_A), 8, 0x93), pin(3, REG(DMU, DC_GPIO_DDC5_A), 8, 0x94);
    vbios.connectors = objects.data(), vbios.gpioPins = pins.data(), vbios.rom = objects.data(), vbios.romBytes = 58;
}

// The picture for a mirror outside the kernel, on the 1080p mode of check_display, and what a host that follows it hears.
bool check_screen(Card &c, const pectin::amdgpu::Bus &bus, const char *dir, const pectin::amdgpu::Gfx10Vbios &vbios) {
    using namespace pectin::amdgpu;
    const ScreenCalls &calls = kGfx11ScreenCalls;
    const uint64_t home = kFbMc + (16u << 20), other = kFbMc + (5ull << 30);
    Gfx10Screen s;
    if (gfx11_display_port(bus, vbios) || !gfx11_screen(bus, vbios, s) || s.pipe || s.hpd != 3 || s.width != 1920 ||
        s.height != 1080 || s.pitch != 1920 || s.home != home || s.shown != home || s.modeWidth != 1920 || s.modeHeight != 1080 ||
        s.hubPerPixel != uint32_t(50000.0 / 148500 * 65536))
        return printf("SIM: %ux%u, pitch %u, mode %ux%u, 0x%x\n", s.width, s.height, s.pitch, s.modeWidth, s.modeHeight, s.hubPerPixel), false;
    uint32_t &inUse = c.reg[REG(DMU, HUBPREQ0_DCSURF_SURFACE_EARLIEST_INUSE)];
    calls.flip(bus, s, other);
    if (!calls.flip_pending(bus, s) || !gfx11_screen(bus, vbios, s) || s.shown != other) return false;
    inUse = uint32_t(other);
    if (calls.flip_pending(bus, s)) return false;
    calls.flip(bus, s, home), inUse = uint32_t(home);
    // The same registers and values as the kernel's cursor, which has run on a W7700
    calls.cursor(bus, s, other, -5, 600);
    if (c.reg[REG(DMU, CURSOR0_0_CURSOR_CONTROL)] != 0x3010205 || c.reg[REG(DMU, HUBPREQ0_CURSOR_SETTINGS)] != 0x300 ||
        c.reg[REG(DMU, CNVC_CUR0_CURSOR0_CONTROL)] != 0x21 || c.reg[REG(DMU, CURSOR0_0_CURSOR_POSITION)] != 600 ||
        c.reg[REG(DMU, CURSOR0_0_CURSOR_HOT_SPOT)] != 5u << 16)
        return printf("SIM: the cursor is wrong\n"), false;
    calls.cursor(bus, s, 0, 0, 0);
    if (c.reg[REG(DMU, CURSOR0_0_CURSOR_CONTROL)] & 1) return false;
    if (!calls.frame(bus, s, 1024, 768) || c.reg[REG(DMU, HUBPREQ0_DCSURF_SURFACE_PITCH)] != 1023 || !gfx11_screen(bus, vbios, s) ||
        s.width != 1024 || s.pitch != 1024 || s.modeWidth != 1920 || !calls.frame(bus, s, 1920, 1080))
        return printf("SIM: a smaller desktop is wrong\n"), false;
    wf_display d{};
    windfall::Mode m{};
    return calls.plugged(bus, s) && !gfx11_modeset(bus, dir, vbios, {}, &d) && d.count == 1 && d.modes[0].hdisplay == 1920 &&
           d.modes[0].clock == 148500 && windfall::detailed_timing(d.edid + 54, m) && m.hdisplay == 1920;
}

// A mode as Linux sets it for that adapter.
bool check_display(Card &c, const pectin::amdgpu::Bus &bus, const char *dir, const pectin::amdgpu::Gfx10Vbios &vbios) {
    if (pectin::amdgpu::gfx11_display_edid(bus, vbios)) return false;
    // Linux's commands and registers for this monitor on a W7700, where this code means to write the same
    const std::vector<uint32_t> want{2, 16, 1485000, 0x00031e14, 0, 0, 12, 0x04030f00, 14850, 2, 1, 60, 0x04030100, 14850, 4};
    const auto is = [&](std::initializer_list<std::pair<uint32_t, uint32_t>> values) {
        bool ok = true;
        for (const auto &[r, v] : values)
            if (c.reg[r] != v) printf("  register 0x%x holds 0x%x, not 0x%x\n", r, c.reg[r], v), ok = false;
        return ok;
    };
    if (pectin::amdgpu::gfx11_modeset(bus, dir, vbios, {1920, 1080, 60}) || c.display != want || c.held[PPCLK_DCFCLK] != 199 ||
        c.held[PPCLK_DISPCLK] < 149 ||
        !is({{REG(DMU, OTG0_OTG_H_TOTAL), 0x897}, {REG(DMU, OTG0_OTG_H_BLANK_START_END), 0xc00840},
             {REG(DMU, OTG0_OTG_H_SYNC_A), 0x2c0000}, {REG(DMU, OTG0_OTG_V_TOTAL), 0x464},
             {REG(DMU, OTG0_OTG_V_BLANK_START_END), 0x290461}, {REG(DMU, OTG0_OTG_V_SYNC_A), 0x50000},
             {REG(DMU, OTG0_OTG_VSTARTUP_PARAM), 0x2c}, {REG(DMU, OTG0_OTG_VUPDATE_PARAM), 0xf70226},
             {REG(DMU, OTG0_OTG_VREADY_PARAM), 0x148}, {REG(DMU, VTG0_CONTROL), 0x84610002},
             {REG(DMU, ODM0_OPTC_DATA_SOURCE_SELECT), 0xfff00000}, {REG(DMU, DPG0_DPG_DIMENSIONS), 0x7800438},
             {REG(DMU, HUBP0_DCHUBP_REQ_SIZE_CONFIG), 0x33d1b40}, {REG(DMU, HUBPREQ0_BLANK_OFFSET_0), 0x290040},
             {REG(DMU, HUBPREQ0_BLANK_OFFSET_1), 0x1188}, {REG(DMU, HUBPREQ0_DST_DIMENSIONS), 0x2e4bd},
             {REG(DMU, HUBPREQ0_DST_AFTER_SCALER), 0x4a}, {REG(DMU, HUBPREQ0_REF_FREQ_TO_PIX_FREQ), 0x2b18f},
             {REG(DMU, HUBPREQ0_PER_LINE_DELIVERY), 0x286}, {REG(DMU, HUBPREQ0_DCN_TTU_QOS_WM), 0xb920000},
             {REG(DMU, HUBPREQ0_DCN_SURF0_TTU_CNTL0), 0x8005631}, {REG(DMU, HUBPREQ0_DCSURF_SURFACE_PITCH), 0x77f},
             {REG(DMU, DSCL0_RECOUT_SIZE), 0x4380780}, {REG(DMU, DENTIST_DISPCLK_CNTL), 0x58180058},
             {REG(DMU, DIG0_DIG_BE_CNTL), 0x30030100}, {REG(DMU, DIG0_HDMI_CONTROL), 0x19},
             {REG(DMU, DIG0_DIG_CLOCK_PATTERN), 0x1f}, {REG(DMU, DIG0_DIG_FIFO_CTRL0), 0x1d}, {REG(DMU, OTG0_OTG_MASTER_UPDATE_LOCK), 0},
             {REG(DMU, HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS), uint32_t(kFbMc + (16u << 20))}}))
        return false;
    // Its sound: the clock from the pixels, 48 kHz as N and CTS, and what the sound controller says of the monitor
    if (!c.announced() || c.sound[0x25] != 0x10001 || c.sound[0x28] != 0x04050401 || c.sound[0x29] || c.sound[0x3a] != 0x0001855c ||
        c.sound[0x3b] != 4 || c.sound[0x3e] != 0x006d6953 ||
        !is({{REG(DMU, DCCG_AUDIO_DTO_SOURCE), 0}, {REG(DMU, DCCG_AUDIO_DTO0_MODULE), 1485000}, {REG(DMU, DCCG_AUDIO_DTO0_PHASE), 240000},
             {REG(DMU, DIG0_AFMT_CNTL), 0x101}, {REG(DMU, AFMT0_AFMT_AUDIO_PACKET_CONTROL), 0x04000001},
             {REG(DMU, AFMT0_AFMT_AUDIO_PACKET_CONTROL2), 0x300}, {REG(DMU, DIG0_HDMI_ACR_PACKET_CONTROL), 0x1000},
             {REG(DMU, DIG0_HDMI_ACR_44_0), 165000u << 12}, {REG(DMU, DIG0_HDMI_ACR_44_1), 6272},
             {REG(DMU, DIG0_HDMI_ACR_48_0), 148500u << 12}, {REG(DMU, DIG0_HDMI_ACR_48_1), 6144},
             {REG(DMU, DIG0_HDMI_INFOFRAME_CONTROL0), 0x10}, {REG(DMU, DP0_DP_SEC_CNTL), 0}}))
        return printf("SIM: HDMI's sound is wrong\n"), false;
    // The same adapter on the second link, in front of an I2C block that hangs once
    std::vector<uint8_t> second(vbios.connectors, vbios.connectors + 58);
    pectin::amdgpu::Gfx10Vbios moved = vbios;
    second[29] = 0x22, moved.connectors = second.data();
    c.reg[REG(DMU, DIG1_DIG_CLOCK_PATTERN)] = 0x63, c.i2cStuck = true;
    if (pectin::amdgpu::gfx11_display_edid(bus, moved) ||
        pectin::amdgpu::gfx11_modeset(bus, dir, moved, {1920, 1080, 60}) ||
        !is({{REG(DMU, DIG1_DIG_BE_CNTL), 0x30030100}, {REG(DMU, DIG1_DIG_CLOCK_PATTERN), 0x1f}, {REG(DMU, DIG0_DIG_BE_CNTL), 0x30030000}}) ||
        pectin::amdgpu::gfx11_modeset(bus, dir, vbios, {1920, 1080, 60}))
        return printf("SIM: HDMI on the second link is wrong\n"), false;
    if (!check_screen(c, bus, dir, vbios)) return printf("SIM: the picture for a mirror is wrong\n"), false;
    // Without UEFI the display engine needs its first setup too: ATOM_INIT, then each pipe off
    c.display.clear();
    c.reg[REG(DMU, OTG0_OTG_CONTROL)] = 0, c.reg[REG(DMU, DCHUBBUB_GLOBAL_TIMER_CNTL)] = 0;
    c.reg[REG(DMU, DMCUB_SCRATCH0)] = 0; // the firmware isn't loaded either, but ASIC_Init has set FB_LOCATION
    std::vector<uint32_t> first{3, 20, 0x700, 0, 0};
    for (uint32_t i = 0; i < 4; ++i) first.insert(first.end(), {3, 20, i, 0, 0});
    first.insert(first.end(), want.begin(), want.end());
    if (pectin::amdgpu::gfx11_modeset(bus, dir, vbios, {1920, 1080, 60}) || c.display != first ||
        !is({{REG(DMU, DCN_VM_FB_LOCATION_BASE), uint32_t(kFbMc >> 24)}, {REG(DMU, DCN_VM_FB_LOCATION_TOP), uint32_t((kFbMc + kMem - 1) >> 24)},
             {REG(DMU, DCN_VM_FB_OFFSET), uint32_t(kFbPa >> 24)}, {REG(DMU, DCHUBBUB_GLOBAL_TIMER_CNTL), 0x1002},
             {REG(DMU, HUBPREQ0_DST_DIMENSIONS), 0x2e4bd}}))
        return printf("SIM: the first mode without UEFI is wrong\n"), false;
    // The adapter carries no more than 165 MHz, so 1440p isn't offered
    if (!pectin::amdgpu::gfx11_modeset(bus, dir, vbios, {2560, 1440, 0})) return false;
    unsigned offered = 0, held = 0, asked = 0;
    pectin::amdgpu::DisplayHost host;
    host.modes = [&](const wf_display &d) { return ++offered, d.count == 2 && d.modes[1].hdisplay == 1280; };
    host.wanted = [&]() -> pectin::amdgpu::DisplayPick {
        return ++asked < 3 ? pectin::amdgpu::DisplayPick{1, 0, 1920, 1080} : pectin::amdgpu::DisplayPick{1, 0, 1024, 768};
    };
    host.hold = [&] { ++held; };
    host.shown = [](uint32_t) {};
    return !pectin::amdgpu::gfx11_display_watch(bus, dir, vbios, host, 5) && offered == 1 && !held && // it is there already
           is({{REG(DMU, DSCL0_SCL_MODE), 1}, {REG(DMU, HUBP0_DCSURF_PRI_VIEWPORT_DIMENSION), 768u << 16 | 1024},
               {REG(DMU, HUBPREQ0_DCSURF_SURFACE_PITCH), 1023}, {REG(DMU, DSCL0_RECOUT_SIZE), 1080u << 16 | 1440}});
}

// A DisplayPort monitor on the first connector, after the picture on the second one's adapter; then what can go wrong.
bool check_displayport(Card &c, const pectin::amdgpu::Bus &bus, const char *dir, const pectin::amdgpu::Gfx10Vbios &vbios) {
    using namespace pectin::amdgpu;
    const uint32_t hpd = REG(DMU, HPD0_DC_HPD_INT_STATUS);
    const auto plug = [&](bool in) { c.reg[hpd] = in ? 0x12 : 0, c.dp.plugged = in, c.dp.forget(); };
    const auto fail = [](const char *what) { return printf("SIM: DisplayPort: %s\n", what), false; };
    const auto is = [&](std::initializer_list<std::pair<uint32_t, uint32_t>> values) {
        bool ok = true;
        for (const auto &[r, v] : values)
            if (c.reg[r] != v) printf("  register 0x%x holds 0x%x, not 0x%x\n", r, c.reg[r], v), ok = false;
        return ok;
    };
    c.dp = DpMonitor(Card::edid());
    plug(true);
    if (gfx11_display_edid(bus, vbios)) return fail("no EDID");
    c.display.clear();
    const std::vector<uint32_t> want{1, 60, 0x04030000, 0, 4, // the adapter's link off, then 4 lanes at 2.7 Gbit/s and their drive
                                     1, 60, 0x04000104, 27000, 1, 1, 60, 0x04000b04, 27000, 1, 1, 60, 0x04090b04, 27000, 1,
                                     1, 60, 0x04090b04, 27000, 1};
    if (gfx11_modeset(bus, dir, vbios, {2560, 1440, 60}) || !c.dp.receives() || c.display != want ||
        !is({{REG(DMU, DP_DTO0_PHASE), 241500000}, {REG(DMU, DP_DTO0_MODULO), 716666000}, {REG(DMU, OTG0_PIXEL_RATE_CNTL), 0x1010},
             {REG(DMU, OTG_PIXEL_RATE_DIV), 6}, {REG(DMU, DIG4_DIG_BE_CNTL), 0x100}, {REG(DMU, DIG0_DIG_BE_CNTL), 0x30030000},
             {REG(DMU, DP4_DP_CONFIG), 3}, {REG(DMU, DP0_DP_MSA_TIMING_PARAM1), 2720u << 16 | 1481},
             {REG(DMU, DP0_DP_MSA_TIMING_PARAM2), 112u << 16 | 38}, {REG(DMU, DP0_DP_MSA_TIMING_PARAM3), 32u << 16 | 1u << 15 | 5},
             {REG(DMU, DP0_DP_MSA_TIMING_PARAM4), 2560u << 16 | 1440}, {REG(DMU, DP0_DP_VID_N), 0x8000},
             {REG(DMU, DP0_DP_VID_M), 29309}, {REG(DMU, DP0_DP_VID_STREAM_CNTL), 0x10001}, {REG(DMU, DP0_DP_STEER_FIFO), 0}}))
        return fail("2560x1440 is not set as it should be");
    if (!c.announced() || c.sound[0x25] != 0x20001 ||
        !is({{REG(DMU, DCCG_AUDIO_DTO_SOURCE), 0x100010}, {REG(DMU, DCCG_AUDIO_DTO1_MODULE), 7166660}, {REG(DMU, DCCG_AUDIO_DTO1_PHASE), 240000},
             {REG(DMU, DP0_DP_SEC_CNTL), 0x1111}, {REG(DMU, DP0_DP_SEC_AUD_N), 0x8000}, {REG(DMU, DIG0_HDMI_INFOFRAME_CONTROL0), 0}}))
        return fail("the sound is wrong");

    // The picture is there already. Then the monitor loses the link, is unplugged (the adapter takes over), and comes back.
    unsigned rounds = 0, held = 0, offered = 0;
    DisplayHost host;
    bool wrong = false;
    host.modes = [&](const wf_display &d) { return ++offered, d.count == (offered == 1 ? 3u : 2u); };
    host.hold = [&] { ++held; };
    host.shown = [](uint32_t) {};
    host.wanted = [&]() -> DisplayPick {
        ++rounds;
        if (rounds == 5) wrong |= held != 0, c.dp.forget();                         // the poll in round 11 finds that
        if (rounds == 14) wrong |= held != 1 || !c.dp.receives(), plug(false);
        if (rounds == 18) wrong |= c.reg[REG(DMU, DIG0_DIG_BE_CNTL)] != 0x30030100 || c.reg[REG(DMU, DIG4_DIG_BE_CNTL)] & 0x7f00;
        return {0, 0, 0, 0};
    };
    if (gfx11_display_watch(bus, dir, vbios, host, 20) || wrong || held != 2 || offered != 2) return fail("lost links and cables");
    // Without the adapter it finds the DisplayPort connector by itself
    c.reg[REG(DMU, HPD3_DC_HPD_INT_STATUS)] = 0;
    held = offered = rounds = 0;
    host.modes = [&](const wf_display &) { return ++offered, true; };
    host.wanted = [&]() -> DisplayPick {
        if (++rounds == 3) plug(true);
        if (rounds == 6) wrong |= !c.announced(), c.dp.dpcd[0x200] = 0; // an adapter whose monitor goes keeps the pin up
        return {0, 0, 0, 0};
    };
    if (gfx11_display_watch(bus, dir, vbios, host, 5) || held != 1 || offered != 1 || !c.dp.receives()) return fail("a late monitor");

    // A cable with two good lanes: 1440p needs them at 5.4 Gbit/s. One without any
    c.dp.goodLanes = 2;
    if (gfx11_modeset(bus, dir, vbios, {2560, 1440, 60}) || !c.dp.receives() || c.dp.lanes != 2 || c.dp.rate != 0x14)
        return fail("two lanes");
    c.dp.goodLanes = 0;
    if (!gfx11_modeset(bus, dir, vbios, {2560, 1440, 60})) return fail("a dead cable is not noticed");
    c.dp.goodLanes = 4;
    // An active HDMI adapter for 165 MHz (no 1440p), then without a monitor
    c.dp.dpcd[5] = 0x15, c.dp.dpcd[0x80] = 3, c.dp.dpcd[0x81] = 66;
    if (!gfx11_modeset(bus, dir, vbios, {2560, 1440, 60}) || gfx11_modeset(bus, dir, vbios, {1920, 1080, 60}) || !c.dp.receives() ||
        c.dp.dpcd[0x3050] != 1 || c.dp.rate != 0x06)
        return fail("an active adapter");
    held = offered = rounds = 0;
    host.wanted = [&]() -> DisplayPick {
        ++rounds;
        if (rounds == 2) wrong |= !c.announced(), c.dp.dpcd[0x200] = 0;
        return {0, 0, 0, 0};
    };
    if (gfx11_display_watch(bus, dir, vbios, host, 16) || offered != 1 || held || wrong || c.announced())
        return fail("an adapter without a monitor");
    c.dp.dpcd[0x200] = 1; // the monitor is back: the picture still runs, and the sound has to start again
    if (gfx11_display_watch(bus, dir, vbios, host, 3) || offered != 2 || held || !c.announced()) return fail("no sound after a cable came back");
    // Back to the passive adapter
    plug(false), c.reg[REG(DMU, HPD3_DC_HPD_INT_STATUS)] = 0x12;
    return !gfx11_modeset(bus, dir, vbios, {1920, 1080, 60}) && !c.dp.problems &&
           is({{REG(DMU, OTG0_PIXEL_RATE_CNTL), 0}, {REG(DMU, DIG0_DIG_BE_CNTL), 0x30030100}, {REG(DMU, DIG4_DIG_BE_CNTL), 0},
               {REG(DMU, DP0_DP_VID_STREAM_CNTL), 0x200}});
}

// Two sessions at once, whose streams ci/gfx11_sim.sh decodes; then a block that hangs, and a process that was killed.
bool check_video(Card &c, const pectin::amdgpu::Bus &bus, const std::string &dir) {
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
    auto v = pectin::amdgpu::gfx11_video(bus, dir.c_str());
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
    if (!(v = pectin::amdgpu::gfx11_video(bus, dir.c_str()))) return fail("it does not start again");
    c.video.hang = true;
    if (v->run({0}) || v->run({0})) return fail("a hang is not noticed");
    c.reg[VcnSim::r(regUVD_LMI_STATUS)] = 0;
    v.reset();
    if (c.video.powered) return fail("a stuck block keeps its power");
    c.reg[VcnSim::r(regUVD_LMI_STATUS)] = ~0u, c.video.hang = false;
    // Killed: nobody has stopped it
    if (!(v = pectin::amdgpu::gfx11_video(bus, dir.c_str()))) return fail("it does not start after a hang");
    auto second = pectin::amdgpu::gfx11_video(bus, dir.c_str());
    const bool ok = second && c.video.powered;
    second.reset(), gfx11_sim_killed = v.release(); // its owner never stops it
    return ok && !c.video.powered;
}

// `windfall-amdgpu video` with two programs at once, one that goes away in the middle, and a block that hangs.
bool check_video_server(Card &c, const pectin::amdgpu::Bus &bus, const std::string &dir) {
    using namespace windfall;
    const auto fail = [](const char *what) { return printf("SIM: video service: %s\n", what), false; };
    const std::string path = dir + "/video.sock";
    std::map<uint64_t, uint64_t> taken; // offset, bytes
    int starts = 0, result = -1;
    VideoHost host;
    host.vram = bus.vram, host.idleMs = 700;
    host.start = [&] { return ++starts, pectin::amdgpu::gfx11_video(bus, dir.c_str()); };
    host.allocate = [&](uint64_t bytes, uint64_t &offset) {
        offset = 224u << 20;
        for (const auto &[at, size] : taken) {
            if (offset + bytes <= at) break;
            offset = (at + size + 4095) & ~4095ull;
        }
        return offset + bytes <= kBar && taken.emplace(offset, bytes).second;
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
    if (!off || !strict || !again || starts != 2 || result || c.video.powered || !taken.empty()) return fail("it does not clean up");
    server = std::thread([&] { result = serve_video(host, path.c_str()); });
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
    if (pectin::amdgpu::gfx11_firmware_check(argv[1])) return printf("SIM FAIL: the firmware files\n"), 1;
    pectin::amdgpu::Gfx10Vbios vbios{};
    vbios.capability = 0x400;
    int failed = 0;
    const auto check = [&](const char *name, bool pass) {
        printf("SIM %s: %s\n\n", pass ? "PASS" : "FAIL", name);
        failed += !pass;
    };
    for (int f = 0; f < kFaults; ++f) {
        Card card{Fault(f)};
        const pectin::amdgpu::Bus bus{&card, card_rd, card_wr, reinterpret_cast<volatile uint8_t *>(card.vram.data()), kBar, 0x7470, 0};
        printf("--- %s\n", kFaultNames[f]);
        const int r = pectin::amdgpu::gfx11_ring_test(bus, argv[1], vbios, {false, 150, 2000, 0});
        bool pass = !card.problems && (r == 0) == (f == NONE);
        if (f == NONE) pass = pass && card.dispatches == 3 && card.copies == 2;
        if (f == NONE)
            pass = pass && card.memory == 96 && card.watts == 150 && !pectin::amdgpu::gfx11_status(bus) &&
                   !pectin::amdgpu::gfx11_clocks(bus, -1, INT_MAX, -1) && card.memory == 1124 && !card.problems &&
                   !pectin::amdgpu::gfx11_reset(bus) && card.reset;
        if (f >= NO_FAN) pass = pass && !card.features; // no clocks above the boot clocks without every limit
        check(kFaultNames[f], pass);
    }
    { // Looking at a card that is only posted must not touch its graphics engine.
        Card card{NONE};
        const pectin::amdgpu::Bus bus{&card, card_rd, card_wr, reinterpret_cast<volatile uint8_t *>(card.vram.data()), kBar, 0x7470, 0};
        check("the state of a card that is only posted", !pectin::amdgpu::gfx11_status(bus) && !card.problems);
        const int r = pectin::amdgpu::gfx11_ring_test(bus, argv[1], vbios, {true, 0, 0, 0});
        check("a refused start without power management", r && !card.problems && !card.features && !card.dispatches);
    }
    { // What the kernel and radeonsi get
        Card card{NONE};
        pectin::amdgpu::Bus bus{&card, card_rd, card_wr, reinterpret_cast<volatile uint8_t *>(card.vram.data()), kBar, 0x7470, 0};
        bus.hostBus = 0xa4c00000, bus.hostBytes = 768ull << 20;
        pectin::amdgpu::Handoff h{};
        const std::string path = std::string(argv[1]) + "/card";
        vbios.refClock = 10000;
        bool pass = !pectin::amdgpu::gfx11_init(bus, argv[1], vbios, {}, h) && h.gfx == 11 && h.fbMc == kFbMc &&
                    h.clientOffset + h.clientBytes <= std::min(kBar, card.tmrAt) && h.vramMiB == kMem >> 20 &&
                    *card.at(kFbMc + h.fenceOffset) == h.fence;
        // Shaders reach the start of VRAM at its offset too, and the host window at its bus address, snooped.
        pass = pass && card.virt(1, 512ull << 20) == card.at(kFbMc + (512ull << 20));
        const uint64_t table = (uint64_t(card.reg[REG(GC, GCVM_CONTEXT1_PAGE_TABLE_BASE_ADDR_HI32)]) << 32 |
                                card.reg[REG(GC, GCVM_CONTEXT1_PAGE_TABLE_BASE_ADDR_LO32)]) - 1 - kFbPa + kFbMc;
        pass = pass && (*card.at(table + (bus.hostBus >> 21) * 8) & ~0xf80u) == (uint32_t(bus.hostBus) | 0x77);
        // Array 3 is off, and with it its two render backends
        card.reg[REG(GC, CC_GC_SA_UNIT_DISABLE)] = 1u << 3 << CC_GC_SA_UNIT_DISABLE__SA_DISABLE__SHIFT;
        pass = pass && pectin::amdgpu::gfx11_write_card(bus, argv[1], vbios, path.c_str()) && !card.problems;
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
        pectin::amdgpu::Bus piBus = bus;
        piBus.cookie = &pi, piBus.vram = reinterpret_cast<volatile uint8_t *>(pi.vram.data());
        piBus.hostBus = 1ull << 36, piBus.hostBytes = 16ull << 30;
        pass = !pectin::amdgpu::gfx11_init(piBus, argv[1], vbios, {}, h) && !pi.problems &&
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

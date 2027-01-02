// SPDX-License-Identifier: MIT
// Runs gfx10.cpp against a simulated Navi 22: a register file, 12 GiB of VRAM behind a 256 MiB BAR, and just
// enough of the PSP, SMU, RLC and command processor to answer it. It checks the order of the steps, the
// addresses and the packets; it can't tell whether real hardware agrees. The firmware files are made up.
// Usage: gfx10_sim DIR   (DIR receives the firmware files)
// Built with GFX10_1=1, as gfx10.cpp is then, it is a Navi 14 instead, whose display takes its commands as the VBIOS's tables.
#ifndef GFX10_1
#define GFX10_1 0
#endif
#include "desktop.hpp"
#include "displays.hpp"
#include "dp_sim.hpp"
#include "gfx10.hpp"
#include "stock_mac.hpp"
#include "modes.hpp"

#include <algorithm>
#include <bit>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <stdexcept>
#include <string>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <csignal>
#include <sys/stat.h>
#include <unistd.h>

#if GFX10_1
#include "asic_reg/dcn/dcn_2_0_0_offset.h"
#include "asic_reg/gc/gc_10_1_0_offset.h"
#include "asic_reg/gc/gc_10_1_0_sh_mask.h"
#else
#include "asic_reg/dcn/dcn_3_0_0_offset.h"
#include "asic_reg/gc/gc_10_3_0_offset.h"
#include "asic_reg/gc/gc_10_3_0_sh_mask.h"
#endif
#include "asic_reg/hdp/hdp_5_0_0_offset.h"
#include "asic_reg/mmhub/mmhub_2_0_0_offset.h"
#include "asic_reg/mp/mp_11_0_offset.h"
#include "asic_reg/nbio/nbio_2_3_offset.h"
#include "amdgpu/nvd.h"
#include "amdgpu/psp_gfx_if.h"
#include "smu11.hpp"
#if GFX10_1
#define VCN2 1
#define NAVI33 0
#define VCN5 0
#include "vcn_sim.hpp"
#include "video_server.hpp"
#include "../video/client.hpp"
extern windfall::amdgpu::VideoBlock *sim_killed;
windfall::amdgpu::VideoBlock *sim_killed; // so that it doesn't count as a leak
#endif
#if GFX10_1 // a field of the power table's board part, and one of a workload profile that is not the engine's
#define BOARD_FIELD MaxVoltageStepGfx
#define OTHER_FIELD Soc_PD_Data_limit_c
#else
#define BOARD_FIELD GpioScl
#define OTHER_FIELD Fclk_PD_Data_limit_c
#endif

namespace {

#if GFX10_1
namespace driver = windfall::amdgpu::navi14;
#else
namespace driver = windfall::amdgpu;
#endif

constexpr uint64_t kBar = 256u << 20, kMem = (GFX10_1 ? 8176ull : 12272ull) << 20;
constexpr uint64_t kFbMc = 0x8000000000, kFbPa = 0x10000000; // apart, so that mixing them up shows
uint64_t kHost = 0xb4c00000, kHostBytes = 256u << 20; // the Altra's host window; "pi": the Pi 5's whole RAM

// The card's own bases. HDP is not where Linux's header has it, to show that the discovery table is used.
enum { GC, MMHUB, HDP, NBIO, MP0, MP1, DMU, VCN, kIps };
struct Block { uint16_t hwid; uint8_t major, minor, rev; std::vector<uint32_t> base; };
const Block kBlocks[kIps] = {
#if GFX10_1
    {11, 10, 1, 1, {0x1260, 0xa000, 0x2402c00}},
    {34, 2, 0, 2, {0x1a000, 0x2408800}},
#else
    {11, 10, 3, 2, {0x1260, 0xa000, 0x1c000, 0x2402c00}},
    {34, 2, 1, 0, {0x1a000, 0x2408800}},
#endif
    {41, 5, 0, 3, {0xf30, 0x240a400}},
    {108, 3, 3, 1, {0, 0x14, 0xd20, 0x10400, 0x241b000}},
    {255, 11, 0, GFX10_1 ? 5 : 11, {0x16000, 0xdc0000, 0xe00000, 0xe40000, 0x243fc00}},
    {1, 11, 0, GFX10_1 ? 5 : 11, {0x16000, 0xdc0000, 0xe00000, 0xe40000, 0x243fc00}},
    {271, GFX10_1 ? 2 : 3, 0, GFX10_1 ? 2 : 0, {0x12, 0xc0, 0x34c0, 0x9000, 0x2403c00}},
    {12, GFX10_1 ? 2 : 3, 0, GFX10_1 ? 2 : 0, {0x7800, 0x7e00, 0x2403000}},
};
#define REG(ip, name) (kBlocks[ip].base[mm##name##_BASE_IDX] + mm##name)
#define EACH(block, name, i) (REG(DMU, block##0_##name) + (i) * (REG(DMU, block##1_##name) - REG(DMU, block##0_##name)))

enum Fault { NONE, UNPOSTED, PSP_RUNS, NO_DISCOVERY, REFUSE_FIRMWARE, RLC_STUCK, SHADER_WRONG, NO_FAN, REFUSE_POWER, REFUSE_FETCH, kFaults };
const char *const kFaultNames[] = {"a good card", "a card that is not posted", "a PSP that already runs",
                                   "no discovery table", "a refused image", "an RLC that never finishes",
                                   "a shader with one wrong result", "a fan control that stays off", "a refused power table",
                                   "a refused display clock"};
bool goes_on(Fault f) { return f == NONE || f == NO_FAN || f == REFUSE_POWER || f == REFUSE_FETCH; } // without power management, if need be

struct Card {
    Fault fault = NONE;
    std::vector<uint32_t> vram = std::vector<uint32_t>(kBar / 4, 0xa5a5a5a5);
    std::map<uint64_t, uint32_t> high; // VRAM past the BAR
    std::map<uint32_t, uint32_t> reg;
    std::vector<uint32_t> boot, loaded; // bootloader commands and firmware types, in order
    uint64_t rptr = 0;
    unsigned problems = 0, dispatches = 0;
    bool toc = false, tmr = false, smu = false, autoload = false, powerTable = false, btc = false;
    uint64_t allowed = 0, features = 0, driver = 0;
    DpmActivityMonitorCoeffInt_t burst{};
    static constexpr uint32_t kBurstTable = TABLE_ACTIVITY_MONITOR_COEFF | WORKLOAD_PPLIB_CUSTOM_BIT << 16;
    uint32_t memory = 500, userMemory = 500; // MHz it is held at, for the display and for the user
    uint32_t clock = 500, displays = 0, looks = 0; // the clock moves a step with each look at the metrics
    uint32_t held[PPCLK_COUNT] = {}; // the display's clocks
#if GFX10_1
    uint32_t memoryFirmware = 3; // GetUMCFWWA's answer, a W5500's; 0: it needs patterns to read
    uint64_t patterns = 0;
    bool counted = false, asked = false;
    bool patterns_there() { // smu_11_0_cdr_table.h: two of 4 KiB, by turns, 256 KiB in all
        if (!patterns) return false;
        for (uint64_t i = 0; i < 0x40000; i += 0x2000)
            if (*at(patterns + i) != 0x0f0f0f0f || *at(patterns + i + 0x1ffc) == 0xa5a5a5a5 || memcmp(at(patterns + i), at(patterns), 0x2000) ||
                !memcmp(at(patterns + i), at(patterns + i + 0x1000), 0x1000))
                return false;
        return true;
    }
#endif
    std::vector<uint8_t> i2c; // the I2C block's buffer
    uint32_t i2cAt = 0, i2cWritten = 0;
    std::vector<uint32_t> display; // the display firmware's commands: sub type, then the first payload dwords

    void bad(const char *what, uint64_t v) {
        ++problems;
        printf("SIM: %s (0x%llx)\n", what, (unsigned long long)v);
    }
#if GFX10_1
#define CARD_PART
#include "navi_video_sim.inc"
#undef CARD_PART
#endif
    // Dword at an MC address; only VRAM exists.
    uint32_t *at(uint64_t mc) {
        if (mc < kFbMc || mc - kFbMc + 4 > kMem || mc & 3) {
            bad("the card was given an address outside its VRAM", mc);
            static uint32_t sink;
            return &sink;
        }
        return mc - kFbMc < kBar ? &vram[(mc - kFbMc) / 4] : &high[mc - kFbMc];
    }

    // Below VRAM's own address, VMID 1 reaches exactly the host window's pages, snooped, and the first 2 GiB of VRAM.
    void check_host() {
        const uint32_t lo = REG(GC, GCVM_CONTEXT1_PAGE_TABLE_BASE_ADDR_LO32);
        const uint64_t table = ((uint64_t(reg[lo + 1]) << 32 | reg[lo]) & ~0xfffull) - kFbPa + kFbMc;
        for (uint64_t va = 0; va < kFbMc; va += 2u << 20) {
            const uint32_t *e = at(table + (va >> 21) * 8);
            const uint64_t pte = uint64_t(e[1]) << 32 | e[0];
            const bool in = va >= kHost && va < kHost + kHostBytes;
            const bool low = va && va < std::min<uint64_t>(kHost, 4ull << 30);
            if (in || low ? (pte & 0xfffffffff077ull) != (in ? va | 0x77 : (va + kFbPa) | 0x71) || !(pte >> 54 & 1) : pte != 0)
                return bad("wrong page table entry below VRAM", va);
        }
    }

    // Dword at a GPU address: VMID 0 has one flat page table and sees VRAM directly, VMID 1 one level of 2 MiB pages.
    uint32_t *virt(uint32_t vmid, uint64_t va) {
        if (!vmid && va >= kFbMc) return at(va);
        const uint32_t lo = vmid ? REG(GC, GCVM_CONTEXT1_PAGE_TABLE_BASE_ADDR_LO32) : REG(GC, GCVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32);
        const uint32_t end = vmid ? REG(GC, GCVM_CONTEXT1_PAGE_TABLE_END_ADDR_LO32) : REG(GC, GCVM_CONTEXT0_PAGE_TABLE_END_ADDR_LO32);
        const uint32_t cntl = reg[vmid ? REG(GC, GCVM_CONTEXT1_CNTL) : REG(GC, GCVM_CONTEXT0_CNTL)];
        const uint64_t table = (uint64_t(reg[lo + 1]) << 32 | reg[lo]) & ~0xfffull;
        if (!(cntl & 1) || va >> 12 > reg[end]) return bad("page fault: no page table here", va), at(kFbMc);
        const uint32_t shift = vmid ? 21 : 12;
        if ((cntl >> GCVM_CONTEXT1_CNTL__PAGE_TABLE_DEPTH__SHIFT & 3) != (vmid ? 1 : 0)) bad("wrong page table depth", cntl);
        const uint32_t *e = at(table - kFbPa + kFbMc + (va >> shift) * 8);
        const uint64_t pte = uint64_t(e[1]) << 32 | e[0];
        if ((pte & 0x71) != 0x71) return bad("page fault: a page without all rights", va), at(kFbMc);
        if (vmid && !(pte >> 54 & 1)) return bad("a 2 MiB page without its PTE bit", pte), at(kFbMc);
        return at((pte & 0xfffffffff000ull) - kFbPa + kFbMc + (va & ((1u << shift) - 1)));
    }

    void bootloader(uint32_t cmd) {
        const uint64_t buf = uint64_t(reg[REG(MP0, MP0_SMN_C2PMSG_36)]) << 20;
        boot.push_back(cmd);
        if (cmd == 0x100000) { // long training
            if (buf + (1u << 20) > kMem || buf < kMem - (8u << 20)) bad("training data is not at the end of VRAM", buf);
            high[kMem - 0x8000] = 0x54534942;
        } else {
            const uint32_t *image = at(buf);
            const uint32_t number = cmd == 0x80000 ? 1 : cmd == 0x10000000 ? 2 : cmd == 0x10000 ? 3 : 4; // make_firmware's
            if (image[0] != 0x1a6e0000u + number) bad("the bootloader got the wrong image", image[0]);
        }
        reg[REG(MP0, MP0_SMN_C2PMSG_33)] = reg[REG(MP0, MP0_SMN_C2PMSG_35)] = 0x80000000;
        if (cmd == 0x20000) {
            std::vector<uint32_t> want{0x100000, 0x80000, 0x10000000, 0x10000, 0x20000};
            if (GFX10_1) want.erase(want.begin() + 2); // no SPL table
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
            cmd->resp.tmr_size = 0x1000000;
            break;
        case GFX_CMD_ID_SETUP_TMR: {
            const auto &t = cmd->cmd.cmd_setup_tmr;
            const uint64_t mc = uint64_t(t.buf_phy_addr_hi) << 32 | t.buf_phy_addr_lo;
            const uint64_t pa = uint64_t(t.system_phy_addr_hi) << 32 | t.system_phy_addr_lo;
            at(mc), at(mc + t.buf_size - 4);
            if (!toc || !smu) bad("trusted memory set up too early", cmd->cmd_id);
            if (mc & 0xfffff || t.buf_size != 0x1000000) bad("trusted memory misplaced", mc);
            if (pa - kFbPa != mc - kFbMc) bad("trusted memory's physical address is wrong", pa);
            tmr = true;
            break;
        }
        case GFX_CMD_ID_LOAD_IP_FW: {
            const auto &l = cmd->cmd.cmd_load_ip_fw;
            const uint32_t *image = at(uint64_t(l.fw_phy_addr_hi) << 32 | l.fw_phy_addr_lo);
#if GFX10_1
            if (l.fw_type == GFX_FW_TYPE_VCN0_RAM) {
                video.load(image, l.fw_size);
                break;
            }
            if (l.fw_type == GFX_FW_TYPE_VCN) video.firmware = true;
#endif
            if (l.fw_type == GFX_FW_TYPE_SMU) smu = true;
            else if (!tmr) bad("firmware loaded before the trusted memory exists", l.fw_type);
            if (image[0] >> 16 != 0x1a6e) bad("not an image", image[0]);
            if (fault == REFUSE_FIRMWARE && l.fw_type == GFX_FW_TYPE_CP_ME) status = 0xffff000d;
            loaded.push_back(l.fw_type);
            break;
        }
        case GFX_CMD_ID_AUTOLOAD_RLC:
            if (loaded.empty() || loaded.back() != GFX_FW_TYPE_RLC_G) bad("the RLC's own firmware must be last", 0);
            if (std::count(loaded.begin(), loaded.end(), GFX_FW_TYPE_SDMA1) != GFX10_1) bad("wrong copy engine firmware", loaded.size());
            autoload = true;
            if (fault != RLC_STUCK)
                reg[REG(GC, RLC_RLCS_BOOTLOAD_STATUS)] = RLC_RLCS_BOOTLOAD_STATUS__BOOTLOAD_COMPLETE_MASK;
            break;
        default: bad("unknown PSP command", cmd->cmd_id);
        }
        cmd->resp.status = status;
        *at(uint64_t(f.fence_addr_hi) << 32 | f.fence_addr_lo) = f.fence_value;
    }

    void dispatch(uint32_t vmid, uint32_t groups, uint32_t initiator) {
        ++dispatches;
        if (!vmid) return bad("a shader in VMID 0, where the real card fetches garbage", 0);
        const auto sh = [&](uint32_t r) { return reg[r]; };
        const uint64_t code = uint64_t(sh(REG(GC, COMPUTE_PGM_HI))) << 40 | uint64_t(sh(REG(GC, COMPUTE_PGM_LO))) << 8;
        const uint64_t out = uint64_t(sh(REG(GC, COMPUTE_USER_DATA_1))) << 32 | sh(REG(GC, COMPUTE_USER_DATA_0));
        const uint32_t threads = sh(REG(GC, COMPUTE_NUM_THREAD_X));
        uint32_t i = 0;
        while (i < 256 && *virt(vmid, code + i * 4) != 0xbf810000) ++i; // s_endpgm
        if (i == 256) return bad("no shader at COMPUTE_PGM", code);
        if (!(initiator & 1) || !(initiator & COMPUTE_DISPATCH_INITIATOR__CS_W32_EN_MASK)) bad("odd dispatch", initiator);
        if (!sh(REG(GC, COMPUTE_STATIC_THREAD_MGMT_SE0)) || !sh(REG(GC, COMPUTE_STATIC_THREAD_MGMT_SE1)))
            bad("no shader engine may run the shader", 0);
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
            case PACKET3_PREAMBLE_CNTL: case PACKET3_CONTEXT_CONTROL: case PACKET3_CLEAR_STATE:
            case PACKET3_SET_BASE: case PACKET3_EVENT_WRITE: break;
            default: bad("unknown packet", h);
            }
        }
    }

#if GFX10_1
    // The caches of WGP 3 in array 1 (see rd) are left out of invalidations; the bits above the WGPs' stay as they were.
    void check_harvest() {
        const uint32_t tlb = REG(GC, UTCL1_UTCL0_INVREQ_DISABLE), cache = REG(GC, GCRD_SA_TARGETS_DISABLE);
        const std::map<std::pair<uint32_t, uint32_t>, uint32_t> want{
            {{0x40000000, tlb}, 0x11000000}, {{0x40000100, tlb}, 0x110c00c0 | 0x11000000},
            {{0x40000000, cache}, 0x240000}, {{0x40000100, cache}, 0x240000 | 0x80c0}};
        if (harvest != want) bad("the wrong caches are left out", harvest.size());
        if (reg[REG(GC, GRBM_GFX_INDEX)] != 0xe0000000) bad("one shader array stays selected", reg[REG(GC, GRBM_GFX_INDEX)]);
    }
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> harvest;
#endif
    void command_processor(uint32_t wptr) {
        if (reg[REG(GC, CP_MEC_CNTL)]) return; // the real PFP waits for the MECs
        if (!autoload || reg[REG(GC, CP_ME_CNTL)] & (CP_ME_CNTL__ME_HALT_MASK | CP_ME_CNTL__PFP_HALT_MASK)) return;
        const uint64_t ring =
            (uint64_t(reg[REG(GC, CP_RB0_BASE_HI)]) << 32 | reg[REG(GC, CP_RB0_BASE)]) << 8;
        const uint32_t dwords = 2u << (reg[REG(GC, CP_RB0_CNTL)] & CP_RB0_CNTL__RB_BUFSZ_MASK);
        virt(0, 0); // the real CE reads address 0 when a ring starts
        uint64_t left = wptr - rptr;
        packets(0, left, [&] { --left; return *at(ring + (rptr++ % dwords) * 4); });
    }

    bool staleAck = false;
    std::map<uint32_t, unsigned> flushes; // ACK registers of TLB flushes under way, and how often each was read
    uint32_t rd(uint32_t r) {
#if GFX10_1
        video.check(r);
#endif
#if GFX10_1 // before GFX10.3 the last flush's ACK stays until the request has been read back
        constexpr uint32_t eng = 17 * (mmGCVM_INVALIDATE_ENG1_REQ - mmGCVM_INVALIDATE_ENG0_REQ);
        if (r == REG(GC, GCVM_INVALIDATE_ENG0_REQ) + eng) staleAck = false;
        if (r == REG(GC, GCVM_INVALIDATE_ENG0_ACK) + eng && staleAck) bad("an old TLB flush's ACK taken for the new one's", r);
#endif
        if (const auto f = flushes.find(r); f != flushes.end()) return f->second++ ? 3 : 1; // VMID 1 is done later
        if (r == 1) { // MM_DATA
            const uint64_t off = uint64_t(reg[6]) << 31 | (reg[0] & 0x7fffffff);
            if (!(reg[0] >> 31)) bad("MM_INDEX without its VRAM bit", reg[0]);
            return off < kBar ? vram[off / 4] : high.count(off) ? high[off] : 0;
        }
        // Fused off: WGP 3 of shader array 1 in engine 0, the array's second RB, and L2 bank 17
        if (r == REG(GC, CC_GC_SHADER_ARRAY_CONFIG) && reg[REG(GC, GRBM_GFX_INDEX)] == 0x40000100) return 8u << 16;
        if (r == REG(GC, CC_RB_BACKEND_DISABLE) && reg[REG(GC, GRBM_GFX_INDEX)] == 0x40000100) return 2u << 16;
        if (r == REG(GC, CGTS_TCC_DISABLE)) return 2u << 8;
        if (r == aux().data) return dp.readData();
        if (r == REG(DMU, DC_I2C_DATA)) return i2cAt < i2c.size() ? uint32_t(i2c[i2cAt++]) << 8 : 0;
        if (r == REG(DMU, DCHUBBUB_TEST_DEBUG_DATA))
            return reg[REG(DMU, DCHUBBUB_TEST_DEBUG_INDEX)] == 0xb && blank_allows() && ++looks % 4 == 0 ? 1u << 30 : 0;
        if (r == REG(NBIO, PCIE_DATA2)) return reg[REG(NBIO, PCIE_INDEX2)] == (0x03b00000 | 0x3010024) ? smu : 0;
        return reg[r];
    }
    // Is the blank longer than the change of the memory clock the display engine was told of?
    bool blank_allows() {
        const uint32_t need = reg[REG(DMU, DCHUBBUB_ARB_ALLOW_DRAM_CLK_CHANGE_WATERMARK_A)] & 0xffff;
        for (uint32_t i = 0; i < 4; ++i)
            if (reg[EACH(OTG, OTG_CONTROL, i)] & 1 && (reg[EACH(HUBPREQ, DCN_GLOBAL_TTU_CNTL, i)] & 0xffff) <= need) return false;
        return need;
    }
    // One 4K monitor with HDMI 2.0 on DDC4: 3840x2160 at 60 Hz preferred, and 2560x1440, 1920x1080 and 1280x720
    static std::vector<uint8_t> edid() {
        std::vector<uint8_t> e(256);
        const auto put = [&](size_t at, std::initializer_list<int> v) { for (const int x : v) e[at++] = uint8_t(x); };
        put(0, {0, 255, 255, 255, 255, 255, 255, 0, 0x5c, 0x85, 1, 0});
        for (unsigned i = 38; i < 54; ++i) e[i] = 1;
        put(38, {0xa9, 0xc0});                                                                 // 1600x900 at 60 Hz
        put(54, {0x08, 0xe8, 0x00, 0x30, 0xf2, 0x70, 0x5a, 0x80, 0xb0, 0x58, 0x8a, 0, 0, 0, 0, 0, 0, 0x1e});
        put(72, {0x56, 0x5e, 0x00, 0xa0, 0xa0, 0xa0, 0x29, 0x50, 0x30, 0x20, 0x35, 0, 0, 0, 0, 0, 0, 0x1a});
        put(90, {0, 0, 0, 0xfc, 0, 'S', 'i', 'm', ' ', '4', 'K', '\n', ' ', ' ', ' ', ' ', ' ', ' '});
        put(126, {1});
        put(128, {2, 3, 4 + 6 + 8 + 8, 0, 0x45, 97, 95, 0x90, 4, 107, 0x67, 0x03, 0x0c, 0, 0x10, 0, 0, 0x3c,
                  0x67, 0xd8, 0x5d, 0xc4, 1, 0x78, 0x80, 0});
        for (const size_t b : {0, 128}) {
            uint8_t sum = 0;
            for (unsigned i = 0; i < 127; ++i) sum = uint8_t(sum + e[b + i]);
            e[b + 127] = uint8_t(-sum);
        }
        return e;
    }
    uint8_t scdc[256] = {}; // the monitor's scrambling registers
    static constexpr uint32_t kLink = 0, kHdmiLink = GFX10_1 ? 5 : 1; // the second one, on DDC5, is there for check_heads only
    void i2c_transfer(uint32_t control) {
        const bool other = second && (control >> 8 & 7) == 4;
        const uint32_t setup = reg[other ? REG(DMU, DC_I2C_DDC5_SETUP) : REG(DMU, DC_I2C_DDC4_SETUP)], first = reg[REG(DMU, DC_I2C_TRANSACTION0)];
        const uint32_t next = reg[REG(DMU, DC_I2C_TRANSACTION1)], count = first >> 16;
        const bool reads = control >> 20 & 3;
        if ((!other && (control >> 8 & 7) != 3) || !(setup >> 6 & 1)) bad("I2C on a line without a monitor", control);
        if ((first & 0xffff) != (reads ? 0x1100u : 0x3100u) || !count || i2cWritten != count + 1 + reads) bad("odd I2C transactions", first);
        i2cWritten = 0;
        const uint8_t to = i2c[0] >> 1, at = i2c[1];
        reg[REG(DMU, DC_I2C_SW_STATUS)] = to == 0x50 || to == 0x54 ? 4 : 0x100;
        if (to == 0x54 && !reads) scdc[at] = i2c[2];
        scdc[0x21] = scdc[0x20] == 3 && reg[REG(DMU, DIG0_HDMI_CONTROL)] >> 1 & 1; // the signal has to be scrambled too
        if (!reads) return;
        if ((next & 0xffff) != 0x3101 || i2c[count + 1] != (i2c[0] | 1)) bad("odd I2C read", next);
        for (uint32_t i = 0; i < next >> 16; ++i) i2c[count + 2 + i] = to == 0x54 ? scdc[uint8_t(at + i)] : edid()[(at + i) % 256];
    }
    // A DisplayPort monitor on DDC4, and what link 0 sends it
    DpMonitor dp;
    bool second = false; // another monitor on DDC5
    static DpMonitor::Block aux() {
        return {REG(DMU, DP_AUX3_AUX_CONTROL), REG(DMU, DP_AUX3_AUX_SW_CONTROL), REG(DMU, DP_AUX3_AUX_ARB_CONTROL),
                REG(DMU, DP_AUX3_AUX_INTERRUPT_CONTROL), REG(DMU, DP_AUX3_AUX_SW_STATUS), REG(DMU, DP_AUX3_AUX_SW_DATA)};
    }
    void dp_link(uint32_t r, uint32_t v) {
        if (r == aux().softwareControl && v & 1 && (!(reg[REG(DMU, DC_GPIO_DDC4_MASK)] >> 16 & 1) || reg[REG(DMU, DC_GPIO_AUX_CTRL_5)] >> 15 & 1))
            bad("an AUX request on pins that are DDC lines", v);
        const uint32_t back = reg[REG(DMU, DIG0_DIG_BE_CNTL)];
        dp.fed = back >> 8 & 0x3f && !(back >> 16 & 7);
        dp.pattern = reg[REG(DMU, DP0_DP_LINK_CNTL)] >> 4 & 1 ? 0 : uint8_t(reg[REG(DMU, DP0_DP_DPHY_TRAINING_PATTERN_SEL)] + 1);
        dp.write(aux(), reg, r, v);
        for (uint32_t i = 0; i < 4; ++i)
            if (r == EACH(DP, DP_VID_STREAM_CNTL, i)) reg[r] = (v & ~(1u << 16)) | (v & 1) << 16;
    }
    void dp_command(const uint32_t *c) { // the display firmware's transmitter command
        const uint8_t link = c[1] & 0xff, action = c[1] >> 8 & 0xff, what = c[1] >> 16 & 0xff, lanes = uint8_t(c[1] >> 24);
        if (link != 0) return;
        if (action == 11) dp.drive = what;
        else dp.on = action && !what, dp.lanes = lanes, dp.rate = uint8_t(c[2] / 2700), dp.drive = 0;
        if (dp.on && lanes != reg[REG(DMU, DP0_DP_CONFIG)] + 1) bad("the link has another number of lanes", lanes);
    }
    void display_command(uint32_t sub, uint32_t bytes, const uint32_t *c) { // c[1] on: the parameters
        for (const uint32_t d : {sub, bytes, c[1], c[2], c[3]}) display.push_back(d);
        if (sub == 1) dp_command(c);
    }
#if GFX10_1
    bool table(int index, const uint32_t *params, int dwords) { // the VBIOS's command tables
        const struct { int index; uint32_t sub, bytes; } known[] = {{4, 0, 12}, {76, 1, 60}, {12, 2, 16}, {13, 3, 20}};
        for (const auto &k : known) {
            if (k.index != index) continue;
            if (uint32_t(dwords) * 4 < k.bytes) bad("a command table with too few parameters", uint64_t(index));
            display_command(k.sub, k.bytes, params - 1);
            return true;
        }
        return bad("an unknown command table", uint64_t(index)), false;
    }
#endif
    void display_engine(uint32_t r, uint32_t v) {
        dp_link(r, v);
        if (r == REG(DMU, DC_I2C_ARBITRATION)) reg[r] = v >> 21 & 1 ? 1 : v >> 20 & 1 ? 5 : reg[r];
        if (r == REG(DMU, DC_I2C_DATA)) {
            if (v >> 31) i2cAt = v >> 16 & 0x3ff;
            if (v & 1) return;
            i2c.resize(300), i2c[i2cAt++] = uint8_t(v >> 8), ++i2cWritten;
        }
        if (r == REG(DMU, DC_I2C_CONTROL) && v & 1) i2c_transfer(v);
        for (uint32_t i = 0; i < 4; ++i) { // each pipe, whose hub and scaler have a domain each
            for (uint32_t domain = 2 * i; domain < 2 * i + 2; ++domain)
                if (const uint32_t at = domain * (REG(DMU, DOMAIN1_PG_CONFIG) - REG(DMU, DOMAIN0_PG_CONFIG)); r == REG(DMU, DOMAIN0_PG_CONFIG) + at) {
                    if (!(reg[REG(DMU, DC_IP_REQUEST_CNTL)] & 1)) bad("a pipe's power switched without asking", v);
                    if (reg[EACH(OTG, OTG_CONTROL, i)] & 1) bad("a running pipe's power is switched", i);
                    reg[REG(DMU, DOMAIN0_PG_STATUS) + at] = v >> 8 & 1 ? 2u << 30 : 0;
                }
            if (r == EACH(OTG, OTG_CLOCK_CONTROL, i)) reg[r] = v | (v & 1) << 8;
            if (r == EACH(OTG, OTG_CONTROL, i)) reg[r] = (v & ~(1u << 16)) | (v & 1) << 16;
        }
        if (r == REG(DMU, DENTIST_DISPCLK_CNTL)) reg[r] = v | 3u << 19;
        if (r == REG(DMU, HPD3_DC_HPD_CONTROL)) reg[REG(DMU, HPD3_DC_HPD_INT_STATUS)] = v >> 28 & 1 ? 0x12 : 0;
#if !GFX10_1
        if (r == REG(DMU, DMCUB_GPINT_DATAIN1) && v == 0x10020000) reg[REG(DMU, DMCUB_SCRATCH7)] = 0xdeaddead;
        if (r == REG(DMU, DMCUB_CNTL) && v & 1u << 16 && !(v & 1u << 17)) {
            if (loaded.empty() || loaded.back() != GFX_FW_TYPE_DMUB) bad("the display controller starts without its firmware", v);
            if (reg[REG(DMU, MMHUBBUB_SOFT_RESET)] & 1u << 8) bad("the display controller's memory is in reset", v);
            reg[REG(DMU, DMCUB_SCRATCH0)] = 3;
        }
        if (r == REG(DMU, DMCUB_INBOX1_WPTR) && v) {
            const uint64_t box = uint64_t(reg[REG(DMU, DMCUB_REGION3_CW4_OFFSET_HIGH)]) << 32 | reg[REG(DMU, DMCUB_REGION3_CW4_OFFSET)];
            const uint32_t *c = at(box + v - 64);
            if (reg[REG(DMU, DMCUB_SCRATCH0)] != 3 || (c[0] & 0xff) != 128) bad("odd display command", c[0]);
            display_command(c[0] >> 8 & 0xff, c[0] >> 24, c);
            reg[REG(DMU, DMCUB_INBOX1_RPTR)] = v;
        }
#endif
    }

    void wr(uint32_t r, uint32_t v) {
        for (const auto &[ack, looks] : flushes)
            if (looks < 2) bad("goes on before both VMIDs' TLB flush is done", ack);
        flushes.clear();
#if GFX10_1
        if (r == REG(GC, UTCL1_UTCL0_INVREQ_DISABLE) || r == REG(GC, GCRD_SA_TARGETS_DISABLE)) {
            harvest[{reg[REG(GC, GRBM_GFX_INDEX)], r}] = v; // each array has its own
            return;
        }
#endif
        [[maybe_unused]] const uint32_t before = reg[r];
        reg[r] = v;
#if GFX10_1
        video.write(r, before, v);
#endif
        display_engine(r, v);
        const uint32_t gcEng = mmGCVM_INVALIDATE_ENG1_REQ - mmGCVM_INVALIDATE_ENG0_REQ;
        const uint32_t mmEng = mmMMVM_INVALIDATE_ENG1_REQ - mmMMVM_INVALIDATE_ENG0_REQ;
        if (r == REG(GC, GCVM_INVALIDATE_ENG0_REQ) + 17 * gcEng) flushes[REG(GC, GCVM_INVALIDATE_ENG0_ACK) + 17 * gcEng] = 0, staleAck = true;
        if (r == REG(MMHUB, MMVM_INVALIDATE_ENG0_REQ) + 17 * mmEng) flushes[REG(MMHUB, MMVM_INVALIDATE_ENG0_ACK) + 17 * mmEng] = 0;
        if (r == REG(MP0, MP0_SMN_C2PMSG_35)) bootloader(v);
        if (r == REG(MP0, MP0_SMN_C2PMSG_64)) reg[r] = 0x80000000;
        if (r == REG(MP0, MP0_SMN_C2PMSG_67)) psp_ring(v);
        if (r == REG(MP1, MP1_SMN_C2PMSG_66)) {
            const uint32_t result = smu_message(v, reg[REG(MP1, MP1_SMN_C2PMSG_82)], reg[REG(MP1, MP1_SMN_C2PMSG_82)]);
            reg[REG(MP1, MP1_SMN_C2PMSG_90)] = result;
        }
        if (r == REG(MP1, MP1_SMN_C2PMSG_74)) { // the display driver's mailbox
            uint32_t &arg = reg[REG(MP1, MP1_SMN_C2PMSG_51)];
            const uint32_t clk = arg >> 16;
            if (v == 0xe) { // number of displays
                if (!arg || arg > 1u + second || clock < memory) bad("odd number of displays, or during a change of the memory clock", arg);
                displays = arg;
                reg[REG(MP1, MP1_SMN_C2PMSG_52)] = 1;
                return;
            }
            const bool display = clk == PPCLK_DCEFCLK || clk == PPCLK_DISPCLK || clk == PPCLK_PIXCLK || clk == PPCLK_PHYCLK;
            if (v != 9 || !display) bad("odd display clock message", v << 24 | clk);
            const bool ok = smu && fault != REFUSE_FETCH && display && features >> FEATURE_DPM_DCEFCLK_BIT & 1;
            arg = ok ? held[clk] = arg & 0xffff : 0;
            reg[REG(MP1, MP1_SMN_C2PMSG_52)] = ok ? 1 : 0xff;
        }
        if (r == REG(GC, CP_RB0_WPTR) && v) command_processor(v);
    }

    uint32_t smu_message(uint32_t msg, uint32_t arg, uint32_t &answer) { // sienna_cichlid_ppt.c's side of it
        if (!smu) return PPSMC_Result_Failed;
        const auto half = [arg](uint64_t &v, bool high) { v = high ? (v & 0xffffffff) | uint64_t(arg) << 32 : v >> 32 << 32 | arg; };
        switch (msg) {
        case PPSMC_MSG_GetSmuVersion: answer = GFX10_1 ? 0x00352600 : 0x00413f00; break;
        case PPSMC_MSG_GetDriverIfVersion: answer = 0x3b; break;
        case PPSMC_MSG_SetDriverDramAddrHigh: half(driver, true); break;
        case PPSMC_MSG_SetDriverDramAddrLow: half(driver, false); break;
        case PPSMC_MSG_SetToolsDramAddrHigh: case PPSMC_MSG_SetToolsDramAddrLow: break;
        case PPSMC_MSG_TransferTableDram2Smu: {
            if (arg == kBurstTable) {
                memcpy(&burst, at(driver), sizeof burst);
                if (!features || burst.Gfx_PD_Data_limit_c != 10u << 16 || burst.Gfx_PD_Data_error_coeff != 0xfffc0000 ||
                    burst.OTHER_FIELD != 0x1234)
                    bad("odd burst profile", burst.Gfx_PD_Data_limit_c);
                break;
            }
            const auto *t = reinterpret_cast<const PPTable_t *>(at(driver));
            if (arg != TABLE_PPTABLE || features) bad("a table the SMU does not expect", arg);
            if (t->FreqTableGfx[1] != 2854 || t->BOARD_FIELD != 0x5c) bad("the power table's SKU or board part is wrong", t->BOARD_FIELD);
#if GFX10_1
            if (t->MinVoltageGfx != 750 * 4) bad("the lowest engine voltage is wrong", t->MinVoltageGfx);
#endif
            if (fault == REFUSE_POWER) return PPSMC_Result_Failed;
            powerTable = true;
            break;
        }
        case PPSMC_MSG_RunDcBtc:
            if (!powerTable) bad("calibration without a power table", 0);
            btc = true;
            break;
        case PPSMC_MSG_SetAllowedFeaturesMaskHigh: half(allowed, true); break;
        case PPSMC_MSG_SetAllowedFeaturesMaskLow: half(allowed, false); break;
#if GFX10_1
        case PPSMC_MSG_OverridePcieParameters: break;
        case PPSMC_MSG_PowerUpVcn: video.power(true, arg); break;
        case PPSMC_MSG_PowerDownVcn: video.power(false, arg); break;
        case PPSMC_MSG_EnableSmuFeaturesLow: features |= allowed & arg; break;
        case PPSMC_MSG_EnableSmuFeaturesHigh: features |= allowed & uint64_t(arg) << 32; break;
#endif
        case PPSMC_MSG_EnableAllSmuFeatures:
            if (!powerTable || !btc) bad("features before the power table", allowed);
            if (allowed & 1ull << FEATURE_GFXOFF_BIT) bad("a feature nothing here supports", allowed);
            features = fault == NO_FAN ? allowed & ~(1ull << FEATURE_FAN_CONTROL_BIT) : allowed;
            break;
        case PPSMC_MSG_DisableAllSmuFeatures: features = 0; break;
        case PPSMC_MSG_DisableSmuFeaturesLow: features &= ~uint64_t(arg); break;
        case PPSMC_MSG_GetRunningSmuFeaturesLow: answer = uint32_t(features); break;
        case PPSMC_MSG_GetRunningSmuFeaturesHigh: answer = uint32_t(features >> 32); break;
        case PPSMC_MSG_GetMinDpmFreq: answer = 500; break;
#if GFX10_1
        case PPSMC_MSG_GetVoltageByDpm: answer = 900 * 4; break;
#endif
        case PPSMC_MSG_GetMaxDpmFreq: answer = arg >> 16 == PPCLK_UCLK ? 1000 : 2854; break;
        case PPSMC_MSG_SetHardMinByFreq:
            if (arg >> 16 == PPCLK_UCLK && features >> FEATURE_DPM_UCLK_BIT & 1) {
                memory = arg & 0xffff;
                if (memory != 1000 && (!displays || !blank_allows() || (reg[REG(DMU, DCHUBBUB_ARB_ALLOW_DRAM_CLK_CHANGE_WATERMARK_A)] & 0xffff) < 20200))
                    bad("the memory clock changes behind the display's back", memory);
#if GFX10_1 // no mailbox of the display's own
            } else if (const uint32_t clk = arg >> 16; features >> FEATURE_DPM_DCEFCLK_BIT & 1 && fault != REFUSE_FETCH &&
                       (clk == PPCLK_DCEFCLK || clk == PPCLK_DISPCLK || clk == PPCLK_PIXCLK || clk == PPCLK_PHYCLK)) {
                held[clk] = arg & 0xffff;
#endif
            } else return PPSMC_Result_Failed; // as a real Navi 22 answers for the display's clocks
            break;
        case PPSMC_MSG_SetSoftMinByFreq: case PPSMC_MSG_SetSoftMaxByFreq:
            if (msg == PPSMC_MSG_SetSoftMinByFreq && arg >> 16 == PPCLK_UCLK) {
                userMemory = arg & 0xffff;
                break;
            }
            if (arg >> 16 != PPCLK_GFXCLK || (arg & 0xffff) < 500 || (arg & 0xffff) > 2854) bad("odd clock limit", arg);
            break;
        case PPSMC_MSG_SetWorkloadMask:
            if (arg != 1u << 5 && (arg != 1u << WORKLOAD_PPLIB_CUSTOM_BIT || !burst.Gfx_PD_Data_limit_c)) bad("odd workload profile", arg);
            break;
#if GFX10_1
        case PPSMC_MSG_NumOfDisplays:
            if (powerTable ? !arg || arg > 1u + second || clock < memory : arg != 0) bad("odd number of displays, or during a change of the memory clock", arg);
            counted = true, displays = arg;
            break;
        case PPSMC_MSG_GetUMCFWWA:
            if (!(features >> FEATURE_DPM_UCLK_BIT & 1)) bad("asked for the memory's firmware too early", features);
            answer = memoryFirmware, asked = true;
            break;
        case PPSMC_MSG_SetDriverDummyTableDramAddrHigh: half(patterns, true); break;
        case PPSMC_MSG_SetDriverDummyTableDramAddrLow: half(patterns, false); break;
#endif
        case PPSMC_MSG_SetPptLimit:
            if (arg != 150) bad("odd power limit", arg);
            break;
        case PPSMC_MSG_TransferTableSmu2Dram: {
            if (arg == kBurstTable) { // only the engine's part may change
                DpmActivityMonitorCoeffInt_t c{};
                c.OTHER_FIELD = 0x1234;
                memcpy(at(driver), &c, sizeof c);
                break;
            }
            if (arg != TABLE_SMU_METRICS) bad("a table the SMU does not have", arg);
            auto *m = reinterpret_cast<Metrics *>(at(driver));
            memset(m, 0, sizeof *m);
            clock = std::min(clock + 100, std::max(memory, userMemory));
            m->CurrClock[PPCLK_UCLK] = clock;
            m->CurrClock[PPCLK_GFXCLK] = 2500, m->AverageSocketPower = 150;
            break;
        }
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
        p32(ip, 0x53445049), p16(ip + 16, die);
        p16(die + 2, kIps);
        uint32_t o = die + 4;
        for (const Block &b : kBlocks) {
            p16(o, b.hwid), t[o + 3] = uint8_t(b.base.size()), t[o + 4] = b.major, t[o + 5] = b.minor, t[o + 6] = b.rev;
            for (size_t k = 0; k < b.base.size(); ++k) p32(o + 8 + 4 * k, b.base[k]);
            o += 8 + 4 * uint32_t(b.base.size());
        }
        p16(20, o); // GC table: what a RX 6700 XT has, except the made-up last fields
        p32(o, 0x4347), p16(o + 4, 1);
#if GFX10_1 // one engine with two arrays of 6 WGPs, as in Linux's gfx_v10_0_tcp_harvest
        const uint32_t gc[] = {1, 3, 3, 8, 8, 1024, 32, 32, 1792, 512, 1, 64, 20, 32, 65536, 2, 2, 2};
#else
        const uint32_t gc[] = {2, 5, 0, 8, 12, 1024, 32, 32, 1792, 1024, 1, 64, 16, 32, 65536, 2, 2, 4};
#endif
        for (uint32_t i = 0; i < 18; ++i) p32(o + 12 + 4 * i, gc[i]);
        o += 12 + sizeof gc;
        p16(10, o);
        uint32_t sum = 0;
        for (uint32_t i = 10; i < o; ++i) sum += t[i];
        p16(8, sum & 0xffff);
        for (size_t i = 0; i < t.size(); i += 4) memcpy(&high[kMem - 0x10000 + i], &t[i], 4);
    }
    explicit Card(Fault f) : fault(f) {
        reg[REG(NBIO, RCC_DEV0_EPF0_RCC_CONFIG_MEMSIZE)] = f == UNPOSTED ? 0 : uint32_t(kMem >> 20);
        reg[REG(GC, GCMC_VM_FB_LOCATION_BASE)] = uint32_t(kFbMc >> 24);
        reg[REG(GC, GCMC_VM_FB_OFFSET)] = uint32_t(kFbPa >> 24);
        reg[REG(GC, CP_ME_CNTL)] = CP_ME_CNTL__ME_HALT_MASK | CP_ME_CNTL__PFP_HALT_MASK | CP_ME_CNTL__CE_HALT_MASK;
        reg[REG(GC, CP_MEC_CNTL)] = CP_MEC_CNTL__MEC_ME1_HALT_MASK | CP_MEC_CNTL__MEC_ME2_HALT_MASK;
        reg[REG(MP0, MP0_SMN_C2PMSG_33)] = reg[REG(MP0, MP0_SMN_C2PMSG_35)] = 0x80000000;
#if GFX10_1
        reg[REG(GC, UTCL1_UTCL0_INVREQ_DISABLE)] = 0x11000fff, reg[REG(GC, GCRD_SA_TARGETS_DISABLE)] = 0x240fff;
#endif
        reg[REG(DMU, DC_I2C_ARBITRATION)] = 1;
#if GFX10_1 // CLK3_CLK_PLL_REQ and CLK3_CLK2_DFS_CNTL: 3850 MHz, over 5.5
        reg[0x1720e] = 0x80000026, reg[0x17254] = 22;
#else
        reg[REG(DMU, DMCUB_CNTL)] = 0x1900c6;
#endif
        reg[REG(DMU, DCHUBBUB_GLOBAL_TIMER_CNTL)] = 0x1002; // as UEFI leaves it
        if (f == PSP_RUNS) reg[REG(MP0, MP0_SMN_C2PMSG_81)] = 1;
        if (f != NO_DISCOVERY) put_discovery();
    }
};

// Files with amdgpu's headers and images that hold only their number.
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
        FILE *f = fopen((dir + (GFX10_1 ? "/navi14_" : "/navy_flounder_") + name + ".bin").c_str(), "wb");
        if (!f || fwrite(w.data(), 4, w.size(), f) != w.size()) exit((perror(dir.c_str()), 1));
        fclose(f);
    }
};
void make_firmware(const std::string &dir) {
    File s;
    const uint32_t base = s.image(3, 4096), os = s.image(4, 4096), kdb = s.image(1, 4096), spl = s.image(2, 512);
    const uint32_t toc = s.image(9, 512);
    s.w[6] = base;
    const auto put = [&](uint32_t at, uint32_t image, uint32_t bytes) { s.w[at / 4 + 1] = image - base, s.w[at / 4 + 2] = bytes; };
    put(32, os, 4096), put(44, toc, 512), put(56, kdb, 4096), put(68, spl, 512);
    if (GFX10_1) memset(&s.w[17], 0xff, 12); // a v1_1 header ends before the SPL table's description
    s.save(dir, "sos", 1, GFX10_1 ? 1 : 3);
#if GFX10_1
    for (const char *name : {"smc", "sdma", "sdma1", "ce_wks", "pfp_wks", "me_wks", "mec_wks", "mec2_wks"}) {
#else
    for (const char *name : {"smc", "sdma", "ce", "pfp", "me", "mec", "mec2", "dmcub"}) {
#endif
        File f;
        f.w[6] = f.image(16, 8192), f.w[5] = 8192;
        if (!strncmp(name, "mec", 3)) f.w[10] = 64;
        if (!strcmp(name, "dmcub")) f.w[8] = 8192; // inst_const_bytes
        f.save(dir, name, !strcmp(name, "smc") ? 2 : 1, 0);
    }
    File r;
    r.w[6] = r.image(32, 8192), r.w[5] = 8192;
    for (uint32_t dword : {29u, 33u, 37u}) r.w[dword + 1] = r.image(33, 512), r.w[dword] = 512; // restore lists
    if (GFX10_1) memset(&r.w[39], 0xff, 22 * 4); // a v2_1 header ends here; what a later one has is not to be read
    r.save(dir, "rlc", 2, GFX10_1 ? 1 : 4);
#if GFX10_1
    File v;
    v.w[6] = v.image(GFX_FW_TYPE_VCN, VcnSim::kFirmware), v.w[5] = VcnSim::kFirmware, v.w[4] = VcnSim::kVersion;
    v.save(dir, "vcn", 1, 0);
#endif
}

uint32_t card_rd(void *c, uint32_t r) { return static_cast<Card *>(c)->rd(r); }
void card_wr(void *c, uint32_t r, uint32_t v) { static_cast<Card *>(c)->wr(r, v); }

} // namespace

namespace windfall::amdgpu {
int gfx_client_run_kernel(const Bus &, const char *, const char *) { return 1; } // gfx8.cpp's; nothing here compiles kernels
}

#if GFX10_1
#undef NAVI
#define NAVI(name) navi14::gfx10_##name
#include "navi_video_sim.inc"
#undef NAVI
#endif
constexpr uint32_t kHd = GFX10_1 ? 3 : 2; // up to 165 MHz Navi 22 sends DVI, as its UEFI does

// The description for radeonsi names what the registers above say is fused off.
bool check_card(const windfall::amdgpu::Bus &bus, const char *dir) {
    const std::string path = std::string(dir) + "/card";
    windfall::amdgpu::Gfx10Vbios vbios{};
    vbios.capability = 0x400, vbios.refClock = 10000, vbios.engineClock = 50000, vbios.memoryClock = 80000;
    if (!driver::gfx10_write_card(bus, dir, vbios, path.c_str())) return false;
    [[maybe_unused]] const std::string low = "\nvram_mib 12272\nlow_vram_mib " + std::to_string(std::min<uint64_t>(kHost >> 20, 4096)) + "\n";
    std::string text;
    char line[256];
    FILE *f = fopen(path.c_str(), "r");
    while (f && fgets(line, sizeof line, f)) text += line;
    if (f) fclose(f);
#if GFX10_1 // the second array has one RB less, but Linux only asks the first one
    for (const char *want : {"\ngc_version 10 1 1\n", "\ndevice 0x7341 0x0 0\n", "\nnum_gl2c 8\n", "\nwgps 0 0 0x3f\n", "\nwgps 0 1 0x37\n",
                             "\nrb_mask 0xdf\n", "\ntile_steering 0x121000\n", "\nclocks_10khz 10000 50000 80000\n"})
#else
    for (const char *want : {"\ngc_version 10 3 2\n", "\ndevice 0x73df 0xc1 0\n", low.c_str(), "\nnum_gl2c 12\n",
                             "\nnum_sa_per_se 2\n", "\nwgps 0 0 0x1f\n", "\nwgps 0 1 0x17\n", "\nwgps 1 1 0x1f\n",
                             "\nrb_mask 0xffdf\n", "\ntcc_disabled 0x20000\n", "\nclocks_10khz 10000 50000 80000\n"})
#endif
        if (text.find(want) == std::string::npos) return printf("SIM: the description lacks%s%s", want, text.c_str()), false;
    return true;
}

// What the Pi's mirror and a Mac's desktop do with the 1920x1080 picture: flips, the cursor, and the hot-plug pin.
bool check_screen(Card &c, const windfall::amdgpu::Bus &bus, const windfall::amdgpu::Gfx10Vbios &vbios) {
    windfall::amdgpu::Gfx10Screen s;
    const windfall::amdgpu::ScreenCalls &calls = driver::kGfx10ScreenCalls;
    const uint64_t home = kFbMc + (16u << 20), other = kFbMc + (5ull << 30);
    if (driver::gfx10_display_port(bus, vbios) || !driver::gfx10_screen(bus, vbios, s) || s.pipe || s.hpd != 3 ||
        s.width != 1920 || s.height != 1080 || s.pitch != 1920 || s.home != home || s.shown != home ||
        s.modeWidth != 1920 || s.modeHeight != 1080 || s.hubPerPixel != uint32_t(50000.0 / 148500 * 65536)) // the hub's timer runs at 50 MHz
        return false;
    const uint32_t id = driver::gfx10_monitor_id(bus, vbios); // for the desktop on a stock Mac
    if (!id || id != driver::gfx10_monitor_id(bus, vbios)) return printf("SIM: the monitor has no lasting number\n"), false;
    uint32_t &inUse = c.reg[REG(DMU, HUBPREQ0_DCSURF_SURFACE_EARLIEST_INUSE)];
    inUse = uint32_t(home);
    if (calls.flip_pending(bus, s)) return false;
    calls.flip(bus, s, other);
    if (!calls.flip_pending(bus, s) || !driver::gfx10_screen(bus, vbios, s) || s.shown != other) return false;
    inUse = uint32_t(other);
    if (calls.flip_pending(bus, s)) return false;
    calls.flip(bus, s, home), inUse = uint32_t(home);
    calls.cursor(bus, s, other, -5, 600);
    const bool drawn = c.reg[REG(DMU, CURSOR0_0_CURSOR_CONTROL)] & 1 && c.reg[REG(DMU, CNVC_CUR0_CURSOR0_CONTROL)] == 0x21 &&
                       c.reg[REG(DMU, CURSOR0_0_CURSOR_SURFACE_ADDRESS)] == uint32_t(other) &&
                       c.reg[REG(DMU, CURSOR0_0_CURSOR_POSITION)] == 600 && c.reg[REG(DMU, CURSOR0_0_CURSOR_HOT_SPOT)] == 5u << 16;
    calls.cursor(bus, s, 0, 0, 0);
    if (!drawn || c.reg[REG(DMU, CURSOR0_0_CURSOR_CONTROL)] & 1 || c.reg[REG(DMU, CNVC_CUR0_CURSOR0_CONTROL)] & 1) return false;
    // A desktop of 1024x768, enlarged, and its cursor in its own pixels; a mirror that starts then still knows the mode
    if (!calls.frame(bus, s, 1024, 768) || calls.frame(bus, s, 2560, 1440)) return false;
    calls.cursor(bus, s, other, 512, 100);
    if (c.reg[REG(DMU, DSCL0_RECOUT_SIZE)] != (1080u << 16 | 1440) || c.reg[REG(DMU, DSCL0_RECOUT_START)] != 240 ||
        c.reg[REG(DMU, HUBPREQ0_DCSURF_SURFACE_PITCH)] != 1024 || c.reg[REG(DMU, CURSOR0_0_CURSOR_POSITION)] != (512u << 16 | 100) ||
        c.reg[REG(DMU, CURSOR0_0_CURSOR_DST_OFFSET)] != uint32_t(uint64_t(720) * s.hubPerPixel >> 16) ||
        !driver::gfx10_screen(bus, vbios, s) || s.width != 1024 || s.height != 768 || s.modeWidth != 1920 ||
        s.modeHeight != 1080 || !calls.frame(bus, s, 1920, 1080) || s.width != 1920 || s.pitch != 1920)
        return false;
    calls.cursor(bus, s, 0, 0, 0);
    uint32_t &pin = c.reg[REG(DMU, HPD3_DC_HPD_INT_STATUS)];
    const uint32_t before = pin;
    pin = 0;
    const bool gone = !calls.plugged(bus, s);
    pin = before;
    return gone && calls.plugged(bus, s);
}

// The HDMI port as this card's VBIOS lists it, then the display firmware and its commands.
bool check_display(Card &c, const windfall::amdgpu::Bus &bus, const char *dir, windfall::amdgpu::Gfx10Vbios vbios) {
    std::vector<uint8_t> objects(37), pins(4 + 3 * 8);
    objects[0] = 37, objects[2] = 1, objects[3] = 4, objects[6] = 1;
    const uint16_t path[] = {0x310c, 24, 0x211e, 0, 0, 0, 0x400, 0};
    const uint8_t records[] = {1, 4, 0x93, 0, 2, 4, 4, 0, 0xff};
    memcpy(&objects[8], path, sizeof path), memcpy(&objects[24], records, sizeof records);
    const auto pin = [&](unsigned i, uint32_t reg, uint8_t shift, uint8_t id) {
        memcpy(&pins[4 + 8 * i], &reg, 4), pins[8 + 8 * i] = shift, pins[10 + 8 * i] = id;
    };
    pins[0] = uint8_t(pins.size());
    pin(0, REG(DMU, DC_GPIO_HPD_A), 0, 1), pin(1, REG(DMU, DC_GPIO_HPD_A), 24, 4), pin(2, REG(DMU, DC_GPIO_DDC4_A), 8, 0x93);
    vbios.connectors = objects.data(), vbios.gpioPins = pins.data(), vbios.rom = objects.data(), vbios.romBytes = 37;
    if (GFX10_1) c.reg[REG(DMU, DCN_VM_FB_LOCATION_BASE)] = uint32_t(kFbMc >> 24); // set up already, as by UEFI
    if (driver::gfx10_display_edid(bus, vbios) || driver::gfx10_display_link(bus, dir, vbios, false) ||
        driver::gfx10_display_link(bus, dir, vbios, true))
        return false;
    const std::vector<uint32_t> want{1, 60, 0x04000000 | kHd << 16, 0, 0x104,          // transmitter off on link A, HPD4, DIG0
                                     2, 16, 1485000, kHd << 16 | 0x1e14, 0,        // 148.5 MHz from PHY PLL A, UNIPHY, DVI
                                     0, 12, 0x04000f00 | kHd << 16, 14850, 2,          // DIG0, 4 lanes, 8 bits
                                     1, 60, 0x04000100 | kHd << 16, 14850, 0x104};     // transmitter on
    if (c.display != want) return false;
    // No mode of UEFI's: 1920x1080 with the same commands, but nothing to switch off first, and UEFI's timing
    const auto is = [&](std::initializer_list<std::pair<uint32_t, uint32_t>> values) {
        bool ok = true;
        for (const auto &[r, v] : values)
            if (c.reg[r] != v) printf("  register 0x%x holds 0x%x, not 0x%x\n", r, c.reg[r], v), ok = false;
        return ok;
    };
    c.display.clear();
    c.reg[REG(DMU, OTG0_OTG_CONTROL)] = 0, c.reg[REG(DMU, DCHUBBUB_GLOBAL_TIMER_CNTL)] = 0x1002, c.reg[REG(DMU, DCN_VM_FB_LOCATION_BASE)] = 0;
    c.reg[REG(DMU, DENTIST_DISPCLK_CNTL)] = 0x4c194c4c, c.reg[REG(DMU, DIG0_HDMI_CONTROL)] = 0x00010011;
    // Without UEFI the display engine needs its first setup too: ATOM_INIT, then each pipe off
    std::vector<uint32_t> first{3, 20, 0x700, 0, 0};
    for (uint32_t i = 0; i < 5; ++i) first.insert(first.end(), {3, 20, i, 0, 0});
    first.insert(first.end(), want.begin() + 5, want.end());
    if (driver::gfx10_modeset(bus, dir, vbios, false) || c.display != first ||
        !is({{REG(DMU, DCN_VM_FB_LOCATION_BASE), uint32_t(kFbMc >> 24)}, {REG(DMU, DCN_VM_FB_LOCATION_TOP), uint32_t((kFbMc + kMem - 1) >> 24)},
             {REG(DMU, DCN_VM_FB_OFFSET), uint32_t(kFbPa >> 24)}, {REG(DMU, OTG0_OTG_H_TOTAL), 2199}, {REG(DMU, OTG0_OTG_H_BLANK_START_END), 0x00c00840},
             {REG(DMU, OTG0_OTG_H_SYNC_A), 0x002c0000}, {REG(DMU, OTG0_OTG_V_TOTAL), 1124},
             {REG(DMU, OTG0_OTG_V_BLANK_START_END), 0x00290461}, {REG(DMU, OTG0_OTG_V_SYNC_A), 0x00050000},
             {REG(DMU, OTG0_OTG_VSTARTUP_PARAM), 44}, {REG(DMU, OTG0_OTG_VUPDATE_PARAM), 0x01400226},
             {REG(DMU, OTG0_OTG_VREADY_PARAM), 300}, {REG(DMU, VTG0_CONTROL), 0x84610002},
             {REG(DMU, OTG0_OTG_DRR_CONTROL), 0x04650000}, {REG(DMU, DSCL0_LB_MEMORY_CTRL), 0x08083f00},
             {REG(DMU, HUBPREQ0_PREFETCH_SETTINGS), 0x28080000}, {REG(DMU, HUBPREQ0_DCSURF_SURFACE_PITCH), 1920},
             {REG(DMU, DPG0_DPG_DIMENSIONS), 0x07800438}, {REG(DMU, DSCL0_RECOUT_SIZE), 0x04380780},
             {REG(DMU, HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS), uint32_t(kFbMc + (16u << 20))}}))
        return false;
    if (!is({{REG(DMU, HUBPREQ0_DCN_GLOBAL_TTU_CNTL), 0xe00050aa}, {REG(DMU, DCHUBBUB_ARB_ALLOW_DRAM_CLK_CHANGE_WATERMARK_A), GFX10_1 ? 0x5014 : 0x50145014},
             {REG(DMU, DCHUBBUB_ARB_DATA_URGENCY_WATERMARK_D), GFX10_1 ? 0x190 : 0x01900190}}) || c.memory != 500 || c.displays != 1)
        return printf("SIM: the memory clock is not free at 1080p60\n"), false;
#if GFX10_1 // what the display firmware does elsewhere, and the pipe's way through the blender and the front end
    if (!is({{REG(DMU, MICROSECOND_TIME_BASE_DIV), 0x120264}, {REG(DMU, MPC_OUT0_MUX), 0}, {REG(DMU, MPCC0_MPCC_BOT_SEL), 0xf},
             {REG(DMU, MPCC0_MPCC_CONTROL), 0xffff0422}, {REG(DMU, ODM0_OPTC_DATA_SOURCE_SELECT), 0xf000},
             {REG(DMU, DIG0_DIG_BE_CNTL), 0x30030100}, {REG(DMU, DIG0_AFMT_GENERIC_HDR), 0x000d0282},
             {REG(DMU, DIG0_AFMT_VBI_PACKET_CONTROL1), 4}, {REG(DMU, DCHUBBUB_ARB_DF_REQ_OUTSTAND), 0x1ff0000}}))
        return false;
#endif
    if (!check_screen(c, bus, vbios)) return printf("SIM: the picture for a mirror is wrong\n"), false;
    // 4K at 60 Hz: 594 MHz, HDMI mode, scrambled at both ends, the display clocks raised with the SMU's consent
    c.display.clear();
    const std::vector<uint32_t> fast{1, 60, 0x04000000 | kHd << 16, 0, 0x104, 2, 16, 5940000, 0x00031e14, 0,
                                     0, 12, 0x04030f00, 59400, 2, 1, 60, 0x04030100, 59400, 0x104};
    if (driver::gfx10_modeset(bus, dir, vbios, false, {3840, 2160, 0}) || c.display != fast ||
        !is({{REG(DMU, OTG0_OTG_H_TOTAL), 4399}, {REG(DMU, OTG0_OTG_V_TOTAL), 2249},
             {REG(DMU, HUBPREQ0_DCSURF_SURFACE_PITCH), 3840}, {REG(DMU, DSCL0_LB_MEMORY_CTRL), 0x04043f00},
             {REG(DMU, DIG0_HDMI_CONTROL), 0x0001001f}, {REG(DMU, DENTIST_DISPCLK_CNTL), (GFX10_1 ? 0x19194c19 : 0x17194c17) | 3u << 19}}) ||
        c.scdc[0x20] != 3 || c.held[PPCLK_DISPCLK] < 594 || c.held[PPCLK_PIXCLK] != c.held[PPCLK_DISPCLK])
        return false;
    // macOS picks the modes: the one that is there already, one without scrambling, the first again; then a replug
    unsigned offered = 0, held = 0, asked = 0;
    std::vector<uint32_t> rates;
    windfall::amdgpu::DisplayHost host;
    host.modes = [&](const wf_display &d) {
        ++offered;
        return d.count == 6 && d.modes[0].clock == 594000 && d.modes[1].negative == 2 && d.edid[0] == 0 && d.edid[1] == 0xff;
    };
    host.wanted = [&]() -> windfall::amdgpu::DisplayPick {
        ++asked;
        if (asked == 7) c.reg[REG(DMU, HPD3_DC_HPD_INT_STATUS)] = 0, c.scdc[0x20] = 0;
        if (asked == 9) c.reg[REG(DMU, HPD3_DC_HPD_INT_STATUS)] = 0x12;
        if (asked < 3) return {1, 0, 3840, 2160};
        if (asked < 5) return {2, 1, 2560, 1440};
        return {3, 0, asked > 11 ? 1280u : 3840u, asked > 11 ? 1024u : 2160u}; // at last smaller frames of another shape
    };
    host.hold = [&] { ++held; };
    host.shown = [&](uint32_t mhz) { rates.push_back(mhz); };
    if (driver::gfx10_display_watch(bus, dir, vbios, host, 14) || offered != 1 || held != 3 || c.scdc[0x20] != 3 ||
        rates.size() != 3 || rates[0] < 59900 || rates[0] >= 60000 || rates[1] != 60000 || rates[2] != 60000)
        return printf("SIM: display-watch offered %u times, set %u modes\n", offered, held), false;
    if (!is({{REG(DMU, HUBP0_DCSURF_PRI_VIEWPORT_DIMENSION), 1024u << 16 | 1280}, {REG(DMU, HUBPREQ0_DCSURF_SURFACE_PITCH), 1280},
             {REG(DMU, DSCL0_RECOUT_SIZE), 2160u << 16 | 2700}, {REG(DMU, DSCL0_RECOUT_START), 570},
             {REG(DMU, DSCL0_SCL_HORZ_FILTER_SCALE_RATIO), uint32_t((1280ull << 19) / 2700) << 5},
             {REG(DMU, DSCL0_SCL_TAP_CONTROL), 0x1111}, {REG(DMU, OTG0_OTG_MASTER_UPDATE_LOCK), 0}}))
        return false;
    // A host whose desktop takes the size: the best mode without scrambling, a chosen one, 1080p, and none without a change
    const auto follows = [&](bool own, const windfall::amdgpu::ModeRequest &r, uint32_t width, uint32_t clock) {
        wf_display d{};
        windfall::Mode m{};
        const int failed = driver::gfx10_modeset(bus, dir, vbios, own, r, &d);
        return !failed && d.count == (width ? 1 : 0) &&
               (!width || (d.modes[0].hdisplay == width && d.modes[0].clock == clock &&
                           windfall::detailed_timing(d.edid + 54, m) && m.hdisplay == width && m.clock == clock));
    };
    if (!follows(false, {}, 2560, 241500) || c.scdc[0x20] || !follows(false, {1920, 1080, 60}, 1920, 148500) ||
        !follows(true, {}, 1920, 148500) || !follows(false, {3840, 2160, 60}, 0, 0))
        return false;
    c.reg[REG(DMU, HPD3_DC_HPD_INT_STATUS)] = 0;
    if (!follows(false, {}, 0, 0)) return false;
    c.reg[REG(DMU, HPD3_DC_HPD_INT_STATUS)] = 0x12;
    // 1440p, whose vertical sync is negative, unscrambled again; then a mode the monitor doesn't list
    // Its blank of 462 us is too short for a change of the memory clock.
    return !driver::gfx10_modeset(bus, dir, vbios, false, {2560, 1440, 60}) && c.scdc[0x20] == 0 &&
           c.memory == 1000 && c.displays == 1 && c.blank_allows() &&
           is({{REG(DMU, OTG0_OTG_H_SYNC_A_CNTL), 0}, {REG(DMU, OTG0_OTG_V_SYNC_A_CNTL), 1},
               {REG(DMU, DIG0_HDMI_CONTROL), 0x00010019}}) &&
           driver::gfx10_modeset(bus, dir, vbios, false, {1920, 1200, 0});
}

// The same connector as DisplayPort, with a monitor that needs training, and after it HDMI again on a passive adapter.
bool check_displayport(Card &c, const windfall::amdgpu::Bus &bus, const char *dir, windfall::amdgpu::Gfx10Vbios vbios) {
    std::vector<uint8_t> objects(37), pins(4 + 2 * 8);
    objects[0] = 37, objects[2] = 1, objects[3] = 4, objects[6] = 1;
    const uint16_t path[] = {0x3113, 24, 0x211e, 0, 0, 0, 0x400, 0};
    const uint8_t records[] = {1, 4, 0x93, 0, 2, 4, 4, 0, 0xff};
    memcpy(&objects[8], path, sizeof path), memcpy(&objects[24], records, sizeof records);
    const uint32_t hpd = REG(DMU, DC_GPIO_HPD_A), ddc = REG(DMU, DC_GPIO_DDC4_A);
    pins[0] = uint8_t(pins.size());
    memcpy(&pins[4], &hpd, 4), pins[8] = 24, pins[10] = 4, memcpy(&pins[12], &ddc, 4), pins[16] = 8, pins[18] = 0x93;
    vbios.connectors = objects.data(), vbios.gpioPins = pins.data(), vbios.rom = objects.data(), vbios.romBytes = 37;
    c.dp = DpMonitor(Card::edid());
    c.dp.plugged = true;
    c.display.clear();
    const std::vector<uint32_t> want{1, 60, 0x04000000 | kHd << 16, 0, 0x104, 1, 60, 0x04000100, 54000, 0x104, 1, 60, 0x04000b00, 54000, 0x104,
                                     1, 60, 0x04090b00, 54000, 0x104, 1, 60, 0x04090b00, 54000, 0x104};
    // 4K at 60 Hz, which needs the fastest link; the monitor's HDMI limits don't count
    if (driver::gfx10_display_edid(bus, vbios) || driver::gfx10_modeset(bus, dir, vbios, false, {3840, 2160, 60}) ||
        !c.dp.receives() || c.display != want || c.scdc[0x20] || c.held[PPCLK_PHYCLK] != 540 ||
        c.reg[REG(DMU, DP_DTO0_PHASE)] != 594000000 || c.reg[REG(DMU, DP_DTO0_MODULO)] != (GFX10_1 ? 700000000 : 730000000) ||
        c.reg[REG(DMU, OTG0_PIXEL_RATE_CNTL)] != 0x10 || c.reg[REG(DMU, DIG0_DIG_BE_CNTL)] != 0x30000100 ||
        c.reg[REG(DMU, DP0_DP_VID_STREAM_CNTL)] != 0x10001 || !driver::gfx10_display_link(bus, dir, vbios, true))
        return false;
    c.dp.plugged = false, c.reg[REG(DMU, DC_GPIO_DDC4_Y)] = 0x101;
    c.display.clear();
    const std::vector<uint32_t> back{1, 60, 0x04000000, 0, 0x104, 2, 16, 1485000, kHd << 16 | 0x1e14, 0,
                                     0, 12, 0x04000f00 | kHd << 16, 14850, 2, 1, 60, 0x04000100 | kHd << 16, 14850, 0x104};
    return !driver::gfx10_modeset(bus, dir, vbios, false, {1920, 1080, 60}) && c.display == back && !c.dp.problems &&
           c.reg[REG(DMU, OTG0_PIXEL_RATE_CNTL)] == 0 && (c.reg[REG(DMU, DIG0_DIG_BE_CNTL)] >> 16 & 7) == kHd;
}

// check_displayport's monitor and another on HDMI, DDC5 and link B, or F as on a W5500
#define DCN32 0
#define DCN41 0
#define NAVI(name) driver::gfx10_##name
constexpr uint32_t kHdmiMode = kHd << 16, kSecondOut = GFX10_1 ? 1 : 0x4001, kSecondSource = GFX10_1 ? 0xf100 : 0xfff100;
#include "navi_heads_sim.inc"
bool check_two(Card &c, const windfall::amdgpu::Bus &bus, const char *dir, windfall::amdgpu::Gfx10Vbios vbios) {
    std::vector<uint8_t> objects(58), pins(4 + 4 * 8);
    objects[0] = 58, objects[2] = 1, objects[3] = 4, objects[6] = 2;
    const uint16_t paths[] = {0x3113, 40, 0x211e, 0, 0, 0, 0x400, 0, 0x310c, 49, GFX10_1 ? 0x2221 : 0x221e, 0, 0, 0, 0x400, 0};
    const uint8_t records[] = {1, 4, 0x93, 0, 2, 4, 1, 0, 0xff, 1, 4, 0x94, 0, 2, 4, 4, 0, 0xff};
    memcpy(&objects[8], paths, sizeof paths), memcpy(&objects[40], records, sizeof records);
    const auto pin = [&](unsigned i, uint32_t r, uint8_t shift, uint8_t id) {
        memcpy(&pins[4 + 8 * i], &r, 4), pins[8 + 8 * i] = shift, pins[10 + 8 * i] = id;
    };
    pins[0] = uint8_t(pins.size());
    pin(0, REG(DMU, DC_GPIO_HPD_A), 0, 1), pin(1, REG(DMU, DC_GPIO_HPD_A), 24, 4);
    pin(2, REG(DMU, DC_GPIO_DDC4_A), 8, 0x93), pin(3, REG(DMU, DC_GPIO_DDC5_A), 8, 0x94);
    vbios.connectors = objects.data(), vbios.gpioPins = pins.data(), vbios.rom = objects.data(), vbios.romBytes = 58;
    c.second = true, c.reg[REG(DMU, DC_GPIO_DDC4_Y)] = 0;
    return check_heads(c, bus, dir, vbios) && check_desktop(c, bus, dir, vbios);
}

bool check_modes() {
    windfall::Monitor m;
    const std::vector<uint8_t> e = Card::edid();
    if (!windfall::read_monitor(e.data(), e.size(), m) || strcmp(m.name, "Sim 4K") || !m.hdmi || !m.scdc || m.maxClock != 600000)
        return false;
    std::string list;
    for (const windfall::Mode &a : m.modes)
        list += std::to_string(a.hdisplay) + "x" + std::to_string(a.vdisplay) + "@" + std::to_string((a.millihertz() + 500) / 1000) + " ";
    printf("%s\n", list.c_str());
    if (list != "3840x2160@60 2560x1440@60 3840x2160@30 1920x1080@60 1280x720@60 1600x900@60 ") return false;
    std::vector<uint8_t> old = e; // the same monitor without its HDMI Forum block: 300 MHz, no 4K at 60 Hz
    old[128 + 18] = 0x07, old[255] = uint8_t(old[255] + 0x60);
    if (!windfall::read_monitor(old.data(), old.size(), m) || m.scdc || m.maxClock != 300000 || m.modes[0].hdisplay != 2560) return false;
    old[20] ^= 1; // a damaged first block
    return !windfall::read_monitor(old.data(), old.size(), m);
}

// Which size several monitors share, and the EDID that hands it to a host.
bool check_shared_mode() {
    using windfall::Mode;
    const Mode hd = {148500, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, false, false};
    const Mode hd50 = {148500, 1920, 2448, 2492, 2640, 1080, 1084, 1089, 1125, false, false};
    const Mode qhd = {241500, 2560, 2608, 2640, 2720, 1440, 1443, 1448, 1481, false, true};
    const Mode uhd30 = {297000, 3840, 4016, 4104, 4400, 2160, 2168, 2178, 2250, false, false};
    windfall::Monitor full, quad, ultra, plain;
    full.width = 1920, full.height = 1080, full.modes = {hd50, hd};
    quad.width = 2560, quad.height = 1440, quad.modes = {qhd, hd50};
    ultra.width = 3840, ultra.height = 2160, ultra.modes = {uhd30, hd, qhd};
    plain.modes = {hd};
    Mode m{};
    const auto is = [&](const std::vector<windfall::Monitor> &all, size_t mine, const Mode &want) {
        return windfall::shared_mode(all, mine, m) && m.clock == want.clock && m.htotal == want.htotal;
    };
    if (!is({full}, 0, hd) || !is({quad}, 0, qhd) || !is({ultra}, 0, qhd) || !is({plain, quad}, 1, hd50)) return false;
    if (!is({full, quad}, 0, hd) || !is({full, quad}, 1, hd50) || !is({quad, ultra}, 1, qhd)) return false;
    quad.modes = {qhd};
    if (windfall::shared_mode({full, quad}, 0, m)) return false;
    const std::vector<uint8_t> own = Card::edid();
    for (const uint8_t *e : {static_cast<const uint8_t *>(nullptr), own.data()}) {
        uint8_t out[128];
        windfall::Monitor back;
        windfall::one_mode_edid(e, qhd, out);
        if (!windfall::read_monitor(out, sizeof out, back) || back.width != 2560 || !out[8]) return false;
        if (e && (memcmp(out + 8, e + 8, 4) || strcmp(back.name, "Sim 4K"))) return false;
        Mode same;
        if (!windfall::detailed_timing(out + 54, same) || same.clock != qhd.clock || same.hsync_end != qhd.hsync_end ||
            same.htotal != qhd.htotal || same.vsync_start != qhd.vsync_start || same.vsync_end != qhd.vsync_end ||
            same.vtotal != qhd.vtotal || same.nhsync || !same.nvsync) return false;
        Mode smaller = qhd;
        smaller.vdisplay = 1080;
        uint8_t other[128];
        windfall::one_mode_edid(e, smaller, other);
        if (memcmp(out + 8, other + 8, 4) || !memcmp(out + 12, other + 12, 4)) return false; // another serial number
    }
    return true;
}

int main(int argc, char **argv) {
    if (argc < 2 || argc > 3) return fprintf(stderr, "usage: gfx10_sim DIR [pi]\n"), 2;
    make_firmware(argv[1]);
    if (argc > 2 && !strcmp(argv[2], "pi")) kHost = 1ull << 36, kHostBytes = 16ull << 30;
    // The VBIOS's power tables with one value each to look for: sizes as on a RX 6700 XT or a Pro W5500, the rest made up
    constexpr unsigned kSku = GFX10_1 ? 482 : 802, kBoard = GFX10_1 ? 200 : 296;
    std::vector<uint8_t> sku(kSku + sizeof(PPTable_t)), board(kBoard);
    sku[0] = uint8_t(sku.size()), sku[1] = uint8_t(sku.size() >> 8), sku[5] = uint8_t(kSku), sku[6] = kSku >> 8;
    const uint16_t clocks[2] = {500, 2854}, watts = 186;
    memcpy(&sku[kSku + offsetof(PPTable_t, FreqTableGfx)], clocks, sizeof clocks);
    memcpy(&sku[kSku + offsetof(PPTable_t, SocketPowerLimitAc)], &watts, sizeof watts);
#if GFX10_1
    const uint16_t lowest = 700 * 4;
    memcpy(&sku[kSku + offsetof(PPTable_t, MinVoltageGfx)], &lowest, sizeof lowest);
#endif
    board[0] = kBoard & 0xff, board[1] = kBoard >> 8;
    board[4 + offsetof(PPTable_t, BOARD_FIELD) - offsetof(PPTable_t, I2cControllers)] = 0x5c;
#if GFX10_1
    namespace navi14 = windfall::amdgpu::navi14;
    if (navi14::gfx10_firmware_check(argv[1])) return 1;
    unsigned failed = 0;
    for (const auto &[name, minor] : {std::pair{"sos", 1}, std::pair{"rlc", 1}}) { // a newer header may have more to load
        const std::string path = std::string(argv[1]) + "/navi14_" + name + ".bin";
        const auto put = [&](int v) {
            FILE *f = fopen(path.c_str(), "r+b");
            if (!f || fseek(f, 10, SEEK_SET) || fputc(v, f) != v || fclose(f)) exit((perror(path.c_str()), 1));
        };
        put(minor + 2);
        if (!navi14::gfx10_firmware_check(argv[1])) printf("SIM FAIL: %s with an unknown header version is accepted\n", name), ++failed;
        put(minor);
    }
    for (const Fault f : {NONE, UNPOSTED, PSP_RUNS, NO_DISCOVERY, REFUSE_FIRMWARE, RLC_STUCK, SHADER_WRONG, NO_FAN, REFUSE_POWER, REFUSE_FETCH}) {
        // the good card three times: also with memory firmware that needs patterns, and with a picture UEFI put up
        for (int kind = 0; kind < (f == NONE ? 3 : 1); ++kind) {
            const char *const kinds[] = {"", ", old memory firmware", ", with a picture"};
            printf("\n===== Simulated Navi 14: %s%s =====\n", kFaultNames[f], kinds[kind]);
            Card c{f};
            if (kind == 1) c.memoryFirmware = 0;
            if (kind == 2) c.reg[REG(DMU, OTG0_OTG_CONTROL)] = 1u << 16;
            windfall::amdgpu::Bus bus{&c, card_rd, card_wr, reinterpret_cast<volatile uint8_t *>(c.vram.data()), kBar, 0x7341, 0};
            bus.hostBus = kHost, bus.hostBytes = kHostBytes;
            windfall::amdgpu::Gfx10Vbios vbios{};
            vbios.capability = 0x400, vbios.powerPlay = sku.data(), vbios.board = board.data();
            vbios.command = [&c](int table, uint32_t *params, int dwords) { return c.table(table, params, dwords); };
            const int r = navi14::gfx10_ring_test(bus, argv[1], vbios, {false, 150, 0, 0});
            if (!r && navi14::gfx10_clocks(bus, 2000, -1, f == NONE ? 5 : -1) != (f == NONE || f == REFUSE_FETCH ? 0 : 1)) c.bad("clocks is wrong about power management", 0);
            if ((f == NO_FAN || f == REFUSE_POWER) && c.features) c.bad("features stay on after a failure", c.features);
            if (f == NONE) {
                c.check_host(), c.check_harvest();
                if (!c.counted || !c.asked || !c.burst.Gfx_PD_Data_limit_c) c.bad("a step of power management is missing", c.counted | c.asked << 1);
                if (!c.held[PPCLK_DCEFCLK]) c.bad("the fetch clock is not held", 0);
                if (c.patterns_there() != (kind == 1)) c.bad("the memory's patterns are wrong, or not needed", c.patterns);
                if (c.memory != (kind == 2 ? 1000 : 500) || c.userMemory != 500) c.bad("the memory clock is wrongly free or held", c.memory);
                if (navi14::gfx10_power(bus, vbios, {}) == 0) c.bad("power management started twice", 0);
                if (navi14::gfx10_clocks(bus, -1, INT_MAX, -1) || c.userMemory != 1000) c.bad("the memory clock is not held at its highest", c.userMemory);
                if (navi14::gfx10_clocks(bus, -1, 0, -1) || c.userMemory != 500) c.bad("the memory clock is not free again", c.userMemory);
                if (!check_display(c, bus, argv[1], vbios)) c.bad("the display engine got the wrong commands", c.display.size());
                if (!check_displayport(c, bus, argv[1], vbios)) c.bad("the DisplayPort monitor shows nothing", c.display.size());
                if (!check_card(bus, argv[1])) c.bad("the card's description is wrong", 0);
                windfall::amdgpu::Handoff h{};
                Card fresh{NONE};
                bus.cookie = &fresh, bus.vram = reinterpret_cast<volatile uint8_t *>(fresh.vram.data());
                if (navi14::gfx10_init(bus, argv[1], vbios, {}, h) || h.gfx != WF_HANDOFF_GFX10_1) c.bad("the kernel gets the wrong card", h.gfx);
                c.problems += fresh.problems;
                if (kind == 0) {
                    bus.cookie = &c, bus.vram = reinterpret_cast<volatile uint8_t *>(c.vram.data());
                    if (!check_video(c, bus, argv[1])) c.bad("the video encoder fails", 0);
                    if (!check_video_server(c, bus, argv[1])) c.bad("the video service fails", 0);
                }
            }
            if (f == REFUSE_FETCH && (!c.features || c.features >> FEATURE_DPM_DCEFCLK_BIT & 1))
                c.bad("a refused display clock takes the wrong features with it", c.features);
            const bool ok = !c.problems && (goes_on(f) ? r == 0 && c.dispatches == 2 : r != 0);
            printf("SIM %s: %s%s\n", ok ? "PASS" : "FAIL", kFaultNames[f], kinds[kind]);
            failed += !ok;
        }
    }
    return failed ? 1 : 0;
#else
    if (windfall::amdgpu::gfx10_firmware_check(argv[1])) return 1;
    unsigned failed = 0;
    if (!check_shared_mode()) printf("SIM FAIL: one size for several monitors\n"), ++failed;
    if (!check_modes()) printf("SIM FAIL: the modes of an EDID\n"), ++failed;
    for (int f = 0; f < kFaults; ++f) {
        printf("\n===== Simulated card: %s =====\n", kFaultNames[f]);
        Card c{Fault(f)};
        windfall::amdgpu::Bus bus{&c, card_rd, card_wr, reinterpret_cast<volatile uint8_t *>(c.vram.data()), kBar, 0x73df,
                                0xc1};
        bus.hostBus = kHost, bus.hostBytes = kHostBytes;
        windfall::amdgpu::Gfx10Vbios vbios{};
        vbios.capability = 0x400, vbios.powerPlay = sku.data(), vbios.board = board.data();
        const int r = windfall::amdgpu::gfx10_ring_test(bus, argv[1], vbios, {false, 150, 0, 0});
        if (!r && windfall::amdgpu::gfx10_clocks(bus, 2000, -1, f == NONE ? 5 : -1) != (f == NONE || f == REFUSE_FETCH ? 0 : 1)) c.bad("clocks is wrong about power management", 0);
        if ((f == NO_FAN || f == REFUSE_POWER) && c.features) c.bad("features stay on after a failure", c.features);
        if (f == NONE && windfall::amdgpu::gfx10_power(bus, vbios, {}) == 0) c.bad("power management started twice", 0);
        if (f == REFUSE_FETCH && (!c.features || c.features >> FEATURE_DPM_DCEFCLK_BIT & 1))
            c.bad("a refused display clock takes the wrong features with it", c.features);
        if (f == NONE && !c.held[PPCLK_DCEFCLK]) c.bad("the fetch clock is not held", 0);
        if (f == NONE && c.userMemory != 500) c.bad("the memory clock is not free", c.userMemory);
        if (f == NONE && (windfall::amdgpu::gfx10_clocks(bus, -1, INT_MAX, -1) || c.userMemory != 1000)) c.bad("the memory clock is not held at its highest", c.userMemory);
        if (f == NONE && (windfall::amdgpu::gfx10_clocks(bus, -1, 0, -1) || c.userMemory != 500)) c.bad("the memory clock is not free again", c.userMemory);
        if (f == NONE) c.check_host();
        if (f == NONE && !check_display(c, bus, argv[1], vbios)) c.bad("the display controller got the wrong commands", c.display.size());
        if (f == NONE && !check_displayport(c, bus, argv[1], vbios)) c.bad("the DisplayPort monitor shows nothing", c.display.size());
        if (f == NONE && !check_two(c, bus, argv[1], vbios)) c.bad("two monitors at once don't work", 0);
        if (f == NONE && !check_card(bus, argv[1])) c.bad("the card's description is wrong", 0);
        const bool ok = !c.problems && (goes_on(Fault(f)) ? r == 0 && c.dispatches == 2 : r != 0);
        printf("SIM %s: %s\n", ok ? "PASS" : "FAIL", kFaultNames[f]);
        failed += !ok;
    }
    { // On a stock Mac: started, stopped before the Mac sleeps, and started again
        Card c{NONE};
        windfall::amdgpu::Bus bus{&c, card_rd, card_wr, reinterpret_cast<volatile uint8_t *>(c.vram.data()), kBar, 0x73df, 0xc1};
        bus.hostBus = kHost, bus.hostBytes = kHostBytes;
        windfall::amdgpu::Gfx10Vbios vbios{};
        vbios.capability = 0x400, vbios.powerPlay = sku.data(), vbios.board = board.data();
        const auto regs = c.reg;
        const auto vram = c.vram;
        const auto high = c.high;
        const auto start = [&] { return !windfall::amdgpu::gfx10_ring_test(bus, argv[1], vbios, {false, 150, 0, 0}); };
        windfall::amdgpu::StockMac mac{{}, windfall::amdgpu::gfx10_started, windfall::amdgpu::gfx10_wait_boot};
        bool ok = !windfall::amdgpu::gfx10_started(bus) && start() && windfall::amdgpu::gfx10_started(bus);
        mac.ask = [](uint64_t) { return true; }; // a reset that does nothing
        ok = ok && !windfall::amdgpu::to_power_on(bus, mac);
        mac.ask = [&](uint64_t how) {
            c.reg = regs, c.vram = vram, c.high = high, c.boot.clear(), c.loaded.clear(), c.rptr = 0;
            c.toc = c.tmr = c.smu = c.autoload = c.powerTable = c.btc = false, c.allowed = c.features = c.driver = 0;
            return how == WF_RESET_BUS;
        };
        ok = ok && windfall::amdgpu::to_power_on(bus, mac) && !windfall::amdgpu::gfx10_started(bus) && start() && !c.problems;
        // Polaris: only its memory size tells
        std::map<uint32_t, uint32_t> polaris{{0x150a, 8192}};
        const windfall::amdgpu::Bus old{&polaris, [](void *p, uint32_t r) { return (*static_cast<std::map<uint32_t, uint32_t> *>(p))[r]; }, nullptr, nullptr, 0, 0x67df, 0xe7};
        ok = ok && !windfall::amdgpu::to_power_on(old, {[](uint64_t) { return true; }}) && !windfall::amdgpu::to_power_on(old, {[](uint64_t) { return false; }});
        ok = ok && windfall::amdgpu::to_power_on(old, {[&](uint64_t how) { polaris.clear(); return how == WF_RESET_BUS; }});
        printf("SIM %s: stopped and started again\n", ok ? "PASS" : "FAIL");
        failed += !ok;
    }
    return failed ? 1 : 0;
#endif
}

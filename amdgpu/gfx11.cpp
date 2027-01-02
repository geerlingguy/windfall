// SPDX-License-Identifier: MIT
/*
 * GFX11 bring-up for windfall-amdgpu (Navi 32: GC 11.0.3, PSP and SMU 13.0.10).
 *
 * build.sh compiles this file twice: with NAVI33=1 it is the bring-up for Navi 33 (GC 11.0.2, PSP and SMU 13.0.7), in the
 * namespace navi33. That one follows gfxhub_v3_0.c, mmhub_v3_0_2.c and smu_v13_0_7_ppt.c instead, and has run only
 * against the simulated card of gfx11_sim.cpp.
 *
 * The sequence follows Linux amdgpu at v6.18 (MIT, Copyright Advanced Micro Devices, Inc.):
 * amdgpu_discovery.c, mmhub_v3_0.c and gfxhub_v3_0_3.c (memory hubs), psp_v13_0.c and amdgpu_psp.c (PSP),
 * amdgpu_ucode.h (firmware headers), gfx_v11_0.c (RS64 command processor, the legacy path of cp_gfx_resume) and
 * smu_v13_0_0_ppt.c (power management); navi_video.inc names its own. Registers, packets, the clear state and the SMU's tables come from Linux's
 * own MIT headers, downloaded by pm/fetch.sh.
 *
 * What differs from Navi 22 (gfx10.cpp):
 *  - The PSP's bootloader takes more drivers, and trusted memory comes before the SMU's firmware.
 *  - PFP, ME and MEC are RS64 cores: separate code and stack images, and start addresses set by the driver.
 *  - The graphics engine answers only once the RLC has loaded it. Its memory hub is set up after that, and nothing
 *    here reads its registers before.
 *  - The SMU itself hands out the power table.
 * As there, everything stays in VRAM and the ring runs on CP_RB0 without a doorbell, KIQ or MES.
 */
#ifndef NAVI33
#define NAVI33 0
#endif
#include "dp_link.hpp"
#include "gfx11.hpp"
#include "card.hpp" // displays/
#include "modes.hpp"
#include "soc15.hpp"
#include "vcn_encode.hpp"
#include "windfall_gfx10_pm4.h" // GFX11 kept these packets

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <initializer_list>
#include <utility>

#if NAVI33
#include "asic_reg/dcn/dcn_3_2_1_offset.h"
#include "asic_reg/gc/gc_11_0_0_offset.h"
#include "asic_reg/gc/gc_11_0_0_sh_mask.h"
#include "asic_reg/mmhub/mmhub_3_0_2_offset.h"
#include "asic_reg/mmhub/mmhub_3_0_2_sh_mask.h"
#else
#include "asic_reg/dcn/dcn_3_2_0_offset.h"
#include "asic_reg/gc/gc_11_0_3_offset.h" // the hub's registers are not where gc_11_0_0 has them
#include "asic_reg/gc/gc_11_0_3_sh_mask.h"
#include "asic_reg/mmhub/mmhub_3_0_0_offset.h"
#include "asic_reg/mmhub/mmhub_3_0_0_sh_mask.h"
#endif
#include "asic_reg/mp/mp_13_0_0_offset.h"
#include "asic_reg/nbio/nbio_4_3_0_offset.h"
#include "asic_reg/nbio/nbio_4_3_0_sh_mask.h"
#include "asic_reg/vcn/vcn_4_0_0_offset.h"
#include "asic_reg/vcn/vcn_4_0_0_sh_mask.h"
#include "amdgpu/nvd.h"
#undef PACKET3 // the header's is a signed int
#define PACKET3(op, n) (3u << 30 | ((op) & 0xffu) << 8 | ((n) & 0x3fffu) << 16)
#include "amdgpu/psp_gfx_if.h"

struct cs_extent_def { // clearstate_defs.h
    const unsigned int *extent;
    const unsigned int reg_index;
    const unsigned int reg_count;
};
enum section_id { SECT_NONE, SECT_CONTEXT };
struct cs_section_def {
    const struct cs_extent_def *section;
    const enum section_id id;
};
#include "amdgpu/clearstate_gfx11.h"
#if NAVI33
#include "pm/swsmu/inc/pmfw_if/smu13_driver_if_v13_0_7.h"
#include "pm/swsmu/inc/pmfw_if/smu_v13_0_7_ppsmc.h"
#define SMU_INTERFACE SMU13_0_7_DRIVER_IF_VERSION
#else
#include "pm/swsmu/inc/pmfw_if/smu13_driver_if_v13_0_0.h"
#include "pm/swsmu/inc/pmfw_if/smu_v13_0_0_ppsmc.h"
#define SMU_INTERFACE SMU13_0_0_DRIVER_IF_VERSION
#endif

// mmhub_v3_0.c and gfxhub_v3_0_3.c, the same for both hubs
#define VM_L2_CNTL3_DEFAULT 0x80100007
#define VM_L2_CNTL4_DEFAULT 0x000000c1
#define VM_L2_CNTL5_DEFAULT 0x00003fe0

namespace windfall::amdgpu {
#if NAVI33
namespace navi33 {
#endif
namespace {

// The names in Linux's firmware files: of the graphics engine, the PSP, the SMU and the copy engines
#if NAVI33
#define OWN navi33:: // Bus would bring in the other chip's functions, too
#define GC_FILE(name) "gc_11_0_2_" name
constexpr const char *kChip = "Navi 33", *kPspFile = "psp_13_0_7_sos", *kSmuFile = "smu_13_0_7", *kSdmaFile = "sdma_6_0_2";
#else
#define OWN windfall::amdgpu::
#define GC_FILE(name) "gc_11_0_3_" name
constexpr const char *kChip = "Navi 32", *kPspFile = "psp_13_0_10_sos", *kSmuFile = "smu_13_0_10", *kSdmaFile = "sdma_6_0_3";
#endif

static_assert(sizeof(psp_gfx_cmd_resp) == 1024 && sizeof(psp_gfx_rb_frame) == 64);

// ---------------------------------------------------------------------------
// VRAM layout, as on Navi 22: clear of the scanout (16 MiB) and of memory training (the bottom 32 MiB)
// ---------------------------------------------------------------------------
constexpr uint64_t kPspBuf = 128 * kMiB; // 1 MiB, 1 MiB aligned: images for the PSP's bootloader
constexpr uint64_t kPspRing = 129 * kMiB, kPspCmd = kPspRing + 0x1000, kPspFence = kPspRing + 0x2000;
constexpr uint64_t kFaultPage = kPspRing + 0x3000;
constexpr uint64_t kSmuTable = kPspRing + 0x10000, kSmuTools = kPspRing + 0x20000; // 64 KiB and 100 KiB
constexpr uint64_t kGartTable = 130 * kMiB; // 64 MiB of GART: 16384 entries of 8 bytes
constexpr uint64_t kGartBytes = 64 * kMiB, kGartTableBytes = kGartBytes / 4096 * 8;
constexpr uint64_t kVmTable = 132 * kMiB, kVmTableEnd = 136 * kMiB; // VMID 1's page table
constexpr uint64_t kImages = 136 * kMiB, kImagesEnd = 160 * kMiB;
constexpr uint64_t kGfxRing = 160 * kMiB;
constexpr uint32_t kRingBytes = 64u << 10;
constexpr uint64_t kGfxWb = kGfxRing + kRingBytes; // +0 read pointer, +64 write pointer, +128 fence
constexpr uint64_t kCsb = kGfxWb + 0x1000;
constexpr uint64_t kShader = kCsb + 0x4000, kShaderOut = kShader + 0x1000;
constexpr uint64_t kIb = kShaderOut + 0x8000;
constexpr uint64_t kMqd = 180 * kMiB, kMqdBytes = 0x2000; // the graphics queue's descriptor
constexpr uint64_t kSdma = 181 * kMiB, kSdmaBytes = 0x2000; // for each of the two: a 4 KiB ring, read pointer, test word
constexpr uint64_t kWorkEnd = 224 * kMiB;
// The PSP's own memory, this far below the top, maybe past the BAR. The TOC gives its size: 167 MiB on a W7700, 19 MiB on
// an RX 7600, which has less to spare: clients get nothing from here up. The VBIOS's memory is above it.
constexpr uint64_t kTmrFromEnd = (NAVI33 ? 64 : 512) * kMiB, kTmrMost = (NAVI33 ? 40 : 256) * kMiB;

constexpr uint32_t kPspRingBytes = 0x1000;
constexpr uint32_t kFwCap2StageTraining = 0x400; // ATOM_FIRMWARE_CAP_ENABLE_2STAGE_BIST_TRAINING
constexpr uint32_t kTrainSignature = 0x54534942; // MEM_TRAIN_SYSTEM_SIGNATURE
constexpr uint32_t kMtypeUc = 3;                 // navi10_enum.h MTYPE_UC

// Known before the discovery table is read (amdgpu_discovery.c)
constexpr uint32_t kConfigMemsize = 0xde3, kBootStatus = 0x16061; // mmRCC_CONFIG_MEMSIZE, mmMP0_SMN_C2PMSG_33

enum Ip { GC, MMHUB, NBIO, MP0, MP1, DMU, VCN, kIps };
struct IpInfo {
    const char *name;
    uint16_t hwid; // soc15_hw_ip.h
    bool found;
    uint32_t base[6];
    uint8_t major, minor, rev;
    uint8_t inst; // of the video blocks, the first that can encode
};
IpInfo g_ip[kIps] = { // all bases come from the card
    {"GC", 11, false, {}, 0, 0, 0, 0},   {"MMHUB", 34, false, {}, 0, 0, 0, 0}, {"NBIO", 108, false, {}, 0, 0, 0, 0},
    {"MP0", 255, false, {}, 0, 0, 0, 0}, {"MP1", 1, false, {}, 0, 0, 0, 0},   {"DMU", 271, false, {}, 0, 0, 0, 0}, // the display engine (DCN)
    {"VCN", 12, false, {}, 0, 0, 0, 0}, // video; only the encoder needs it
};

#define REG(ip, name) (g_ip[ip].base[reg##name##_BASE_IDX] + reg##name)
#define FIELD(reg, field, value) (uint32_t(uint32_t(value) << reg##__##field##__SHIFT) & uint32_t(reg##__##field##_MASK))
#define SETF(v, reg, field, value) (v = (v & ~uint32_t(reg##__##field##_MASK)) | FIELD(reg, field, value))

struct Gpu : Card {
    uint32_t pspFence = 0;
    uint32_t wptr = 0, fence = 0;
    uint32_t gc[17] = {}; // the discovery table's gc_info_v1_0 from gc_num_se on
    uint32_t caches[7] = {}; // its gc_info_v1_2 from gc_tcp_l1_size on, in KiB where they are sizes
    uint64_t mall = 0; // bytes of L3 cache

    explicit Gpu(const Bus &b) : Card(b) {}
    uint32_t smn(uint32_t addr) const { // amdgpu_device_indirect_rreg through nbio_v4_3's index and data registers
        wr(REG(NBIO, BIF_BX_PF0_RSMU_INDEX), addr);
        rd(REG(NBIO, BIF_BX_PF0_RSMU_INDEX));
        return rd(REG(NBIO, BIF_BX_PF0_RSMU_DATA));
    }
    // Pushes CPU writes to VRAM through the host data path (amdgpu_hdp_generic_flush without the remap).
    void flush() const {
        barrier();
        wr(REG(NBIO, BIF_BX_PF0_HDP_MEM_COHERENCY_FLUSH_CNTL), 0);
        rd(kConfigMemsize);
    }
    // hdp_v6_0.c has no invalidation: the CPU sees what the card wrote
    uint32_t fresh(uint64_t off) const {
        barrier();
        return vr(off);
    }
    uint64_t tmr() const { return memBytes - kTmrFromEnd; }
    bool psp_runs() const { return rd(REG(MP0, MP0_SMN_C2PMSG_81)) != 0; }
};

// ---------------------------------------------------------------------------
// IP discovery (discovery.h): the table the card's boot firmware leaves near the end of VRAM
// ---------------------------------------------------------------------------
constexpr uint32_t kDiscoveryBytes = 10u << 10, kDiscoveryFromEnd = 64u << 10;

bool read_discovery(Gpu &g, bool verbose) {
    for (IpInfo &ip : g_ip) ip.found = false;
    std::vector<uint8_t> raw(kDiscoveryBytes);
    for (uint32_t i = 0; i < kDiscoveryBytes; i += 4) {
        const uint32_t v = g.vr(g.memBytes - kDiscoveryFromEnd + i);
        memcpy(&raw[i], &v, 4);
    }
    const Bytes b{raw};
    if (b.u32(0) != 0x28211407) {
        printf("No IP discovery table at the end of VRAM (found 0x%08x)\n", b.u32(0));
        return false;
    }
    uint16_t sum = 0;
    for (uint32_t i = 10; i < b.u16(10); ++i) sum = uint16_t(sum + b.u8(i));
    if (sum != b.u16(8) || b.u16(10) > kDiscoveryBytes) {
        printf("The IP discovery table's checksum is wrong (0x%04x, want 0x%04x)\n", sum, b.u16(8));
        return false;
    }
    const uint32_t ipTable = b.u16(12), gcTable = b.u16(20);
    const unsigned dies = b.u16(ipTable + 12);
    const uint32_t harvest = b.u16(28);
    const bool harvested = harvest && b.u32(harvest) == 0x56524148; // HARVEST_TABLE_SIGNATURE
    const auto missing = [&](uint16_t hwid, uint8_t inst) {
        for (unsigned i = 0; harvested && i < 32; ++i)
            if (b.u16(harvest + 8 + 4 * i) == hwid && b.u8(harvest + 10 + 4 * i) == inst) return true;
        return false;
    };
    unsigned umcs = 0;
    if (b.u32(ipTable) != 0x53445049 || !dies || dies > 16 || (b.u16(ipTable + 4) >= 4 && b.u8(ipTable + 78) & 1)) {
        printf("The IP discovery table has an unknown layout (version %u, %u dies)\n", b.u16(ipTable + 4), dies);
        return false;
    }
    for (unsigned d = 0; d < dies; ++d) {
        const uint32_t die = b.u16(ipTable + 16 + 4 * d);
        uint32_t at = die + 4;
        for (unsigned i = 0; i < b.u16(die + 2); ++i) {
            const uint16_t hwid = b.u16(at);
            const uint8_t inst = b.u8(at + 2), bases = b.u8(at + 3);
            if (verbose) {
                printf("  die %u hwid %3u.%u v%u.%u.%u:", d, hwid, inst, b.u8(at + 4), b.u8(at + 5), b.u8(at + 6));
                for (unsigned k = 0; k < bases; ++k) printf(" 0x%x", b.u32(at + 8 + 4 * k));
                printf("\n");
            }
            umcs += hwid == 150; // UMC_HWID
            for (IpInfo &ip : g_ip) {
                if (ip.hwid != hwid || ip.found) continue;
                const bool video = &ip == &g_ip[VCN];
                if (video ? inst > 1 || missing(hwid, inst) || b.u8(at + 6) >> 6 == 2 : inst) continue; // 2: can't encode
                ip.found = true, ip.inst = inst;
                ip.major = b.u8(at + 4), ip.minor = b.u8(at + 5), ip.rev = b.u8(at + 6) & (video ? 0x3f : 0xff);
                for (unsigned k = 0; k < 6; ++k) ip.base[k] = k < bases ? b.u32(at + 8 + 4 * k) : 0;
            }
            at += 8 + 4u * bases;
        }
    }
    // amdgpu_discovery_get_mall_info: so much L3 at each memory controller that the harvest table leaves
    const uint32_t mallTable = b.u16(44);
    if (harvested)
        for (unsigned i = 0; i < 32 && umcs; ++i) umcs -= b.u16(harvest + 8 + 4 * i) == 150;
    if (mallTable && b.u32(mallTable) == 0x4c4c414d) {
        const unsigned version = b.u16(mallTable + 4);
        const uint32_t each = b.u32(mallTable + 12), twice = b.u32(mallTable + 16), half = b.u32(mallTable + 20);
        for (unsigned i = 0; i < umcs && i < 32; ++i)
            g.mall += version == 2 ? each : version != 1 ? 0 : twice >> i & 1 ? each * 2 : half >> i & 1 ? each / 2 : each;
        if (verbose) printf("  L3 table version %u: 0x%x bytes at each of %u controllers, 0x%x, 0x%x\n", version, each, umcs, twice, half);
    }
    printf("IP discovery:");
    bool all = true;
    for (const IpInfo &ip : g_ip) {
        printf(" %s %u.%u.%u%s", ip.name, ip.major, ip.minor, ip.rev, ip.found ? "" : " (MISSING)");
        all = all && (ip.found || &ip == &g_ip[VCN]);
    }
    if (gcTable && b.u32(gcTable) == 0x4347) { // gc_info_v1_0, which the later 1.x versions begin with
        for (unsigned i = 0; i < 17; ++i) g.gc[i] = b.u32(gcTable + 12 + 4 * i);
        printf("; %u shader engines, %u arrays each, %u+%u WGPs per array", g.gc[0], g.gc[16], g.gc[1], g.gc[2]);
        if (b.u16(gcTable + 6) >= 2)
            for (unsigned i = 0; i < 7; ++i) g.caches[i] = b.u32(gcTable + 12 + 4 * (23 + i));
    }
    printf("; L2 %u KiB, L3 %llu MiB", g.caches[6], (unsigned long long)g.mall >> 20);
    printf("\n");
    return all;
}

bool is_supported() {
    const auto is = [](Ip ip, unsigned major, unsigned minor, unsigned rev) {
        return g_ip[ip].major == major && g_ip[ip].minor == minor && g_ip[ip].rev == rev;
    };
    // gmc_v11_0_set_mmhub_funcs: 3.0.1 and 3.0.2 have files of their own, with other offsets
    const IpInfo &mm = g_ip[MMHUB];
    const bool hub = mm.major == 3 && mm.minor == 0 && (NAVI33 ? mm.rev == 2 : mm.rev != 1 && mm.rev != 2);
    constexpr unsigned gc = NAVI33 ? 2 : 3, mp = NAVI33 ? 7 : 10;
    if (is(GC, 11, 0, gc) && is(MP0, 13, 0, mp) && is(MP1, 13, 0, mp) && g_ip[NBIO].major == 4 && g_ip[NBIO].minor == 3 && hub)
        return true;
    printf("Not a %s this code knows (GC 11.0.%u, MP0 and MP1 13.0.%u, NBIO 4.3, MMHUB 3.0%s)\n", kChip, gc, mp, NAVI33 ? ".2" : "");
    return false;
}

bool open_gpu(Gpu &g, bool verbose) {
    const uint32_t mib = OWN gfx11_memsize(g.bus);
    if (!mib || mib == 0xffffffffu) {
        printf("CONFIG_MEMSIZE 0x%x: the card is not posted (run 'post')\n", mib);
        return false;
    }
    g.memBytes = uint64_t(mib) << 20;
    if (!read_discovery(g, verbose) || !is_supported()) {
        g.memBytes = 0; // no register is known
        return false;
    }
    // gmc_v11_0_vram_gtt_location asks the MMHUB: the graphics engine may be off
    g.fbMc = uint64_t(g.rd(REG(MMHUB, MMMC_VM_FB_LOCATION_BASE)) & MMMC_VM_FB_LOCATION_BASE__FB_BASE_MASK) << 24;
    g.fbPa = uint64_t(g.rd(REG(MMHUB, MMMC_VM_FB_OFFSET))) << 24;
    printf("%u MiB of VRAM (%llu MiB in the BAR) at MC 0x%llx, physical 0x%llx\n", mib,
           (unsigned long long)g.bus.vramSize >> 20, (unsigned long long)g.fbMc, (unsigned long long)g.fbPa);
    return true;
}

void print_state(const Gpu &g, bool gfx) {
    const struct { const char *name; uint32_t reg; bool gfx; } regs[] = {
        {"PSP C2PMSG_33 (boot firmware)", REG(MP0, MP0_SMN_C2PMSG_33), false},
        {"PSP C2PMSG_35 (bootloader)", REG(MP0, MP0_SMN_C2PMSG_35), false},
        {"PSP C2PMSG_64 (ring command)", REG(MP0, MP0_SMN_C2PMSG_64), false},
        {"PSP C2PMSG_81 (OS sign of life)", REG(MP0, MP0_SMN_C2PMSG_81), false},
        {"SMU C2PMSG_90 (response)", REG(MP1, MP1_SMN_C2PMSG_90), false},
        {"MMVM fault status", REG(MMHUB, MMVM_L2_PROTECTION_FAULT_STATUS), false},
        {"RLC_RLCS_BOOTLOAD_STATUS", REG(GC, RLC_RLCS_BOOTLOAD_STATUS), true},
        {"RLC_CNTL", REG(GC, RLC_CNTL), true},
        {"RLC_STAT", REG(GC, RLC_STAT), true},
        {"GRBM_STATUS", REG(GC, GRBM_STATUS), true},
        {"GRBM_STATUS2", REG(GC, GRBM_STATUS2), true},
        {"CP_STAT", REG(GC, CP_STAT), true},
        {"CP_BUSY_STAT", REG(GC, CP_BUSY_STAT), true},
        {"CP_STALLED_STAT1", REG(GC, CP_STALLED_STAT1), true},
        {"CP_STALLED_STAT2", REG(GC, CP_STALLED_STAT2), true},
        {"CP_STALLED_STAT3", REG(GC, CP_STALLED_STAT3), true},
        {"CP_ME_CNTL", REG(GC, CP_ME_CNTL), true},
        {"CP_MEC_RS64_CNTL", REG(GC, CP_MEC_RS64_CNTL), true},
        {"CP_GFX_CNTL", REG(GC, CP_GFX_CNTL), true},
        {"CP_GFX_RS64_INSTR_PNTR0", REG(GC, CP_GFX_RS64_INSTR_PNTR0), true},
        {"CP_GFX_RS64_INSTR_PNTR1", REG(GC, CP_GFX_RS64_INSTR_PNTR1), true},
        {"CP_MEC_RS64_INSTR_PNTR", REG(GC, CP_MEC_RS64_INSTR_PNTR), true},
        {"CP_FATAL_ERROR", REG(GC, CP_FATAL_ERROR), true},
        {"CP_RB0_CNTL", REG(GC, CP_RB0_CNTL), true},
        {"CP_RB0_RPTR", REG(GC, CP_RB0_RPTR), true},
        {"CP_RB0_WPTR", REG(GC, CP_RB0_WPTR), true},
        {"GB_ADDR_CONFIG", REG(GC, GB_ADDR_CONFIG), true},
        {"GCVM_CONTEXT0_CNTL", REG(GC, GCVM_CONTEXT0_CNTL), true},
        {"GCVM fault status", REG(GC, GCVM_L2_PROTECTION_FAULT_STATUS), true},
        {"GCVM fault page (low)", REG(GC, GCVM_L2_PROTECTION_FAULT_ADDR_LO32), true},
        {"GCVM fault page (high)", REG(GC, GCVM_L2_PROTECTION_FAULT_ADDR_HI32), true},
    };
    for (const auto &r : regs)
        if (gfx || !r.gfx) printf("  %-32s [0x%05x] 0x%08x\n", r.name, r.reg, g.rd(r.reg));
    if (!gfx) printf("  (the graphics engine has not been started)\n");
}

// ---------------------------------------------------------------------------
// Firmware files (amdgpu_ucode.h)
// ---------------------------------------------------------------------------
struct Start { uint32_t lo = 0, hi = 0; }; // where an RS64 core begins
struct Firmware {
    std::vector<Image> boot; // for the PSP's bootloader, in order
    Image toc, smu;
    std::vector<Image> ip; // for GFX_CMD_ID_LOAD_IP_FW, in Linux's order; RLC_G is last
    Start pfp, me, mec;
};

bool load_firmware(const char *dir, Firmware &fw) {
    std::vector<uint8_t> f;
    const auto file = [&](const char *name, uint16_t major, uint16_t minor) {
        f.clear();
        if (!load_file(std::string(dir) + "/" + name + ".bin", f)) return false;
        const Bytes b{f};
        if (b.u16(8) != major || b.u16(10) < minor) {
            printf("%s: header version %u.%u, this code knows %u.%u\n", name, b.u16(8), b.u16(10), major, minor);
            return false;
        }
        printf("  %-16s version 0x%08x\n", name, b.u32(16));
        return true;
    };
    const auto add = [&](const char *name, uint32_t type, uint32_t off, uint32_t bytes) {
        Image i;
        if (!cut(f, name, type, off, bytes, i)) return false;
        fw.ip.push_back(std::move(i));
        return true;
    };
    // psp_firmware_header_v2_0: a count, then type, version, offset and size of each image
    if (!file(kPspFile, 2, 0)) return false;
    {
        const Bytes b{f};
        const auto find = [&](uint32_t type, const char *name, uint32_t command, Image &out) {
            for (uint32_t i = 0; i < b.u32(32) && i < 32; ++i)
                if (b.u32(36 + 16 * i) == type) return cut(f, name, command, b.u32(24) + b.u32(44 + 16 * i), b.u32(48 + 16 * i), out);
            return false;
        };
        const struct { uint32_t type, command; const char *name; bool optional; } boot[] = { // psp_hw_start's order
            {3, 0x80000, "PSP key database", false},      {2, 0x10000, "PSP system driver", false},
            {7, 0xb0000, "PSP SoC driver", NAVI33},       {8, 0xd0000, "PSP interface driver", NAVI33}, // Navi 33's file has the system driver alone
            {9, 0xc0000, "PSP debug driver", NAVI33},     {10, 0xe0000, "PSP RAS driver", true},
            {11, 0xf0000, "PSP key manager", true},       {1, 0x20000, "PSP secure OS", false},
        };
        for (const auto &s : boot) {
            Image i;
            if (find(s.type, s.name, s.command, i)) fw.boot.push_back(std::move(i));
            else if (!s.optional) return printf("The PSP's firmware lacks the %s\n", s.name), false;
            if (NAVI33 && s.type == 3) { // the SPL table's step. Linux gives it the key database again (psp_v13_0_bootloader_load_spl), not the table
                if (!find(5, "PSP SPL table", 0, i)) return printf("The PSP's firmware lacks the SPL table\n"), false;
                fw.boot.push_back(fw.boot.back());
                fw.boot.back().name = "PSP SPL step", fw.boot.back().type = 0x10000000;
            }
        }
        for (const uint32_t type : {5u, 12u}) { // SPL table and SPDM driver: today's files have neither, but Navi 33's the first
            if (NAVI33 && type == 5) continue;
            Image i;
            if (find(type, "extra", 0, i)) return printf("The PSP's firmware has an image of type %u, which this code doesn't load\n", type), false;
        }
        if (!find(4, "TOC", 0, fw.toc)) return printf("The PSP's firmware lacks the TOC\n"), false;
    }
    if (!file(kSmuFile, 2, 0) || !cut(f, "SMU", GFX_FW_TYPE_SMU, Bytes{f}.u32(24), Bytes{f}.u32(20), fw.smu)) return false;
    if (!file(kSdmaFile, 2, 0)) return false; // sdma_firmware_header_v2_0
    if (!add("SDMA context thread", GFX_FW_TYPE_SDMA_UCODE_TH0, Bytes{f}.u32(24), Bytes{f}.u32(36)) ||
        !add("SDMA control thread", GFX_FW_TYPE_SDMA_UCODE_TH1, Bytes{f}.u32(48), Bytes{f}.u32(52)))
        return false;

    const struct {
        const char *file, *name;
        uint32_t type;
        std::vector<uint32_t> stacks;
        Start *start;
    } cores[] = {
        {GC_FILE("pfp"), "CP PFP", GFX_FW_TYPE_RS64_PFP, {GFX_FW_TYPE_RS64_PFP_P0_STACK, GFX_FW_TYPE_RS64_PFP_P1_STACK}, &fw.pfp},
        {GC_FILE("me"), "CP ME", GFX_FW_TYPE_RS64_ME, {GFX_FW_TYPE_RS64_ME_P0_STACK, GFX_FW_TYPE_RS64_ME_P1_STACK}, &fw.me},
        {GC_FILE("mec"), "CP MEC", GFX_FW_TYPE_RS64_MEC,
         {GFX_FW_TYPE_RS64_MEC_P0_STACK, GFX_FW_TYPE_RS64_MEC_P1_STACK, GFX_FW_TYPE_RS64_MEC_P2_STACK, GFX_FW_TYPE_RS64_MEC_P3_STACK},
         &fw.mec},
    };
    std::vector<Image> stacks; // AMDGPU_UCODE_ID: the three programs, then the stacks
    for (const auto &c : cores) {
        if (!file(c.file, 2, 0)) return false;
        const Bytes b{f}; // gfx_firmware_header_v2_0
        if (!add(c.name, c.type, b.u32(24), b.u32(36))) return false;
        for (const uint32_t type : c.stacks) {
            Image i;
            if (!cut(f, std::string(c.name) + " stack", type, b.u32(48), b.u32(44), i)) return false;
            stacks.push_back(std::move(i));
        }
        *c.start = {b.u32(52), b.u32(56)};
    }
    fw.ip.insert(fw.ip.end(), stacks.begin(), stacks.end());
    // The scheduler, which Linux loads before the RLC's autoload too; nothing here starts it (mes_firmware_header_v1_0)
    if (!file(GC_FILE("mes_2"), 1, 0) ||
        !add("MES", GFX_FW_TYPE_CP_MES, Bytes{f}.u32(40), Bytes{f}.u32(36)) ||
        !add("MES stack", GFX_FW_TYPE_MES_STACK, Bytes{f}.u32(52), Bytes{f}.u32(48)))
        return false;
    if (!file(GC_FILE("mes1"), 1, 0) ||
        !add("MES KIQ", GFX_FW_TYPE_CP_MES_KIQ, Bytes{f}.u32(40), Bytes{f}.u32(36)) ||
        !add("MES KIQ stack", GFX_FW_TYPE_MES_KIQ_STACK, Bytes{f}.u32(52), Bytes{f}.u32(48)))
        return false;
    if (!file(GC_FILE("imu"), 1, 0)) return false; // imu_firmware_header_v1_0: the data follows the code
    if (!add("IMU code", GFX_FW_TYPE_IMU_I, Bytes{f}.u32(24), Bytes{f}.u32(32)) ||
        !add("IMU data", GFX_FW_TYPE_IMU_D, Bytes{f}.u32(24) + Bytes{f}.u32(32), Bytes{f}.u32(40)))
        return false;
    if (!file(GC_FILE("rlc"), 2, 3)) return false;
    const Bytes b{f};
    // rlc_firmware_header_v2_3: v2_0 is 26 dwords, v2_1 adds 13, v2_2 4 and v2_3 8
    constexpr uint32_t v21 = 26 * 4, v22 = v21 + 13 * 4, v23 = v22 + 4 * 4;
    const struct { const char *name; uint32_t type, size, off; bool optional; } rlc[] = {
        {"RLC restore list CNTL", GFX_FW_TYPE_RLC_RESTORE_LIST_SRM_CNTL, v21 + 12, v21 + 16, true},
        {"RLC restore list GPM", GFX_FW_TYPE_RLC_RESTORE_LIST_GPM_MEM, v21 + 28, v21 + 32, true},
        {"RLC restore list SRM", GFX_FW_TYPE_RLC_RESTORE_LIST_SRM_MEM, v21 + 44, v21 + 48, true},
        {"RLC IRAM", GFX_FW_TYPE_RLC_IRAM, v22, v22 + 4, true},
        {"RLC DRAM", GFX_FW_TYPE_RLC_DRAM_BOOT, v22 + 8, v22 + 12, true},
        {"RLC P", GFX_FW_TYPE_RLC_P, v23 + 8, v23 + 12, true},
        {"RLC V", GFX_FW_TYPE_RLC_V, v23 + 24, v23 + 28, true},
        {"RLC G", GFX_FW_TYPE_RLC_G, 20, 24, false},
    };
    for (const auto &r : rlc) {
        if (r.optional && !b.u32(r.size)) continue; // fw_load_skip_check
        if (!add(r.name, r.type, b.u32(r.off), b.u32(r.size))) return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Memory hubs: mmhub_v3_0_gart_enable and gfxhub_v3_0_3_gart_enable for VMID 0
// ---------------------------------------------------------------------------
#define SETUP_HUB(g, IP, P)                                                                                        \
    do {                                                                                                           \
        const uint64_t pt = (g).pa(kGartTable) | 1; /* AMDGPU_PTE_VALID */                                         \
        const uint64_t fault = (g).pa(kFaultPage), end = kGartBytes - 1;                                           \
        uint32_t v;                                                                                                \
        (g).wr(REG(IP, P##VM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32), uint32_t(pt));                                   \
        (g).wr(REG(IP, P##VM_CONTEXT0_PAGE_TABLE_BASE_ADDR_HI32), uint32_t(pt >> 32));                             \
        (g).wr(REG(IP, P##VM_CONTEXT0_PAGE_TABLE_START_ADDR_LO32), 0);                                             \
        (g).wr(REG(IP, P##VM_CONTEXT0_PAGE_TABLE_START_ADDR_HI32), 0);                                             \
        (g).wr(REG(IP, P##VM_CONTEXT0_PAGE_TABLE_END_ADDR_LO32), uint32_t(end >> 12));                             \
        (g).wr(REG(IP, P##VM_CONTEXT0_PAGE_TABLE_END_ADDR_HI32), uint32_t(end >> 44));                             \
        (g).wr(REG(IP, P##MC_VM_AGP_BASE), 0); /* AGP aperture off */                                              \
        (g).wr(REG(IP, P##MC_VM_AGP_BOT), 0xffffff);                                                               \
        (g).wr(REG(IP, P##MC_VM_AGP_TOP), 0);                                                                      \
        (g).wr(REG(IP, P##MC_VM_SYSTEM_APERTURE_LOW_ADDR), uint32_t((g).fbMc >> 18));                              \
        (g).wr(REG(IP, P##MC_VM_SYSTEM_APERTURE_HIGH_ADDR), uint32_t(((g).fbMc + (g).memBytes - 1) >> 18));        \
        (g).wr(REG(IP, P##MC_VM_SYSTEM_APERTURE_DEFAULT_ADDR_LSB), uint32_t(fault >> 12));                         \
        (g).wr(REG(IP, P##MC_VM_SYSTEM_APERTURE_DEFAULT_ADDR_MSB), uint32_t(fault >> 44));                         \
        (g).wr(REG(IP, P##VM_L2_PROTECTION_FAULT_DEFAULT_ADDR_LO32), uint32_t(fault >> 12));                       \
        (g).wr(REG(IP, P##VM_L2_PROTECTION_FAULT_DEFAULT_ADDR_HI32), uint32_t(fault >> 44));                       \
        v = (g).rd(REG(IP, P##VM_L2_PROTECTION_FAULT_CNTL2));                                                      \
        SETF(v, P##VM_L2_PROTECTION_FAULT_CNTL2, ACTIVE_PAGE_MIGRATION_PTE_READ_RETRY, 1);                         \
        (g).wr(REG(IP, P##VM_L2_PROTECTION_FAULT_CNTL2), v);                                                       \
        v = (g).rd(REG(IP, P##MC_VM_MX_L1_TLB_CNTL));                                                              \
        SETF(v, P##MC_VM_MX_L1_TLB_CNTL, ENABLE_L1_TLB, 1);                                                        \
        SETF(v, P##MC_VM_MX_L1_TLB_CNTL, SYSTEM_ACCESS_MODE, 3);                                                   \
        SETF(v, P##MC_VM_MX_L1_TLB_CNTL, ENABLE_ADVANCED_DRIVER_MODEL, 1);                                         \
        SETF(v, P##MC_VM_MX_L1_TLB_CNTL, SYSTEM_APERTURE_UNMAPPED_ACCESS, 0);                                      \
        SETF(v, P##MC_VM_MX_L1_TLB_CNTL, ECO_BITS, 0);                                                             \
        SETF(v, P##MC_VM_MX_L1_TLB_CNTL, MTYPE, kMtypeUc);                                                         \
        (g).wr(REG(IP, P##MC_VM_MX_L1_TLB_CNTL), v);                                                               \
        v = (g).rd(REG(IP, P##VM_L2_CNTL));                                                                        \
        SETF(v, P##VM_L2_CNTL, ENABLE_L2_CACHE, 1);                                                                \
        SETF(v, P##VM_L2_CNTL, ENABLE_L2_FRAGMENT_PROCESSING, 0);                                                  \
        SETF(v, P##VM_L2_CNTL, ENABLE_DEFAULT_PAGE_OUT_TO_SYSTEM_MEMORY, 0); /* Linux: 1. Faults stay in VRAM */   \
        SETF(v, P##VM_L2_CNTL, L2_PDE0_CACHE_TAG_GENERATION_MODE, 0);                                              \
        SETF(v, P##VM_L2_CNTL, PDE_FAULT_CLASSIFICATION, 0);                                                       \
        SETF(v, P##VM_L2_CNTL, CONTEXT1_IDENTITY_ACCESS_MODE, 1);                                                  \
        SETF(v, P##VM_L2_CNTL, IDENTITY_MODE_FRAGMENT_SIZE, 0);                                                    \
        (g).wr(REG(IP, P##VM_L2_CNTL), v);                                                                         \
        v = (g).rd(REG(IP, P##VM_L2_CNTL2));                                                                       \
        SETF(v, P##VM_L2_CNTL2, INVALIDATE_ALL_L1_TLBS, 1);                                                        \
        SETF(v, P##VM_L2_CNTL2, INVALIDATE_L2_CACHE, 1);                                                           \
        (g).wr(REG(IP, P##VM_L2_CNTL2), v);                                                                        \
        v = VM_L2_CNTL3_DEFAULT;                                                                                   \
        SETF(v, P##VM_L2_CNTL3, BANK_SELECT, 9);                                                                   \
        SETF(v, P##VM_L2_CNTL3, L2_CACHE_BIGK_FRAGMENT_SIZE, 6);                                                   \
        (g).wr(REG(IP, P##VM_L2_CNTL3), v);                                                                        \
        v = VM_L2_CNTL4_DEFAULT;                                                                                   \
        SETF(v, P##VM_L2_CNTL4, VMC_TAP_PDE_REQUEST_PHYSICAL, 0);                                                  \
        SETF(v, P##VM_L2_CNTL4, VMC_TAP_PTE_REQUEST_PHYSICAL, 0);                                                  \
        (g).wr(REG(IP, P##VM_L2_CNTL4), v);                                                                        \
        v = VM_L2_CNTL5_DEFAULT;                                                                                   \
        SETF(v, P##VM_L2_CNTL5, L2_CACHE_SMALLK_FRAGMENT_SIZE, 0);                                                 \
        (g).wr(REG(IP, P##VM_L2_CNTL5), v);                                                                        \
        v = (g).rd(REG(IP, P##VM_CONTEXT0_CNTL));                                                                  \
        SETF(v, P##VM_CONTEXT0_CNTL, ENABLE_CONTEXT, 1);                                                           \
        SETF(v, P##VM_CONTEXT0_CNTL, PAGE_TABLE_DEPTH, 0);                                                         \
        SETF(v, P##VM_CONTEXT0_CNTL, RETRY_PERMISSION_OR_INVALID_PAGE_FAULT, 0);                                   \
        (g).wr(REG(IP, P##VM_CONTEXT0_CNTL), v);                                                                   \
        (g).wr(REG(IP, P##VM_L2_CONTEXT1_IDENTITY_APERTURE_LOW_ADDR_LO32), 0xffffffff);                            \
        (g).wr(REG(IP, P##VM_L2_CONTEXT1_IDENTITY_APERTURE_LOW_ADDR_HI32), 0xf);                                   \
        (g).wr(REG(IP, P##VM_L2_CONTEXT1_IDENTITY_APERTURE_HIGH_ADDR_LO32), 0);                                    \
        (g).wr(REG(IP, P##VM_L2_CONTEXT1_IDENTITY_APERTURE_HIGH_ADDR_HI32), 0);                                    \
        (g).wr(REG(IP, P##VM_L2_CONTEXT_IDENTITY_PHYSICAL_OFFSET_LO32), 0);                                        \
        (g).wr(REG(IP, P##VM_L2_CONTEXT_IDENTITY_PHYSICAL_OFFSET_HI32), 0);                                        \
        const uint32_t next = reg##P##VM_INVALIDATE_ENG1_ADDR_RANGE_LO32 - reg##P##VM_INVALIDATE_ENG0_ADDR_RANGE_LO32; \
        for (uint32_t i = 0; i < 18; ++i) {                                                                        \
            (g).wr(REG(IP, P##VM_INVALIDATE_ENG0_ADDR_RANGE_LO32) + i * next, 0xffffffff);                         \
            (g).wr(REG(IP, P##VM_INVALIDATE_ENG0_ADDR_RANGE_HI32) + i * next, 0x1f);                               \
        }                                                                                                          \
    } while (0)

// gmc_v11_0_flush_gpu_tlb for VMIDs 0 and 1 on engine 17, without the semaphore (power gating is off). Each has its ACK.
#define FLUSH_HUB(g, IP, P, ok)                                                                                    \
    do {                                                                                                           \
        const uint32_t eng = 17 * (reg##P##VM_INVALIDATE_ENG1_REQ - reg##P##VM_INVALIDATE_ENG0_REQ);               \
        const uint32_t req = FIELD(P##VM_INVALIDATE_ENG0_REQ, PER_VMID_INVALIDATE_REQ, 3) |                        \
                             FIELD(P##VM_INVALIDATE_ENG0_REQ, INVALIDATE_L2_PTES, 1) |                             \
                             FIELD(P##VM_INVALIDATE_ENG0_REQ, INVALIDATE_L2_PDE0, 1) |                             \
                             FIELD(P##VM_INVALIDATE_ENG0_REQ, INVALIDATE_L2_PDE1, 1) |                             \
                             FIELD(P##VM_INVALIDATE_ENG0_REQ, INVALIDATE_L2_PDE2, 1) |                             \
                             FIELD(P##VM_INVALIDATE_ENG0_REQ, INVALIDATE_L1_PTES, 1);                              \
        (g).wr(REG(IP, P##VM_INVALIDATE_ENG0_REQ) + eng, req);                                                     \
        ok = wait_reg(g, REG(IP, P##VM_INVALIDATE_ENG0_ACK) + eng, 3, 3, 100);                                     \
    } while (0)

bool start_mmhub(Gpu &g) {
    // VMID 0's GART: every page is one zeroed page of VRAM, as on Navi 22, whose CP reads address 0.
    // amdgpu_vm.h: AMDGPU_PTE_VALID, EXECUTABLE, READABLE, WRITEABLE; MTYPE_NV10(UC)
    const uint64_t pte = g.pa(kFaultPage) | 0x71 | uint64_t(kMtypeUc) << 48;
    for (uint64_t i = 0; i < kGartTableBytes; i += 8) {
        g.vw(kGartTable + i, uint32_t(pte));
        g.vw(kGartTable + i + 4, uint32_t(pte >> 32));
    }
    if (!fill_client_table(g, kVmTable, kVmTableEnd)) return false;
    g.fill(kFaultPage, 0x1000, 0);
    g.wr(REG(NBIO, BIF_BX0_BIF_FB_EN), BIF_BX0_BIF_FB_EN__FB_READ_EN_MASK | BIF_BX0_BIF_FB_EN__FB_WRITE_EN_MASK);
    g.flush();
    SETUP_HUB(g, MMHUB, MM);
    g.flush();
    bool ok = false;
    FLUSH_HUB(g, MMHUB, MM, ok);
    printf("MM hub: TLB flush %s\n", ok ? "ok" : "TIMED OUT");
    return ok;
}

bool start_gfxhub(Gpu &g) { // gfx_v11_0_gfxhub_enable, once the RLC has loaded the graphics engine
#if NAVI33 // gfxhub_v3_0_gart_enable; v3_0_3 doesn't
    g.wr(REG(GC, CP_DEBUG), g.rd(REG(GC, CP_DEBUG)) | CP_DEBUG__CPG_UTCL1_ERROR_HALT_DISABLE_MASK);
#endif
    SETUP_HUB(g, GC, GC);
    // gfxhub_v3_0_3_setup_vmid_config; a fault reads zeros from the fault page and goes on
    const uint64_t pt = g.pa(kVmTable) | 1, end = (g.fbMc + g.memBytes - 1) >> 12;
    uint32_t v = g.rd(REG(GC, GCVM_CONTEXT1_CNTL));
    SETF(v, GCVM_CONTEXT1_CNTL, ENABLE_CONTEXT, 1);
    SETF(v, GCVM_CONTEXT1_CNTL, PAGE_TABLE_DEPTH, 1);
    SETF(v, GCVM_CONTEXT1_CNTL, RANGE_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
    SETF(v, GCVM_CONTEXT1_CNTL, DUMMY_PAGE_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
    SETF(v, GCVM_CONTEXT1_CNTL, PDE0_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
    SETF(v, GCVM_CONTEXT1_CNTL, VALID_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
    SETF(v, GCVM_CONTEXT1_CNTL, READ_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
    SETF(v, GCVM_CONTEXT1_CNTL, WRITE_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
    SETF(v, GCVM_CONTEXT1_CNTL, EXECUTE_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
    SETF(v, GCVM_CONTEXT1_CNTL, PAGE_TABLE_BLOCK_SIZE, 0);
    SETF(v, GCVM_CONTEXT1_CNTL, RETRY_PERMISSION_OR_INVALID_PAGE_FAULT, 0);
    g.wr(REG(GC, GCVM_CONTEXT1_CNTL), v);
    g.wr(REG(GC, GCVM_CONTEXT1_PAGE_TABLE_BASE_ADDR_LO32), uint32_t(pt));
    g.wr(REG(GC, GCVM_CONTEXT1_PAGE_TABLE_BASE_ADDR_HI32), uint32_t(pt >> 32));
    g.wr(REG(GC, GCVM_CONTEXT1_PAGE_TABLE_START_ADDR_LO32), 0);
    g.wr(REG(GC, GCVM_CONTEXT1_PAGE_TABLE_START_ADDR_HI32), 0);
    g.wr(REG(GC, GCVM_CONTEXT1_PAGE_TABLE_END_ADDR_LO32), uint32_t(end));
    g.wr(REG(GC, GCVM_CONTEXT1_PAGE_TABLE_END_ADDR_HI32), uint32_t(end >> 32));
    g.flush();
    bool ok = false;
    FLUSH_HUB(g, GC, GC, ok);
    printf("GC hub: TLB flush %s\n", ok ? "ok" : "TIMED OUT");
    return ok;
}

// ---------------------------------------------------------------------------
// PSP (psp_v13_0.c, amdgpu_psp.c)
// ---------------------------------------------------------------------------
bool bootloader_ready(const Gpu &g, int ms) { // on success every other bit is clear
    return wait_reg(g, REG(MP0, MP0_SMN_C2PMSG_35), ~0u, 0x80000000, ms);
}

// The PSP trains the GDDR6 links before its OS starts, if the VBIOS asks for it (psp_v13_0_memory_training).
bool train_memory(const Gpu &g, const Gfx10Vbios &vbios) {
    if (!(vbios.capability & kFwCap2StageTraining)) {
        printf("The VBIOS does not ask for memory training\n");
        return true;
    }
    const uint64_t reserve = vbios.reservedKb ? uint64_t(vbios.reservedKb) << 10 : kDiscoveryFromEnd;
    const uint64_t c2p = (g.memBytes - reserve - kMiB + kMiB - 1) & ~(kMiB - 1);
    if (!bootloader_ready(g, 2000)) {
        printf("The PSP's bootloader is not ready to train memory\n");
        return false;
    }
    g.wr(REG(MP0, MP0_SMN_C2PMSG_36), uint32_t(c2p >> 20));
    g.wr(REG(MP0, MP0_SMN_C2PMSG_35), 0x100000); // PSP_BL__DRAM_LONG_TRAIN
    const bool ok = wait_reg(g, REG(MP0, MP0_SMN_C2PMSG_35), 0x80000000, 0x80000000, 3000);
    const uint32_t header = g.fresh(g.memBytes - 0x8000); // GDDR6_MEM_TRAINING_OFFSET
    printf("Memory training %s; data signature 0x%08x (want 0x%08x)\n", ok ? "finished" : "TIMED OUT", header, kTrainSignature);
    return ok;
}

bool start_psp_os(const Gpu &g, const Firmware &fw) {
    for (const Image &i : fw.boot) {
        const bool os = i.type == 0x20000;
        if (!bootloader_ready(g, 2000)) {
            printf("The PSP's bootloader is not ready for the %s (C2PMSG_35 0x%08x)\n", i.name.c_str(),
                   g.rd(REG(MP0, MP0_SMN_C2PMSG_35)));
            return false;
        }
        if (i.data.size() > kMiB) return false;
        g.fill(kPspBuf, kMiB, 0);
        g.copy(kPspBuf, i.data.data(), i.data.size());
        g.flush();
        g.wr(REG(MP0, MP0_SMN_C2PMSG_36), uint32_t(g.mc(kPspBuf) >> 20));
        g.wr(REG(MP0, MP0_SMN_C2PMSG_35), i.type);
        if (os) sleep_us(20000);
        const bool ok = os ? wait_for([&] { return g.psp_runs(); }, 2000) : bootloader_ready(g, 2000);
        printf("  %-24s %6zu bytes: %s\n", i.name.c_str(), i.data.size(), ok ? "accepted" : "TIMED OUT");
        if (!ok) return printf("  C2PMSG_35 0x%08x\n", g.rd(REG(MP0, MP0_SMN_C2PMSG_35))), false;
    }
    printf("The PSP's OS runs (version 0x%08x)\n", g.rd(REG(MP0, MP0_SMN_C2PMSG_58)));
    return true;
}

bool create_psp_ring(const Gpu &g) {
    const uint32_t cmd = REG(MP0, MP0_SMN_C2PMSG_64);
    g.fill(kPspRing, kFaultPage - kPspRing, 0);
    g.flush();
    if (!wait_reg(g, cmd, 0x8000ffff, 0x80000000, 2000)) {
        printf("The PSP is not ready for a ring (C2PMSG_64 0x%08x)\n", g.rd(cmd));
        return false;
    }
    g.wr(REG(MP0, MP0_SMN_C2PMSG_69), uint32_t(g.mc(kPspRing)));
    g.wr(REG(MP0, MP0_SMN_C2PMSG_70), uint32_t(g.mc(kPspRing) >> 32));
    g.wr(REG(MP0, MP0_SMN_C2PMSG_71), kPspRingBytes);
    g.wr(cmd, 2u << 16); // PSP_RING_TYPE__KM
    sleep_us(20000);
    const bool ok = wait_reg(g, cmd, 0x8000ffff, 0x80000000, 2000);
    printf("PSP ring: %s (C2PMSG_64 0x%08x)\n", ok ? "created" : "FAILED", g.rd(cmd));
    return ok;
}

bool psp_command(Gpu &g, const char *what, psp_gfx_cmd_resp &cmd, uint32_t *tmrBytes = nullptr) {
    const uint32_t wptrReg = REG(MP0, MP0_SMN_C2PMSG_67), ringDw = kPspRingBytes / 4;
    g.copy(kPspCmd, &cmd, sizeof cmd);
    psp_gfx_rb_frame frame{};
    const uint64_t cmdMc = g.mc(kPspCmd), fenceMc = g.mc(kPspFence);
    frame.cmd_buf_addr_lo = uint32_t(cmdMc);
    frame.cmd_buf_addr_hi = uint32_t(cmdMc >> 32);
    frame.fence_addr_lo = uint32_t(fenceMc);
    frame.fence_addr_hi = uint32_t(fenceMc >> 32);
    frame.fence_value = ++g.pspFence;
    const uint32_t wptr = g.rd(wptrReg) % ringDw;
    g.copy(kPspRing + wptr * 4, &frame, sizeof frame);
    g.flush();
    g.wr(wptrReg, (wptr + sizeof frame / 4) % ringDw);
    if (!wait_for([&] { return g.fresh(kPspFence) == g.pspFence; }, 20000)) {
        printf("  %-24s TIMED OUT (fence %u, want %u)\n", what, g.fresh(kPspFence), g.pspFence);
        return false;
    }
    constexpr uint64_t resp = kPspCmd + offsetof(psp_gfx_cmd_resp, resp);
    const uint32_t status = g.vr(resp + offsetof(psp_gfx_resp, status));
    if (tmrBytes) *tmrBytes = g.vr(resp + offsetof(psp_gfx_resp, tmr_size));
    printf("  %-24s %s (status 0x%x)\n", what, status ? "REFUSED" : "ok", status);
    return !status;
}

bool load_ip_firmware(Gpu &g, const Image &i, uint64_t at) {
    g.copy(at, i.data.data(), i.data.size());
    psp_gfx_cmd_resp cmd{};
    cmd.cmd_id = GFX_CMD_ID_LOAD_IP_FW;
    cmd.cmd.cmd_load_ip_fw.fw_phy_addr_lo = uint32_t(g.mc(at));
    cmd.cmd.cmd_load_ip_fw.fw_phy_addr_hi = uint32_t(g.mc(at) >> 32);
    cmd.cmd.cmd_load_ip_fw.fw_size = uint32_t(i.data.size());
    cmd.cmd.cmd_load_ip_fw.fw_type = psp_gfx_fw_type(i.type);
    return psp_command(g, i.name.c_str(), cmd);
}

bool mailbox(const Gpu &g, uint32_t message, uint32_t argument, uint32_t response, uint32_t msg, uint32_t arg, uint32_t &out) {
    g.wr(response, 0);
    g.wr(argument, arg);
    g.wr(message, msg);
    if (!wait_for([&] { return g.rd(response) != 0; }, 1000)) return false;
    out = g.rd(argument);
    return g.rd(response) == PPSMC_Result_OK; // DALSMC_Result_OK is the same
}
bool smu_message(const Gpu &g, uint32_t msg, uint32_t arg, uint32_t &out) {
    return mailbox(g, REG(MP1, MP1_SMN_C2PMSG_66), REG(MP1, MP1_SMN_C2PMSG_82), REG(MP1, MP1_SMN_C2PMSG_90), msg, arg, out);
}

bool load_all_firmware(Gpu &g, const Firmware &fw) {
    printf("Loading firmware through the PSP:\n");
    // The TOC tells how much memory the PSP wants for itself (psp_tmr_init).
    g.fill(kPspBuf, kMiB, 0);
    g.copy(kPspBuf, fw.toc.data.data(), fw.toc.data.size());
    psp_gfx_cmd_resp cmd{};
    cmd.cmd_id = GFX_CMD_ID_LOAD_TOC;
    cmd.cmd.cmd_load_toc.toc_phy_addr_lo = uint32_t(g.mc(kPspBuf));
    cmd.cmd.cmd_load_toc.toc_phy_addr_hi = uint32_t(g.mc(kPspBuf) >> 32);
    cmd.cmd.cmd_load_toc.toc_size = uint32_t(fw.toc.data.size());
    uint32_t tmr = 0;
    if (!psp_command(g, "TOC", cmd, &tmr)) return false;
    printf("  the PSP wants %u KiB for its trusted memory\n", tmr >> 10);
    if (!tmr || tmr > kTmrMost) return false;

    // Before the SMU here: 13.0.10 has no pmfw_centralized_cstate_management
    cmd = {};
    cmd.cmd_id = GFX_CMD_ID_SETUP_TMR;
    auto &t = cmd.cmd.cmd_setup_tmr;
    t.buf_phy_addr_lo = uint32_t(g.mc(g.tmr()));
    t.buf_phy_addr_hi = uint32_t(g.mc(g.tmr()) >> 32);
    t.buf_size = tmr;
    t.bitfield.virt_phy_addr = 1;
    t.system_phy_addr_lo = uint32_t(g.pa(g.tmr()));
    t.system_phy_addr_hi = uint32_t(g.pa(g.tmr()) >> 32);
    if (!psp_command(g, "trusted memory", cmd)) return false;

    if (!load_ip_firmware(g, fw.smu, kImages)) return false;
    // smnMP1_FIRMWARE_FLAGS in the MP1_Public aperture: one register further on 13.0.7 (smu_v13_0_7_check_fw_status)
    const bool alive = wait_for([&] { return g.smn(NAVI33 ? 0x3b10028 : 0x3b10024) & 1; }, 1000);
    uint32_t version = 0, interface = 0;
    const bool talks = smu_message(g, PPSMC_MSG_GetSmuVersion, 0, version) && smu_message(g, PPSMC_MSG_GetDriverIfVersion, 0, interface);
    printf("  SMU: %s, %s, firmware %u.%u.%u, interface 0x%x (this code has 0x%x)\n", alive ? "running" : "NOT RUNNING",
           talks ? "answers" : "DOES NOT ANSWER", version >> 16 & 0xff, version >> 8 & 0xff, version & 0xff, interface,
           SMU_INTERFACE);
    if (!alive || !talks) return false; // the RLC's autoload relies on it

    uint64_t at = kImages + ((fw.smu.data.size() + 0xfff) & ~0xfffull);
    for (const Image &i : fw.ip) {
        if (at + i.data.size() > kImagesEnd) return false;
        if (!load_ip_firmware(g, i, at)) return false;
        at += (i.data.size() + 0xfff) & ~0xfffull;
    }
    cmd = {};
    cmd.cmd_id = GFX_CMD_ID_AUTOLOAD_RLC;
    return psp_command(g, "start RLC autoload", cmd);
}

// ---------------------------------------------------------------------------
// Power management (smu_v13_0_0_ppt.c, smu_smc_hw_setup)
// ---------------------------------------------------------------------------
constexpr uint64_t f(unsigned bit) { return 1ull << bit; }
// Without these the card must not leave its boot clocks: they limit power and heat, and run the fan.
constexpr uint64_t kSmuGuards = f(FEATURE_THROTTLERS_BIT) | f(FEATURE_FW_CTF_BIT) | f(FEATURE_FAN_CONTROL_BIT);
constexpr uint32_t kSmuToolBytes = 0x19000; // SMU13_TOOL_SIZE
constexpr size_t kPowerTableHeader = 832;   // offsetof(smu_13_0_0_powerplay_table, smc_pptable)
static_assert(sizeof(PPTable_t) == 3972);
static_assert(kPowerTableHeader + sizeof(PPTable_t) <= kSmuTools - kSmuTable);

bool smu_call(const Gpu &g, const char *what, uint32_t msg, uint32_t arg, uint32_t *out = nullptr) {
    uint32_t v = 0;
    const bool ok = smu_message(g, msg, arg, v);
    if (!ok) printf("  SMU: %s (0x%x, argument 0x%x) FAILED, response 0x%x\n", what, msg, arg, g.rd(REG(MP1, MP1_SMN_C2PMSG_90)));
    if (out) *out = v;
    return ok;
}
bool smu_features(const Gpu &g, uint64_t &on) {
    uint32_t lo = 0, hi = 0;
    if (!smu_call(g, "running features", PPSMC_MSG_GetRunningSmuFeaturesLow, 0, &lo) ||
        !smu_call(g, "running features", PPSMC_MSG_GetRunningSmuFeaturesHigh, 0, &hi))
        return false;
    on = uint64_t(hi) << 32 | lo;
    return true;
}
template <class T> void read_table(const Gpu &g, uint64_t off, T &t) {
    static_assert(sizeof t % 4 == 0);
    barrier();
    for (size_t i = 0; i < sizeof t; i += 4) {
        const uint32_t v = g.vr(off + i);
        memcpy(reinterpret_cast<uint8_t *>(&t) + i, &v, 4);
    }
}
bool table_address(const Gpu &g) {
    return smu_call(g, "table address", PPSMC_MSG_SetDriverDramAddrHigh, uint32_t(g.mc(kSmuTable) >> 32)) &&
           smu_call(g, "table address", PPSMC_MSG_SetDriverDramAddrLow, uint32_t(g.mc(kSmuTable)));
}

// With SCPM on, the PSP gives the SMU its power table, signed, and the driver may not (psp_get_runtime_db_entry).
bool scpm_enabled(const Gpu &g) {
    const uint64_t db = g.memBytes - 0x100000; // PSP_RUNTIME_DB_OFFSET
    if ((g.fresh(db) & 0xffff) != 0x0ed5) return false;
    const uint32_t count = g.vr(db + 4) & 0xffff; // then entries: type, 16-bit offset, 16-bit size
    for (uint32_t i = 0; i < count && i < 0x40; ++i)
        if (g.vr(db + 8 + 8 * i) == 6) return g.vr(db + (g.vr(db + 12 + 8 * i) & 0xffff)) != 0; // PPTABLE_ERR_STATUS
    return false;
}

// The memory's lowest clock, within the card's own range.
bool memory_floor(const Gpu &g, uint32_t mhz) {
    const uint32_t clk = uint32_t(PPCLK_UCLK) << 16;
    uint32_t lo = 0, hi = 0;
    if (!smu_call(g, "lowest memory clock", PPSMC_MSG_GetMinDpmFreq, clk, &lo) ||
        !smu_call(g, "highest memory clock", PPSMC_MSG_GetMaxDpmFreq, clk, &hi) || lo > hi)
        return false;
    mhz = std::clamp(mhz, lo, hi);
    if (!smu_call(g, "set the memory clock", PPSMC_MSG_SetHardMinByFreq, clk | mhz)) return false;
    printf("  memory clock %u to %u MHz\n", mhz, hi);
    return true;
}

// smu_smc_hw_setup with SCPM on. The SMU also powers the graphics engine up here: without its features the RLC never
// finishes its autoload, so there is no start without power management.
bool start_power(const Gpu &g, const Gfx10Power &power) {
    if (power.off || power.features)
        return printf("%s can't start without all of its power management: --no-pm and --pp-feature don't work here\n", kChip), false;
    if (!scpm_enabled(g)) return printf("This card wants its power table from the driver, which this code can't give\n"), false;
    g.fill(kSmuTools, kSmuToolBytes, 0);
    g.flush();
    PPTable_t t;
    uint64_t on = 0;
    uint32_t v = 0;
    if (!table_address(g) || !smu_call(g, "tools address", PPSMC_MSG_SetToolsDramAddrHigh, uint32_t(g.mc(kSmuTools) >> 32)) ||
        !smu_call(g, "tools address", PPSMC_MSG_SetToolsDramAddrLow, uint32_t(g.mc(kSmuTools))) ||
        !smu_call(g, "read the power table", PPSMC_MSG_TransferTableSmu2Dram, TABLE_COMBO_PPTABLE))
        return false;
    const uint32_t bytes = g.fresh(kSmuTable) & 0xffff; // atom_common_table_header.structuresize
    // A W7700's (interface 0x40) has 620 bytes more than the header file's; amdgpu ignores them as well
    if (bytes < kPowerTableHeader + sizeof t) return printf("  the SMU's power table is too short (%u bytes)\n", bytes), false;
    read_table(g, kSmuTable + kPowerTableHeader, t);
    const uint32_t watts = t.SkuTable.SocketPowerLimitAc[PPT_THROTTLER_PPT0];
    printf("Power management: %u W, %u C hotspot\n", watts, t.SkuTable.TemperatureLimit[TEMP_HOTSPOT]);
    bool ok = smu_call(g, "voltage calibration", PPSMC_MSG_RunDcBtc, 0) &&
              smu_call(g, "enable features", PPSMC_MSG_EnableAllSmuFeatures, 0) && smu_features(g, on);
    if (ok) printf("  features on: 0x%llx\n", (unsigned long long)on);
    if (ok && (on & kSmuGuards) != kSmuGuards) {
        printf("  a power, temperature or fan limit did not come on\n");
        ok = false;
    }
    // Free, the memory saves 20 W at idle; held at its highest clock, short work is faster (Geekbench Metal 115410
    // instead of 97906), as the SMU raises it late.
    if (ok && (on & f(FEATURE_DPM_UCLK_BIT))) ok = memory_floor(g, power.highMemory ? ~0u : 0);
    // PPT0 on mains power; the card's own limit is the most this asks for
    if (ok && power.limitW)
        ok = smu_call(g, "power limit", PPSMC_MSG_SetPptLimit, std::min(power.limitW, watts));
    if (ok && power.maxMHz) {
        const uint32_t clk = uint32_t(PPCLK_GFXCLK) << 16;
        ok = smu_call(g, "highest engine clock", PPSMC_MSG_GetMaxDpmFreq, clk, &v) &&
             smu_call(g, "limit the engine clock", PPSMC_MSG_SetSoftMaxByFreq, clk | std::min(power.maxMHz, v & 0xffff));
    }
    if (ok) return true;
    printf("  power management FAILED\n");
    smu_call(g, "disable features", PPSMC_MSG_DisableAllSmuFeatures, 0, &v);
    return false;
}

// The display driver's own mailbox (dcn32_clk_mgr_smu_msg.c, dalsmc.h).
bool display_message(const Gpu &g, const char *what, uint32_t msg, uint32_t arg, uint32_t &out) {
    const uint32_t response = REG(MP1, MP1_SMN_C2PMSG_52);
    const bool ok = mailbox(g, REG(MP1, MP1_SMN_C2PMSG_74), REG(MP1, MP1_SMN_C2PMSG_51), response, msg, arg, out);
    if (!ok) printf("  SMU: %s (0x%x, argument 0x%x) FAILED, response 0x%x\n", what, msg, arg, g.rd(response));
    return ok;
}
// Asks for display clocks of `mhz` and the voltage they need (dcn32_update_clocks). Linux has the display fetch its
// frames at 199 MHz for 1920x1080; 600 leaves room for the largest modes.
bool display_power(const Gpu &g, uint32_t mhz, bool several) {
    constexpr uint32_t kSetHardMinByFreq = 9, kNumOfDisplays = 0xe, kSetAlwaysWaitDmcubResp = 0x14, kReturnHardMinStatus = 0x15;
    if (!g.psp_runs()) return printf("The SMU does not run: run gfx-init first\n"), false;
    uint32_t got = 0;
    // With one display the SMU hangs within seconds, for a reason not known yet.
    if (!display_message(g, "display firmware", kSetAlwaysWaitDmcubResp, 0, got) ||
        !display_message(g, "number of displays", kNumOfDisplays, 0, got)) return false;
    const struct { const char *name; uint32_t clk, mhz; } clocks[] = {
        {"fetch clock", PPCLK_DCFCLK, mhz > 170 || several ? 600u : 199u}, {"pipe clock", PPCLK_DPPCLK, mhz}, {"display clock", PPCLK_DISPCLK, mhz}};
    for (const auto &c : clocks) {
        if (!display_message(g, c.name, kSetHardMinByFreq, c.clk << 16 | c.mhz, got)) return false;
        got /= 1000; // the reply is in kHz
        uint32_t reached = 0;
        if (!display_message(g, "clock status", kReturnHardMinStatus, 0, reached)) return false;
        printf("  %s held at %u MHz\n", c.name, got);
        if (got + c.mhz / 100 < c.mhz) return printf("  this mode needs %u MHz\n", c.mhz), false; // rounding
    }
    return true;
}

// Several monitors share the buffer, and at large modes it is empty before the memory has changed its clock: then the clock
// has to stay at its highest, through the display driver's mailbox so that memory_floor() goes on.
bool hold_memory(const Gpu &g, bool on) {
    const uint32_t clk = uint32_t(PPCLK_UCLK) << 16;
    uint32_t mhz = 0, got = 0;
    if (!smu_call(g, "a memory clock", on ? PPSMC_MSG_GetMaxDpmFreq : PPSMC_MSG_GetMinDpmFreq, clk, &mhz) ||
        !display_message(g, "memory clock", 9, clk | (mhz & 0xffff), got)) return false; // SetHardMinByFreq
    printf("  the display holds the memory clock at %u MHz or more\n", mhz & 0xffff);
    if (on) sleep_us(20000); // until it is there
    return true;
}

#define DCN32 1
#define DCN20 0
#define DCN41 0
#define OFFSET(name) reg##name
#include "navi_display.inc"
#define VCN5 0
constexpr uint64_t kPteUc = uint64_t(kMtypeUc) << 48; // MTYPE_NV10
#include "navi_video.inc"

bool read_metrics(const Gpu &g, SmuMetricsExternal_t &e) {
    if (!table_address(g) || !smu_call(g, "read metrics", PPSMC_MSG_TransferTableSmu2Dram, TABLE_SMU_METRICS)) return false;
    read_table(g, kSmuTable, e);
    return true;
}
bool print_metrics(const Gpu &g) {
    SmuMetricsExternal_t e;
    if (!read_metrics(g, e)) return false;
    const SmuMetrics_t &m = e.SmuMetrics;
    printf("engine %u MHz (average %u), memory %u, fabric %u, SoC %u; load %u%%, memory %u%%\n", m.CurrClock[PPCLK_GFXCLK],
           m.AverageGfxclkFrequencyPreDs, m.CurrClock[PPCLK_UCLK], m.CurrClock[PPCLK_FCLK], m.CurrClock[PPCLK_SOCCLK],
           m.AverageGfxActivity, m.AverageUclkActivity);
    printf("%u W (board %u W); edge %u C, hotspot %u C, memory %u C; fan %u rpm (%u%%)\n", m.AverageSocketPower,
           m.AverageTotalBoardPower, m.AvgTemperature[TEMP_EDGE], m.AvgTemperature[TEMP_HOTSPOT], m.AvgTemperature[TEMP_MEM],
           m.AvgFanRpm, m.AvgFanPwm);
    for (unsigned i = 0; i < THROTTLER_COUNT; ++i)
        if (m.ThrottlingPercentage[i] >= 100) printf("  held back by its limit THROTTLER bit %u, %u%%\n", i, m.ThrottlingPercentage[i]);
    return true;
}

// ---------------------------------------------------------------------------
// GFX (gfx_v11_0.c)
// ---------------------------------------------------------------------------
void select_pipe(const Gpu &g, uint32_t me, uint32_t pipe, uint32_t vmid) { // soc21_grbm_select
    g.wr(REG(GC, GRBM_GFX_CNTL), FIELD(GRBM_GFX_CNTL, MEID, me) | FIELD(GRBM_GFX_CNTL, PIPEID, pipe) | FIELD(GRBM_GFX_CNTL, VMID, vmid));
}

bool wait_autoload(const Gpu &g) {
    const bool ok = wait_for([&] {
        return g.rd(REG(GC, CP_STAT)) == 0 &&
               g.rd(REG(GC, RLC_RLCS_BOOTLOAD_STATUS)) & RLC_RLCS_BOOTLOAD_STATUS__BOOTLOAD_COMPLETE_MASK;
    }, 2000);
    printf("The RLC %s the graphics firmware (0x%08x)\n", ok ? "loaded" : "DID NOT finish loading",
           g.rd(REG(GC, RLC_RLCS_BOOTLOAD_STATUS)));
    return ok;
}

void set_rs64_starts(const Gpu &g, const Firmware &fw) { // gfx_v11_0_config_gfx_rs64
    const auto lo = [](const Start &s) { return s.hi << 30 | s.lo >> 2; };
    for (uint32_t pipe = 0; pipe < 2; ++pipe) {
        select_pipe(g, 0, pipe, 0);
        g.wr(REG(GC, CP_PFP_PRGRM_CNTR_START), lo(fw.pfp));
        g.wr(REG(GC, CP_PFP_PRGRM_CNTR_START_HI), fw.pfp.hi >> 2);
        g.wr(REG(GC, CP_ME_PRGRM_CNTR_START), lo(fw.me));
        g.wr(REG(GC, CP_ME_PRGRM_CNTR_START_HI), fw.me.hi >> 2);
    }
    for (uint32_t pipe = 0; pipe < 4; ++pipe) {
        select_pipe(g, 1, pipe, 0);
        g.wr(REG(GC, CP_MEC_RS64_PRGRM_CNTR_START), lo(fw.mec));
        g.wr(REG(GC, CP_MEC_RS64_PRGRM_CNTR_START_HI), fw.mec.hi >> 2);
    }
    select_pipe(g, 0, 0, 0);
    // A reset makes each pipe take its new start address.
    const auto pulse = [&](uint32_t reg, uint32_t bits) {
        const uint32_t v = g.rd(reg);
        g.wr(reg, v | bits);
        g.wr(reg, v & ~bits);
    };
    pulse(REG(GC, CP_ME_CNTL), CP_ME_CNTL__PFP_PIPE0_RESET_MASK | CP_ME_CNTL__PFP_PIPE1_RESET_MASK);
    pulse(REG(GC, CP_ME_CNTL), CP_ME_CNTL__ME_PIPE0_RESET_MASK | CP_ME_CNTL__ME_PIPE1_RESET_MASK);
    pulse(REG(GC, CP_MEC_RS64_CNTL), CP_MEC_RS64_CNTL__MEC_PIPE0_RESET_MASK | CP_MEC_RS64_CNTL__MEC_PIPE1_RESET_MASK |
                                         CP_MEC_RS64_CNTL__MEC_PIPE2_RESET_MASK | CP_MEC_RS64_CNTL__MEC_PIPE3_RESET_MASK);
}

void set_constants(const Gpu &g) { // golden_settings_gc_11_0, gfx_v11_0_constants_init
    g.wr(REG(GC, TCP_CNTL), g.rd(REG(GC, TCP_CNTL)) | 0x20000000);
    uint32_t v = g.rd(REG(GC, GRBM_CNTL));
    g.wr(REG(GC, GRBM_CNTL), SETF(v, GRBM_CNTL, READ_TIMEOUT, 0xff));
    for (uint32_t vmid = 0; vmid < 16; ++vmid) {
        select_pipe(g, 0, 0, vmid);
        g.wr(REG(GC, SH_MEM_CONFIG), // 64-bit addresses, unaligned access allowed
             FIELD(SH_MEM_CONFIG, ALIGNMENT_MODE, 3) | FIELD(SH_MEM_CONFIG, INITIAL_INST_PREFETCH, 3));
        // gmc_v11_0: scratch at 0x1000 << 48, LDS at 0x2000 << 48
        if (vmid) g.wr(REG(GC, SH_MEM_BASES), FIELD(SH_MEM_BASES, PRIVATE_BASE, 0x1000) | FIELD(SH_MEM_BASES, SHARED_BASE, 0x2000));
    }
    select_pipe(g, 0, 0, 0);
    for (uint32_t vmid = 1; vmid < 16; ++vmid) {
        g.wr(REG(GC, GDS_VMID0_BASE) + 2 * vmid, 0);
        g.wr(REG(GC, GDS_VMID0_SIZE) + 2 * vmid, 0);
        g.wr(REG(GC, GDS_GWS_VMID0) + vmid, 0);
        g.wr(REG(GC, GDS_OA_VMID0) + vmid, 0);
    }
}

std::vector<uint32_t> clear_state() { // gfx_v11_0_get_csb_buffer
    std::vector<uint32_t> p{PACKET3(PACKET3_PREAMBLE_CNTL, 0), uint32_t(PACKET3_PREAMBLE_BEGIN_CLEAR_STATE),
                            PACKET3(PACKET3_CONTEXT_CONTROL, 1), 0x80000000, 0x80000000};
    for (const cs_section_def *s = gfx11_cs_data; s->section; ++s)
        for (const cs_extent_def *e = s->section; e->extent; ++e) {
            p.push_back(PACKET3(PACKET3_SET_CONTEXT_REG, e->reg_count));
            p.push_back(e->reg_index - PACKET3_SET_CONTEXT_REG_START);
            p.insert(p.end(), e->extent, e->extent + e->reg_count);
        }
    p.insert(p.end(), {PACKET3(PACKET3_SET_CONTEXT_REG, 1),
                       REG(GC, PA_SC_TILE_STEERING_OVERRIDE) - PACKET3_SET_CONTEXT_REG_START, 0,
                       PACKET3(PACKET3_PREAMBLE_CNTL, 0), uint32_t(PACKET3_PREAMBLE_END_CLEAR_STATE),
                       PACKET3(PACKET3_CLEAR_STATE, 0), 0});
    return p;
}

void submit(Gpu &g, std::vector<uint32_t> p) {
    constexpr uint32_t dwords = kRingBytes / 4;
    while ((g.wptr + p.size()) & 0xff) p.push_back(PACKET3(PACKET3_NOP, 0x3fff)); // one-dword NOP
    for (uint32_t v : p) g.vw(kGfxRing + uint64_t(g.wptr++ % dwords) * 4, v);
    g.flush();
    g.wr(REG(GC, CP_RB0_WPTR), g.wptr); // counts on past the ring's end, as amdgpu's 64-bit pointer does
    g.wr(REG(GC, CP_RB0_WPTR_HI), 0);
}

void start_ring(Gpu &g) {
    const std::vector<uint32_t> cs = clear_state();
    g.copy(kCsb, cs.data(), cs.size() * 4);
    g.flush();
    g.wr(REG(GC, RLC_CSIB_ADDR_HI), uint32_t(g.mc(kCsb) >> 32));
    g.wr(REG(GC, RLC_CSIB_ADDR_LO), uint32_t(g.mc(kCsb)) & ~3u);
    g.wr(REG(GC, RLC_CSIB_LENGTH), uint32_t(cs.size()));
    g.wr(REG(GC, RLC_SRM_CNTL),
         g.rd(REG(GC, RLC_SRM_CNTL)) | RLC_SRM_CNTL__AUTO_INCR_ADDR_MASK | RLC_SRM_CNTL__SRM_ENABLE_MASK);

    // gfx_v11_0_cp_compute_enable: on Navi 22 the PFP waits at its start until the MECs run
    uint32_t v = g.rd(REG(GC, CP_MEC_RS64_CNTL));
    v &= ~(CP_MEC_RS64_CNTL__MEC_INVALIDATE_ICACHE_MASK | CP_MEC_RS64_CNTL__MEC_PIPE0_RESET_MASK |
           CP_MEC_RS64_CNTL__MEC_PIPE1_RESET_MASK | CP_MEC_RS64_CNTL__MEC_PIPE2_RESET_MASK |
           CP_MEC_RS64_CNTL__MEC_PIPE3_RESET_MASK | CP_MEC_RS64_CNTL__MEC_HALT_MASK);
    v |= CP_MEC_RS64_CNTL__MEC_PIPE0_ACTIVE_MASK | CP_MEC_RS64_CNTL__MEC_PIPE1_ACTIVE_MASK |
         CP_MEC_RS64_CNTL__MEC_PIPE2_ACTIVE_MASK | CP_MEC_RS64_CNTL__MEC_PIPE3_ACTIVE_MASK;
    g.wr(REG(GC, CP_MEC_RS64_CNTL), v);
    sleep_us(50);

    // gfx_v11_0_cp_gfx_resume, ring 0
    g.fill(kGfxRing, kRingBytes, 0);
    g.fill(kGfxWb, 0x1000, 0);
    g.flush();
    g.wr(REG(GC, CP_RB_WPTR_DELAY), 0);
    g.wr(REG(GC, CP_RB_VMID), 0);
    select_pipe(g, 0, 0, 0);
    const uint32_t size = 31 - uint32_t(__builtin_clz(kRingBytes / 8));
    const uint32_t cntl = FIELD(CP_RB0_CNTL, RB_BUFSZ, size) | FIELD(CP_RB0_CNTL, RB_BLKSZ, size - 2);
    g.wr(REG(GC, CP_RB0_CNTL), cntl);
    g.wptr = 0;
    g.wr(REG(GC, CP_RB0_WPTR), 0);
    g.wr(REG(GC, CP_RB0_WPTR_HI), 0);
    const uint64_t rptr = g.mc(kGfxWb), poll = g.mc(kGfxWb + 64), ring = g.mc(kGfxRing) >> 8;
    g.wr(REG(GC, CP_RB0_RPTR_ADDR), uint32_t(rptr));
    g.wr(REG(GC, CP_RB0_RPTR_ADDR_HI), uint32_t(rptr >> 32) & 0xffff);
    g.wr(REG(GC, CP_RB_WPTR_POLL_ADDR_LO), uint32_t(poll));
    g.wr(REG(GC, CP_RB_WPTR_POLL_ADDR_HI), uint32_t(poll >> 32));
    sleep_us(1000);
    g.wr(REG(GC, CP_RB0_CNTL), cntl);
    g.wr(REG(GC, CP_RB0_BASE), uint32_t(ring));
    g.wr(REG(GC, CP_RB0_BASE_HI), uint32_t(ring >> 32));
    g.wr(REG(GC, CP_RB_ACTIVE), 1);
    v = g.rd(REG(GC, CP_RB_DOORBELL_CONTROL));
    g.wr(REG(GC, CP_RB_DOORBELL_CONTROL), SETF(v, CP_RB_DOORBELL_CONTROL, DOORBELL_EN, 0));

    // The first submit sends the PFP to address 0 without a descriptor (measured on a W7700)
    g.fill(kMqd, kMqdBytes, 0);
    g.flush();
    g.wr(REG(GC, CP_GFX_MQD_BASE_ADDR), uint32_t(g.mc(kMqd)));
    g.wr(REG(GC, CP_GFX_MQD_BASE_ADDR_HI), uint32_t(g.mc(kMqd) >> 32));

    // gfx_v11_0_cp_gfx_start
    g.wr(REG(GC, CP_MAX_CONTEXT), 7);
    g.wr(REG(GC, CP_DEVICE_ID), 1);
    v = g.rd(REG(GC, CP_ME_CNTL));
    SETF(v, CP_ME_CNTL, ME_HALT, 0);
    SETF(v, CP_ME_CNTL, PFP_HALT, 0);
    g.wr(REG(GC, CP_ME_CNTL), v);
    if (!wait_reg(g, REG(GC, CP_STAT), ~0u, 0, 1000)) // Linux goes on as well
        printf("The command processor stays busy after starting (CP_STAT 0x%08x)\n", g.rd(REG(GC, CP_STAT)));
    submit(g, cs);
}

// sdma_v6_0_gfx_resume_instance and _ring_test_ring. Nothing here copies with these engines, but the RLC stops the
// graphics clock only when they report that they are idle, and they do so only once started.
bool start_sdma(const Gpu &g, uint32_t i) {
    const uint32_t queue = i * (regSDMA1_QUEUE0_RB_CNTL - regSDMA0_QUEUE0_RB_CNTL);
    const uint32_t f32 = REG(GC, SDMA0_F32_CNTL) + i * (regSDMA1_F32_CNTL - regSDMA0_F32_CNTL);
    const uint64_t at = kSdma + i * kSdmaBytes, ring = g.mc(at), rptr = g.mc(at + 0x1000), wptr = g.mc(at + 0x1040);
    constexpr uint64_t kTest = 0x1080;
    g.fill(at, kSdmaBytes, 0);
    const uint64_t test = g.mc(at + kTest);
    const uint32_t write[] = {2, uint32_t(test), uint32_t(test >> 32), 0, 0xdeadbeef}; // SDMA_PKT_WRITE_UNTILED
    g.copy(at, write, sizeof write);
    g.flush();
#define SDMA(name) (REG(GC, SDMA0_##name) + queue)
    g.wr(SDMA(SEM_WAIT_FAIL_TIMER_CNTL), 0);
    uint32_t cntl = g.rd(SDMA(QUEUE0_RB_CNTL)), v;
    SETF(cntl, SDMA0_QUEUE0_RB_CNTL, RB_SIZE, 10); // 1024 dwords
    SETF(cntl, SDMA0_QUEUE0_RB_CNTL, RB_PRIV, 1);
    g.wr(SDMA(QUEUE0_RB_CNTL), cntl);
    for (const uint32_t r : {SDMA(QUEUE0_RB_RPTR), SDMA(QUEUE0_RB_RPTR_HI), SDMA(QUEUE0_RB_WPTR), SDMA(QUEUE0_RB_WPTR_HI)}) g.wr(r, 0);
    g.wr(SDMA(QUEUE0_RB_WPTR_POLL_ADDR_LO), uint32_t(wptr));
    g.wr(SDMA(QUEUE0_RB_WPTR_POLL_ADDR_HI), uint32_t(wptr >> 32));
    g.wr(SDMA(QUEUE0_RB_RPTR_ADDR_HI), uint32_t(rptr >> 32));
    g.wr(SDMA(QUEUE0_RB_RPTR_ADDR_LO), uint32_t(rptr));
    SETF(cntl, SDMA0_QUEUE0_RB_CNTL, RPTR_WRITEBACK_ENABLE, 1);
    SETF(cntl, SDMA0_QUEUE0_RB_CNTL, WPTR_POLL_ENABLE, 0);
    SETF(cntl, SDMA0_QUEUE0_RB_CNTL, F32_WPTR_POLL_ENABLE, 0); // no doorbell, so the registers alone count
    g.wr(SDMA(QUEUE0_RB_BASE), uint32_t(ring >> 8));
    g.wr(SDMA(QUEUE0_RB_BASE_HI), uint32_t(ring >> 40));
    g.wr(SDMA(QUEUE0_MINOR_PTR_UPDATE), 1);
    g.wr(SDMA(QUEUE0_RB_WPTR), 0);
    g.wr(SDMA(QUEUE0_RB_WPTR_HI), 0);
    v = g.rd(SDMA(QUEUE0_DOORBELL));
    g.wr(SDMA(QUEUE0_DOORBELL), SETF(v, SDMA0_QUEUE0_DOORBELL, ENABLE, 0));
    g.wr(SDMA(QUEUE0_MINOR_PTR_UPDATE), 0);
    v = g.rd(SDMA(WATCHDOG_CNTL));
    g.wr(SDMA(WATCHDOG_CNTL), SETF(v, SDMA0_WATCHDOG_CNTL, QUEUE_HANG_COUNT, 1));
    v = g.rd(SDMA(UTCL1_CNTL));
    SETF(v, SDMA0_UTCL1_CNTL, RESP_MODE, 3);
    g.wr(SDMA(UTCL1_CNTL), SETF(v, SDMA0_UTCL1_CNTL, REDO_DELAY, 9));
    v = g.rd(SDMA(UTCL1_PAGE)) & 0xff0fff;
    g.wr(SDMA(UTCL1_PAGE), v | 2u << 12 | 3u << 14 | SDMA0_UTCL1_PAGE__LLC_NOALLOC_MASK); // sdma_common.h's default policies
    v = g.rd(f32);
    g.wr(f32, v & ~uint32_t(SDMA0_F32_CNTL__HALT_MASK | SDMA0_F32_CNTL__TH1_RESET_MASK));
    g.wr(SDMA(QUEUE0_RB_CNTL), SETF(cntl, SDMA0_QUEUE0_RB_CNTL, RB_ENABLE, 1));
    v = g.rd(SDMA(QUEUE0_IB_CNTL));
    g.wr(SDMA(QUEUE0_IB_CNTL), SETF(v, SDMA0_QUEUE0_IB_CNTL, IB_ENABLE, 1));
    g.wr(SDMA(QUEUE0_RB_WPTR), sizeof write); // in bytes
    g.wr(SDMA(QUEUE0_RB_WPTR_HI), 0);
#undef SDMA
    const bool ok = wait_for([&] { return g.fresh(at + kTest) == 0xdeadbeef; }, 1000);
    printf("Copy engine %u: %s\n", i, ok ? "passed" : "FAILED");
    return ok;
}

// gfx_v11_0_update_gfx_clock_gating with soc21.c's flags for GC 11.0.3. Without it an idle card draws 150 W.
void gate_clocks(const Gpu &g) {
    const uint32_t safe = REG(GC, RLC_SAFE_MODE), over = REG(GC, RLC_CGTT_MGCG_OVERRIDE);
    const auto allow = [&](uint32_t bits) { g.wr(over, g.rd(over) & ~bits); };
    g.wr(safe, RLC_SAFE_MODE__CMD_MASK | 1u << RLC_SAFE_MODE__MESSAGE__SHIFT);
    if (!wait_reg(g, safe, RLC_SAFE_MODE__CMD_MASK, 0, 100)) printf("The RLC does not enter its safe mode\n");
    allow(RLC_CGTT_MGCG_OVERRIDE__GFXIP_CGCG_OVERRIDE_MASK | RLC_CGTT_MGCG_OVERRIDE__GFXIP_CGLS_OVERRIDE_MASK);
    uint32_t v = g.rd(REG(GC, RLC_CGCG_CGLS_CTRL));
    SETF(v, RLC_CGCG_CGLS_CTRL, CGCG_GFX_IDLE_THRESHOLD, 0x36);
    SETF(v, RLC_CGCG_CGLS_CTRL, CGLS_REP_COMPANSAT_DELAY, 0xf);
    g.wr(REG(GC, RLC_CGCG_CGLS_CTRL), v | RLC_CGCG_CGLS_CTRL__CGCG_EN_MASK | RLC_CGCG_CGLS_CTRL__CGLS_EN_MASK);
    v = g.rd(REG(GC, CP_RB_WPTR_POLL_CNTL));
    SETF(v, CP_RB_WPTR_POLL_CNTL, POLL_FREQUENCY, 0x100);
    g.wr(REG(GC, CP_RB_WPTR_POLL_CNTL), SETF(v, CP_RB_WPTR_POLL_CNTL, IDLE_POLL_COUNT, 0x90));
    const uint32_t idle = CP_INT_CNTL_RING0__CNTX_BUSY_INT_ENABLE_MASK | CP_INT_CNTL_RING0__CNTX_EMPTY_INT_ENABLE_MASK |
                          CP_INT_CNTL_RING0__CMP_BUSY_INT_ENABLE_MASK | CP_INT_CNTL_RING0__GFX_IDLE_INT_ENABLE_MASK;
    g.wr(REG(GC, CP_INT_CNTL), g.rd(REG(GC, CP_INT_CNTL)) | idle); // the same bits
    for (const uint32_t r : {REG(GC, SDMA0_RLC_CGCG_CTRL), REG(GC, SDMA1_RLC_CGCG_CTRL)})
        g.wr(r, g.rd(r) | SDMA0_RLC_CGCG_CTRL__CGCG_INT_ENABLE_MASK);
    if (!NAVI33) // soc21.c: no medium grain gating there
        allow(RLC_CGTT_MGCG_OVERRIDE__GRBM_CGTT_SCLK_OVERRIDE_MASK | RLC_CGTT_MGCG_OVERRIDE__RLC_CGTT_SCLK_OVERRIDE_MASK |
              RLC_CGTT_MGCG_OVERRIDE__GFXIP_MGCG_OVERRIDE_MASK);
    allow(RLC_CGTT_MGCG_OVERRIDE__GFXIP_REPEATER_FGCG_OVERRIDE_MASK);
    g.wr(REG(GC, CP_INT_CNTL_RING0), g.rd(REG(GC, CP_INT_CNTL_RING0)) | idle);
    g.wr(safe, RLC_SAFE_MODE__CMD_MASK);
}

std::vector<uint32_t> call(uint64_t ib, uint32_t dwords) { // in VMID 1, which can run shaders (gfx_v11_0_ring_emit_ib_gfx)
    return {PACKET3(PACKET3_INDIRECT_BUFFER, 2), uint32_t(ib), uint32_t(ib >> 32), dwords | uint32_t(WF10_VMID) << 24};
}

void add_fence(Gpu &g, std::vector<uint32_t> &p) { // the shader caches go back to memory, then the fence
    uint32_t v[WF10_PACKET_DWORDS];
    const unsigned n = wf10_release(v, WF10_CACHE_FLUSH_AND_INV_TS, 1, g.mc(kGfxWb + 128), ++g.fence);
    p.insert(p.end(), v, v + n);
}

bool run(Gpu &g, const char *what, std::vector<uint32_t> p) {
    add_fence(g, p);
    submit(g, std::move(p));
    const bool ok = wait_for([&] { return g.fresh(kGfxWb + 128) == g.fence; }, 2000);
    printf("%s: %s (fence %u, want %u)\n", what, ok ? "done" : "TIMED OUT", g.fresh(kGfxWb + 128), g.fence);
    return ok;
}

void set_sh(std::vector<uint32_t> &p, uint32_t reg, std::initializer_list<uint32_t> values) {
    p.push_back(PACKET3_COMPUTE(PACKET3_SET_SH_REG, uint32_t(values.size())));
    p.push_back(reg - PACKET3_SET_SH_REG_START);
    p.insert(p.end(), values);
}

// 64 groups of 64 threads; each thread stores 0xc0de0000 | its number. s[0:1] = output, s2 = group, v0 = thread.
constexpr uint32_t kGroups = 64, kThreads = 64;
constexpr uint32_t kStoreIds[] = { // llvm-mc -arch=amdgcn -mcpu=gfx1101 -mattr=+wavefrontsize32,-wavefrontsize64
    0x84038602,             // s_lshl_b32 s3, s2, 6
    0x360000ff, 0x000003ff, // v_and_b32_e32 v0, 0x3ff, v0: GFX11 packs the three thread numbers into v0
    0x4a020003,             // v_add_nc_u32_e32 v1, s3, v0
    0x380402ff, 0xc0de0000, // v_or_b32_e32 v2, 0xc0de0000, v1
    0x30060282,             // v_lshlrev_b32_e32 v3, 2, v1
    0xd7006a04, 0x00020600, // v_add_co_u32 v4, vcc_lo, s0, v3
    0x7e0c0201,             // v_mov_b32_e32 v6, s1
    0x400a0c80,             // v_add_co_ci_u32_e32 v5, vcc_lo, 0, v6, vcc_lo
    0xdc6a0000, 0x007c0204, // global_store_b32 v[4:5], v2, off
    0xbc7c0000,             // s_waitcnt_vscnt null, 0x0
    0xbfb00000,             // s_endpgm
};

// The shader waves still on the card (gfx_v11_0_read_wave_data).
void print_waves(const Gpu &g) {
    const auto wave = [&](uint32_t w, uint32_t reg) {
        g.wr(REG(GC, SQ_IND_INDEX), w | reg << SQ_IND_INDEX__INDEX__SHIFT);
        return g.rd(REG(GC, SQ_IND_DATA));
    };
    unsigned found = 0;
    for (uint32_t se = 0; se < 3; ++se)
        for (uint32_t sa = 0; sa < 2; ++sa)
            for (uint32_t inst = 0; inst < 24; ++inst) { // WGP << 2 | SIMD
                g.wr(REG(GC, GRBM_GFX_INDEX), se << 16 | sa << 8 | inst);
                for (uint32_t w = 0; w < 16; ++w) {
                    const uint32_t status = wave(w, ixSQ_WAVE_STATUS);
                    if (status == ~0u || !(status & SQ_WAVE_STATUS__VALID_MASK) || found++ >= 8) continue;
                    printf("  wave SE%u SA%u WGP%u SIMD%u #%u: status 0x%08x pc 0x%x%08x trapsts 0x%08x ib_sts 0x%08x\n", se, sa,
                           inst >> 2, inst & 3, w, status, wave(w, ixSQ_WAVE_PC_HI), wave(w, ixSQ_WAVE_PC_LO),
                           wave(w, ixSQ_WAVE_TRAPSTS), wave(w, ixSQ_WAVE_IB_STS));
                }
            }
    g.wr(REG(GC, GRBM_GFX_INDEX), 0xe0000000);
    printf("  %u waves on the card\n", found);
}

// The shader writes to VRAM offset `at`, which may lie past what the CPU's BAR shows.
bool shader_test(Gpu &g, uint64_t at) {
    g.copy(kShader, kStoreIds, sizeof kStoreIds);
    g.fill(kShader + sizeof kStoreIds, 256, 0xbf9f0000); // s_code_end: the prefetcher reads past the end
    if (at + kGroups * kThreads * 4 <= g.bus.vramSize) g.fill(at, kGroups * kThreads * 4, 0xdeadbeef);
    const uint64_t code = g.mc(kShader) >> 8, out = g.mc(at);
    uint32_t sync[WF10_PACKET_DWORDS];
    std::vector<uint32_t> p(sync, sync + wf10_acquire(sync, 1));
    set_sh(p, REG(GC, COMPUTE_START_X), {0, 0, 0});
    set_sh(p, REG(GC, COMPUTE_NUM_THREAD_X), {kThreads, 1, 1});
    set_sh(p, REG(GC, COMPUTE_PGM_LO), {uint32_t(code), uint32_t(code >> 32)});
    set_sh(p, REG(GC, COMPUTE_PGM_RSRC1),
           {FIELD(COMPUTE_PGM_RSRC1, FLOAT_MODE, 0xc0) | FIELD(COMPUTE_PGM_RSRC1, DX10_CLAMP, 1) |
                FIELD(COMPUTE_PGM_RSRC1, IEEE_MODE, 1) | FIELD(COMPUTE_PGM_RSRC1, MEM_ORDERED, 1), // the fewest VGPRs: 8 or more
            FIELD(COMPUTE_PGM_RSRC2, USER_SGPR, 2) | FIELD(COMPUTE_PGM_RSRC2, TGID_X_EN, 1)});
    set_sh(p, REG(GC, COMPUTE_PGM_RSRC3), {0});
    set_sh(p, REG(GC, COMPUTE_RESOURCE_LIMITS), {0});
    set_sh(p, REG(GC, COMPUTE_STATIC_THREAD_MGMT_SE0), {~0u, ~0u});
    set_sh(p, REG(GC, COMPUTE_TMPRING_SIZE), {0});
    set_sh(p, REG(GC, COMPUTE_STATIC_THREAD_MGMT_SE2), {~0u, ~0u});
    set_sh(p, REG(GC, COMPUTE_USER_DATA_0), {uint32_t(out), uint32_t(out >> 32)});
    p.insert(p.end(), {uint32_t(PACKET3_COMPUTE(PACKET3_DISPATCH_DIRECT, 3)), kGroups, 1, 1,
                       FIELD(COMPUTE_DISPATCH_INITIATOR, COMPUTE_SHADER_EN, 1) |
                           FIELD(COMPUTE_DISPATCH_INITIATOR, FORCE_START_AT_000, 1) |
                           FIELD(COMPUTE_DISPATCH_INITIATOR, ORDER_MODE, 1) |
                           FIELD(COMPUTE_DISPATCH_INITIATOR, CS_W32_EN, 1),
                       PACKET3(PACKET3_EVENT_WRITE, 0), 7u | 4u << 8}); // CS_PARTIAL_FLUSH
    g.copy(kIb, p.data(), p.size() * 4);
    const bool finished = run(g, "Compute shader", call(g.mc(kIb), uint32_t(p.size())));
    if (!finished) print_waves(g);
    unsigned wrong = 0;
    barrier();
    for (uint32_t i = 0; i < kGroups * kThreads; ++i) {
        const uint32_t v = g.vr(at + i * 4), want = 0xc0de0000 | i;
        if (v != want && wrong++ < 4) printf("  word %u is 0x%08x, want 0x%08x\n", i, v, want);
    }
    printf("Compute shader: %u of %u words right at VRAM offset 0x%llx\n", kGroups * kThreads - wrong, kGroups * kThreads,
           (unsigned long long)at);
    return finished && !wrong;
}

bool start_and_test(Gpu &g, const char *fwDir, const Gfx10Vbios &vbios, const Gfx10Power &power, bool &gfx) {
    Firmware fw;
    if (!load_firmware(fwDir, fw)) return false;
    if (g.bus.vramSize < kWorkEnd) {
        printf("The VRAM BAR is too small (%llu MiB)\n", (unsigned long long)g.bus.vramSize >> 20);
        return false;
    }
    if (!open_gpu(g, false)) return false;
    // Linux resets the card here (soc21_need_reset_on_init): a second start on a running PSP is not defined.
    if (g.psp_runs()) {
        printf("The PSP already runs: reset the card and post it first\n");
        return false;
    }
    if (!start_mmhub(g) || !train_memory(g, vbios) || !start_psp_os(g, fw) || !create_psp_ring(g) || !load_all_firmware(g, fw) ||
        !start_power(g, power))
        return false;
    gfx = true;
    if (!wait_autoload(g)) return false;
    set_rs64_starts(g, fw);
    if (!start_gfxhub(g)) return false;
    set_constants(g);
    start_ring(g);
    const uint32_t scratch = REG(GC, SCRATCH_REG0); // gfx_v11_0_ring_test_ring
    g.wr(scratch, 0xcafedead);
    submit(g, {PACKET3(PACKET3_SET_UCONFIG_REG, 1), scratch - PACKET3_SET_UCONFIG_REG_START, 0xdeadbeef});
    const bool ring = wait_reg(g, scratch, ~0u, 0xdeadbeef, 1000);
    printf("Ring test: %s (SCRATCH_REG0 0x%08x)\n", ring ? "passed" : "FAILED", g.rd(scratch));
    // The second output is near the end of the clients' memory: it shows that the page table reaches all of it.
    if (!ring || !run(g, "Fence test", {}) || !shader_test(g, kShaderOut) || !shader_test(g, g.tmr() - 64 * kMiB)) return false;
    if (!start_sdma(g, 0) || !start_sdma(g, 1)) return false;
    gate_clocks(g);
    return shader_test(g, kShaderOut); // the clock comes back for work
}

uint32_t client_submit(void *cookie, uint64_t ib, uint32_t dwords) {
    Gpu &g = *static_cast<Gpu *>(cookie);
    std::vector<uint32_t> p = call(ib, dwords);
    add_fence(g, p);
    submit(g, std::move(p));
    return g.fence;
}
bool client_wait(void *cookie, uint32_t fence) {
    const Gpu &g = *static_cast<Gpu *>(cookie);
    const bool ok = wait_for([&] { return int32_t(g.fresh(kGfxWb + 128) - fence) >= 0; }, 2000);
    if (!ok) print_waves(g), print_state(g, true);
    return ok;
}

} // namespace

uint32_t gfx11_memsize(const Bus &bus) { return bus.rd(bus.cookie, kConfigMemsize); }

bool gfx11_wait_boot(const Bus &bus) { // amdgpu_discovery_read_binary_from_mem
    return wait_reg(Card(bus), kBootStatus, 0x80000000, 0x80000000, 2000);
}

int gfx11_status(const Bus &bus) {
    const CardLock lock;
    Gpu g(bus);
    if (!open_gpu(g, true)) return 1;
    // The PSP's OS runs only after a start, which goes on to load the graphics engine.
    print_state(g, g.psp_runs());
    return 0;
}

int gfx11_firmware_check(const char *fwDir) {
    Firmware fw;
    if (!load_firmware(fwDir, fw)) return 1;
    uint64_t total = 0;
    const auto show = [&](const Image &i) {
        printf("  %-24s type 0x%-8x %7zu bytes\n", i.name.c_str(), i.type, i.data.size());
        total += (i.data.size() + 0xfff) & ~0xfffull;
    };
    for (const Image &i : fw.boot) show(i);
    show(fw.toc);
    show(fw.smu);
    for (const Image &i : fw.ip) show(i);
    printf("%llu KiB of images\n", (unsigned long long)total >> 10);
    return 0;
}

int gfx11_ring_test(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const Gfx10Power &power) {
    Gpu g(bus);
    bool gfx = false;
    const bool ok = start_and_test(g, fwDir, vbios, power, gfx);
    if (g.memBytes) {
        printf("State after the %s:\n", ok ? "tests" : "failure");
        print_state(g, gfx);
    }
    printf("\n===== Results =====\nRESULT: %s\n", ok ? "the ring, fence and compute shader tests passed" : "FAILED");
    return ok ? 0 : 1;
}

bool gfx11_started(const Bus &bus) {
    Gpu g(bus);
    return open_gpu(g, false) && g.psp_runs();
}

int gfx11_reset(const Bus &bus, const std::function<bool()> &restore) {
    Gpu g(bus);
    if (!open_gpu(g, false)) return 1;
    if (!g.psp_runs()) return printf("The PSP does not run: no reset needed\n"), 0;
#if NAVI33 // smu_v13_0_mode1_reset: a message like any other. No answer may come once the SMU itself resets.
    const uint32_t response = REG(MP1, MP1_SMN_C2PMSG_90);
    g.wr(response, 0);
    g.wr(REG(MP1, MP1_SMN_C2PMSG_82), 0);
    g.wr(REG(MP1, MP1_SMN_C2PMSG_66), PPSMC_MSG_Mode1Reset);
#else // smu_v13_0_0_mode1_reset: 13.0.10 takes it through the SMU's debug mailbox
    const uint32_t response = REG(MP1, MP1_SMN_C2PMSG_54);
    g.wr(response, 0);
    g.wr(REG(MP1, MP1_SMN_C2PMSG_53), 0);
    g.wr(REG(MP1, MP1_SMN_C2PMSG_75), 2); // DEBUGSMC_MSG_Mode1Reset, smu_v13_0_0_ppt.c
#endif
    const bool answered = wait_for([&] { return g.rd(response) != 0; }, 1000);
    const uint32_t v = g.rd(response);
    sleep_us(500000); // SMU13_MODE1_RESET_WAIT_TIME_IN_MS
    const bool ok = answered && (v == PPSMC_Result_OK || v == 0xffffffff);
    printf("Mode 1 reset: %s (response 0x%x).%s\n", ok ? "sent" : "NOT TAKEN", v,
           restore ? "" : " The card's PCI configuration is lost now: scan its bus again");
    if (!ok || !restore) return ok ? 0 : 1;
    if (!restore()) return printf("The card did not get its PCI configuration back\n"), 1;
    if (!OWN gfx11_wait_boot(bus)) return printf("The card's own boot firmware did not finish after the reset\n"), 1;
    if (g.psp_runs()) return printf("The PSP still runs after the reset\n"), 1;
    printf("The card is as after power-on\n");
    return 0;
}

int gfx11_init(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const Gfx10Power &power, Handoff &out) {
    Gpu g(bus);
    bool gfx = false;
    if (!start_and_test(g, fwDir, vbios, power, gfx)) {
        if (g.memBytes) print_state(g, gfx);
        return 1;
    }
    const uint64_t clientEnd = std::min(bus.vramSize, g.tmr()); // this high the firmware's own memory at the top is far
    // The kernel also hands out what lies above the BAR, so it must not hear of the PSP's memory there. Nothing stops a
    // shader from writing over the graphics engine's firmware in it, and the next occlusion query then hung an RX 7600.
    const uint64_t vram = bus.vramSize < g.memBytes ? g.tmr() : g.memBytes;
    out = {kGfxRing, kRingBytes / 4, g.wptr, kGfxWb + 128, g.fence, g.fbMc, kWorkEnd, clientEnd - kWorkEnd,
           NAVI33 ? WF_HANDOFF_NAVI33 : 11, REG(GC, CP_RB0_RPTR), REG(GC, CP_RB0_WPTR), REG(NBIO, BIF_BX_PF0_HDP_MEM_COHERENCY_FLUSH_CNTL),
           0, vram >> 20};
    return 0;
}

// Sources: gfx_v11_0.c (get_cu_info, setup_rb, get_tcc_info), nbio_v4_3.c, and the VBIOS.
bool gfx11_write_card(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const char *path) {
    Gpu g(bus);
    if (!open_gpu(g, false)) return false;
    const uint32_t se = g.gc[0], wgps = g.gc[1] + g.gc[2], rbPerSe = g.gc[3], sa = g.gc[16];
    if (!se || se > 4 || !sa || sa > 2 || !g.caches[6] || !wgps || wgps > 16 || !rbPerSe || rbPerSe % sa || rbPerSe * se >= 32) {
        printf("The IP discovery table doesn't describe the graphics engine\n");
        return false;
    }
    FILE *f = fopen(path, "w");
    if (!f) return perror(path), false;
    const uint32_t strap = g.rd(REG(NBIO, RCC_STRAP0_RCC_DEV0_EPF0_STRAP0));
    write_card_head(f, g, g_ip[GC].major, g_ip[GC].minor, g_ip[GC].rev,
                    uint32_t(strap & RCC_STRAP0_RCC_DEV0_EPF0_STRAP0__STRAP_ATI_REV_ID_DEV0_F0_MASK) >>
                        RCC_STRAP0_RCC_DEV0_EPF0_STRAP0__STRAP_ATI_REV_ID_DEV0_F0__SHIFT,
                    g.rd(REG(GC, GB_ADDR_CONFIG)), g.gc);
    const char *const caches[] = {"tcp_l1_kib", "num_sqc_per_wgp", "sqc_inst_kib", "sqc_data_kib", "gl1c_per_sa", "gl1c_kib", "gl2c_kib"};
    for (unsigned i = 0; i < 7; ++i) fprintf(f, "%s %u\n", caches[i], g.caches[i]);
    fprintf(f, "l3_mib %llu\n", (unsigned long long)g.mall >> 20);
    const uint32_t saOff = ((g.rd(REG(GC, CC_GC_SA_UNIT_DISABLE)) | g.rd(REG(GC, GC_USER_SA_UNIT_DISABLE))) &
                            CC_GC_SA_UNIT_DISABLE__SA_DISABLE_MASK) >> CC_GC_SA_UNIT_DISABLE__SA_DISABLE__SHIFT;
    const uint32_t rbOff = ((g.rd(REG(GC, CC_RB_BACKEND_DISABLE)) | g.rd(REG(GC, GC_USER_RB_BACKEND_DISABLE))) &
                            CC_RB_BACKEND_DISABLE__BACKEND_DISABLE_MASK) >> CC_RB_BACKEND_DISABLE__BACKEND_DISABLE__SHIFT;
    uint32_t rbs = 0;
    for (uint32_t i = 0; i < se * sa; ++i) {
        if (saOff >> i & 1) {
            fprintf(f, "wgps %u %u 0x0\n", i / sa, i % sa);
            continue;
        }
        g.wr(REG(GC, GRBM_GFX_INDEX), 1u << 30 | i / sa << 16 | i % sa << 8); // one array, all of its instances
        const uint32_t off = (g.rd(REG(GC, CC_GC_SHADER_ARRAY_CONFIG)) | g.rd(REG(GC, GC_USER_SHADER_ARRAY_CONFIG))) &
                             CC_GC_SHADER_ARRAY_CONFIG__INACTIVE_WGPS_MASK;
        fprintf(f, "wgps %u %u 0x%x\n", i / sa, i % sa,
                ~(off >> CC_GC_SHADER_ARRAY_CONFIG__INACTIVE_WGPS__SHIFT) & ((1u << wgps) - 1));
        rbs |= ((1u << rbPerSe / sa) - 1) << i * (rbPerSe / sa);
    }
    g.wr(REG(GC, GRBM_GFX_INDEX), 0xe0000000);
    fprintf(f, "rb_mask 0x%x\n", rbs & ~rbOff);
    const uint32_t tcc = g.rd(REG(GC, CGTS_TCC_DISABLE)) | g.rd(REG(GC, CGTS_USER_TCC_DISABLE));
    fprintf(f, "tcc_disabled 0x%x\n", uint32_t((tcc & CGTS_TCC_DISABLE__TCC_DISABLE_MASK) >> CGTS_TCC_DISABLE__TCC_DISABLE__SHIFT |
                                          (tcc & CGTS_TCC_DISABLE__HI_TCC_DISABLE_MASK) >> CGTS_TCC_DISABLE__HI_TCC_DISABLE__SHIFT << 16));
    const bool ok = write_card_tail(f, vbios, std::string(fwDir) + "/" GC_FILE(""));
    printf("The card's description %s %s\n", ok ? "is in" : "could not be written to", path);
    return ok;
}

int gfx11_modeset(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const ModeRequest &want, wf_display *follow) {
    return modeset(bus, fwDir, vbios, false, want, follow);
}
int gfx11_display_port(const Bus &bus, const Gfx10Vbios &vbios) { return display_port(bus, vbios); }
bool gfx11_sound_connected(const Bus &bus, bool &dp) { return sound_connected(bus, dp); }
bool gfx11_screen(const Bus &bus, const Gfx10Vbios &vbios, Gfx10Screen &out) { return screen(bus, vbios, out); }
uint32_t gfx11_monitor_id(const Bus &bus, const Gfx10Vbios &vbios) { return monitor_id(bus, vbios); }
std::unique_ptr<displays::Heads> gfx11_heads(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, Fill fill) { return open_heads(bus, fwDir, vbios, std::move(fill)); }
void gfx11_flush(const Bus &bus) { Gpu(bus).flush(); }
const ScreenCalls kGfx11ScreenCalls = {screen_frame, screen_flip, screen_flip_pending, screen_cursor, screen_plugged};
int gfx11_display_watch(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const DisplayHost &host, unsigned rounds) {
    return display_watch(bus, fwDir, vbios, host, rounds);
}
int gfx11_display_status(const Bus &bus) { return display_status(bus); }
int gfx11_display_edid(const Bus &bus, const Gfx10Vbios &vbios) { return display_edid(bus, vbios); }

bool gfx11_load(const Bus &bus, int &percent, int &celsius) {
    const CardLock lock;
    Gpu g(bus);
    SmuMetricsExternal_t e;
    if (!open_gpu(g, false) || !g.psp_runs() || !read_metrics(g, e)) return false;
    percent = e.SmuMetrics.AverageGfxActivity, celsius = e.SmuMetrics.AvgTemperature[TEMP_EDGE];
    return true;
}

int gfx11_clocks(const Bus &bus, int sclkMHz, int mclkMHz, int profile) {
    const CardLock lock;
    Gpu g(bus);
    uint64_t on = 0;
    if (!open_gpu(g, false)) return 1;
    if (!g.psp_runs() || !smu_features(g, on)) return printf("The card is not started: run gfx-test or gfx-init\n"), 1;
    printf("SMU features 0x%llx\n", (unsigned long long)on);
    if (profile >= 0 && (profile == WORKLOAD_PPLIB_CUSTOM_BIT ||
                         !smu_call(g, "set the workload profile", PPSMC_MSG_SetWorkloadMask, 1u << profile)))
        return printf("%s doesn't take this profile\n", kChip), 1;
    if (sclkMHz >= 0) {
        uint32_t lo = 0, hi = 0;
        const uint32_t clk = uint32_t(PPCLK_GFXCLK) << 16;
        if (!smu_call(g, "lowest engine clock", PPSMC_MSG_GetMinDpmFreq, clk, &lo) ||
            !smu_call(g, "highest engine clock", PPSMC_MSG_GetMaxDpmFreq, clk, &hi))
            return 1;
        const uint32_t floor = lo;
        if (sclkMHz) lo = hi = std::clamp(uint32_t(sclkMHz), lo, hi);
        if (!smu_call(g, "set lowest", PPSMC_MSG_SetSoftMinByFreq, clk | floor) ||
            !smu_call(g, "set highest", PPSMC_MSG_SetSoftMaxByFreq, clk | hi) ||
            !smu_call(g, "set lowest", PPSMC_MSG_SetSoftMinByFreq, clk | lo))
            return 1;
        printf("The engine clock may be %u to %u MHz\n", lo, hi);
        sleep_us(100000);
    }
    if (mclkMHz >= 0 && !memory_floor(g, uint32_t(mclkMHz))) return 1;
    return print_metrics(g) ? 0 : 1;
}

std::unique_ptr<VideoBlock> gfx11_video(const Bus &bus, const char *fwDir) {
    auto v = std::make_unique<Vcn>(bus);
    if (!v->start(fwDir)) v.reset();
    return v;
}

int gfx11_run_kernel(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const char *path, const char *check) {
    Gpu g(bus);
    bool gfx = false;
    if (!start_and_test(g, fwDir, vbios, {}, gfx)) return 1;
    Bus client{};
    client.cookie = &g;
    client.vram = bus.vram;
    client.vramSize = bus.vramSize;
    client.submit = client_submit;
    client.wait = client_wait;
    client.fbMc = g.fbMc;
    client.area = kWorkEnd;
    client.gfx10 = client.gfx11 = true, client.navi33 = NAVI33;
    return gfx_client_run_kernel(client, path, check);
}

#if NAVI33
} // namespace navi33
#endif
} // namespace windfall::amdgpu

// SPDX-License-Identifier: MIT
/*
 * GFX9 bring-up for windfall-amdgpu (Vega 10: RX Vega 56 and 64).
 *
 * The sequence follows Linux amdgpu at v6.18 (MIT, Copyright Advanced Micro Devices, Inc.): soc15.c and nbio_v6_1.c
 * (bus interface), gmc_v9_0.c, gfxhub_v1_0.c, mmhub_v1_0.c, umc_v6_0.c and hdp_v4_0.c (memory hubs), psp_v3_1.c and
 * amdgpu_psp.c (PSP bootloader, ring and firmware loading), amdgpu_ucode.h (firmware headers), amdgpu_cgs.c (which SMU
 * firmware), df_v1_7.c (data fabric) and gfx_v9_0.c (golden settings, RLC, cp_gfx_resume). Register offsets and fields,
 * the PSP interface, the packet encodings and the clear state come from Linux's own MIT headers, downloaded by
 * pm/fetch.sh.
 *
 * Differences from Linux:
 *  - Firmware images, the PSP ring, the GFX ring, fences and page tables are in VRAM; bus mastering stays off.
 *  - No page table entry is left invalid: an access through one stalled a copy engine until the next power cycle, with
 *    retries off and a default page set, as Linux has them. Whether the graphics engine would go on is not known. Every
 *    entry not in use, on every level, leads to one page of VRAM (kGuard).
 *  - The GFX ring runs on CP_RB0 without a doorbell or KIQ. The MECs run without a queue: with them halted, the ring's
 *    first packets never finish.
 *  - A start that fails halts the command processor and tells power management to hold the lowest clock: a card with a
 *    hung command processor drew 150 W, because it counts as busy and gets the highest clock.
 *  - The data fabric's clock gating is set before power management starts; later its registers read as all ones.
 *  - No interrupts, and no other clock gating yet. A register that reads as all ones is never written back.
 *
 * Vega 10 has no IP discovery table: the register bases are those of vega10_ip_offset.h.
 */
#include "gfx9.hpp"
#include "pm/vega10_pm.h"
#include "sha256.hpp"
#include "soc15.hpp"

#include <algorithm>
#include <cstddef>
#include <initializer_list>
#include <map>
#include <string>
#include <vector>

#define __maybe_unused __attribute__((unused))
#include "vega10_ip_offset.h"
#include "asic_reg/athub/athub_1_0_offset.h"
#include "asic_reg/df/df_1_7_default.h"
#include "asic_reg/df/df_1_7_offset.h"
#include "asic_reg/df/df_1_7_sh_mask.h"
#include "asic_reg/gc/gc_9_0_default.h"
#include "asic_reg/gc/gc_9_0_offset.h"
#include "asic_reg/gc/gc_9_0_sh_mask.h"
#include "asic_reg/hdp/hdp_4_0_offset.h"
#include "asic_reg/hdp/hdp_4_0_sh_mask.h"
#include "asic_reg/mp/mp_9_0_offset.h"
#include "asic_reg/nbio/nbio_6_1_offset.h"
#include "asic_reg/nbio/nbio_6_1_smn.h"
#include "asic_reg/oss/osssys_4_0_sh_mask.h"
#include "amdgpu/soc15d.h"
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
#include "amdgpu/clearstate_gfx9.h"

// From dce_12_0 and nbio_6_1's offset.h and sh_mask.h, 23 MB for these few
#define mmVGA_RENDER_CONTROL 0x0000
#define mmVGA_RENDER_CONTROL_BASE_IDX 1
#define mmVGA_HDP_CONTROL 0x000a
#define mmVGA_HDP_CONTROL_BASE_IDX 1
#define VGA_RENDER_CONTROL__VGA_VSTATUS_CNTL_MASK 0x00030000
#define VGA_HDP_CONTROL__VGA_MEMORY_DISABLE_MASK 0x00000010
#define PCIE_CONFIG_CNTL__CI_SWUS_MAX_READ_REQUEST_SIZE_MODE_MASK 0x08000000
#define PCIE_CONFIG_CNTL__CI_SWUS_MAX_READ_REQUEST_SIZE_PRIV_MASK 0x30000000
#define PCIE_CONFIG_CNTL__CI_SWUS_MAX_READ_REQUEST_SIZE_PRIV__SHIFT 0x1c
#define PCIE_CI_CNTL__CI_SLV_ORDERING_DIS_MASK 0x00000100
#define RCC_PF_0_0_RCC_DOORBELL_APER_EN__BIF_DOORBELL_APER_EN_MASK 0x00000001
#define BIF_SDMA0_DOORBELL_RANGE__SIZE_MASK 0x001f0000

namespace windfall::amdgpu {
namespace {

static_assert(sizeof(psp_gfx_cmd_resp) == 1024 && sizeof(psp_gfx_rb_frame) == 64);

// ---------------------------------------------------------------------------
// VRAM layout: 128 MiB up, as on the Navi cards. A BAR of 256 MiB shows all of it.
// ---------------------------------------------------------------------------
constexpr uint64_t kPspBuf = 128 * kMiB; // 1 MiB, 1 MiB aligned: images for the PSP's bootloader
constexpr uint64_t kPspRing = 129 * kMiB, kPspCmd = kPspRing + 0x1000, kPspFence = kPspRing + 0x2000;
constexpr uint64_t kGartTable = 130 * kMiB; // 512 MiB of GART: 131072 entries of 8 bytes
constexpr uint64_t kGartBytes = 512 * kMiB, kGartTableBytes = kGartBytes / 4096 * 8;
constexpr uint64_t kPmTables = 131 * kMiB, kPmTableBytes = kMiB; // power management's
constexpr uint64_t kVmTable = 132 * kMiB, kVmTableEnd = 134 * kMiB;
constexpr uint64_t kGuard = 134 * kMiB; // 2 MiB: where every address without memory leads
constexpr uint64_t kImages = 136 * kMiB, kImagesEnd = 160 * kMiB;
constexpr uint64_t kGfxRing = 160 * kMiB;
constexpr uint32_t kRingBytes = 64u << 10;
constexpr uint64_t kGfxWb = kGfxRing + kRingBytes; // +0 read pointer, +64 write pointer, +128 fence
constexpr uint64_t kCsb = kGfxWb + 0x1000;
constexpr uint64_t kShader = kCsb + 0x4000, kShaderOut = kShader + 0x1000;
constexpr uint64_t kIb = kShaderOut + 0x8000;
constexpr uint64_t kTmr = 192 * kMiB, kTmrBytes = 4 * kMiB; // the PSP's own memory: PSP_TMR_SIZE
constexpr uint64_t kWorkEnd = 224 * kMiB;
static_assert(kPmTableBytes >= VEGA10_PM_TABLE_BYTES && kGuard % kHugePage == 0);
static_assert(kPspBuf + kMiB <= kPspRing && kPspFence < kGartTable && kGartTable + kGartTableBytes <= kPmTables &&
              kPmTables + kPmTableBytes <= kVmTable && kVmTableEnd <= kGuard && kGuard + kHugePage <= kImages &&
              kImagesEnd <= kGfxRing && kIb + 0x1000 <= kTmr && kTmr + kTmrBytes <= kWorkEnd);

constexpr uint32_t kPspRingBytes = 0x1000;
constexpr uint32_t kMtypeUc = 3;     // vega10_enum.h MTYPE_UC
constexpr uint32_t kPosted = 0x200;  // ATOM_S7_ASIC_INIT_COMPLETE_MASK
constexpr uint32_t kVmids = 16, kEngines = 4; // shader engines, with one array each
constexpr uint32_t kGone = 0xffffffff;

// ---------------------------------------------------------------------------
// Registers
// ---------------------------------------------------------------------------
enum Ip { GC, MMHUB, HDP, NBIO, MP0, MP1, DF, ATHUB, DCE, kIps };
#define BASES(ip) {ip##_BASE__INST0_SEG0, ip##_BASE__INST0_SEG1, ip##_BASE__INST0_SEG2, ip##_BASE__INST0_SEG3, ip##_BASE__INST0_SEG4}
constexpr uint32_t kBase[kIps][5] = {
    BASES(GC), BASES(MMHUB), BASES(HDP), BASES(NBIO), BASES(MP0),
    BASES(MP0), // MP1_BASE is this too; the header's MP1_BASE__INST0_SEG0 is something else
    BASES(DF), BASES(ATHUB), BASES(DCE),
};
#undef BASES
#define REG(ip, name) (kBase[ip][mm##name##_BASE_IDX] + mm##name)
#define FIELD(reg, field, value) (uint32_t(uint32_t(value) << reg##__##field##__SHIFT) & uint32_t(reg##__##field##_MASK))
#define SETF(v, reg, field, value) (v = (v & ~uint32_t(reg##__##field##_MASK)) | FIELD(reg, field, value))

// Both memory hubs have the same registers and fields, at other places. Linux's two headers give them the same names, so
// the second one is included after the first one's numbers are taken.
struct Hub {
    const char *name;
    uint32_t fbBase, fbOffset, agpBase, agpBottom, agpTop, systemLow, systemHigh, systemDefault, l1;
    uint32_t l2, l2Invalidate, l2Three, l2Four, faultControl, faultControl2, faultStatus, faultAddress, faultDefault, identity;
    uint32_t context, tableBase, tableStart, tableEnd;                 // VMID 0's; one, two, two and two on for the next
    uint32_t semaphore, request, acknowledge, range;                   // engine 0's; one and two on
    uint32_t threeDefault, fourDefault;
};
#define HUB(ip)                                                                                                        \
    {#ip, REG(ip, MC_VM_FB_LOCATION_BASE), REG(ip, MC_VM_FB_OFFSET), REG(ip, MC_VM_AGP_BASE), REG(ip, MC_VM_AGP_BOT),   \
     REG(ip, MC_VM_AGP_TOP), REG(ip, MC_VM_SYSTEM_APERTURE_LOW_ADDR), REG(ip, MC_VM_SYSTEM_APERTURE_HIGH_ADDR),         \
     REG(ip, MC_VM_SYSTEM_APERTURE_DEFAULT_ADDR_LSB), REG(ip, MC_VM_MX_L1_TLB_CNTL), REG(ip, VM_L2_CNTL),               \
     REG(ip, VM_L2_CNTL2), REG(ip, VM_L2_CNTL3), REG(ip, VM_L2_CNTL4), REG(ip, VM_L2_PROTECTION_FAULT_CNTL),            \
     REG(ip, VM_L2_PROTECTION_FAULT_CNTL2), REG(ip, VM_L2_PROTECTION_FAULT_STATUS),                                    \
     REG(ip, VM_L2_PROTECTION_FAULT_ADDR_LO32), REG(ip, VM_L2_PROTECTION_FAULT_DEFAULT_ADDR_LO32),                     \
     REG(ip, VM_L2_CONTEXT1_IDENTITY_APERTURE_LOW_ADDR_LO32), REG(ip, VM_CONTEXT0_CNTL),                               \
     REG(ip, VM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32), REG(ip, VM_CONTEXT0_PAGE_TABLE_START_ADDR_LO32),                  \
     REG(ip, VM_CONTEXT0_PAGE_TABLE_END_ADDR_LO32), REG(ip, VM_INVALIDATE_ENG0_SEM), REG(ip, VM_INVALIDATE_ENG0_REQ),  \
     REG(ip, VM_INVALIDATE_ENG0_ACK), REG(ip, VM_INVALIDATE_ENG0_ADDR_RANGE_LO32), mmVM_L2_CNTL3_DEFAULT,              \
     mmVM_L2_CNTL4_DEFAULT}
// What the code below relies on: how far apart the contexts and engines are, and where the fields it sets lie.
#define HUB_SHAPE                                                                                                      \
    {mmVM_CONTEXT1_CNTL - mmVM_CONTEXT0_CNTL, mmVM_CONTEXT1_PAGE_TABLE_BASE_ADDR_LO32 - mmVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32, \
     mmVM_CONTEXT1_PAGE_TABLE_START_ADDR_LO32 - mmVM_CONTEXT0_PAGE_TABLE_START_ADDR_LO32,                              \
     mmVM_CONTEXT1_PAGE_TABLE_END_ADDR_LO32 - mmVM_CONTEXT0_PAGE_TABLE_END_ADDR_LO32,                                  \
     mmVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_HI32 - mmVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32,                                \
     mmVM_INVALIDATE_ENG1_SEM - mmVM_INVALIDATE_ENG0_SEM, mmVM_INVALIDATE_ENG1_REQ - mmVM_INVALIDATE_ENG0_REQ,         \
     mmVM_INVALIDATE_ENG1_ACK - mmVM_INVALIDATE_ENG0_ACK,                                                              \
     mmVM_INVALIDATE_ENG1_ADDR_RANGE_LO32 - mmVM_INVALIDATE_ENG0_ADDR_RANGE_LO32,                                      \
     mmVM_L2_CONTEXT_IDENTITY_PHYSICAL_OFFSET_HI32 - mmVM_L2_CONTEXT1_IDENTITY_APERTURE_LOW_ADDR_LO32,                 \
     mmMC_VM_SYSTEM_APERTURE_DEFAULT_ADDR_MSB - mmMC_VM_SYSTEM_APERTURE_DEFAULT_ADDR_LSB,                              \
     mmVM_L2_PROTECTION_FAULT_DEFAULT_ADDR_HI32 - mmVM_L2_PROTECTION_FAULT_DEFAULT_ADDR_LO32,                          \
     MC_VM_FB_LOCATION_BASE__FB_BASE_MASK, MC_VM_MX_L1_TLB_CNTL__ENABLE_L1_TLB_MASK, MC_VM_MX_L1_TLB_CNTL__SYSTEM_ACCESS_MODE_MASK, \
     MC_VM_MX_L1_TLB_CNTL__SYSTEM_APERTURE_UNMAPPED_ACCESS_MASK, MC_VM_MX_L1_TLB_CNTL__ENABLE_ADVANCED_DRIVER_MODEL_MASK, \
     MC_VM_MX_L1_TLB_CNTL__MTYPE_MASK, MC_VM_MX_L1_TLB_CNTL__ATC_EN_MASK, VM_L2_CNTL__ENABLE_L2_CACHE_MASK,            \
     VM_L2_CNTL__ENABLE_L2_FRAGMENT_PROCESSING_MASK, VM_L2_CNTL__ENABLE_DEFAULT_PAGE_OUT_TO_SYSTEM_MEMORY_MASK,        \
     VM_L2_CNTL__L2_PDE0_CACHE_TAG_GENERATION_MODE_MASK, VM_L2_CNTL__PDE_FAULT_CLASSIFICATION_MASK,                    \
     VM_L2_CNTL__CONTEXT1_IDENTITY_ACCESS_MODE_MASK, VM_L2_CNTL__IDENTITY_MODE_FRAGMENT_SIZE_MASK,                     \
     VM_L2_CNTL2__INVALIDATE_ALL_L1_TLBS_MASK, VM_L2_CNTL2__INVALIDATE_L2_CACHE_MASK, VM_L2_CNTL3__BANK_SELECT_MASK,   \
     VM_L2_CNTL3__L2_CACHE_BIGK_FRAGMENT_SIZE_MASK, VM_L2_CNTL4__VMC_TAP_PDE_REQUEST_PHYSICAL_MASK,                    \
     VM_L2_CNTL4__VMC_TAP_PTE_REQUEST_PHYSICAL_MASK, VM_CONTEXT0_CNTL__ENABLE_CONTEXT_MASK,                            \
     VM_CONTEXT0_CNTL__PAGE_TABLE_DEPTH_MASK, VM_CONTEXT0_CNTL__PAGE_TABLE_BLOCK_SIZE_MASK,                            \
     VM_CONTEXT0_CNTL__RETRY_PERMISSION_OR_INVALID_PAGE_FAULT_MASK,                                                    \
     VM_CONTEXT1_CNTL__PAGE_TABLE_DEPTH_MASK, VM_CONTEXT1_CNTL__PAGE_TABLE_BLOCK_SIZE_MASK, FAULTS_TO_DEFAULT,         \
     CONTEXT_FAULTS_TO_DEFAULT, VM_L2_PROTECTION_FAULT_CNTL2__ACTIVE_PAGE_MIGRATION_PTE_READ_RETRY_MASK,               \
     VM_INVALIDATE_ENG0_REQ__PER_VMID_INVALIDATE_REQ_MASK, VM_INVALIDATE_ENG0_REQ__INVALIDATE_L2_PTES_MASK,            \
     VM_INVALIDATE_ENG0_REQ__INVALIDATE_L2_PDE0_MASK, VM_INVALIDATE_ENG0_REQ__INVALIDATE_L2_PDE1_MASK,                 \
     VM_INVALIDATE_ENG0_REQ__INVALIDATE_L2_PDE2_MASK, VM_INVALIDATE_ENG0_REQ__INVALIDATE_L1_PTES_MASK}
#define FAULTS_TO_DEFAULT                                                                                              \
    (VM_L2_PROTECTION_FAULT_CNTL__RANGE_PROTECTION_FAULT_ENABLE_DEFAULT_MASK |                                         \
     VM_L2_PROTECTION_FAULT_CNTL__PDE0_PROTECTION_FAULT_ENABLE_DEFAULT_MASK |                                          \
     VM_L2_PROTECTION_FAULT_CNTL__PDE1_PROTECTION_FAULT_ENABLE_DEFAULT_MASK |                                          \
     VM_L2_PROTECTION_FAULT_CNTL__PDE2_PROTECTION_FAULT_ENABLE_DEFAULT_MASK |                                          \
     VM_L2_PROTECTION_FAULT_CNTL__TRANSLATE_FURTHER_PROTECTION_FAULT_ENABLE_DEFAULT_MASK |                             \
     VM_L2_PROTECTION_FAULT_CNTL__NACK_PROTECTION_FAULT_ENABLE_DEFAULT_MASK |                                          \
     VM_L2_PROTECTION_FAULT_CNTL__DUMMY_PAGE_PROTECTION_FAULT_ENABLE_DEFAULT_MASK |                                    \
     VM_L2_PROTECTION_FAULT_CNTL__VALID_PROTECTION_FAULT_ENABLE_DEFAULT_MASK |                                         \
     VM_L2_PROTECTION_FAULT_CNTL__READ_PROTECTION_FAULT_ENABLE_DEFAULT_MASK |                                          \
     VM_L2_PROTECTION_FAULT_CNTL__WRITE_PROTECTION_FAULT_ENABLE_DEFAULT_MASK |                                         \
     VM_L2_PROTECTION_FAULT_CNTL__EXECUTE_PROTECTION_FAULT_ENABLE_DEFAULT_MASK)
#define CONTEXT_FAULTS_TO_DEFAULT                                                                                      \
    (VM_CONTEXT1_CNTL__RANGE_PROTECTION_FAULT_ENABLE_DEFAULT_MASK |                                                    \
     VM_CONTEXT1_CNTL__DUMMY_PAGE_PROTECTION_FAULT_ENABLE_DEFAULT_MASK |                                               \
     VM_CONTEXT1_CNTL__PDE0_PROTECTION_FAULT_ENABLE_DEFAULT_MASK |                                                     \
     VM_CONTEXT1_CNTL__VALID_PROTECTION_FAULT_ENABLE_DEFAULT_MASK |                                                    \
     VM_CONTEXT1_CNTL__READ_PROTECTION_FAULT_ENABLE_DEFAULT_MASK |                                                     \
     VM_CONTEXT1_CNTL__WRITE_PROTECTION_FAULT_ENABLE_DEFAULT_MASK |                                                    \
     VM_CONTEXT1_CNTL__EXECUTE_PROTECTION_FAULT_ENABLE_DEFAULT_MASK)
constexpr Hub kGcHub = HUB(GC);
constexpr uint32_t kGcShape[] = HUB_SHAPE;
static_assert(kGcShape[0] == 1 && kGcShape[1] == 2 && kGcShape[2] == 2 && kGcShape[3] == 2 && kGcShape[4] == 1 &&
              kGcShape[5] == 1 && kGcShape[6] == 1 && kGcShape[7] == 1 && kGcShape[8] == 2 && kGcShape[9] == 5 &&
              kGcShape[10] == 1 && kGcShape[11] == 1);

} // namespace
} // namespace windfall::amdgpu

#include "asic_reg/mmhub/mmhub_1_0_default.h"
#include "asic_reg/mmhub/mmhub_1_0_offset.h"
#include "asic_reg/mmhub/mmhub_1_0_sh_mask.h"

namespace windfall::amdgpu {

// linux-firmware 20261124, amdgpu/
static const Gfx9Sum kSums[] = {
    {"vega10_acg_smc.bin", "f2c436c5b8963bffe734a2001f2b220e7f93ba1850913543c4e3c507aa40c82f"},
    {"vega10_asd.bin", "c1cfd36cfe96b44abb87887ff59edaba7af643012771fb8c66ee63e1b5e2e04f"},
    {"vega10_ce.bin", "6bb4c122368678975fa1108c44e7e6e643311fb332165bbde2743c76f888baea"},
    {"vega10_me.bin", "fdfc713030594d008dd861c1014a6fe87d02aeea24a37d016295de920f2cde6c"},
    {"vega10_mec.bin", "f5f32cd54001b824326f739f44a57875186d0481b5aa19970b87cc4fdc3bb7fb"},
    {"vega10_mec2.bin", "f5f32cd54001b824326f739f44a57875186d0481b5aa19970b87cc4fdc3bb7fb"},
    {"vega10_pfp.bin", "bf8bf9e34e5b15b6d2378315b291d7f8227ec7c610004e72a5fc19724f0b1499"},
    {"vega10_rlc.bin", "6b58ded2b3bdea5601dcb88e9b102a62ef2b29b5535d5bf6e0a56e30083fca48"},
    {"vega10_sdma.bin", "c5e748cfbba6a655295d500880f11df435c8d4cb8db8f077a98579beadd4a13b"},
    {"vega10_sdma1.bin", "1f7977027eff7c71ccb198341f7b94b1efa592dc6e8afd0f67ba4744dc7e118f"},
    {"vega10_smc.bin", "14b4b055546d15136cd549277ef02b2434bbc97873765239dd7f4bd89af2c3e5"},
    {"vega10_sos.bin", "083a03f42eb5098d5a7b9037bbd0c9f177fd555035cdc073089f59c7eb4f8ca5"},
    {"vega10_uvd.bin", "88c76158c9937e22c94ffc6b18ae9a43e4305904809b96ec697e350f4753da66"},
    {"vega10_vce.bin", "e6c98b3855db3f998aaa2fd4b2a91a12d950655424108c90a9b9131023eb3b85"},
    {nullptr, nullptr},
};
const Gfx9Sum *gfx9_sums = kSums;

namespace {

constexpr Hub kMmHub = HUB(MMHUB);
constexpr uint32_t kMmShape[] = HUB_SHAPE;
constexpr bool same_shape() {
    for (size_t i = 0; i < std::size(kGcShape); ++i)
        if (kGcShape[i] != kMmShape[i]) return false;
    return std::size(kGcShape) == std::size(kMmShape);
}
static_assert(same_shape());

struct Gpu : Card {
    uint32_t pspFence = 0, wptr = 0, fence = 0;
    bool pspRing = false; // from here on the SMU may have been started
    bool hung = false; // a client's command buffer did not finish
    mutable bool lost = false; // a register read as all ones: the card, or that block of it, does not answer
    vega10_pm_dev pm{};

    explicit Gpu(const Bus &b) : Card(b) {}
    uint32_t smn(uint32_t addr) const { // amdgpu_device_indirect_rreg
        wr(REG(NBIO, PCIE_INDEX2), addr);
        rd(REG(NBIO, PCIE_INDEX2));
        return rd(REG(NBIO, PCIE_DATA2));
    }
    void smn_write(uint32_t addr, uint32_t v) const {
        wr(REG(NBIO, PCIE_INDEX2), addr);
        rd(REG(NBIO, PCIE_INDEX2));
        wr(REG(NBIO, PCIE_DATA2), v);
        rd(REG(NBIO, PCIE_DATA2));
    }
    // Clears and sets bits of a register that answers.
    void change(uint32_t reg, uint32_t clear, uint32_t set) const {
        const uint32_t v = rd(reg);
        if (v == kGone) {
            if (!lost) printf("Register 0x%05x reads as all ones: left alone\n", reg);
            lost = true;
            return;
        }
        wr(reg, (v & ~clear) | set);
    }
    // Writes VRAM at any offset, past the BAR through MM_INDEX as Card::vr reads it.
    void put(uint64_t off, uint32_t v) const {
        if (off + 4 <= bus.vramSize) return vw(off, v);
        wr(0, uint32_t(off) | 1u << 31);
        wr(6, uint32_t(off >> 31));
        wr(1, v);
    }
    // Pushes CPU writes to VRAM through the host data path (hdp_v4_0_flush_hdp without the remap).
    void flush() const {
        barrier();
        wr(REG(NBIO, BIF_BX_PF0_HDP_MEM_COHERENCY_FLUSH_CNTL), 0);
        rd(REG(NBIO, RCC_PF_0_0_RCC_CONFIG_MEMSIZE));
    }
    void invalidate() const { // hdp_v4_0_invalidate_hdp
        wr(REG(HDP, HDP_READ_CACHE_INVALIDATE), 1);
        rd(REG(HDP, HDP_READ_CACHE_INVALIDATE));
        barrier();
    }
    uint32_t fresh(uint64_t off) const {
        invalidate();
        return vr(off);
    }
    uint32_t psp_runs() const { return rd(REG(MP0, MP0_SMN_C2PMSG_81)); }
};

bool open_gpu(Gpu &g, const Gfx9Vbios &vbios) {
    const uint32_t mib = gfx9_memsize(g.bus), scratch = g.rd(vbios.scratch7);
    if (mib == kGone || scratch == kGone) {
        printf("The card does not answer (CONFIG_MEMSIZE 0x%x)\n", mib);
        return false;
    }
    if (!(scratch & kPosted) || !mib) {
        printf("The card is not posted: run 'post' (VBIOS scratch 7 0x%x, CONFIG_MEMSIZE 0x%x)\n", scratch, mib);
        return false;
    }
    // mmhub_v1_0_get_fb_location, gfxhub_v1_0_get_mc_fb_offset
    g.fbMc = uint64_t(g.rd(kMmHub.fbBase) & MC_VM_FB_LOCATION_BASE__FB_BASE_MASK) << 24;
    g.fbPa = uint64_t(g.rd(kGcHub.fbOffset)) << 24;
    g.memBytes = uint64_t(mib) << 20;
    printf("%u MiB of VRAM (%llu MiB in the BAR) at MC 0x%llx, physical 0x%llx\n", mib,
           (unsigned long long)g.bus.vramSize >> 20, (unsigned long long)g.fbMc, (unsigned long long)g.fbPa);
    return true;
}

void print_state(const Gpu &g) {
    const struct { const char *name; uint32_t reg; } regs[] = {
        {"PSP C2PMSG_35 (bootloader)", REG(MP0, MP0_SMN_C2PMSG_35)},
        {"PSP C2PMSG_64 (ring command)", REG(MP0, MP0_SMN_C2PMSG_64)},
        {"PSP C2PMSG_81 (OS sign of life)", REG(MP0, MP0_SMN_C2PMSG_81)},
        {"SMU C2PMSG_90 (response)", REG(MP1, MP1_SMN_C2PMSG_90)},
        {"RLC_CNTL", REG(GC, RLC_CNTL)},
        {"RLC_STAT", REG(GC, RLC_STAT)},
        {"RLC_GPM_STAT", REG(GC, RLC_GPM_STAT)},
        {"GRBM_STATUS", REG(GC, GRBM_STATUS)},
        {"GRBM_STATUS2", REG(GC, GRBM_STATUS2)},
        {"CP_STAT", REG(GC, CP_STAT)},
        {"CP_ME_CNTL", REG(GC, CP_ME_CNTL)},
        {"CP_MEC_CNTL", REG(GC, CP_MEC_CNTL)},
        {"CP_RB0_CNTL", REG(GC, CP_RB0_CNTL)},
        {"CP_RB0_RPTR", REG(GC, CP_RB0_RPTR)},
        {"CP_RB0_WPTR", REG(GC, CP_RB0_WPTR)},
        {"GB_ADDR_CONFIG", REG(GC, GB_ADDR_CONFIG)},
    };
    const auto show = [&](const char *name, uint32_t reg) { printf("  %-32s [0x%05x] 0x%08x\n", name, reg, g.rd(reg)); };
    for (const auto &r : regs) show(r.name, r.reg);
    for (const Hub *h : {&kGcHub, &kMmHub}) {
        const std::string n = h->name;
        show((n + " VM_CONTEXT0_CNTL").c_str(), h->context);
        show((n + " MX_L1_TLB_CNTL").c_str(), h->l1);
        show((n + " fault status").c_str(), h->faultStatus);
        show((n + " fault page (low)").c_str(), h->faultAddress);
        show((n + " fault page (high)").c_str(), h->faultAddress + 1);
    }
}

// ---------------------------------------------------------------------------
// Firmware files (amdgpu_ucode.h). Every field is a little-endian dword at a fixed offset.
// ---------------------------------------------------------------------------
struct Firmware {
    Image driver, os, asd;
    std::vector<Image> ip; // for GFX_CMD_ID_LOAD_IP_FW, in Linux's order
};

const char *smu_file(uint8_t revision) { // amdgpu_cgs_get_firmware_info, for 687f
    return revision == 0xc0 || revision == 0xc1 || revision == 0xc3 ? "acg_smc" : "smc";
}

// ipMajor: the header's ip_version_major, the block the file is for
bool firmware_file(const char *dir, const std::string &name, uint16_t major, uint16_t ipMajor, std::vector<uint8_t> &out) {
    const std::string file = "vega10_" + name + ".bin";
    out.clear();
    if (!load_file(std::string(dir) + "/" + file, out)) return false;
    const Bytes b{out};
    if (b.u16(8) != major || b.u16(12) != ipMajor) {
        printf("%s: header version %u for block version %u, want %u for %u\n", file.c_str(), b.u16(8), b.u16(12), major, ipMajor);
        return false;
    }
    const std::string sum = sha256(out);
    const Gfx9Sum *known = gfx9_sums;
    while (known->file && file != known->file) ++known;
    if (!known->file || sum != known->sha256) {
        printf("%s is not the file this start was written with: SHA-256 %s, want %s\n", file.c_str(), sum.c_str(),
               known->file ? known->sha256 : "one that is on the list");
        return false;
    }
    printf("  %-8s version 0x%08x\n", name.c_str(), b.u32(16));
    return true;
}

bool load_firmware(const char *dir, uint8_t revision, Firmware &fw) {
    std::vector<uint8_t> f;
    // psp_firmware_header_v1_0: the system driver, then at sos.offset_bytes the OS
    if (!firmware_file(dir, "sos", 1, 3, f)) return false;
    {
        const Bytes b{f};
        if (!cut(f, "PSP system driver", 0x10000, b.u32(24), b.u32(36), fw.driver) ||
            !cut(f, "PSP secure OS", 0x20000, b.u32(24) + b.u32(36), b.u32(40), fw.os))
            return false;
    }
    if (!firmware_file(dir, "asd", 1, 3, f) || !cut(f, "PSP ASD", GFX_FW_TYPE_NONE, Bytes{f}.u32(24), Bytes{f}.u32(20), fw.asd)) return false;
    for (const Image *i : {&fw.driver, &fw.os, &fw.asd})
        if (i->data.size() > kMiB) return printf("%s is larger than the PSP's buffer\n", i->name.c_str()), false;

    const struct { const char *file, *name; uint32_t type; uint16_t major, ip; uint32_t tableType; } files[] = {
        {"sdma", "SDMA0", GFX_FW_TYPE_SDMA0, 1, 4, 0},
        {"sdma1", "SDMA1", GFX_FW_TYPE_SDMA1, 1, 4, 0},
        {"ce", "CP CE", GFX_FW_TYPE_CP_CE, 1, 9, 0},
        {"pfp", "CP PFP", GFX_FW_TYPE_CP_PFP, 1, 9, 0},
        {"me", "CP ME", GFX_FW_TYPE_CP_ME, 1, 9, 0},
        {"mec", "CP MEC1", GFX_FW_TYPE_CP_MEC, 1, 9, GFX_FW_TYPE_CP_MEC_ME1},
        {"mec2", "CP MEC2", GFX_FW_TYPE_CP_MEC, 1, 9, GFX_FW_TYPE_CP_MEC_ME2},
        {"rlc", "RLC G", GFX_FW_TYPE_RLC_G, 2, 9, 0},
        {smu_file(revision), "SMU", GFX_FW_TYPE_SMU, 1, 9, 0},
        {"uvd", "UVD", GFX_FW_TYPE_UVD, 1, 6, 0},
        {"vce", "VCE", GFX_FW_TYPE_VCE, 1, 3, 0},
    };
    for (const auto &s : files) {
        if (!firmware_file(dir, s.file, s.major, s.ip, f)) return false;
        const Bytes b{f};
        const uint32_t at = b.u32(24), bytes = b.u32(20);
        // gfx_firmware_header_v1_0: a MEC's jump table is an image of its own
        const uint32_t table = s.tableType ? b.u32(36) * 4 : 0, tableBytes = s.tableType ? b.u32(40) * 4 : 0;
        Image i, t;
        if (tableBytes >= bytes || !cut(f, s.name, s.type, at, bytes - tableBytes, i)) return false;
        fw.ip.push_back(std::move(i));
        if (!s.tableType) continue;
        if (!cut(f, std::string(s.name) + " jump table", s.tableType, at + table, tableBytes, t)) return false;
        fw.ip.push_back(std::move(t));
    }
    return true;
}

// ---------------------------------------------------------------------------
// Bus interface: soc15_common_hw_init for NBIO 6.1
// ---------------------------------------------------------------------------
void start_bus_interface(const Gpu &g) {
    const auto change = [&](uint32_t addr, uint32_t clear, uint32_t set) {
        const uint32_t v = g.smn(addr), want = (v & ~clear) | set;
        if (v == kGone) g.lost = true;
        else if (v != want) g.smn_write(addr, want);
    };
    change(smnPCIE_CONFIG_CNTL, PCIE_CONFIG_CNTL__CI_SWUS_MAX_READ_REQUEST_SIZE_PRIV_MASK,
           PCIE_CONFIG_CNTL__CI_SWUS_MAX_READ_REQUEST_SIZE_MODE_MASK | FIELD(PCIE_CONFIG_CNTL, CI_SWUS_MAX_READ_REQUEST_SIZE_PRIV, 1));
    change(smnPCIE_CI_CNTL, 0, PCIE_CI_CNTL__CI_SLV_ORDERING_DIS_MASK);
    // No doorbells
    g.change(REG(NBIO, RCC_PF_0_0_RCC_DOORBELL_APER_EN), RCC_PF_0_0_RCC_DOORBELL_APER_EN__BIF_DOORBELL_APER_EN_MASK, 0);
    g.change(REG(NBIO, BIF_SDMA0_DOORBELL_RANGE), BIF_SDMA0_DOORBELL_RANGE__SIZE_MASK, 0);
    g.change(REG(NBIO, BIF_SDMA1_DOORBELL_RANGE), BIF_SDMA0_DOORBELL_RANGE__SIZE_MASK, 0);
}

// ---------------------------------------------------------------------------
// Memory hubs: gmc_v9_0_hw_init, gfxhub_v1_0_gart_enable and mmhub_v1_0_gart_enable
// ---------------------------------------------------------------------------
constexpr uint64_t kPage = 0x71; // amdgpu_vm.h: AMDGPU_PTE_VALID, EXECUTABLE, READABLE, WRITEABLE

// Four levels, as Linux has on this card, of which the last is not used: directories of 512 entries for 512 GiB, 1 GiB
// and 2 MiB each, the last with AMDGPU_PDE_PTE (a page of 2 MiB, fragment 9, MTYPE_NC). VMID 1 has all of VRAM at its MC
// address, so one address works in VMIDs 0 and 1. All else in the 48 bits of address space is the guard page.
struct ClientTables {
    uint64_t root, guardRoot; // VRAM offsets
};
bool fill_client_tables(const Gpu &g, ClientTables &out) {
    constexpr size_t kEntries = 512;
    std::vector<uint64_t> t;
    const auto huge = [&](uint64_t off) { return g.pa(off) | kPage | 9u << 7 | 1ull << 54; };
    const auto at = [&](size_t table) { return g.pa(kVmTable + table * 0x1000) | 1; }; // AMDGPU_PTE_VALID
    const auto add = [&](uint64_t entry) {
        t.insert(t.end(), kEntries, entry);
        return t.size() / kEntries - 1;
    };
    const uint64_t guardPages = at(add(huge(kGuard))), guardMiddle = at(add(guardPages));
    const size_t guardRoot = add(guardMiddle), root = add(guardMiddle);
    const auto next = [&](size_t table, uint64_t index, uint64_t guard) { // the table below, made if need be
        const size_t e = table * kEntries + index % kEntries;
        if (t[e] == guard) {
            const size_t made = add(guard == guardMiddle ? guardPages : huge(kGuard));
            t[e] = at(made);
        }
        return size_t(((t[e] & ~0xfffull) - g.pa(kVmTable)) / 0x1000);
    };
    if (g.fbMc % kHugePage || g.fbPa % kHugePage || (g.fbMc + g.memBytes) >> 48) return false;
    for (uint64_t off = 0; off < g.memBytes; off += kHugePage) {
        const uint64_t va = g.mc(off);
        const size_t middle = next(root, va >> 39, guardMiddle);
        const size_t pages = next(middle, va >> 30, guardPages);
        t[pages * kEntries + (va >> 21) % kEntries] = huge(off);
    }
    if (kVmTable + t.size() * 8 > kVmTableEnd) return false;
    g.copy(kVmTable, t.data(), t.size() * 8);
    out = {kVmTable + root * 0x1000, kVmTable + guardRoot * 0x1000};
    return true;
}

void setup_hub(const Gpu &g, const Hub &h, const ClientTables &tables) {
    const auto pair = [&](uint32_t reg, uint64_t v) { g.wr(reg, uint32_t(v)), g.wr(reg + 1, uint32_t(v >> 32)); };
    const uint64_t guard = g.pa(kGuard) >> 12;
    pair(h.tableBase, g.pa(kGartTable) | 1);
    pair(h.tableStart, 0);
    pair(h.tableEnd, (kGartBytes - 1) >> 12);
    g.wr(h.agpBase, 0); // AGP aperture off
    g.wr(h.agpBottom, 0xffffff);
    g.wr(h.agpTop, 0);
    g.wr(h.systemLow, uint32_t(g.fbMc >> 18));
    g.wr(h.systemHigh, uint32_t((g.fbMc + g.memBytes - 1) >> 18));
    pair(h.systemDefault, guard);
    pair(h.faultDefault, guard);
    g.change(h.faultControl2, 0, VM_L2_PROTECTION_FAULT_CNTL2__ACTIVE_PAGE_MIGRATION_PTE_READ_RETRY_MASK);
    g.change(h.l1, MC_VM_MX_L1_TLB_CNTL__SYSTEM_APERTURE_UNMAPPED_ACCESS_MASK,
             FIELD(MC_VM_MX_L1_TLB_CNTL, ENABLE_L1_TLB, 1) | FIELD(MC_VM_MX_L1_TLB_CNTL, SYSTEM_ACCESS_MODE, 3) |
                 FIELD(MC_VM_MX_L1_TLB_CNTL, ENABLE_ADVANCED_DRIVER_MODEL, 1) |
                 FIELD(MC_VM_MX_L1_TLB_CNTL, MTYPE, kMtypeUc) | FIELD(MC_VM_MX_L1_TLB_CNTL, ATC_EN, 1));
    g.change(h.l2,
             VM_L2_CNTL__ENABLE_DEFAULT_PAGE_OUT_TO_SYSTEM_MEMORY_MASK | VM_L2_CNTL__L2_PDE0_CACHE_TAG_GENERATION_MODE_MASK |
                 VM_L2_CNTL__PDE_FAULT_CLASSIFICATION_MASK | VM_L2_CNTL__CONTEXT1_IDENTITY_ACCESS_MODE_MASK |
                 VM_L2_CNTL__IDENTITY_MODE_FRAGMENT_SIZE_MASK,
             FIELD(VM_L2_CNTL, ENABLE_L2_CACHE, 1) | FIELD(VM_L2_CNTL, ENABLE_L2_FRAGMENT_PROCESSING, 1) |
                 FIELD(VM_L2_CNTL, CONTEXT1_IDENTITY_ACCESS_MODE, 1));
    g.change(h.l2Invalidate, 0, FIELD(VM_L2_CNTL2, INVALIDATE_ALL_L1_TLBS, 1) | FIELD(VM_L2_CNTL2, INVALIDATE_L2_CACHE, 1));
    uint32_t v = h.threeDefault;
    SETF(v, VM_L2_CNTL3, BANK_SELECT, 9);
    SETF(v, VM_L2_CNTL3, L2_CACHE_BIGK_FRAGMENT_SIZE, 6);
    g.wr(h.l2Three, v);
    v = h.fourDefault;
    SETF(v, VM_L2_CNTL4, VMC_TAP_PDE_REQUEST_PHYSICAL, 0);
    SETF(v, VM_L2_CNTL4, VMC_TAP_PTE_REQUEST_PHYSICAL, 0);
    g.wr(h.l2Four, v);
    g.change(h.context,
             VM_CONTEXT0_CNTL__PAGE_TABLE_DEPTH_MASK | VM_CONTEXT0_CNTL__PAGE_TABLE_BLOCK_SIZE_MASK |
                 VM_CONTEXT0_CNTL__RETRY_PERMISSION_OR_INVALID_PAGE_FAULT_MASK,
             FIELD(VM_CONTEXT0_CNTL, ENABLE_CONTEXT, 1));
    pair(h.identity, 0xfffffffffull); // off: it ends before it begins
    pair(h.identity + 2, 0);
    pair(h.identity + 4, 0);
    for (uint32_t i = 1; i < kVmids; ++i) {
        // Linux enables all of them, without a table. Those that nothing uses here have one that is all guard page.
        pair(h.tableBase + 2 * i, g.pa(i == 1 ? tables.root : tables.guardRoot) | 1);
        g.change(h.context + i,
                 VM_CONTEXT1_CNTL__PAGE_TABLE_DEPTH_MASK | VM_CONTEXT1_CNTL__PAGE_TABLE_BLOCK_SIZE_MASK |
                     VM_CONTEXT1_CNTL__RETRY_PERMISSION_OR_INVALID_PAGE_FAULT_MASK,
                 FIELD(VM_CONTEXT1_CNTL, ENABLE_CONTEXT, 1) | FIELD(VM_CONTEXT1_CNTL, PAGE_TABLE_DEPTH, 3) | CONTEXT_FAULTS_TO_DEFAULT);
        pair(h.tableStart + 2 * i, 0);
        pair(h.tableEnd + 2 * i, (1ull << 36) - 1);
    }
    for (uint32_t i = 0; i < 18; ++i) pair(h.range + 2 * i, 0x1fffffffffull);
}

// gmc_v9_0_flush_gpu_tlb on engine 17. The MMHUB may be asked only while its semaphore is held.
bool flush_hub(const Gpu &g, const Hub &h, uint32_t vmid) {
    const uint32_t semaphore = h.semaphore + 17, request = h.request + 17, acknowledge = h.acknowledge + 17;
    const bool mm = &h == &kMmHub;
    bool ok = !mm || wait_reg(g, semaphore, 1, 1, 100);
    g.wr(request, FIELD(VM_INVALIDATE_ENG0_REQ, PER_VMID_INVALIDATE_REQ, 1u << vmid) |
                      FIELD(VM_INVALIDATE_ENG0_REQ, INVALIDATE_L2_PTES, 1) | FIELD(VM_INVALIDATE_ENG0_REQ, INVALIDATE_L2_PDE0, 1) |
                      FIELD(VM_INVALIDATE_ENG0_REQ, INVALIDATE_L2_PDE1, 1) | FIELD(VM_INVALIDATE_ENG0_REQ, INVALIDATE_L2_PDE2, 1) |
                      FIELD(VM_INVALIDATE_ENG0_REQ, INVALIDATE_L1_PTES, 1));
    if (!mm) g.rd(request); // "Issue a dummy read to wait for the ACK register to be cleared"
    ok = wait_reg(g, acknowledge, 1u << vmid, 1u << vmid, 100) && ok;
    if (mm) g.wr(semaphore, 0);
    if (!ok) printf("The %s hub did not flush VMID %u\n", h.name, vmid);
    return ok;
}

struct Golden { uint32_t reg, mask, value; };
void apply(const Gpu &g, std::initializer_list<Golden> table) { // soc15_program_register_sequence
    for (const Golden &e : table)
        if (e.mask == 0xffffffff) g.wr(e.reg, e.value);
        else g.change(e.reg, e.mask, e.value & e.mask);
}

bool start_memory_hubs(const Gpu &g) {
    g.fill(kGuard, kHugePage, 0);
    // The CE reads address 0 when a ring starts
    const uint64_t pte = g.pa(kGuard) | kPage | uint64_t(kMtypeUc) << 57; // AMDGPU_PTE_MTYPE_VG10
    for (uint64_t i = 0; i < kGartTableBytes; i += 8) g.copy(kGartTable + i, &pte, 8);
    ClientTables tables;
    if (!fill_client_tables(g, tables)) return printf("VRAM at MC 0x%llx does not fit the page table\n", (unsigned long long)g.fbMc), false;
    g.flush();
    apply(g, {{REG(MMHUB, DAGB1_WRCLI2), 0x00000007, 0xfe5fe0fa}, // golden_settings_mmhub_1_0_0, golden_settings_athub_1_0_0
              {REG(MMHUB, MMEA1_DRAM_WR_CLI2GRP_MAP0), 0x00000030, 0x55555565},
              {REG(ATHUB, RPB_ARB_CNTL), 0x0000ff00, 0x00000800},
              {REG(ATHUB, RPB_ARB_CNTL2), 0x00ff00ff, 0x00080008}});
    g.change(REG(DCE, VGA_HDP_CONTROL), 0, VGA_HDP_CONTROL__VGA_MEMORY_DISABLE_MASK); // the VGA aperture hides VRAM
    g.change(REG(DCE, VGA_RENDER_CONTROL), VGA_RENDER_CONTROL__VGA_VSTATUS_CNTL_MASK, 0);
    g.change(REG(HDP, HDP_MISC_CNTL), 0, HDP_MISC_CNTL__FLUSH_INVALIDATE_CACHE_MASK); // hdp_v4_0_init_registers
    g.wr(REG(HDP, HDP_NONSURFACE_BASE), uint32_t(g.fbMc >> 8));
    g.wr(REG(HDP, HDP_NONSURFACE_BASE_HI), uint32_t(g.fbMc >> 40));
    g.flush();
    for (const Hub *h : {&kGcHub, &kMmHub}) g.change(h->faultControl, 0, FAULTS_TO_DEFAULT);
    for (uint32_t i = 0; i < 4; ++i) // umc_v6_0_init_registers
        for (uint32_t j = 0; j < 4; ++j) g.wr((i * 0x100000 + 0x5010c + j * 0x2000) / 4, 0x1002);
    for (const Hub *h : {&kGcHub, &kMmHub}) setup_hub(g, *h, tables);
    g.flush();
    bool ok = !g.lost;
    for (const Hub *h : {&kGcHub, &kMmHub})
        for (uint32_t vmid = 0; vmid < 2; ++vmid) ok = flush_hub(g, *h, vmid) && ok;
    printf("Memory hubs: %s\n", ok ? "ok" : "FAILED");
    return ok;
}

// ---------------------------------------------------------------------------
// PSP (psp_v3_1.c, amdgpu_psp.c)
// ---------------------------------------------------------------------------
void put_image(const Gpu &g, const Image &i) { // psp_copy_fw
    g.fill(kPspBuf, kMiB, 0);
    g.copy(kPspBuf, i.data.data(), i.data.size());
    g.flush();
}

bool start_psp_os(const Gpu &g, const Firmware &fw) {
    const uint32_t boot = REG(MP0, MP0_SMN_C2PMSG_35), life = REG(MP0, MP0_SMN_C2PMSG_81);
    for (const Image *i : {&fw.driver, &fw.os}) {
        if (!wait_reg(g, boot, 0x80000000, 0x80000000, 2000) || g.rd(boot) == kGone) {
            printf("The PSP's bootloader is not ready for the %s (C2PMSG_35 0x%08x)\n", i->name.c_str(), g.rd(boot));
            return false;
        }
        put_image(g, *i);
        g.wr(REG(MP0, MP0_SMN_C2PMSG_36), uint32_t(g.mc(kPspBuf) >> 20));
        g.wr(boot, i->type);
        sleep_us(20000);
        // The OS first says 1, and something else once it is up (psp_v3_1_bootloader_load_sos waits for a change too)
        const auto up = [&] { const uint32_t v = g.rd(life); return v > 1 && v != kGone; };
        const bool ok = i == &fw.os ? wait_for(up, 2000) : wait_reg(g, boot, 0x80000000, 0x80000000, 2000) && g.rd(boot) != kGone;
        printf("  %-24s %6zu bytes: %s\n", i->name.c_str(), i->data.size(), ok ? "accepted" : "TIMED OUT");
        if (!ok) return false;
    }
    printf("The PSP's OS runs (C2PMSG_81 0x%08x)\n", g.rd(life));
    return true;
}

bool psp_ring_command(const Gpu &g, uint32_t low, uint32_t high, uint32_t command) {
    const uint32_t cmd = REG(MP0, MP0_SMN_C2PMSG_64);
    g.wr(REG(MP0, MP0_SMN_C2PMSG_69), low);
    g.wr(REG(MP0, MP0_SMN_C2PMSG_70), high);
    if (command == 2u << 16) g.wr(REG(MP0, MP0_SMN_C2PMSG_71), kPspRingBytes);
    g.wr(cmd, command);
    sleep_us(20000);
    return wait_reg(g, cmd, 0x8000ffff, 0x80000000, 2000);
}

bool create_psp_ring(Gpu &g) {
    g.fill(kPspRing, 0x3000, 0);
    g.flush();
    // psp_v3_1_reroute_ih: interrupts of the VM hubs and of the UMC go to rings 1 and 2. Linux goes on without it as well.
    if (!psp_ring_command(g, 3, FIELD(IH_CLIENT_CFG_DATA, CREDIT_RETURN_ADDR, 0x1244b) | FIELD(IH_CLIENT_CFG_DATA, CLIENT_TYPE, 1) |
                                    FIELD(IH_CLIENT_CFG_DATA, RING_ID, 1), GFX_CTRL_CMD_ID_GBR_IH_SET) ||
        !psp_ring_command(g, 4, FIELD(IH_CLIENT_CFG_DATA, CREDIT_RETURN_ADDR, 0x1216b) | FIELD(IH_CLIENT_CFG_DATA, RING_ID, 1),
                          GFX_CTRL_CMD_ID_GBR_IH_SET))
        printf("The PSP did not reroute the interrupts (C2PMSG_64 0x%08x)\n", g.rd(REG(MP0, MP0_SMN_C2PMSG_64)));
    const bool ok = g.pspRing = psp_ring_command(g, uint32_t(g.mc(kPspRing)), uint32_t(g.mc(kPspRing) >> 32), 2u << 16); // PSP_RING_TYPE__KM
    printf("PSP ring: %s (C2PMSG_64 0x%08x)\n", ok ? "created" : "FAILED", g.rd(REG(MP0, MP0_SMN_C2PMSG_64)));
    return ok;
}

bool psp_command(Gpu &g, const std::string &what, const psp_gfx_cmd_resp &cmd) {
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
        printf("  %-24s TIMED OUT (fence %u, want %u)\n", what.c_str(), g.fresh(kPspFence), g.pspFence);
        return false;
    }
    const uint32_t status = g.vr(kPspCmd + offsetof(psp_gfx_cmd_resp, resp) + offsetof(psp_gfx_resp, status));
    printf("  %-24s %s (status 0x%x)\n", what.c_str(), status ? "REFUSED" : "ok", status);
    return !status;
}

bool load_all_firmware(Gpu &g, const Firmware &fw) {
    printf("Loading firmware through the PSP:\n");
    psp_gfx_cmd_resp cmd{};
    cmd.cmd_id = GFX_CMD_ID_SETUP_TMR;
    auto &t = cmd.cmd.cmd_setup_tmr;
    t.buf_phy_addr_lo = uint32_t(g.mc(kTmr));
    t.buf_phy_addr_hi = uint32_t(g.mc(kTmr) >> 32);
    t.buf_size = uint32_t(kTmrBytes);
    t.bitfield.virt_phy_addr = 1;
    t.system_phy_addr_lo = uint32_t(g.pa(kTmr));
    t.system_phy_addr_hi = uint32_t(g.pa(kTmr) >> 32);
    if (!psp_command(g, "trusted memory", cmd)) return false;
    uint64_t at = kImages;
    for (const Image &i : fw.ip) {
        if (at + i.data.size() > kImagesEnd) return false;
        g.copy(at, i.data.data(), i.data.size());
        cmd = {};
        cmd.cmd_id = GFX_CMD_ID_LOAD_IP_FW;
        cmd.cmd.cmd_load_ip_fw.fw_phy_addr_lo = uint32_t(g.mc(at));
        cmd.cmd.cmd_load_ip_fw.fw_phy_addr_hi = uint32_t(g.mc(at) >> 32);
        cmd.cmd.cmd_load_ip_fw.fw_size = uint32_t(i.data.size());
        cmd.cmd.cmd_load_ip_fw.fw_type = psp_gfx_fw_type(i.type);
        if (!psp_command(g, i.name, cmd)) return false;
        at += (i.data.size() + 0xfff) & ~0xfffull;
    }
    // smnMP1_FIRMWARE_FLAGS in the MP1_Public aperture (psp_v3_1_smu_reload_quirk)
    if (!wait_for([&] { const uint32_t v = g.smn(0x03b00000 | 0x3010028); return v != kGone && v & 1; }, 1000)) {
        printf("The SMU does not run its firmware\n");
        return false;
    }
    put_image(g, fw.asd);
    cmd = {};
    cmd.cmd_id = GFX_CMD_ID_LOAD_ASD;
    cmd.cmd.cmd_load_ta.app_phy_addr_lo = uint32_t(g.mc(kPspBuf));
    cmd.cmd.cmd_load_ta.app_phy_addr_hi = uint32_t(g.mc(kPspBuf) >> 32);
    cmd.cmd.cmd_load_ta.app_len = uint32_t(fw.asd.data.size());
    return psp_command(g, fw.asd.name, cmd);
}

// ---------------------------------------------------------------------------
// Data fabric: gmc_v9_0_late_init's part of it and df_v1_7_update_medium_grain_clock_gating
// ---------------------------------------------------------------------------
bool gate_data_fabric(const Gpu &g) {
    const uint32_t mode = REG(DF, DF_CS_AON0_CoherentSlaveModeCtrlA0), access = REG(DF, FabricConfigAccessControl);
    const uint32_t gater = REG(DF, DF_PIE_AON0_DfGlobalClkGater);
    if (g.rd(mode) == kGone || g.rd(access) == kGone || g.rd(gater) == kGone) {
        printf("The data fabric's registers don't answer: power management runs already?\n");
        return false;
    }
    g.change(mode, DF_CS_AON0_CoherentSlaveModeCtrlA0__ForceParWrRMW_MASK, 0);
    g.change(access, FabricConfigAccessControl__CfgRegInstAccEn_MASK, 0); // to all instances
    g.change(gater, DF_PIE_AON0_DfGlobalClkGater__MGCGMode_MASK, 13);     // DF_V1_7_MGCG_ENABLE_15_CYCLE_DELAY
    g.wr(access, mmFabricConfigAccessControl_DEFAULT);
    return !g.lost;
}

// ---------------------------------------------------------------------------
// GFX (gfx_v9_0.c)
// ---------------------------------------------------------------------------
void golden_settings(const Gpu &g) {
#define G(name, mask, value) {REG(GC, name), mask, value}
    apply(g, { // golden_settings_gc_9_0
        G(DB_DEBUG2, 0xf00fffff, 0x00000400), G(DB_DEBUG3, 0x80000000, 0x80000000), G(GB_GPU_ID, 0x0000000f, 0),
        G(PA_SC_BINNER_EVENT_CNTL_3, 0x00000003, 0x82400024), G(PA_SC_ENHANCE, 0x3fffffff, 0x00000001),
        G(PA_SC_LINE_STIPPLE_STATE, 0x0000ff0f, 0), G(SH_MEM_CONFIG, 0x00001000, 0x00001000),
        G(SPI_RESOURCE_RESERVE_CU_0, 0x0007ffff, 0x00000800), G(SPI_RESOURCE_RESERVE_CU_1, 0x0007ffff, 0x00000800),
        G(SPI_RESOURCE_RESERVE_EN_CU_0, 0x01ffffff, 0x00ffff87), G(SPI_RESOURCE_RESERVE_EN_CU_1, 0x01ffffff, 0x00ffff8f),
        G(SQC_CONFIG, 0x03000000, 0x020a2000), G(TA_CNTL_AUX, 0xfffffeef, 0x010b0000),
        G(TCP_CHAN_STEER_HI, 0xffffffff, 0x4a2c0e68), G(TCP_CHAN_STEER_LO, 0xffffffff, 0xb5d3f197),
        G(VGT_CACHE_INVALIDATION, 0x3fff3af3, 0x19200000), G(VGT_GS_MAX_WAVE_ID, 0x00000fff, 0x000003ff),
        G(CP_MEC1_F32_INT_DIS, 0x00000800, 0x00000800), G(CP_MEC2_F32_INT_DIS, 0x00000800, 0x00000800),
        G(CP_DEBUG, 0x00008000, 0x00008000)});
    apply(g, { // golden_settings_gc_9_0_vg10
        G(CB_HW_CONTROL, 0x0000f000, 0x00012107), G(CB_HW_CONTROL_3, 0x30000000, 0x10000000),
        G(CPC_UTCL1_CNTL, 0x08000000, 0x08000080), G(CPF_UTCL1_CNTL, 0x08000000, 0x08000080),
        G(CPG_UTCL1_CNTL, 0x08000000, 0x08000080), G(GB_ADDR_CONFIG, 0xffff77ff, 0x2a114042),
        G(GB_ADDR_CONFIG_READ, 0xffff77ff, 0x2a114042), G(IA_UTCL1_CNTL, 0x08000000, 0x08000080),
        G(PA_SC_ENHANCE_1, 0x00008000, 0x00048000), G(RLC_GPM_UTCL1_CNTL_0, 0x08000000, 0x08000080),
        G(RLC_GPM_UTCL1_CNTL_1, 0x08000000, 0x08000080), G(RLC_GPM_UTCL1_CNTL_2, 0x08000000, 0x08000080),
        G(RLC_PREWALKER_UTCL1_CNTL, 0x08000000, 0x08000080), G(RLC_SPM_UTCL1_CNTL, 0x08000000, 0x08000080),
        G(RMI_UTCL1_CNTL2, 0x00030000, 0x00020000), G(SPI_CONFIG_CNTL_1, 0x0000000f, 0x01000107),
        G(TD_CNTL, 0x00001800, 0x00000800), G(WD_UTCL1_CNTL, 0x08000000, 0x08000080)});
    apply(g, { // golden_settings_gc_9_x_common
        G(CP_SD_CNTL, 0xffffffff, 0x000001ff), G(GRBM_CAM_INDEX, 0xffffffff, 0), G(GRBM_CAM_DATA, 0xffffffff, 0x2544c382)});
#undef G
}

void select_vmid(const Gpu &g, uint32_t vmid) { g.wr(REG(GC, GRBM_GFX_CNTL), FIELD(GRBM_GFX_CNTL, VMID, vmid)); }

void set_constants(const Gpu &g) { // gfx_v9_0_constants_init
    g.change(REG(GC, GRBM_CNTL), 0, FIELD(GRBM_CNTL, READ_TIMEOUT, 0xff));
    for (uint32_t vmid = 0; vmid < kVmids; ++vmid) {
        select_vmid(g, vmid);
        // SH_MEM_ALIGNMENT_MODE_UNALIGNED; no retry of faulting accesses in any VMID (Linux: in the first eight)
        g.wr(REG(GC, SH_MEM_CONFIG), FIELD(SH_MEM_CONFIG, ALIGNMENT_MODE, 3) | FIELD(SH_MEM_CONFIG, RETRY_DISABLE, 1));
        g.wr(REG(GC, SH_MEM_BASES), vmid ? FIELD(SH_MEM_BASES, PRIVATE_BASE, 0x1000) | FIELD(SH_MEM_BASES, SHARED_BASE, 0x2000) : 0);
    }
    select_vmid(g, 0);
    for (uint32_t vmid = 1; vmid < kVmids; ++vmid) {
        g.wr(REG(GC, GDS_VMID0_BASE) + 2 * vmid, 0);
        g.wr(REG(GC, GDS_VMID0_SIZE) + 2 * vmid, 0);
        g.wr(REG(GC, GDS_GWS_VMID0) + vmid, 0);
        g.wr(REG(GC, GDS_OA_VMID0) + vmid, 0);
    }
}

std::vector<uint32_t> clear_state() { // gfx_v9_0_get_csb_buffer
    std::vector<uint32_t> p{PACKET3(PACKET3_PREAMBLE_CNTL, 0), uint32_t(PACKET3_PREAMBLE_BEGIN_CLEAR_STATE),
                            PACKET3(PACKET3_CONTEXT_CONTROL, 1), 0x80000000, 0x80000000};
    for (const cs_section_def *s = gfx9_cs_data; s->section; ++s)
        for (const cs_extent_def *e = s->section; e->extent; ++e) {
            p.push_back(PACKET3(PACKET3_SET_CONTEXT_REG, e->reg_count));
            p.push_back(e->reg_index - PACKET3_SET_CONTEXT_REG_START);
            p.insert(p.end(), e->extent, e->extent + e->reg_count);
        }
    p.insert(p.end(), {PACKET3(PACKET3_PREAMBLE_CNTL, 0), uint32_t(PACKET3_PREAMBLE_END_CLEAR_STATE),
                       PACKET3(PACKET3_CLEAR_STATE, 0), 0});
    return p;
}

void idle_interrupts(const Gpu &g, bool on) { // gfx_v9_0_enable_gui_idle_interrupt: they drive the RLC, not the host
    const uint32_t bits = CP_INT_CNTL_RING0__CNTX_BUSY_INT_ENABLE_MASK | CP_INT_CNTL_RING0__CNTX_EMPTY_INT_ENABLE_MASK |
                          CP_INT_CNTL_RING0__CMP_BUSY_INT_ENABLE_MASK | CP_INT_CNTL_RING0__GFX_IDLE_INT_ENABLE_MASK;
    g.change(REG(GC, CP_INT_CNTL_RING0), on ? 0 : bits, on ? bits : 0);
}

bool start_rlc(const Gpu &g, const std::vector<uint32_t> &cs) { // gfx_v9_0_rlc_resume; the PSP has loaded its firmware
    g.change(REG(GC, RLC_CNTL), RLC_CNTL__RLC_ENABLE_F32_MASK, 0);
    idle_interrupts(g, false);
    bool quiet = true; // gfx_v9_0_wait_for_rlc_serdes
    for (uint32_t se = 0; se < kEngines && quiet; ++se) {
        g.wr(REG(GC, GRBM_GFX_INDEX), GRBM_GFX_INDEX__INSTANCE_BROADCAST_WRITES_MASK | FIELD(GRBM_GFX_INDEX, SE_INDEX, se));
        quiet = wait_reg(g, REG(GC, RLC_SERDES_CU_MASTER_BUSY), ~0u, 0, 100);
    }
    g.wr(REG(GC, GRBM_GFX_INDEX), 0xe0000000); // broadcast
    quiet = quiet && wait_reg(g, REG(GC, RLC_SERDES_NONCU_MASTER_BUSY),
                              RLC_SERDES_NONCU_MASTER_BUSY__SE_MASTER_BUSY_MASK | RLC_SERDES_NONCU_MASTER_BUSY__GC_MASTER_BUSY_MASK |
                                  RLC_SERDES_NONCU_MASTER_BUSY__TC0_MASTER_BUSY_MASK | RLC_SERDES_NONCU_MASTER_BUSY__TC1_MASTER_BUSY_MASK,
                              0, 100);
    if (!quiet) return printf("The RLC's serial bus stays busy\n"), false;
    g.wr(REG(GC, RLC_CGCG_CGLS_CTRL), 0);
    g.copy(kCsb, cs.data(), cs.size() * 4);
    g.flush();
    g.wr(REG(GC, RLC_CSIB_ADDR_HI), uint32_t(g.mc(kCsb) >> 32));
    g.wr(REG(GC, RLC_CSIB_ADDR_LO), uint32_t(g.mc(kCsb)) & ~3u);
    g.wr(REG(GC, RLC_CSIB_LENGTH), uint32_t(cs.size()));
    g.change(REG(GC, RLC_SPM_MC_CNTL), 0, FIELD(RLC_SPM_MC_CNTL, RLC_SPM_VMID, 0xf));
    g.change(REG(GC, RLC_CNTL), 0, RLC_CNTL__RLC_ENABLE_F32_MASK);
    sleep_us(50);
    idle_interrupts(g, true);
    sleep_us(50);
    const uint32_t v = g.rd(REG(GC, RLC_CNTL));
    printf("RLC: %s (RLC_CNTL 0x%08x)\n", v != kGone && v & RLC_CNTL__RLC_ENABLE_F32_MASK ? "runs" : "DOES NOT RUN", v);
    return !g.lost && v != kGone && v & RLC_CNTL__RLC_ENABLE_F32_MASK;
}

void submit(Gpu &g, std::vector<uint32_t> p) {
    constexpr uint32_t dwords = kRingBytes / 4;
    while ((g.wptr + p.size()) & 0xff) p.push_back(PACKET3(PACKET3_NOP, 0x3fff)); // one-dword NOP
    for (uint32_t v : p) g.vw(kGfxRing + uint64_t(g.wptr++ % dwords) * 4, v);
    g.flush();
    g.wr(REG(GC, CP_RB0_WPTR), g.wptr); // counts on past the ring's end, as amdgpu's 64-bit pointer does
    g.wr(REG(GC, CP_RB0_WPTR_HI), 0);
}

constexpr uint32_t kMeStop = CP_ME_CNTL__CE_INVALIDATE_ICACHE_MASK | CP_ME_CNTL__PFP_INVALIDATE_ICACHE_MASK |
                             CP_ME_CNTL__ME_INVALIDATE_ICACHE_MASK | CP_ME_CNTL__CE_PIPE0_RESET_MASK |
                             CP_ME_CNTL__CE_PIPE1_RESET_MASK | CP_ME_CNTL__PFP_PIPE0_RESET_MASK |
                             CP_ME_CNTL__PFP_PIPE1_RESET_MASK | CP_ME_CNTL__ME_PIPE0_RESET_MASK |
                             CP_ME_CNTL__ME_PIPE1_RESET_MASK | CP_ME_CNTL__ME_HALT_MASK | CP_ME_CNTL__PFP_HALT_MASK |
                             CP_ME_CNTL__CE_HALT_MASK;
constexpr uint32_t kMecStop = CP_MEC_CNTL__MEC_INVALIDATE_ICACHE_MASK | CP_MEC_CNTL__MEC_ME1_PIPE0_RESET_MASK |
                              CP_MEC_CNTL__MEC_ME1_PIPE1_RESET_MASK | CP_MEC_CNTL__MEC_ME1_PIPE2_RESET_MASK |
                              CP_MEC_CNTL__MEC_ME1_PIPE3_RESET_MASK | CP_MEC_CNTL__MEC_ME2_PIPE0_RESET_MASK |
                              CP_MEC_CNTL__MEC_ME2_PIPE1_RESET_MASK | CP_MEC_CNTL__MEC_ME1_HALT_MASK | CP_MEC_CNTL__MEC_ME2_HALT_MASK;
void halt_gfx(const Gpu &g) { // gfx_v9_0_cp_gfx_enable, gfx_v9_0_cp_compute_enable
    g.change(REG(GC, CP_ME_CNTL), 0, kMeStop);
    sleep_us(50);
    g.wr(REG(GC, CP_MEC_CNTL), kMecStop);
    sleep_us(50);
}

bool start_gfx(Gpu &g, const std::vector<uint32_t> &cs) { // gfx_v9_0_cp_resume
    idle_interrupts(g, false);
    halt_gfx(g);
    // gfx_v9_0_cp_gfx_resume
    g.fill(kGfxRing, kRingBytes, 0);
    g.fill(kGfxWb, 0x1000, 0);
    g.flush();
    g.wr(REG(GC, CP_RB_WPTR_DELAY), 0);
    g.wr(REG(GC, CP_RB_VMID), 0);
    const uint32_t size = 31 - uint32_t(__builtin_clz(kRingBytes / 8));
    const uint32_t cntl = FIELD(CP_RB0_CNTL, RB_BUFSZ, size) | FIELD(CP_RB0_CNTL, RB_BLKSZ, size - 2);
    g.wr(REG(GC, CP_RB0_CNTL), cntl);
    g.wptr = 0;
    g.wr(REG(GC, CP_RB0_WPTR), 0);
    g.wr(REG(GC, CP_RB0_WPTR_HI), 0);
    const uint64_t rptr = g.mc(kGfxWb), poll = g.mc(kGfxWb + 64), ring = g.mc(kGfxRing) >> 8;
    g.wr(REG(GC, CP_RB0_RPTR_ADDR), uint32_t(rptr));
    g.wr(REG(GC, CP_RB0_RPTR_ADDR_HI), uint32_t(rptr >> 32) & CP_RB_RPTR_ADDR_HI__RB_RPTR_ADDR_HI_MASK);
    g.wr(REG(GC, CP_RB_WPTR_POLL_ADDR_LO), uint32_t(poll));
    g.wr(REG(GC, CP_RB_WPTR_POLL_ADDR_HI), uint32_t(poll >> 32));
    sleep_us(1000);
    g.wr(REG(GC, CP_RB0_CNTL), cntl);
    g.wr(REG(GC, CP_RB0_BASE), uint32_t(ring));
    g.wr(REG(GC, CP_RB0_BASE_HI), uint32_t(ring >> 32));
    g.change(REG(GC, CP_RB_DOORBELL_CONTROL), CP_RB_DOORBELL_CONTROL__DOORBELL_EN_MASK, 0);
    // gfx_v9_0_cp_gfx_start
    g.wr(REG(GC, CP_MAX_CONTEXT), 7);
    g.wr(REG(GC, CP_DEVICE_ID), 1);
    if (g.lost) return false;
    g.change(REG(GC, CP_ME_CNTL), kMeStop, 0);
    sleep_us(50);
    std::vector<uint32_t> p = cs;
    p.insert(p.end(), {PACKET3(PACKET3_SET_BASE, 2), PACKET3_BASE_INDEX(CE_PARTITION_BASE), 0x8000, 0x8000,
                       PACKET3(PACKET3_SET_UCONFIG_REG, 1),
                       uint32_t(PACKET3_SET_UCONFIG_REG_INDEX_TYPE) | (REG(GC, VGT_INDEX_TYPE) - PACKET3_SET_UCONFIG_REG_START), 0});
    submit(g, p);
    g.wr(REG(GC, CP_MEC_CNTL), 0); // the ring's first packets wait for the MECs
    sleep_us(50);
    return !g.lost;
}

// Where each microcontroller runs: one address is a wait or a halt, a few are a polling loop.
void print_microcode(const Gpu &g) {
    const struct { const char *name; uint32_t reg; } pcs[] = {
        {"PFP", REG(GC, CP_PFP_INSTR_PNTR)}, {"ME", REG(GC, CP_ME_INSTR_PNTR)}, {"CE", REG(GC, CP_CE_INSTR_PNTR)},
        {"MEC1", REG(GC, CP_MEC1_INSTR_PNTR)}, {"MEC2", REG(GC, CP_MEC2_INSTR_PNTR)},
    };
    for (const auto &p : pcs) {
        std::map<uint32_t, unsigned> seen;
        for (int i = 0; i < 2000; ++i) {
            const uint32_t at = g.rd(p.reg);
            if (at == kGone && gfx9_memsize(g.bus) == kGone) return; // each read may take seconds now
            ++seen[at];
        }
        printf("  %-4s at", p.name);
        int n = 0;
        for (const auto &e : seen)
            if (n++ < 12) printf(" 0x%x (%u)", e.first, e.second);
        printf("%s\n", n > 12 ? " ..." : "");
    }
    printf("  CP_STAT 0x%08x BUSY 0x%08x STALLED 0x%08x 0x%08x 0x%08x\n", g.rd(REG(GC, CP_STAT)), g.rd(REG(GC, CP_BUSY_STAT)),
           g.rd(REG(GC, CP_STALLED_STAT1)), g.rd(REG(GC, CP_STALLED_STAT2)), g.rd(REG(GC, CP_STALLED_STAT3)));
}

// The shader waves still on the card (gfx_v9_0_read_wave_data).
void print_waves(const Gpu &g) {
    auto wave = [&](uint32_t simd, uint32_t w, uint32_t reg) {
        g.wr(REG(GC, SQ_IND_INDEX), FIELD(SQ_IND_INDEX, WAVE_ID, w) | FIELD(SQ_IND_INDEX, SIMD_ID, simd) |
                                        FIELD(SQ_IND_INDEX, INDEX, reg) | SQ_IND_INDEX__FORCE_READ_MASK);
        return g.rd(REG(GC, SQ_IND_DATA));
    };
    unsigned found = 0;
    for (uint32_t se = 0; se < kEngines; ++se)
        for (uint32_t cu = 0; cu < 16; ++cu) {
            g.wr(REG(GC, GRBM_GFX_INDEX), FIELD(GRBM_GFX_INDEX, SE_INDEX, se) | FIELD(GRBM_GFX_INDEX, INSTANCE_INDEX, cu));
            for (uint32_t w = 0; w < 40; ++w) { // ten on each of four SIMDs
                const uint32_t simd = w / 10, n = w % 10, status = wave(simd, n, ixSQ_WAVE_STATUS);
                if (status == kGone && gfx9_memsize(g.bus) == kGone) return;
                if (status == kGone || !(status & SQ_WAVE_STATUS__VALID_MASK) || found++ >= 8) continue;
                printf("  wave SE%u CU%u SIMD%u #%u: status 0x%08x pc 0x%x%08x inst 0x%08x trapsts 0x%08x ib_sts 0x%08x\n", se, cu,
                       simd, n, status, wave(simd, n, ixSQ_WAVE_PC_HI), wave(simd, n, ixSQ_WAVE_PC_LO),
                       wave(simd, n, ixSQ_WAVE_INST_DW0), wave(simd, n, ixSQ_WAVE_TRAPSTS), wave(simd, n, ixSQ_WAVE_IB_STS));
            }
        }
    g.wr(REG(GC, GRBM_GFX_INDEX), 0xe0000000);
    printf("  %u waves on the card\n", found);
}

// Writes the shader caches back to memory, then the fence (gfx_v9_0_ring_emit_fence, without an interrupt).
void add_fence(Gpu &g, std::vector<uint32_t> &p) {
    const uint64_t at = g.mc(kGfxWb + 128);
    p.insert(p.end(), {PACKET3(PACKET3_RELEASE_MEM, 6),
                       uint32_t(EOP_TCL1_ACTION_EN | EOP_TC_ACTION_EN | EOP_TC_WB_ACTION_EN | EOP_TC_MD_ACTION_EN | EVENT_TYPE(0x14) |
                                EVENT_INDEX(5)), // CACHE_FLUSH_AND_INV_TS_EVENT
                       uint32_t(DATA_SEL(1)), uint32_t(at), uint32_t(at >> 32), ++g.fence, 0, 0});
}
bool run(Gpu &g, const char *what, std::vector<uint32_t> p) {
    add_fence(g, p);
    submit(g, std::move(p));
    const bool ok = wait_for([&] { return g.fresh(kGfxWb + 128) == g.fence; }, 2000);
    printf("%s: %s (fence %u, want %u)\n", what, ok ? "done" : "TIMED OUT", g.fresh(kGfxWb + 128), g.fence);
    return ok;
}

// The ring calls packets in VMID 1, which can run shaders (gfx_v9_0_ring_emit_ib_gfx).
std::vector<uint32_t> call(uint64_t ib, uint32_t dwords) {
    return {PACKET3(PACKET3_INDIRECT_BUFFER, 2), uint32_t(ib), uint32_t(ib >> 32), dwords | 1u << 24};
}

void set_sh(std::vector<uint32_t> &p, uint32_t reg, std::initializer_list<uint32_t> values) {
    p.push_back(PACKET3(PACKET3_SET_SH_REG, uint32_t(values.size())));
    p.push_back(reg - PACKET3_SET_SH_REG_START);
    p.insert(p.end(), values);
}

// 64 groups of 64 threads; each thread stores 0xc0de0000 | its number. s[0:1] = output, s2 = group, v0 = thread.
constexpr uint32_t kGroups = 64, kThreads = 64;
constexpr uint32_t kStoreIds[] = { // llvm-mc -arch=amdgcn -mcpu=gfx900
    0x8e038602,             // s_lshl_b32 s3, s2, 6
    0x68020003,             // v_add_u32_e32 v1, s3, v0
    0x280402ff, 0xc0de0000, // v_or_b32_e32 v2, 0xc0de0000, v1
    0x24060282,             // v_lshlrev_b32_e32 v3, 2, v1
    0x7e0c0201,             // v_mov_b32_e32 v6, s1
    0x32080600,             // v_add_co_u32_e32 v4, vcc, s0, v3
    0x380a0c80,             // v_addc_co_u32_e32 v5, vcc, 0, v6, vcc
    0xdc708000, 0x007f0204, // global_store_dword v[4:5], v2, off
    0xbf8c0000,             // s_waitcnt vmcnt(0) expcnt(0) lgkmcnt(0)
    0xbf810000,             // s_endpgm
};

// The shader writes to GPU address va, whose memory is at VRAM offset `at`, which may lie past what the CPU's BAR shows.
bool shader_test(Gpu &g, const char *what, uint64_t va, uint64_t at) {
    constexpr uint32_t bytes = kGroups * kThreads * 4;
    g.copy(kShader, kStoreIds, sizeof kStoreIds);
    g.fill(kShader + sizeof kStoreIds, 256, 0xbf800000); // s_nop: the prefetcher reads past the end
    for (uint32_t i = 0; i < bytes; i += 4) g.put(at + i, 0xdeadbeef); // an earlier run may have left the right words
    const uint64_t code = g.mc(kShader) >> 8;
    std::vector<uint32_t> p{PACKET3(PACKET3_ACQUIRE_MEM, 5), // gfx_v9_0_emit_mem_sync
                            uint32_t(PACKET3_ACQUIRE_MEM_CP_COHER_CNTL_SH_ICACHE_ACTION_ENA(1) |
                                     PACKET3_ACQUIRE_MEM_CP_COHER_CNTL_SH_KCACHE_ACTION_ENA(1) |
                                     PACKET3_ACQUIRE_MEM_CP_COHER_CNTL_TC_ACTION_ENA(1) |
                                     PACKET3_ACQUIRE_MEM_CP_COHER_CNTL_TCL1_ACTION_ENA(1) |
                                     PACKET3_ACQUIRE_MEM_CP_COHER_CNTL_TC_WB_ACTION_ENA(1)),
                            0xffffffff, 0xffffff, 0, 0, 0xa};
    set_sh(p, REG(GC, COMPUTE_START_X), {0, 0, 0});
    set_sh(p, REG(GC, COMPUTE_NUM_THREAD_X), {kThreads, 1, 1});
    set_sh(p, REG(GC, COMPUTE_PGM_LO), {uint32_t(code), uint32_t(code >> 32)});
    set_sh(p, REG(GC, COMPUTE_PGM_RSRC1),
           {FIELD(COMPUTE_PGM_RSRC1, VGPRS, 1) | FIELD(COMPUTE_PGM_RSRC1, FLOAT_MODE, 0xc0) | FIELD(COMPUTE_PGM_RSRC1, DX10_CLAMP, 1) |
                FIELD(COMPUTE_PGM_RSRC1, IEEE_MODE, 1), // 8 VGPRs, 16 SGPRs
            FIELD(COMPUTE_PGM_RSRC2, USER_SGPR, 2) | FIELD(COMPUTE_PGM_RSRC2, TGID_X_EN, 1)});
    set_sh(p, REG(GC, COMPUTE_RESOURCE_LIMITS), {0});
    set_sh(p, REG(GC, COMPUTE_STATIC_THREAD_MGMT_SE0), {~0u, ~0u});
    set_sh(p, REG(GC, COMPUTE_TMPRING_SIZE), {0});
    set_sh(p, REG(GC, COMPUTE_STATIC_THREAD_MGMT_SE2), {~0u, ~0u});
    set_sh(p, REG(GC, COMPUTE_USER_DATA_0), {uint32_t(va), uint32_t(va >> 32)});
    p.insert(p.end(), {PACKET3(PACKET3_DISPATCH_DIRECT, 3) | 1u << 1, kGroups, 1, 1, // the shader type bit: compute
                       FIELD(COMPUTE_DISPATCH_INITIATOR, COMPUTE_SHADER_EN, 1) | FIELD(COMPUTE_DISPATCH_INITIATOR, FORCE_START_AT_000, 1),
                       PACKET3(PACKET3_EVENT_WRITE, 0), 7u | 4u << 8}); // CS_PARTIAL_FLUSH
    while (p.size() % 8) p.push_back(PACKET3(PACKET3_NOP, 0x3fff));
    g.copy(kIb, p.data(), p.size() * 4);
    const bool finished = run(g, what, call(g.mc(kIb), uint32_t(p.size())));
    if (!finished) print_waves(g), print_microcode(g);
    g.invalidate();
    unsigned wrong = 0;
    for (uint32_t i = 0; i < kGroups * kThreads; ++i) {
        const uint32_t v = g.vr(at + i * 4), want = 0xc0de0000 | i;
        if (v != want && wrong++ < 4) printf("  word %u is 0x%08x, want 0x%08x\n", i, v, want);
    }
    printf("%s: %u of %u words right at 0x%llx\n", what, kGroups * kThreads - wrong, kGroups * kThreads, (unsigned long long)va);
    return finished && !wrong;
}

// ---------------------------------------------------------------------------
// The whole start
// ---------------------------------------------------------------------------
bool start_engine(Gpu &g, const Firmware &fw) {
    if (!load_all_firmware(g, fw) || !gate_data_fabric(g)) return false;
    if (g.pm.host && vega10_pm_start(&g.pm)) return printf("Power management did not start\n"), false;
    // The RLC and the command processor follow each other without a pause
    golden_settings(g);
    set_constants(g);
    const std::vector<uint32_t> cs = clear_state();
    if (!start_rlc(g, cs) || !start_gfx(g, cs)) return false;
    const uint32_t scratch = REG(GC, SCRATCH_REG0); // gfx_v9_0_ring_test_ring
    g.wr(scratch, 0xcafedead);
    submit(g, {PACKET3(PACKET3_SET_UCONFIG_REG, 1), scratch - PACKET3_SET_UCONFIG_REG_START, 0xdeadbeef});
    const bool ring = wait_reg(g, scratch, ~0u, 0xdeadbeef, 1000);
    printf("Ring test: %s (SCRATCH_REG0 0x%08x)\n", ring ? "passed" : "FAILED", g.rd(scratch));
    if (!ring) return print_microcode(g), false;
    idle_interrupts(g, true);
    // The second output is near the top of VRAM: it shows that the page table reaches all of it. The third goes to an
    // address that has no memory and has to end up in the guard page.
    if (!run(g, "Fence test", {}) || !shader_test(g, "Compute shader", g.mc(kShaderOut), kShaderOut) ||
        !shader_test(g, "Compute shader", g.mc(g.memBytes - 64 * kMiB), g.memBytes - 64 * kMiB) ||
        !shader_test(g, "Address without memory", 1ull << 40, kGuard))
        return false;
    g.fill(kGuard, kGroups * kThreads * 4, 0);
    g.flush();
    return !g.lost;
}

// gfx_client_run_kernel's way to the ring. After a hang nothing more is sent.
uint32_t client_submit(void *cookie, uint64_t ib, uint32_t dwords) {
    Gpu &g = *static_cast<Gpu *>(cookie);
    if (g.hung) return 0;
    std::vector<uint32_t> p = call(ib, dwords);
    p.insert(p.end(), {PACKET3(PACKET3_EVENT_WRITE, 0), 7u | 4u << 8}); // CS_PARTIAL_FLUSH, as in shader_test
    add_fence(g, p);
    submit(g, std::move(p));
    return g.fence;
}
// A hung command processor at full clocks turns 150 W into heat.
void make_safe(Gpu &g) {
    if (gfx9_memsize(g.bus) == kGone) {
        printf("The card does not answer any more: it needs a power cycle\n");
        return;
    }
    halt_gfx(g);
    const uint32_t me = g.rd(REG(GC, CP_ME_CNTL)), mec = g.rd(REG(GC, CP_MEC_CNTL));
    constexpr uint32_t meHalt = CP_ME_CNTL__ME_HALT_MASK | CP_ME_CNTL__PFP_HALT_MASK | CP_ME_CNTL__CE_HALT_MASK;
    constexpr uint32_t mecHalt = CP_MEC_CNTL__MEC_ME1_HALT_MASK | CP_MEC_CNTL__MEC_ME2_HALT_MASK;
    const bool halted = me != kGone && mec != kGone && (me & meHalt) == meHalt && (mec & mecHalt) == mecHalt;
    // Without power management, or before the PSP has loaded the SMU's firmware, the clocks are those of the VBIOS
    const bool slow = !g.pm.host || !g.pspRing || !vega10_pm_safe(&g.pm);
    if (halted && slow) printf("After the failure: the command processor is halted. The next start needs a reset card.\n");
    else printf("After the failure: %s. SWITCH THE CARD OFF: it may draw full power without work.\n",
                halted ? "the engine clock is not held down" : "THE COMMAND PROCESSOR IS NOT HALTED");
}

void print_failure(const Gpu &g) {
    if (!g.memBytes || gfx9_memsize(g.bus) == kGone) return;
    printf("State after the failure:\n");
    print_state(g);
}

// The card is stopped here, not by the caller: until then it may draw full power.
bool client_wait(void *cookie, uint32_t fence) {
    Gpu &g = *static_cast<Gpu *>(cookie);
    if (g.hung) return false;
    g.hung = !wait_for([&] { return int32_t(g.fresh(kGfxWb + 128) - fence) >= 0; }, 2000);
    if (!g.hung) return true;
    print_waves(g), print_microcode(g);
    print_failure(g);
    make_safe(g);
    return false;
}

bool start_and_test(Gpu &g, const char *fwDir, const Gfx9Vbios &vbios) {
    Firmware fw;
    if (!is_vega10(g.bus.deviceId)) return printf("PCI device 0x%04x is not a Vega 10 this code knows\n", g.bus.deviceId), false;
    if (!load_firmware(fwDir, g.bus.revision, fw)) return false;
    if (g.bus.vramSize < kWorkEnd) {
        printf("The VRAM BAR is too small (%llu MiB)\n", (unsigned long long)g.bus.vramSize >> 20);
        return false;
    }
    if (!open_gpu(g, vbios)) return false; // before this the memory hubs may not answer
    g.pm.tables_mc = g.mc(kPmTables);
    // Linux resets the card here (soc15_need_reset_on_init): a second start on a running PSP is not defined.
    if (const uint32_t life = g.psp_runs()) {
        printf("The PSP already runs (C2PMSG_81 0x%08x): reset the card and post it first\n", life);
        return false;
    }
    start_bus_interface(g);
    if (start_memory_hubs(g) && start_psp_os(g, fw) && create_psp_ring(g) && start_engine(g, fw)) return true;
    make_safe(g);
    return false;
}

void use_power_management(Gpu &g, const Gfx9Vbios &vbios, const windfall_pm_host *pm) {
    g.pm.host = pm;
    g.pm.bios_bytes = vbios.bytes;
    g.pm.card = &g;
    g.pm.flush = [](void *c) { static_cast<Gpu *>(c)->flush(); };
    g.pm.invalidate = [](void *c) { static_cast<Gpu *>(c)->invalidate(); };
    g.pm.tables = g.bus.vram + kPmTables;
    g.pm.tables_bytes = uint32_t(kPmTableBytes);
}

} // namespace

uint32_t gfx9_memsize(const Bus &bus) { return bus.rd(bus.cookie, REG(NBIO, RCC_PF_0_0_RCC_CONFIG_MEMSIZE)); }

int gfx9_post(const Bus &bus, const Gfx9Vbios &vbios, const std::function<int()> &asicInit) {
    const auto rd = [&](uint32_t reg) { return bus.rd(bus.cookie, reg); };
    const uint32_t before = rd(vbios.scratch7), life = rd(REG(MP0, MP0_SMN_C2PMSG_81));
    printf("CONFIG_MEMSIZE before 0x%x, VBIOS scratch 7 0x%x\n", gfx9_memsize(bus), before);
    if (before == kGone) return printf("The card does not answer\n"), 1;
    if (before & kPosted) return printf("The card is already posted\n"), 0;
    if (life) return printf("The PSP runs on a card that is not posted (C2PMSG_81 0x%08x): reset the card first\n", life), 1;
    if (const int r = asicInit()) return r;
    const uint32_t after = rd(vbios.scratch7), mib = gfx9_memsize(bus);
    if (after != kGone && after & kPosted && mib && mib != kGone) return 0;
    printf("ASIC_Init left the card unposted (VBIOS scratch 7 0x%x, CONFIG_MEMSIZE 0x%x)\n", after, mib);
    return 1;
}

int gfx9_status(const Bus &bus, const Gfx9Vbios &vbios) {
    Gpu g(bus);
    if (!open_gpu(g, vbios)) return 1;
    print_state(g);
    return 0;
}

int gfx9_firmware_check(const char *fwDir) {
    bool ok = true;
    for (const uint8_t revision : {uint8_t(0xc1), uint8_t(0)}) { // the two kinds of SMU firmware
        printf("%s\n", revision ? "RX Vega (PCI revisions c0, c1 and c3):" : "Other revisions:");
        Firmware fw;
        if (!load_firmware(fwDir, revision, fw)) {
            ok = false;
            continue;
        }
        uint64_t total = 0;
        auto show = [&](const Image &i) {
            printf("  %-24s type 0x%-8x %7zu bytes\n", i.name.c_str(), i.type, i.data.size());
            total += (i.data.size() + 0xfff) & ~0xfffull;
        };
        for (const Image *i : {&fw.driver, &fw.os, &fw.asd}) show(*i);
        for (const Image &i : fw.ip) show(i);
        printf("%llu KiB of images\n", (unsigned long long)total >> 10);
    }
    return ok ? 0 : 1;
}

int gfx9_ring_test(const Bus &bus, const char *fwDir, const Gfx9Vbios &vbios, const windfall_pm_host *pm) {
    const CardLock lock;
    Gpu g(bus);
    use_power_management(g, vbios, pm);
    const bool ok = start_and_test(g, fwDir, vbios);
    if (g.memBytes && gfx9_memsize(bus) != kGone) {
        printf("State after the %s:\n", ok ? "tests" : "failure");
        print_state(g);
    }
    printf("\n===== Results =====\nRESULT: %s\n", ok ? "the ring, fence and compute shader tests passed" : "FAILED");
    return ok ? 0 : 1;
}

int gfx9_run_kernel(const Bus &bus, const char *fwDir, const Gfx9Vbios &vbios, const windfall_pm_host *pm, const char *path,
                    const char *check) {
    const CardLock lock;
    Gpu g(bus);
    use_power_management(g, vbios, pm);
    Bus client{};
    client.cookie = &g;
    client.vram = bus.vram;
    client.vramSize = bus.vramSize;
    client.submit = client_submit;
    client.wait = client_wait;
    client.area = kWorkEnd;
    client.gfx9 = true;
    if (!gfx_client_takes_kernel(client, path, check)) return 1; // now: each start of this card costs a reset
    if (!start_and_test(g, fwDir, vbios)) return print_failure(g), 1;
    client.fbMc = g.fbMc;
    const int r = gfx_client_run_kernel(client, path, check);
    if (r && !g.hung) print_failure(g);
    return r;
}

int gfx9_clocks(const Gfx9Vbios &vbios, const windfall_pm_host *pm, int sclkMHz, int mclkMHz) {
    const CardLock lock; // the SMU takes one message at a time
    vega10_pm_dev card{};
    card.host = pm;
    card.bios_bytes = vbios.bytes;
    return vega10_pm_clocks(&card, sclkMHz, mclkMHz);
}

} // namespace windfall::amdgpu

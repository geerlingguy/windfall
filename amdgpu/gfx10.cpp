// SPDX-License-Identifier: MIT
/*
 * GFX10.3 bring-up for pectin-amdgpu (Navi 22, "navy_flounder").
 *
 * The sequence follows Linux amdgpu at v6.18 (MIT, Copyright Advanced Micro Devices, Inc.):
 * amdgpu_discovery.c (IP discovery table), gfxhub_v2_1.c, mmhub_v2_0.c and hdp_v5_0.c (memory hubs),
 * psp_v11_0.c and amdgpu_psp.c (PSP bootloader, ring and firmware loading), amdgpu_ucode.h (firmware
 * headers), gfx_v10_0.c (golden settings, RLC autoload, the legacy path of cp_gfx_resume) and
 * smu_cmn.c (SMU mailbox). Register offsets and fields, the PSP interface, the packet encodings and the
 * clear state come from Linux's own MIT headers, downloaded by pm/fetch.sh.
 *
 * Differences from Linux, all to keep the GPU inside its own VRAM:
 *  - Firmware images, the PSP ring, the GFX ring, fences and the GART table are in VRAM; the GART is empty
 *    and faulting accesses go to a page of VRAM instead of host memory.
 *    Clients can also reach the host window, if the kernel has one; bus mastering starts only at HANDOFF.
 *  - The GFX ring runs on CP_RB0 without a doorbell, KIQ or MEC, and in VMID 0.
 *  - Power management leaves out what would need display watermarks (start_power); no clock gating or interrupts.
 */
#include "gfx10.hpp"
#include "modes.hpp"
#include "windfall_gfx10_pm4.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <functional>
#include <initializer_list>
#include <map>
#include <string>
#include <vector>

#include "asic_reg/dcn/dcn_3_0_0_offset.h"
#include "asic_reg/gc/gc_10_3_0_offset.h"
#include "asic_reg/gc/gc_10_3_0_sh_mask.h"
#include "asic_reg/gc/gc_10_3_0_default.h"
#include "asic_reg/hdp/hdp_5_0_0_offset.h"
#include "asic_reg/hdp/hdp_5_0_0_sh_mask.h"
#include "asic_reg/mmhub/mmhub_2_0_0_offset.h"
#include "asic_reg/mmhub/mmhub_2_0_0_sh_mask.h"
#include "asic_reg/mmhub/mmhub_2_0_0_default.h"
#include "asic_reg/mp/mp_11_0_offset.h"
#include "asic_reg/nbio/nbio_2_3_offset.h"
#include "asic_reg/nbio/nbio_2_3_sh_mask.h"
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
#include "amdgpu/clearstate_gfx10.h"
#include "pm/swsmu/inc/pmfw_if/smu11_driver_if_sienna_cichlid.h"
#include "pm/swsmu/inc/pmfw_if/smu_v11_0_7_ppsmc.h"

// Registers missing from gc_10_3_0_offset.h; values from gfx_v10_0.c and gc_10_1_0_offset.h.
#define mmCGTT_SPI_CS_CLK_CTRL_NV 0x507c
#define mmCGTT_SPI_CS_CLK_CTRL_NV_BASE_IDX 1
#define mmCGTT_SPI_RA0_CLK_CTRL_NV 0x507a
#define mmCGTT_SPI_RA0_CLK_CTRL_NV_BASE_IDX 1
#define mmCGTT_SPI_RA1_CLK_CTRL_NV 0x507b
#define mmCGTT_SPI_RA1_CLK_CTRL_NV_BASE_IDX 1
#define mmGL2C_CTRL3_NV 0x2e0c
#define mmGL2C_CTRL3_NV_BASE_IDX 1
#define mmTA_CNTL_AUX_NV 0x12e2
#define mmTA_CNTL_AUX_NV_BASE_IDX 0
#define mmGCUTCL2_CGTT_CLK_CTRL_NV 0x16f3
#define mmGCUTCL2_CGTT_CLK_CTRL_NV_BASE_IDX 0
#define mmGCVM_L2_CGTT_CLK_CTRL_NV 0x15db
#define mmGCVM_L2_CGTT_CLK_CTRL_NV_BASE_IDX 0

namespace pectin::amdgpu {
namespace {

static_assert(sizeof(psp_gfx_cmd_resp) == 1024 && sizeof(psp_gfx_rb_frame) == 64);

// ---------------------------------------------------------------------------
// VRAM layout: 128 MiB up, clear of the scanout (16 MiB) and of memory training (the bottom 32 MiB)
// ---------------------------------------------------------------------------
constexpr uint64_t kMiB = 1u << 20;
constexpr uint64_t kPspBuf = 128 * kMiB; // 1 MiB, 1 MiB aligned: images for the PSP's bootloader
constexpr uint64_t kPspRing = 129 * kMiB, kPspCmd = kPspRing + 0x1000, kPspFence = kPspRing + 0x2000;
constexpr uint64_t kFaultPage = kPspRing + 0x3000;
constexpr uint64_t kSmuTable = kPspRing + 0x10000, kSmuTools = kPspRing + 0x20000; // 64 KiB and 100 KiB
constexpr uint64_t kGartTable = 130 * kMiB; // 64 MiB of GART: 16384 entries of 8 bytes
constexpr uint64_t kGartBytes = 64 * kMiB, kGartTableBytes = kGartBytes / 4096 * 8;
constexpr uint64_t kVmTable = 132 * kMiB, kVmTableEnd = 136 * kMiB; // VMID 1's page table
constexpr uint64_t kHugePage = 2 * kMiB;
constexpr uint64_t kImages = 136 * kMiB, kImagesEnd = 160 * kMiB;
constexpr uint64_t kGfxRing = 160 * kMiB;
constexpr uint32_t kRingBytes = 64u << 10;
constexpr uint64_t kGfxWb = kGfxRing + kRingBytes; // +0 read pointer, +64 write pointer, +128 fence
constexpr uint64_t kCsb = kGfxWb + 0x1000;
constexpr uint64_t kShader = kCsb + 0x4000, kShaderOut = kShader + 0x1000;
constexpr uint64_t kIb = kShaderOut + 0x8000;
constexpr uint64_t kTmr = 192 * kMiB; // the PSP's own memory; its size comes from the TOC
constexpr uint64_t kWorkEnd = 224 * kMiB; // clients get the rest

constexpr uint32_t kPspRingBytes = 0x1000;
constexpr uint32_t kFwCap2StageTraining = 0x400; // ATOM_FIRMWARE_CAP_ENABLE_2STAGE_BIST_TRAINING
constexpr uint32_t kTrainSignature = 0x54534942; // MEM_TRAIN_SYSTEM_SIGNATURE
constexpr uint32_t kMtypeUc = 3;                 // navi10_enum.h MTYPE_UC

// ---------------------------------------------------------------------------
// Register bases: per IP block and segment, replaced by the card's own discovery table
// ---------------------------------------------------------------------------
enum Ip { GC, MMHUB, HDP, NBIO, MP0, MP1, DMU, kIps };
struct IpInfo {
    const char *name;
    uint16_t hwid; // soc15_hw_ip.h
    uint32_t base[6];
    uint8_t major, minor, rev;
};
// Bases from sienna_cichlid_ip_offset.h: enough to reach the discovery table.
IpInfo g_ip[kIps] = {
    {"GC", 11, {0x1260, 0xa000, 0x1c000, 0x2402c00}, 0, 0, 0},
    {"MMHUB", 34, {0x1a000, 0x2408800}, 0, 0, 0},
    {"HDP", 41, {0xf20, 0x240a400}, 0, 0, 0},
    {"NBIO", 108, {0, 0x14, 0xd20, 0x10400, 0x241b000}, 0, 0, 0},
    {"MP0", 255, {0x16000, 0xdc0000, 0xe00000, 0xe40000, 0x243fc00}, 0, 0, 0},
    {"MP1", 1, {0x16000, 0xdc0000, 0xe00000, 0xe40000, 0x243fc00}, 0, 0, 0},
    {"DMU", 271, {0x12, 0xc0, 0x34c0, 0x9000, 0x2403c00}, 0, 0, 0}, // the display engine (DCN)
};

#define REG(ip, name) (g_ip[ip].base[mm##name##_BASE_IDX] + mm##name)
#define FIELD(reg, field, value) (uint32_t(uint32_t(value) << reg##__##field##__SHIFT) & uint32_t(reg##__##field##_MASK))
#define SETF(v, reg, field, value) (v = (v & ~uint32_t(reg##__##field##_MASK)) | FIELD(reg, field, value))

void sleep_us(long us) {
    const timespec ts{us / 1000000, us % 1000000 * 1000};
    nanosleep(&ts, nullptr);
}
void barrier() {
#ifdef __aarch64__
    __asm__ volatile("dsb sy" ::: "memory");
#else
    __sync_synchronize();
#endif
}

struct Gpu {
    const Bus &bus;
    uint64_t memBytes = 0; // all of VRAM, not only what the BAR shows
    uint64_t fbMc = 0;     // MC address of VRAM offset 0
    uint64_t fbPa = 0;     // its physical address, which page tables and the PSP's TMR use
    uint32_t pspFence = 0;
    uint32_t wptr = 0, fence = 0;
    uint32_t gc[17] = {};  // the discovery table's gc_info_v1_0 from gc_num_se on

    explicit Gpu(const Bus &b) : bus(b) {}
    uint32_t rd(uint32_t reg) const { return bus.rd(bus.cookie, reg); }
    void wr(uint32_t reg, uint32_t v) const { bus.wr(bus.cookie, reg, v); }
    uint32_t smn(uint32_t addr) const { // amdgpu_device_indirect_rreg
        wr(REG(NBIO, PCIE_INDEX2), addr);
        rd(REG(NBIO, PCIE_INDEX2));
        return rd(REG(NBIO, PCIE_DATA2));
    }
    uint32_t vr(uint64_t off) const {
        if (off + 4 <= bus.vramSize) return reinterpret_cast<volatile uint32_t *>(bus.vram)[off / 4];
        wr(0, uint32_t(off) | 1u << 31); // MM_INDEX, MM_INDEX_HI, MM_DATA (amdgpu_device_mm_access)
        wr(6, uint32_t(off >> 31));
        return rd(1);
    }
    // Dword stores only: the BAR may be mapped as device memory.
    void vw(uint64_t off, uint32_t v) const { reinterpret_cast<volatile uint32_t *>(bus.vram)[off / 4] = v; }
    void fill(uint64_t off, uint64_t bytes, uint32_t v) const {
        for (uint64_t i = 0; i < bytes; i += 4) vw(off + i, v);
    }
    void copy(uint64_t off, const void *src, size_t bytes) const {
        const auto *p = static_cast<const uint8_t *>(src);
        for (size_t i = 0; i < bytes; i += 4) {
            uint32_t v = 0;
            memcpy(&v, p + i, std::min<size_t>(4, bytes - i));
            vw(off + i, v);
        }
    }
    // Pushes CPU writes to VRAM through the host data path (nbio_v2_3_hdp_flush without the remap).
    void flush() const {
        barrier();
        wr(REG(NBIO, BIF_BX_PF_HDP_MEM_COHERENCY_FLUSH_CNTL), 0);
        rd(REG(NBIO, BIF_BX_PF_HDP_MEM_COHERENCY_FLUSH_CNTL));
    }
    void invalidate() const { // hdp_v5_0_invalidate_hdp
        wr(REG(HDP, HDP_READ_CACHE_INVALIDATE), 1);
        rd(REG(HDP, HDP_READ_CACHE_INVALIDATE));
        barrier();
    }
    uint32_t fresh(uint64_t off) const {
        invalidate();
        return vr(off);
    }
    uint64_t mc(uint64_t off) const { return fbMc + off; }
    uint64_t pa(uint64_t off) const { return fbPa + off; }
};

bool wait_for(const std::function<bool()> &done, int ms) {
    timespec t0, t;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        if (done()) return true;
        clock_gettime(CLOCK_MONOTONIC, &t);
        if ((t.tv_sec - t0.tv_sec) * 1000 + (t.tv_nsec - t0.tv_nsec) / 1000000 > ms) return done();
        sleep_us(50);
    }
}
bool wait_reg(const Gpu &g, uint32_t reg, uint32_t mask, uint32_t want, int ms) {
    return wait_for([&] { return (g.rd(reg) & mask) == want; }, ms);
}

// ---------------------------------------------------------------------------
// IP discovery (discovery.h): the table the card's boot firmware leaves near the end of VRAM
// ---------------------------------------------------------------------------
constexpr uint32_t kDiscoveryBytes = 10u << 10, kDiscoveryFromEnd = 64u << 10;

struct Bytes {
    const std::vector<uint8_t> &b;
    uint8_t u8(size_t at) const { return at < b.size() ? b[at] : 0; }
    uint16_t u16(size_t at) const { return uint16_t(u8(at) | u8(at + 1) << 8); }
    uint32_t u32(size_t at) const { return u16(at) | uint32_t(u16(at + 2)) << 16; }
};

bool read_discovery(Gpu &g, bool verbose) {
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
    if (b.u32(ipTable) != 0x53445049) return false;
    unsigned found = 0;
    const uint32_t die = b.u16(ipTable + 16); // the first die's offset: Navi 22 has one
    uint32_t at = die + 4;
    for (unsigned i = 0; i < b.u16(die + 2); ++i) {
        const uint16_t hwid = b.u16(at);
        const uint8_t inst = b.u8(at + 2), bases = b.u8(at + 3);
        if (verbose) {
            printf("  hwid %3u.%u v%u.%u.%u:", hwid, inst, b.u8(at + 4), b.u8(at + 5), b.u8(at + 6));
            for (unsigned k = 0; k < bases; ++k) printf(" 0x%x", b.u32(at + 8 + 4 * k));
            printf("\n");
        }
        for (IpInfo &ip : g_ip) {
            if (ip.hwid != hwid || inst) continue;
            ++found;
            ip.major = b.u8(at + 4), ip.minor = b.u8(at + 5), ip.rev = b.u8(at + 6);
            for (unsigned k = 0; k < 6; ++k) {
                const uint32_t base = k < bases ? b.u32(at + 8 + 4 * k) : 0;
                if (base != ip.base[k])
                    printf("  %s segment %u is at 0x%x here (0x%x in Linux's header)\n", ip.name, k, base, ip.base[k]);
                ip.base[k] = base;
            }
        }
        at += 8 + 4u * bases;
    }
    printf("IP discovery: GC %u.%u.%u, MP0 %u.%u.%u, MP1 %u.%u.%u, MMHUB %u.%u.%u", g_ip[GC].major, g_ip[GC].minor,
           g_ip[GC].rev, g_ip[MP0].major, g_ip[MP0].minor, g_ip[MP0].rev, g_ip[MP1].major, g_ip[MP1].minor,
           g_ip[MP1].rev, g_ip[MMHUB].major, g_ip[MMHUB].minor, g_ip[MMHUB].rev);
    if (gcTable && b.u32(gcTable) == 0x4347) { // gc_info_v1_0
        for (unsigned i = 0; i < 17; ++i) g.gc[i] = b.u32(gcTable + 12 + 4 * i);
        printf("; %u shader engines, %u arrays each, %u+%u WGPs per array", b.u32(gcTable + 12),
               b.u32(gcTable + 12 + 4 * 16), b.u32(gcTable + 16), b.u32(gcTable + 20));
    }
    printf("\n");
    if (found != kIps) {
        printf("The IP discovery table lacks a block this code needs (%u of %d)\n", found, kIps);
        return false;
    }
    return true;
}

bool open_gpu(Gpu &g, bool verbose) {
    const uint32_t mib = gfx10_memsize(g.bus);
    if (!mib || mib == 0xffffffffu) {
        printf("CONFIG_MEMSIZE 0x%x: the card is not posted (run 'post')\n", mib);
        return false;
    }
    g.memBytes = uint64_t(mib) << 20;
    if (!read_discovery(g, verbose)) return false;
    g.fbMc = uint64_t(g.rd(REG(GC, GCMC_VM_FB_LOCATION_BASE)) & GCMC_VM_FB_LOCATION_BASE__FB_BASE_MASK) << 24;
    g.fbPa = uint64_t(g.rd(REG(GC, GCMC_VM_FB_OFFSET))) << 24;
    printf("%u MiB of VRAM (%llu MiB in the BAR) at MC 0x%llx, physical 0x%llx\n", mib,
           (unsigned long long)g.bus.vramSize >> 20, (unsigned long long)g.fbMc, (unsigned long long)g.fbPa);
    return true;
}

void print_state(const Gpu &g) {
    const struct { const char *name; uint32_t reg; } regs[] = {
        {"PSP C2PMSG_33 (boot firmware)", REG(MP0, MP0_SMN_C2PMSG_33)},
        {"PSP C2PMSG_35 (bootloader)", REG(MP0, MP0_SMN_C2PMSG_35)},
        {"PSP C2PMSG_64 (ring command)", REG(MP0, MP0_SMN_C2PMSG_64)},
        {"PSP C2PMSG_81 (OS sign of life)", REG(MP0, MP0_SMN_C2PMSG_81)},
        {"SMU C2PMSG_90 (response)", REG(MP1, MP1_SMN_C2PMSG_90)},
        {"RLC_RLCS_BOOTLOAD_STATUS", REG(GC, RLC_RLCS_BOOTLOAD_STATUS)},
        {"RLC_CNTL", REG(GC, RLC_CNTL)},
        {"RLC_STAT", REG(GC, RLC_STAT)},
        {"GRBM_STATUS", REG(GC, GRBM_STATUS)},
        {"GRBM_STATUS2", REG(GC, GRBM_STATUS2)},
        {"CP_STAT", REG(GC, CP_STAT)},
        {"CP_ME_CNTL", REG(GC, CP_ME_CNTL)},
        {"CP_MEC_CNTL", REG(GC, CP_MEC_CNTL)},
        {"CP_RB0_CNTL", REG(GC, CP_RB0_CNTL)},
        {"CP_RB0_RPTR", REG(GC, CP_RB0_RPTR)},
        {"CP_RB0_WPTR", REG(GC, CP_RB0_WPTR)},
        {"GB_ADDR_CONFIG", REG(GC, GB_ADDR_CONFIG)},
        {"GCVM_CONTEXT0_CNTL", REG(GC, GCVM_CONTEXT0_CNTL)},
        {"GCMC_VM_MX_L1_TLB_CNTL", REG(GC, GCMC_VM_MX_L1_TLB_CNTL)},
        {"GCVM fault status", REG(GC, GCVM_L2_PROTECTION_FAULT_STATUS)},
        {"GCVM fault page (low)", REG(GC, GCVM_L2_PROTECTION_FAULT_ADDR_LO32)},
        {"GCVM fault page (high)", REG(GC, GCVM_L2_PROTECTION_FAULT_ADDR_HI32)},
        {"MMVM fault status", REG(MMHUB, MMVM_L2_PROTECTION_FAULT_STATUS)},
    };
    for (const auto &r : regs) printf("  %-32s [0x%05x] 0x%08x\n", r.name, r.reg, g.rd(r.reg));
}

// ---------------------------------------------------------------------------
// Firmware files (amdgpu_ucode.h). Every field is a little-endian dword at a fixed offset.
// ---------------------------------------------------------------------------
struct Image {
    std::string name;
    uint32_t type = 0; // GFX_FW_TYPE_*, or the bootloader's command
    std::vector<uint8_t> data;
};
struct Firmware {
    std::vector<Image> boot; // for the PSP's bootloader, in order
    Image toc, smu;
    std::vector<Image> ip; // for GFX_CMD_ID_LOAD_IP_FW, in Linux's order; RLC_G is last
};

bool load_file(const std::string &path, std::vector<uint8_t> &out) {
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) {
        printf("cannot open %s\n", path.c_str());
        return false;
    }
    uint8_t buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) out.insert(out.end(), buf, buf + n);
    fclose(f);
    const Bytes b{out};
    if (out.size() < 256 || b.u32(0) != out.size()) { // common_firmware_header.size_bytes
        printf("%s is not a whole amdgpu firmware file\n", path.c_str());
        return false;
    }
    return true;
}
bool cut(const std::vector<uint8_t> &file, const std::string &name, uint32_t type, uint32_t off, uint32_t bytes,
         Image &out) {
    if (!bytes || off > file.size() || bytes > file.size() - off) {
        printf("%s: bad image (offset %u, %u bytes)\n", name.c_str(), off, bytes);
        return false;
    }
    out.name = name;
    out.type = type;
    out.data.assign(file.begin() + off, file.begin() + off + bytes);
    return true;
}

bool load_firmware(const char *dir, Firmware &fw) {
    const std::string prefix = std::string(dir) + "/navy_flounder_";
    auto file = [&](const char *name, std::vector<uint8_t> &out, uint16_t major, uint16_t minor) {
        out.clear();
        if (!load_file(prefix + name + ".bin", out)) return false;
        const Bytes b{out};
        if (b.u16(8) != major || b.u16(10) < minor) {
            printf("%s: header version %u.%u, this code knows %u.%u\n", name, b.u16(8), b.u16(10), major, minor);
            return false;
        }
        printf("  %-5s version 0x%08x\n", name, b.u32(16));
        return true;
    };
    std::vector<uint8_t> f;
    // sos: psp_firmware_header_v1_3; each description is version, offset, size
    if (!file("sos", f, 1, 3)) return false;
    {
        const Bytes b{f};
        const uint32_t at = b.u32(24), sos = 32, toc = 44, kdb = 56, spl = 68;
        fw.boot.resize(4);
        if (!cut(f, "PSP key database", 0x80000, at + b.u32(kdb + 4), b.u32(kdb + 8), fw.boot[0]) ||
            !cut(f, "PSP SPL table", 0x10000000, at + b.u32(spl + 4), b.u32(spl + 8), fw.boot[1]) ||
            !cut(f, "PSP system driver", 0x10000, at, b.u32(sos + 4), fw.boot[2]) || // it ends where the OS starts
            !cut(f, "PSP secure OS", 0x20000, at + b.u32(sos + 4), b.u32(sos + 8), fw.boot[3]) ||
            !cut(f, "TOC", 0, at + b.u32(toc + 4), b.u32(toc + 8), fw.toc))
            return false;
    }
    if (!file("smc", f, 2, 0) || !cut(f, "SMU", GFX_FW_TYPE_SMU, Bytes{f}.u32(24), Bytes{f}.u32(20), fw.smu)) return false;

    auto add = [&](const char *name, uint32_t type, uint32_t off, uint32_t bytes) {
        Image i;
        if (!cut(f, name, type, off, bytes, i)) return false;
        fw.ip.push_back(std::move(i));
        return true;
    };
    const struct { const char *file, *name; uint32_t type; bool mec; } simple[] = {
        {"sdma", "SDMA", GFX_FW_TYPE_SDMA0, false}, {"ce", "CP CE", GFX_FW_TYPE_CP_CE, false},
        {"pfp", "CP PFP", GFX_FW_TYPE_CP_PFP, false}, {"me", "CP ME", GFX_FW_TYPE_CP_ME, false},
        {"mec", "CP MEC1", GFX_FW_TYPE_CP_MEC, true}, {"mec2", "CP MEC2", GFX_FW_TYPE_CP_MEC, true},
    };
    for (const auto &s : simple) {
        if (!file(s.file, f, 1, 0)) return false;
        const Bytes b{f};
        // gfx_firmware_header_v1_0: the MEC's jump table is not part of what the PSP takes
        const uint32_t jt = s.mec ? b.u32(40) * 4 : 0;
        if (jt >= b.u32(20) || !add(s.name, s.type, b.u32(24), b.u32(20) - jt)) return false;
    }
    if (!file("rlc", f, 2, 4)) return false;
    const Bytes b{f};
    // rlc_firmware_header_v2_4: v2_0 is 26 dwords, v2_1 adds 13, v2_2 4, v2_3 8 and v2_4 10
    constexpr uint32_t v21 = 26 * 4, v22 = v21 + 13 * 4, v23 = v22 + 4 * 4, v24 = v23 + 8 * 4;
    const struct { const char *name; uint32_t type, size, off; bool optional; } rlc[] = {
        {"global tap delays", GFX_FW_TYPE_GLOBAL_TAP_DELAYS, v24, v24 + 4, true},
        {"SE0 tap delays", GFX_FW_TYPE_SE0_TAP_DELAYS, v24 + 8, v24 + 12, true},
        {"SE1 tap delays", GFX_FW_TYPE_SE1_TAP_DELAYS, v24 + 16, v24 + 20, true},
        {"SE2 tap delays", GFX_FW_TYPE_SE2_TAP_DELAYS, v24 + 24, v24 + 28, true},
        {"SE3 tap delays", GFX_FW_TYPE_SE3_TAP_DELAYS, v24 + 32, v24 + 36, true},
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
// Memory hubs: gfxhub_v2_1_gart_enable and mmhub_v2_0_gart_enable for VMID 0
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
        v = mm##P##VM_L2_CNTL3_DEFAULT;                                                                            \
        SETF(v, P##VM_L2_CNTL3, BANK_SELECT, 9);                                                                   \
        SETF(v, P##VM_L2_CNTL3, L2_CACHE_BIGK_FRAGMENT_SIZE, 6);                                                   \
        (g).wr(REG(IP, P##VM_L2_CNTL3), v);                                                                        \
        v = mm##P##VM_L2_CNTL4_DEFAULT;                                                                            \
        SETF(v, P##VM_L2_CNTL4, VMC_TAP_PDE_REQUEST_PHYSICAL, 0);                                                  \
        SETF(v, P##VM_L2_CNTL4, VMC_TAP_PTE_REQUEST_PHYSICAL, 0);                                                  \
        (g).wr(REG(IP, P##VM_L2_CNTL4), v);                                                                        \
        v = mm##P##VM_L2_CNTL5_DEFAULT;                                                                            \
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
        const uint32_t next = mm##P##VM_INVALIDATE_ENG1_ADDR_RANGE_LO32 - mm##P##VM_INVALIDATE_ENG0_ADDR_RANGE_LO32; \
        for (uint32_t i = 0; i < 18; ++i) {                                                                        \
            (g).wr(REG(IP, P##VM_INVALIDATE_ENG0_ADDR_RANGE_LO32) + i * next, 0xffffffff);                         \
            (g).wr(REG(IP, P##VM_INVALIDATE_ENG0_ADDR_RANGE_HI32) + i * next, 0x1f);                               \
        }                                                                                                          \
    } while (0)

// gmc_v10_0_flush_gpu_tlb for VMIDs 0 and 1 on engine 17, without the semaphore (power gating is off).
#define FLUSH_HUB(g, IP, P, ok)                                                                                    \
    do {                                                                                                           \
        const uint32_t eng = 17 * (mm##P##VM_INVALIDATE_ENG1_REQ - mm##P##VM_INVALIDATE_ENG0_REQ);                 \
        const uint32_t req = FIELD(P##VM_INVALIDATE_ENG0_REQ, PER_VMID_INVALIDATE_REQ, 3) |                        \
                             FIELD(P##VM_INVALIDATE_ENG0_REQ, INVALIDATE_L2_PTES, 1) |                             \
                             FIELD(P##VM_INVALIDATE_ENG0_REQ, INVALIDATE_L2_PDE0, 1) |                             \
                             FIELD(P##VM_INVALIDATE_ENG0_REQ, INVALIDATE_L2_PDE1, 1) |                             \
                             FIELD(P##VM_INVALIDATE_ENG0_REQ, INVALIDATE_L2_PDE2, 1) |                             \
                             FIELD(P##VM_INVALIDATE_ENG0_REQ, INVALIDATE_L1_PTES, 1);                              \
        (g).wr(REG(IP, P##VM_INVALIDATE_ENG0_REQ) + eng, req);                                                     \
        ok = wait_reg(g, REG(IP, P##VM_INVALIDATE_ENG0_ACK) + eng, 1, 1, 100);                                     \
    } while (0)

// The start of VRAM is also at its offset, for radeonsi's buffers with 32-bit addresses; address 0 stays a fault.
uint64_t low_vram(const Gpu &g) {
    // As far as the host window: every app's renderer needs a piece, and with ten apps open 2 GiB was too little.
    const uint64_t most = !g.bus.hostBytes ? 2048 * kMiB : g.bus.hostBus < 4096 * kMiB ? g.bus.hostBus : 4096 * kMiB;
    return most < g.memBytes ? most : g.memBytes;
}

// The display engine, read only: which timing generators run, and what the hubs scan out. dcn_3_0_0_offset.h;
// instances 0 to 5 are evenly spaced.
#define DCN_REG(block, name, i) (REG(DMU, block##0_##name) + (i) * (mm##block##1_##name - mm##block##0_##name))
void print_display(const Gpu &g, const char *when) {
    uint32_t running = 0, before[6], after[6];
    for (unsigned i = 0; i < 6; ++i) {
        running |= (g.rd(DCN_REG(OTG, OTG_CONTROL, i)) >> 16 & 1) << i; // OTG_CURRENT_MASTER_EN_STATE
        before[i] = g.rd(DCN_REG(OTG, OTG_STATUS_FRAME_COUNT, i));
    }
    if (running) sleep_us(50000);
    printf("Display %s: %s", when, running ? "" : "no timing generator runs\n");
    for (unsigned i = 0; i < 6; ++i) {
        if (!(running >> i & 1)) continue;
        after[i] = g.rd(DCN_REG(OTG, OTG_STATUS_FRAME_COUNT, i));
        printf("OTG%u %u frames in 50 ms, ", i, after[i] - before[i]);
    }
    if (running) printf("VM fault 0x%x\n", g.rd(REG(DMU, DCN_VM_FAULT_STATUS)));
}
bool start_memory_hubs(Gpu &g) {
    // The CE reads address 0 when a ring starts, and a fault there halts the CP: every page is one zeroed page of VRAM.
    // amdgpu_vm.h: AMDGPU_PTE_VALID, EXECUTABLE, READABLE, WRITEABLE; MTYPE_NV10(UC)
    const uint64_t pte = g.pa(kFaultPage) | 0x71 | uint64_t(kMtypeUc) << 48;
    for (uint64_t i = 0; i < kGartTableBytes; i += 8) {
        g.vw(kGartTable + i, uint32_t(pte));
        g.vw(kGartTable + i + 4, uint32_t(pte >> 32));
    }
    // Shaders run in VMID 1, whose table maps all of VRAM at its MC address, so one address works in both VMIDs. One
    // level of 2 MiB pages (AMDGPU_PDE_PTE, fragment 9), MTYPE_NC as Linux has it; everything else faults.
    const uint64_t vmEnd = g.fbMc + g.memBytes;
    if (kVmTable + vmEnd / kHugePage * 8 > kVmTableEnd) {
        printf("VRAM lies too high for the page table (MC 0x%llx)\n", (unsigned long long)g.fbMc);
        return false;
    }
    // The host window is there too, at its bus address: AMDGPU_PTE_SYSTEM and SNOOPED, as Linux maps cached host memory.
    const uint64_t host = g.bus.hostBus, hostEnd = host + g.bus.hostBytes;
    if ((host | hostEnd) % kHugePage || hostEnd < host || hostEnd > g.fbMc) {
        printf("The host window 0x%llx+0x%llx does not fit the page table\n", (unsigned long long)host,
               (unsigned long long)g.bus.hostBytes);
        return false;
    }
    const uint64_t low = low_vram(g);
    for (uint64_t va = 0; va < vmEnd; va += kHugePage) {
        constexpr uint64_t bits = 0x71 | 9u << 7 | 1ull << 54;
        const uint64_t e = va >= g.fbMc                 ? g.pa(va - g.fbMc) | bits
                           : va >= host && va < hostEnd ? va | bits | 6
                           : va && va < low             ? g.pa(va) | bits
                                                        : 0;
        g.vw(kVmTable + va / kHugePage * 8, uint32_t(e));
        g.vw(kVmTable + va / kHugePage * 8 + 4, uint32_t(e >> 32));
    }
    g.fill(kFaultPage, 0x1000, 0);
    g.wr(REG(NBIO, BIF_FB_EN), BIF_FB_EN__FB_READ_EN_MASK | BIF_FB_EN__FB_WRITE_EN_MASK);
    g.flush();
    SETUP_HUB(g, GC, GC);
    SETUP_HUB(g, MMHUB, MM);
    uint32_t v = g.rd(REG(HDP, HDP_MISC_CNTL)); // hdp_v5_0_init_registers
    g.wr(REG(HDP, HDP_MISC_CNTL), v | HDP_MISC_CNTL__FLUSH_INVALIDATE_CACHE_MASK);
    g.flush();
    // gfxhub_v2_1_setup_vmid_config; a fault reads zeros from the fault page and goes on
    const uint64_t pt = g.pa(kVmTable) | 1, end = (vmEnd - 1) >> 12;
    v = g.rd(REG(GC, GCVM_CONTEXT1_CNTL));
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
    bool mm = false, gc = false;
    FLUSH_HUB(g, MMHUB, MM, mm);
    FLUSH_HUB(g, GC, GC, gc);
    printf("Memory hubs: GC TLB flush %s, MM TLB flush %s\n", gc ? "ok" : "TIMED OUT", mm ? "ok" : "TIMED OUT");
    return gc && mm;
}

// ---------------------------------------------------------------------------
// PSP (psp_v11_0.c, amdgpu_psp.c)
// ---------------------------------------------------------------------------
bool bootloader_ready(const Gpu &g, int ms) {
    return wait_reg(g, REG(MP0, MP0_SMN_C2PMSG_35), 0x8000ffff, 0x80000000, ms);
}

// The PSP trains the GDDR6 links before its OS starts, if the VBIOS asks for it (psp_v11_0_memory_training).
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
    printf("Memory training %s; data signature 0x%08x (want 0x%08x)\n", ok ? "finished" : "TIMED OUT", header,
           kTrainSignature);
    return ok;
}

bool start_psp_os(const Gpu &g, const Firmware &fw) {
    const uint32_t sol = REG(MP0, MP0_SMN_C2PMSG_81);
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
        const bool ok = os ? wait_for([&] { return g.rd(sol) != 0; }, 2000) : bootloader_ready(g, 2000);
        printf("  %-24s %6zu bytes: %s\n", i.name.c_str(), i.data.size(), ok ? "accepted" : "TIMED OUT");
        if (!ok) return false;
    }
    printf("The PSP's OS runs (C2PMSG_81 0x%08x, version 0x%08x)\n", g.rd(sol), g.rd(REG(MP0, MP0_SMN_C2PMSG_58)));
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
    return g.rd(response) == 1; // PPSMC_Result_OK, DALSMC_Result_OK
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
    if (!tmr || kTmr + tmr > kWorkEnd) return false;

    // On MP0 11.0.11 the SMU comes before the trusted memory (pmfw_centralized_cstate_management).
    if (!load_ip_firmware(g, fw.smu, kImages)) return false;
    // smnMP1_FIRMWARE_FLAGS in the MP1_Public aperture (smu_v11_0.h)
    const bool alive = wait_for([&] { return g.smn(0x03b00000 | 0x3010024) & 1; }, 1000);
    uint32_t version = 0, interface = 0;
    const bool talks = smu_message(g, 2, 0, version) && smu_message(g, 3, 0, interface); // PPSMC_MSG_GetSmuVersion...
    printf("  SMU: %s, %s, firmware %u.%u.%u, interface 0x%x\n", alive ? "running" : "NOT RUNNING",
           talks ? "answers" : "DOES NOT ANSWER", version >> 16 & 0xff, version >> 8 & 0xff, version & 0xff, interface);

    cmd = {};
    cmd.cmd_id = GFX_CMD_ID_SETUP_TMR;
    auto &t = cmd.cmd.cmd_setup_tmr;
    t.buf_phy_addr_lo = uint32_t(g.mc(kTmr));
    t.buf_phy_addr_hi = uint32_t(g.mc(kTmr) >> 32);
    t.buf_size = tmr;
    t.bitfield.virt_phy_addr = 1;
    t.system_phy_addr_lo = uint32_t(g.pa(kTmr));
    t.system_phy_addr_hi = uint32_t(g.pa(kTmr) >> 32);
    if (!psp_command(g, "trusted memory", cmd)) return false;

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
// The SMU's messages
// ---------------------------------------------------------------------------
bool smu_call(const Gpu &g, const char *what, uint32_t msg, uint32_t arg, uint32_t *out = nullptr) {
    uint32_t v = 0;
    const bool ok = smu_message(g, msg, arg, v);
    if (!ok) printf("  SMU: %s (0x%x, argument 0x%x) FAILED, response 0x%x\n", what, msg, arg, g.rd(REG(MP1, MP1_SMN_C2PMSG_90)));
    if (out) *out = v;
    return ok;
}
bool smu_features(const Gpu &g, uint64_t &on) {
    uint32_t lo = 0, hi = 0;
    if (!smu_call(g, "read features", PPSMC_MSG_GetRunningSmuFeaturesLow, 0, &lo) ||
        !smu_call(g, "read features", PPSMC_MSG_GetRunningSmuFeaturesHigh, 0, &hi))
        return false;
    on = uint64_t(hi) << 32 | lo;
    return true;
}
// Asks for the voltage that display clocks of `mhz` need. The display's own clocks and its fetch clock (DCEFCLK) are one
// feature of the SMU's; the fetch clock is held at its highest, as the memory clock is.
// The SMU takes the display's clocks only through the display driver's own mailbox (dcn30_clk_mgr_smu_msg.c, dalsmc.h):
// it refuses them on the other one (measured). It answers with the MHz it set.
bool hold_display_clock(const Gpu &g, const char *what, uint32_t clk, uint32_t mhz) {
    constexpr uint32_t kSetHardMinByFreq = 9;
    const uint32_t response = REG(MP1, MP1_SMN_C2PMSG_52);
    uint32_t got = 0;
    const bool ok = mailbox(g, REG(MP1, MP1_SMN_C2PMSG_74), REG(MP1, MP1_SMN_C2PMSG_51), response, kSetHardMinByFreq,
                            clk << 16 | mhz, got) && got + mhz / 100 >= mhz; // rounding
    if (ok) printf("  %s held at %u MHz\n", what, got);
    else printf("  SMU: %s at %u MHz FAILED, response 0x%x, %u MHz\n", what, mhz, g.rd(response), got);
    return ok;
}

bool display_power(const Gpu &g, uint32_t mhz) {
    uint64_t on = 0;
    uint32_t top = 0, fetch = 0;
    if (!g.rd(REG(MP0, MP0_SMN_C2PMSG_81)) || !smu_features(g, on) || !(on >> FEATURE_DPM_DCEFCLK_BIT & 1)) {
        printf("This mode needs the power management of a newer gfx-init\n");
        return false;
    }
    if (!smu_call(g, "highest display clock", PPSMC_MSG_GetMaxDpmFreq, uint32_t(PPCLK_DISPCLK) << 16, &top) ||
        !smu_call(g, "highest fetch clock", PPSMC_MSG_GetMaxDpmFreq, uint32_t(PPCLK_DCEFCLK) << 16, &fetch))
        return false;
    if (mhz > top) return printf("The card's display clock ends at %u MHz, not the %u this mode needs\n", top, mhz), false;
    return hold_display_clock(g, "fetch clock", PPCLK_DCEFCLK, fetch & 0xffff) &&
           hold_display_clock(g, "pipe clock", PPCLK_PIXCLK, mhz) && hold_display_clock(g, "display clock", PPCLK_DISPCLK, mhz);
}

#include "gfx10_display.inc"

// ---------------------------------------------------------------------------
// Power management (amdgpu_smu.c, smu_v11_0.c and sienna_cichlid_ppt.c): the SMU gets the card's power table and
// then sets clocks, voltages and the fan by itself.
// ---------------------------------------------------------------------------
constexpr uint64_t f(unsigned bit) { return 1ull << bit; }
// Linux's set without what this start can't support yet:
// - data fabric or display sleep: nothing here gives the display engine watermarks for them.
// - GFXOFF and deep sleep: the kernel driver writes the ring's registers without waking the engine first.
// - PCIe link levels, video and BACO: unused.
constexpr uint64_t kSmuFeatures =
    f(FEATURE_DPM_PREFETCHER_BIT) | f(FEATURE_DPM_GFXCLK_BIT) | f(FEATURE_DPM_GFX_GPO_BIT) | f(FEATURE_DPM_UCLK_BIT) |
    f(FEATURE_MEM_VDDCI_SCALING_BIT) | f(FEATURE_MEM_MVDD_SCALING_BIT) | f(FEATURE_DPM_FCLK_BIT) |
    f(FEATURE_DPM_SOCCLK_BIT) | f(FEATURE_DPM_MP0CLK_BIT) | f(FEATURE_DPM_DCEFCLK_BIT) | f(FEATURE_PPT_BIT) |
    f(FEATURE_TDC_BIT) |
    f(FEATURE_VR0HOT_BIT) | f(FEATURE_FW_CTF_BIT) | f(FEATURE_FAN_CONTROL_BIT) | f(FEATURE_THERMAL_BIT) |
    f(FEATURE_GFX_SS_BIT) | f(FEATURE_APCC_DFLL_BIT);
// Without these the card must not leave its boot clocks: they limit power and heat, and run the fan.
constexpr uint64_t kSmuGuards =
    f(FEATURE_PPT_BIT) | f(FEATURE_TDC_BIT) | f(FEATURE_FW_CTF_BIT) | f(FEATURE_FAN_CONTROL_BIT) | f(FEATURE_THERMAL_BIT);
constexpr uint32_t kSmuToolBytes = 0x19000; // smu_v11_0.h SMU11_TOOL_SIZE
static_assert(sizeof(PPTable_t) == 1668 && kSmuTable + sizeof(PPTable_t) <= kSmuTools);

// The SKU part comes from powerplayinfo, the board part from smc_dpm_info (sienna_cichlid_append_powerplay_table).
bool power_table(const Gfx10Vbios &vbios, PPTable_t &t) {
    const uint8_t *p = vbios.powerPlay, *b = vbios.board;
    if (!p || !b) return false;
    const auto u16 = [](const uint8_t *at) { return uint32_t(at[0] | at[1] << 8); };
    const uint32_t bytes = u16(p), at = u16(p + 5); // smu_11_0_7_powerplay_table: size, then table_size
    constexpr size_t kBoard = offsetof(PPTable_t, I2cControllers);
    constexpr size_t kBoardBytes = offsetof(PPTable_t, BoardReserved) + sizeof t.BoardReserved - kBoard;
    if (at < 7 || bytes != at + sizeof t || u16(b) != 4 + kBoardBytes) {
        printf("  the VBIOS's power tables have unknown sizes (%u bytes with %u before the SMU's part, %u)\n", bytes, at, u16(b));
        return false;
    }
    memcpy(&t, p + at, sizeof t);
    memcpy(reinterpret_cast<uint8_t *>(&t) + kBoard, b + 4, kBoardBytes);
    return true;
}

// The SMU's settings per workload, for the engine clock (sienna_cichlid_get_power_profile_mode).
bool read_profile(const Gpu &g, unsigned workload, DpmActivityMonitorCoeffInt_t &c) {
    if (!smu_call(g, "read a workload profile", PPSMC_MSG_TransferTableSmu2Dram, TABLE_ACTIVITY_MONITOR_COEFF | workload << 16))
        return false;
    g.invalidate();
    for (size_t i = 0; i < sizeof c; i += 4) {
        const uint32_t v = g.vr(kSmuTable + i);
        memcpy(reinterpret_cast<uint8_t *>(&c) + i, &v, 4);
    }
    return true;
}
// Short bursts of compute (Geekbench, llama.cpp with layers on the CPU) never pass the default profile's target of 70%
// load, so the engine stays at 500 MHz; the SMU's compute profile holds it high when idle too, 107 W. This one aims for
// 10% and reacts four times as strongly: full clocks for the bursts, 35 W at rest.
bool burst_profile(const Gpu &g) {
    DpmActivityMonitorCoeffInt_t c;
    if (!read_profile(g, WORKLOAD_PPLIB_CUSTOM_BIT, c)) return false;
    c.Gfx_IdleHystLimit = 1;
    c.Gfx_BoosterFreq = 1000;
    c.Gfx_PD_Data_time_constant = 10;
    c.Gfx_PD_Data_limit_c = 10u << 16;
    c.Gfx_PD_Data_error_coeff = uint32_t(-4) << 16;
    for (size_t i = 0; i < sizeof c; i += 4) {
        uint32_t v;
        memcpy(&v, reinterpret_cast<uint8_t *>(&c) + i, 4);
        g.vw(kSmuTable + i, v);
    }
    g.flush();
    return smu_call(g, "write the burst profile", PPSMC_MSG_TransferTableDram2Smu,
                    TABLE_ACTIVITY_MONITOR_COEFF | WORKLOAD_PPLIB_CUSTOM_BIT << 16) &&
           smu_call(g, "set the burst profile", PPSMC_MSG_SetWorkloadMask, 1u << WORKLOAD_PPLIB_CUSTOM_BIT);
}

// False only when the SMU has stopped answering: without power management the card runs on at its boot clocks.
bool start_power(const Gpu &g, const Gfx10Vbios &vbios, const Gfx10Power &power) {
    PPTable_t t;
    if (power.off || !power_table(vbios, t)) {
        printf("Power management is off: the card stays at its boot clocks\n");
        return true;
    }
    const uint64_t want = power.features ? power.features : kSmuFeatures;
    if ((want & kSmuGuards) != kSmuGuards) {
        printf("Refused: SMU features 0x%llx lack a power, temperature or fan limit (0x%llx)\n", (unsigned long long)want,
               (unsigned long long)kSmuGuards);
        return true;
    }
    printf("Power management: up to %u MHz engine, %u W, %u C hotspot\n", t.FreqTableGfx[1], t.SocketPowerLimitAc[0],
           t.TemperatureLimit[TEMP_HOTSPOT]);
    g.fill(kSmuTools, kSmuToolBytes, 0);
    g.copy(kSmuTable, &t, sizeof t);
    g.flush();
    uint64_t on = 0;
    uint32_t v = 0;
    bool ok = smu_call(g, "table address", PPSMC_MSG_SetDriverDramAddrHigh, uint32_t(g.mc(kSmuTable) >> 32)) &&
              smu_call(g, "table address", PPSMC_MSG_SetDriverDramAddrLow, uint32_t(g.mc(kSmuTable))) &&
              smu_call(g, "tools address", PPSMC_MSG_SetToolsDramAddrHigh, uint32_t(g.mc(kSmuTools) >> 32)) &&
              smu_call(g, "tools address", PPSMC_MSG_SetToolsDramAddrLow, uint32_t(g.mc(kSmuTools))) &&
              smu_call(g, "power table", PPSMC_MSG_TransferTableDram2Smu, TABLE_PPTABLE) &&
              smu_call(g, "voltage calibration", PPSMC_MSG_RunDcBtc, 0) &&
              smu_call(g, "allowed features", PPSMC_MSG_SetAllowedFeaturesMaskHigh, uint32_t(want >> 32)) &&
              smu_call(g, "allowed features", PPSMC_MSG_SetAllowedFeaturesMaskLow, uint32_t(want)) &&
              smu_call(g, "enable features", PPSMC_MSG_EnableAllSmuFeatures, 0) && smu_features(g, on);
    if (ok) printf("  features on: 0x%llx of 0x%llx\n", (unsigned long long)on, (unsigned long long)want);
    if (ok && (on & kSmuGuards) != kSmuGuards) {
        printf("  a power, temperature or fan limit did not come on\n");
        ok = false;
    }
    // The memory stays at its highest clock: a change without display watermarks can disturb the picture. Without this
    // feature the SMU leaves the memory at a low clock (measured: a fifth of the copy speed at boot).
    if (ok && (on & f(FEATURE_DPM_UCLK_BIT))) {
        const uint32_t clk = uint32_t(PPCLK_UCLK) << 16;
        ok = smu_call(g, "highest memory clock", PPSMC_MSG_GetMaxDpmFreq, clk, &v) &&
             smu_call(g, "hold the memory clock", PPSMC_MSG_SetHardMinByFreq, clk | (v & 0xffff));
        if (ok) printf("  memory held at %u MHz\n", v);
    }
    // Nor may the display's fetch clock fall below what the running mode needs. Without a hold it stays at its boot clock.
    if (ok && (on & f(FEATURE_DPM_DCEFCLK_BIT)) &&
        !(smu_call(g, "highest fetch clock", PPSMC_MSG_GetMaxDpmFreq, uint32_t(PPCLK_DCEFCLK) << 16, &v) &&
          hold_display_clock(g, "fetch clock", PPCLK_DCEFCLK, v & 0xffff))) {
        printf("  no display clock control: modes above 1080p60 will be refused\n");
        ok = smu_call(g, "disable display clock control", PPSMC_MSG_DisableSmuFeaturesLow, uint32_t(f(FEATURE_DPM_DCEFCLK_BIT)));
    }
    // PPT0 on mains power (smu_v11_0_set_power_limit); the card's own limit is the most this asks for
    if (ok && power.limitW)
        ok = smu_call(g, "power limit", PPSMC_MSG_SetPptLimit, std::min<uint32_t>(power.limitW, t.SocketPowerLimitAc[0]));
    if (ok && power.maxMHz)
        ok = smu_call(g, "highest engine clock", PPSMC_MSG_SetSoftMaxByFreq,
                      uint32_t(PPCLK_GFXCLK) << 16 | std::min<uint32_t>(power.maxMHz, t.FreqTableGfx[1]));
    if (ok && !burst_profile(g)) printf("  no burst profile: short jobs will run at low clocks\n");
    if (ok) return true;
    printf("  power management FAILED: back to the boot clocks\n");
    return smu_call(g, "disable features", PPSMC_MSG_DisableAllSmuFeatures, 0, &v);
}

bool print_metrics(const Gpu &g) {
    if (!smu_call(g, "read metrics", PPSMC_MSG_TransferTableSmu2Dram, TABLE_SMU_METRICS)) return false;
    g.invalidate();
    SmuMetrics_V2_t m; // the layout of Navi 22 firmware from 65.45.0 on (sienna_cichlid_get_smu_metrics_data)
    for (size_t i = 0; i < sizeof m; i += 4) {
        const uint32_t v = g.vr(kSmuTable + i);
        memcpy(reinterpret_cast<uint8_t *>(&m) + i, &v, 4);
    }
    printf("engine %u MHz (average %u), memory %u, fabric %u, SoC %u; load %u%%, memory %u%%\n", m.CurrClock[PPCLK_GFXCLK],
           m.AverageGfxclkFrequencyPreDs, m.CurrClock[PPCLK_UCLK], m.CurrClock[PPCLK_FCLK], m.CurrClock[PPCLK_SOCCLK],
           m.AverageGfxActivity, m.AverageUclkActivity);
    printf("%u W; edge %u C, hotspot %u C, memory %u C, regulator %u C; fan %u rpm (%u%%)\n", m.AverageSocketPower,
           m.TemperatureEdge, m.TemperatureHotspot, m.TemperatureMem, m.TemperatureVrGfx, m.CurrFanSpeed, m.CurrFanPwm);
    for (unsigned i = 0; i < THROTTLER_COUNT; ++i) {
        const char *what = i == THROTTLER_PPT0_BIT ? "power" : i == THROTTLER_TDC_GFX_BIT ? "engine current" :
                           i == THROTTLER_TEMP_HOTSPOT_BIT ? "hotspot temperature" : "THROTTLER bit";
        if (m.ThrottlingPercentage[i]) printf("  held back by its limit: %s (%u), %u%%\n", what, i, m.ThrottlingPercentage[i]);
    }
    return true;
}

// ---------------------------------------------------------------------------
// GFX (gfx_v10_0.c)
// ---------------------------------------------------------------------------
struct Golden { uint32_t reg, mask, value; };
void golden_settings(const Gpu &g) {
#define G(name, mask, value) {REG(GC, name), mask, value}
    const Golden table[] = { // golden_settings_gc_10_3_2
        G(CGTT_SPI_CS_CLK_CTRL_NV, 0xff7f0fff, 0x78000100), G(CGTT_SPI_PS_CLK_CTRL, 0xff7f0fff, 0x78000100),
        G(CGTT_SPI_RA0_CLK_CTRL_NV, 0xff7f0fff, 0x30000100), G(CGTT_SPI_RA1_CLK_CTRL_NV, 0xff7f0fff, 0x7e000100),
        G(CPF_GCR_CNTL, 0x0007ffff, 0x0000c000), G(DB_DEBUG3, 0xffffffff, 0x00000280),
        G(DB_DEBUG4, 0xffffffff, 0x00800000), G(DB_EXCEPTION_CONTROL, 0x7fff0f1f, 0x00b80000),
        G(GCR_GENERAL_CNTL, 0x1ff1ffff, 0x00000500), G(GCUTCL2_CGTT_CLK_CTRL_NV, 0xffffffff, 0xff008080),
        G(GCVM_L2_CGTT_CLK_CTRL_NV, 0xffff8fff, 0xff008080), G(GE_PC_CNTL, 0x003fffff, 0x00280400),
        G(GL2A_ADDR_MATCH_MASK, 0xffffffff, 0xffffffcf), G(GL2C_ADDR_MATCH_MASK, 0xffffffff, 0xffffffcf),
        G(GL2C_CM_CTRL1, 0xff8fff0f, 0x580f1008), G(GL2C_CTRL3_NV, 0xf7ffffff, 0x00f80988),
        G(PA_CL_ENHANCE, 0xf17fffff, 0x01200007), G(PA_SC_BINNER_TIMEOUT_COUNTER, 0xffffffff, 0x00000800),
        G(PA_SC_ENHANCE_2, 0xffffffbf, 0x00000820), G(SPI_CONFIG_CNTL_1, 0xffffffff, 0x00070104),
        G(SPI_START_PHASE, 0x000000ff, 0x00000004), G(SQ_CONFIG, 0xe07df47f, 0x00180070),
        G(SQ_PERFCOUNTER0_SELECT, 0xf0f001ff, 0), G(SQ_PERFCOUNTER1_SELECT, 0xf0f001ff, 0),
        G(SQ_PERFCOUNTER10_SELECT, 0xf0f001ff, 0), G(SQ_PERFCOUNTER11_SELECT, 0xf0f001ff, 0),
        G(SQ_PERFCOUNTER12_SELECT, 0xf0f001ff, 0), G(SQ_PERFCOUNTER13_SELECT, 0xf0f001ff, 0),
        G(SQ_PERFCOUNTER14_SELECT, 0xf0f001ff, 0), G(SQ_PERFCOUNTER15_SELECT, 0xf0f001ff, 0),
        G(SQ_PERFCOUNTER2_SELECT, 0xf0f001ff, 0), G(SQ_PERFCOUNTER3_SELECT, 0xf0f001ff, 0),
        G(SQ_PERFCOUNTER4_SELECT, 0xf0f001ff, 0), G(SQ_PERFCOUNTER5_SELECT, 0xf0f001ff, 0),
        G(SQ_PERFCOUNTER6_SELECT, 0xf0f001ff, 0), G(SQ_PERFCOUNTER7_SELECT, 0xf0f001ff, 0),
        G(SQ_PERFCOUNTER8_SELECT, 0xf0f001ff, 0), G(SQ_PERFCOUNTER9_SELECT, 0xf0f001ff, 0),
        G(TA_CNTL_AUX_NV, 0xfff7ffff, 0x01030000), G(UTCL1_CTRL, 0xffbfffff, 0x00a00000),
        G(VGT_GS_MAX_WAVE_ID, 0x00000fff, 0x000003ff),
        G(LDS_CONFIG, 0x00000020, 0x00000020), // Linux: "fixes a GPU hang on Navy Flounder"
    };
#undef G
    for (const Golden &e : table)
        g.wr(e.reg, e.mask == 0xffffffff ? e.value : (g.rd(e.reg) & ~e.mask) | (e.value & e.mask));
}

// User drivers write the old addresses of seven registers; the GRBM's CAM sends them to the new ones.
void remap_grbm_cam(const Gpu &g) {
    const uint32_t ring = REG(GC, VGT_ESGS_RING_SIZE), user = REG(GC, VGT_ESGS_RING_SIZE_UMD);
    const uint32_t old = g.rd(ring);
    g.wr(ring, 0);
    g.wr(user, 0xdeadbeef);
    if (g.rd(ring) == 0xdeadbeef) {
        g.wr(user, old);
        return;
    }
    g.wr(ring, old);
    const uint32_t map[][2] = {
        {REG(GC, VGT_TF_RING_SIZE_UMD), REG(GC, VGT_TF_RING_SIZE)},
        {REG(GC, VGT_TF_MEMORY_BASE_UMD), REG(GC, VGT_TF_MEMORY_BASE)},
        {REG(GC, VGT_TF_MEMORY_BASE_HI_UMD), REG(GC, VGT_TF_MEMORY_BASE_HI)},
        {REG(GC, VGT_HS_OFFCHIP_PARAM_UMD), REG(GC, VGT_HS_OFFCHIP_PARAM)},
        {user, ring},
        {REG(GC, VGT_GSVS_RING_SIZE_UMD), REG(GC, VGT_GSVS_RING_SIZE)},
        {REG(GC, SPI_CONFIG_CNTL_REMAP), REG(GC, SPI_CONFIG_CNTL)},
    };
    g.wr(REG(GC, GRBM_CAM_INDEX), 0); // advances by itself after each entry
    for (const auto &m : map) {
        g.wr(REG(GC, GRBM_CAM_DATA_UPPER), 0);
        g.wr(REG(GC, GRBM_CAM_DATA), m[0] << GRBM_CAM_DATA__CAM_ADDR__SHIFT | m[1] << GRBM_CAM_DATA__CAM_REMAPADDR__SHIFT);
    }
}

void select_vmid(const Gpu &g, uint32_t vmid) { g.wr(REG(GC, GRBM_GFX_CNTL), FIELD(GRBM_GFX_CNTL, VMID, vmid)); }

void set_constants(const Gpu &g) { // gfx_v10_0_constants_init
    uint32_t v = g.rd(REG(GC, GRBM_CNTL));
    g.wr(REG(GC, GRBM_CNTL), SETF(v, GRBM_CNTL, READ_TIMEOUT, 0xff));
    for (uint32_t vmid = 0; vmid < 16; ++vmid) {
        select_vmid(g, vmid);
        g.wr(REG(GC, SH_MEM_CONFIG), // 64-bit addresses, unaligned access allowed
             FIELD(SH_MEM_CONFIG, ALIGNMENT_MODE, 3) | FIELD(SH_MEM_CONFIG, INITIAL_INST_PREFETCH, 3));
        if (vmid) g.wr(REG(GC, SH_MEM_BASES), 0x60006000);
    }
    select_vmid(g, 0);
    for (uint32_t vmid = 1; vmid < 16; ++vmid) {
        g.wr(REG(GC, GDS_VMID0_BASE) + 2 * vmid, 0);
        g.wr(REG(GC, GDS_VMID0_SIZE) + 2 * vmid, 0);
        g.wr(REG(GC, GDS_GWS_VMID0) + vmid, 0);
        g.wr(REG(GC, GDS_OA_VMID0) + vmid, 0);
    }
}

std::vector<uint32_t> clear_state() { // gfx_v10_0_get_csb_buffer
    std::vector<uint32_t> p{PACKET3(PACKET3_PREAMBLE_CNTL, 0), uint32_t(PACKET3_PREAMBLE_BEGIN_CLEAR_STATE),
                            PACKET3(PACKET3_CONTEXT_CONTROL, 1), 0x80000000, 0x80000000};
    for (const cs_section_def *s = gfx10_cs_data; s->section; ++s)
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

// Where each microcontroller runs: one address is a wait or a halt, a few are a polling loop.
void print_microcode(const Gpu &g) {
    const struct { const char *name; uint32_t reg; } pcs[] = {
        {"PFP", REG(GC, CP_PFP_INSTR_PNTR)}, {"ME", REG(GC, CP_ME_INSTR_PNTR)}, {"CE", REG(GC, CP_CE_INSTR_PNTR)},
        {"MEC1", REG(GC, CP_MEC1_INSTR_PNTR)}, {"MEC2", REG(GC, CP_MEC2_INSTR_PNTR)},
    };
    for (const auto &p : pcs) {
        std::map<uint32_t, unsigned> seen;
        for (int i = 0; i < 2000; ++i) ++seen[g.rd(p.reg)];
        printf("  %-4s at", p.name);
        int n = 0;
        for (const auto &e : seen)
            if (n++ < 12) printf(" 0x%x (%u)", e.first, e.second);
        printf("%s\n", n > 12 ? " ..." : "");
    }
    const struct { const char *name; uint32_t reg; } regs[] = {
        {"CP_ME_CNTL", REG(GC, CP_ME_CNTL)}, {"CP_INT_STATUS_RING0", REG(GC, CP_INT_STATUS_RING0)},
        {"CPG_UTCL1_STATUS", REG(GC, CPG_UTCL1_STATUS)}, {"CPF_UTCL1_STATUS", REG(GC, CPF_UTCL1_STATUS)},
        {"CPG_UTCL1_ERROR", REG(GC, CPG_UTCL1_ERROR)}, {"CP_FATAL_ERROR", REG(GC, CP_FATAL_ERROR)},
        {"CP_GFX_ERROR", REG(GC, CP_GFX_ERROR)}, {"CP_RB0_BASE", REG(GC, CP_RB0_BASE)},
        {"CP_RB0_BASE_HI", REG(GC, CP_RB0_BASE_HI)}, {"CP_RB_ACTIVE", REG(GC, CP_RB_ACTIVE)},
        {"GCVM fault", REG(GC, GCVM_L2_PROTECTION_FAULT_STATUS)},
    };
    for (const auto &r : regs) printf("  %-20s 0x%08x\n", r.name, g.rd(r.reg));
    printf("  CP_STAT 0x%08x BUSY 0x%08x STALLED 0x%08x 0x%08x 0x%08x\n", g.rd(REG(GC, CP_STAT)), g.rd(REG(GC, CP_BUSY_STAT)),
           g.rd(REG(GC, CP_STALLED_STAT1)), g.rd(REG(GC, CP_STALLED_STAT2)), g.rd(REG(GC, CP_STALLED_STAT3)));
}

bool start_gfx(Gpu &g) {
    if (!wait_for([&] {
            return g.rd(REG(GC, CP_STAT)) == 0 &&
                   g.rd(REG(GC, RLC_RLCS_BOOTLOAD_STATUS)) & RLC_RLCS_BOOTLOAD_STATUS__BOOTLOAD_COMPLETE_MASK;
        }, 2000)) {
        printf("The RLC did not finish loading the graphics firmware\n");
        return false;
    }
    printf("The RLC loaded the graphics firmware (0x%08x)\n", g.rd(REG(GC, RLC_RLCS_BOOTLOAD_STATUS)));
    const std::vector<uint32_t> cs = clear_state();
    g.copy(kCsb, cs.data(), cs.size() * 4);
    g.flush();
    g.wr(REG(GC, RLC_CSIB_ADDR_HI), uint32_t(g.mc(kCsb) >> 32));
    g.wr(REG(GC, RLC_CSIB_ADDR_LO), uint32_t(g.mc(kCsb)) & ~3u);
    g.wr(REG(GC, RLC_CSIB_LENGTH), uint32_t(cs.size()));
    g.wr(REG(GC, RLC_SRM_CNTL),
         g.rd(REG(GC, RLC_SRM_CNTL)) | RLC_SRM_CNTL__AUTO_INCR_ADDR_MASK | RLC_SRM_CNTL__SRM_ENABLE_MASK);
    g.wr(REG(GC, CP_MEC_CNTL), 0); // the PFP waits at its start until the MECs run

    // gfx_v10_0_cp_gfx_resume, ring 0
    g.fill(kGfxRing, kRingBytes, 0);
    g.fill(kGfxWb, 0x1000, 0);
    g.flush();
    g.wr(REG(GC, CP_RB_WPTR_DELAY), 0);
    g.wr(REG(GC, CP_RB_VMID), 0);
    select_vmid(g, 0);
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
    uint32_t v = g.rd(REG(GC, CP_RB_DOORBELL_CONTROL));
    g.wr(REG(GC, CP_RB_DOORBELL_CONTROL), SETF(v, CP_RB_DOORBELL_CONTROL, DOORBELL_EN, 0));

    // gfx_v10_0_cp_gfx_start
    g.wr(REG(GC, CP_MAX_CONTEXT), 7);
    g.wr(REG(GC, CP_DEVICE_ID), 1);
    v = g.rd(REG(GC, CP_ME_CNTL));
    SETF(v, CP_ME_CNTL, ME_HALT, 0);
    SETF(v, CP_ME_CNTL, PFP_HALT, 0);
    SETF(v, CP_ME_CNTL, CE_HALT, 0);
    g.wr(REG(GC, CP_ME_CNTL), v);
    if (!wait_reg(g, REG(GC, CP_STAT), ~0u, 0, 1000)) { // Linux goes on as well
        printf("The command processor stays busy after starting (CP_STAT 0x%08x)\n", g.rd(REG(GC, CP_STAT)));
        print_microcode(g);
    }
    std::vector<uint32_t> p = cs;
    p.insert(p.end(), {PACKET3(PACKET3_SET_BASE, 2), PACKET3_BASE_INDEX(CE_PARTITION_BASE), 0x8000, 0x8000});
    submit(g, p);
    return true;
}

// Writes the shader caches back to memory, then the fence.
void add_fence(Gpu &g, std::vector<uint32_t> &p) {
    uint32_t v[WF10_PACKET_DWORDS];
    const unsigned n = wf10_release(v, WF10_CACHE_FLUSH_AND_INV_TS, 1, g.mc(kGfxWb + 128), ++g.fence);
    p.insert(p.end(), v, v + n);
}
// The ring calls packets in VMID 1, which can run shaders (gfx_v10_0_ring_emit_ib_gfx).
std::vector<uint32_t> call(uint64_t ib, uint32_t dwords) {
    return {PACKET3(PACKET3_INDIRECT_BUFFER, 2), uint32_t(ib), uint32_t(ib >> 32), dwords | uint32_t(WF10_VMID) << 24};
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
constexpr uint32_t kStoreIds[] = { // llvm-mc -arch=amdgcn -mcpu=gfx1031
    0x8f038602,             // s_lshl_b32 s3, s2, 6
    0x4a020003,             // v_add_nc_u32_e32 v1, s3, v0
    0x380402ff, 0xc0de0000, // v_or_b32_e32 v2, 0xc0de0000, v1
    0x34060282,             // v_lshlrev_b32_e32 v3, 2, v1
    0xd70f6a04, 0x00020600, // v_add_co_u32 v4, vcc_lo, s0, v3
    0x7e0c0201,             // v_mov_b32_e32 v6, s1
    0x500a0c80,             // v_add_co_ci_u32_e32 v5, vcc_lo, 0, v6, vcc_lo
    0xdc708000, 0x007d0204, // global_store_dword v[4:5], v2, off
    0xbbfd0000,             // s_waitcnt_vscnt null, 0x0
    0xbf810000,             // s_endpgm
};

// The shader waves still on the card (gfx_v10_0_read_wave_data).
void print_waves(const Gpu &g) {
    auto wave = [&](uint32_t w, uint32_t reg) {
        g.wr(REG(GC, SQ_IND_INDEX), w | reg << SQ_IND_INDEX__INDEX__SHIFT);
        return g.rd(REG(GC, SQ_IND_DATA));
    };
    unsigned found = 0;
    for (uint32_t se = 0; se < 2; ++se)
        for (uint32_t sa = 0; sa < 2; ++sa)
            for (uint32_t inst = 0; inst < 24; ++inst) { // WGP << 2 | SIMD
                g.wr(REG(GC, GRBM_GFX_INDEX), se << 16 | sa << 8 | inst);
                for (uint32_t w = 0; w < 20; ++w) {
                    const uint32_t status = wave(w, ixSQ_WAVE_STATUS);
                    if (status == ~0u || !(status & SQ_WAVE_STATUS__VALID_MASK) || found++ >= 8) continue;
                    printf("  wave SE%u SA%u WGP%u SIMD%u #%u: status 0x%08x pc 0x%x%08x inst 0x%08x trapsts 0x%08x ib_sts 0x%08x\n",
                           se, sa, inst >> 2, inst & 3, w, status, wave(w, ixSQ_WAVE_PC_HI), wave(w, ixSQ_WAVE_PC_LO),
                           wave(w, ixSQ_WAVE_INST_DW0), wave(w, ixSQ_WAVE_TRAPSTS), wave(w, ixSQ_WAVE_IB_STS));
                }
            }
    for (uint32_t se = 0; se < 2; ++se) {
        g.wr(REG(GC, GRBM_GFX_INDEX), 0x60000000 | se << 16);
        printf("  SE%u: GRBM 0x%08x SPI active 0x%08x count %x %x %x %x dispatch 0x%08x pgm 0x%08x%08x\n", se,
               g.rd(REG(GC, GRBM_STATUS_SE0) + se), g.rd(REG(GC, SPI_CSQ_WF_ACTIVE_STATUS)), g.rd(REG(GC, SPI_CSQ_WF_ACTIVE_COUNT_0)),
               g.rd(REG(GC, SPI_CSQ_WF_ACTIVE_COUNT_1)), g.rd(REG(GC, SPI_CSQ_WF_ACTIVE_COUNT_2)), g.rd(REG(GC, SPI_CSQ_WF_ACTIVE_COUNT_3)),
               g.rd(REG(GC, COMPUTE_DISPATCH_INITIATOR)), g.rd(REG(GC, COMPUTE_PGM_HI)), g.rd(REG(GC, COMPUTE_PGM_LO)));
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
                FIELD(COMPUTE_PGM_RSRC1, IEEE_MODE, 1) | FIELD(COMPUTE_PGM_RSRC1, MEM_ORDERED, 1), // 8 VGPRs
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
    g.invalidate();
    unsigned wrong = 0;
    for (uint32_t i = 0; i < kGroups * kThreads; ++i) {
        const uint32_t v = g.vr(at + i * 4), want = 0xc0de0000 | i;
        if (v != want && wrong++ < 4) printf("  word %u is 0x%08x, want 0x%08x\n", i, v, want);
    }
    printf("Compute shader: %u of %u words right at VRAM offset 0x%llx\n", kGroups * kThreads - wrong, kGroups * kThreads,
           (unsigned long long)at);
    return finished && !wrong;
}

} // namespace

uint32_t gfx10_memsize(const Bus &bus) { return bus.rd(bus.cookie, REG(NBIO, RCC_DEV0_EPF0_RCC_CONFIG_MEMSIZE)); }

bool gfx10_wait_boot(const Bus &bus) { // amdgpu_discovery_read_binary_from_mem
    return wait_reg(Gpu(bus), REG(MP0, MP0_SMN_C2PMSG_33), 0x80000000, 0x80000000, 2000);
}

// One "name value..." line per fact, for radeonsi's ac_pectin_drm.c, which has no registers and no amdgpu to ask.
// Sources: gfx_v10_0.c (get_cu_info, setup_rb, get_tcc_info), amdgpu_discovery.c, nbio_v2_3.c, and the VBIOS.
bool gfx10_write_card(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const char *path) {
    Gpu g(bus);
    if (!open_gpu(g, false)) return false;
    const uint32_t se = g.gc[0], wgps = g.gc[1] + g.gc[2], rbPerSe = g.gc[3], sa = g.gc[16];
    if (!se || se > 4 || !sa || sa > 2 || !wgps || wgps > 16 || !rbPerSe || rbPerSe % sa || rbPerSe * se > 32) {
        printf("The IP discovery table doesn't describe the graphics engine\n");
        return false;
    }
    FILE *f = fopen(path, "w");
    if (!f) return perror(path), false;
    const uint32_t strap = g.rd(REG(NBIO, RCC_DEV0_EPF0_STRAP0));
    fprintf(f, "# written by pectin-amdgpu: what the card, its VBIOS and its firmware files say\n");
    fprintf(f, "gc_version %u %u %u\n", g_ip[GC].major, g_ip[GC].minor, g_ip[GC].rev);
    fprintf(f, "device 0x%x 0x%x %u\n", bus.deviceId, bus.revision,
            uint32_t(strap & RCC_DEV0_EPF0_STRAP0__STRAP_ATI_REV_ID_DEV0_F0_MASK) >> RCC_DEV0_EPF0_STRAP0__STRAP_ATI_REV_ID_DEV0_F0__SHIFT);
    fprintf(f, "vram_mib %llu\nlow_vram_mib %llu\n", (unsigned long long)g.memBytes >> 20,
            (unsigned long long)low_vram(g) >> 20);
    fprintf(f, "gb_addr_config 0x%x\n", g.rd(REG(GC, GB_ADDR_CONFIG)));
    const char *const names[] = {"num_se", "num_wgp0_per_sa", "num_wgp1_per_sa", "num_rb_per_se", "num_gl2c", "num_gprs",
                                 "num_max_gs_thds", "gs_table_depth", "gsprim_buff_depth", "parameter_cache_depth",
                                 "double_offchip_lds_buffer", "wave_size", "max_waves_per_simd", "max_scratch_slots_per_cu",
                                 "lds_size", "num_sc_per_se", "num_sa_per_se"};
    for (unsigned i = 0; i < 17; ++i) fprintf(f, "%s %u\n", names[i], g.gc[i]);
    uint32_t rbs = 0;
    for (uint32_t s = 0; s < se; ++s)
        for (uint32_t a = 0; a < sa; ++a) {
            g.wr(REG(GC, GRBM_GFX_INDEX), 1u << 30 | s << 16 | a << 8); // one array, all of its instances
            const uint32_t off = (g.rd(REG(GC, CC_GC_SHADER_ARRAY_CONFIG)) | g.rd(REG(GC, GC_USER_SHADER_ARRAY_CONFIG))) &
                                 CC_GC_SHADER_ARRAY_CONFIG__INACTIVE_WGPS_MASK;
            const uint32_t on = ~(off >> CC_GC_SHADER_ARRAY_CONFIG__INACTIVE_WGPS__SHIFT) & ((1u << wgps) - 1);
            fprintf(f, "wgps %u %u 0x%x\n", s, a, on);
            const uint32_t rbOff = (g.rd(REG(GC, CC_RB_BACKEND_DISABLE)) | g.rd(REG(GC, GC_USER_RB_BACKEND_DISABLE))) &
                                   CC_RB_BACKEND_DISABLE__BACKEND_DISABLE_MASK;
            const uint32_t per = rbPerSe / sa;
            rbs |= (~(rbOff >> CC_RB_BACKEND_DISABLE__BACKEND_DISABLE__SHIFT) & ((1u << per) - 1)) << ((s * sa + a) * per);
        }
    g.wr(REG(GC, GRBM_GFX_INDEX), 0xe0000000);
    fprintf(f, "rb_mask 0x%x\n", rbs);
    const uint32_t tcc = g.rd(REG(GC, CGTS_TCC_DISABLE)) | g.rd(REG(GC, CGTS_USER_TCC_DISABLE));
    fprintf(f, "tcc_disabled 0x%x\n", uint32_t((tcc & CGTS_TCC_DISABLE__TCC_DISABLE_MASK) >> CGTS_TCC_DISABLE__TCC_DISABLE__SHIFT |
                                          (tcc & CGTS_TCC_DISABLE__HI_TCC_DISABLE_MASK) >> CGTS_TCC_DISABLE__HI_TCC_DISABLE__SHIFT << 16));
    fprintf(f, "clocks_10khz %u %u %u\n", vbios.refClock, vbios.engineClock, vbios.memoryClock);
    bool ok = true;
    for (const char *name : {"pfp", "me", "mec"}) { // common_firmware_header's ucode_version, and the feature version
        std::vector<uint8_t> raw;
        ok = ok && load_file(std::string(fwDir) + "/navy_flounder_" + name + ".bin", raw);
        const Bytes b{raw};
        fprintf(f, "fw_%s %u %u\n", name, b.u32(16), b.u32(32));
    }
    ok = !ferror(f) && ok;
    ok = !fclose(f) && ok;
    printf("The card's description %s %s\n", ok ? "is in" : "could not be written to", path);
    return ok;
}

int gfx10_display_status(const Bus &bus) {
    Gpu g(bus);
    if (!open_gpu(g, false)) return 1;
    print_display(g, "now");
    const struct { const char *name; uint32_t reg; } one[] = {
        {"FB_LOCATION_BASE", REG(DMU, DCN_VM_FB_LOCATION_BASE)}, {"FB_LOCATION_TOP", REG(DMU, DCN_VM_FB_LOCATION_TOP)},
        {"FB_OFFSET", REG(DMU, DCN_VM_FB_OFFSET)}, {"AGP_BASE", REG(DMU, DCN_VM_AGP_BASE)},
        {"AGP_BOT", REG(DMU, DCN_VM_AGP_BOT)}, {"AGP_TOP", REG(DMU, DCN_VM_AGP_TOP)},
        {"CONTEXT0_CNTL", REG(DMU, DCN_VM_CONTEXT0_CNTL)}, {"FAULT_STATUS", REG(DMU, DCN_VM_FAULT_STATUS)},
        {"FAULT_ADDR_MSB", REG(DMU, DCN_VM_FAULT_ADDR_MSB)}, {"FAULT_ADDR_LSB", REG(DMU, DCN_VM_FAULT_ADDR_LSB)},
        {"GLOBAL_TIMER", REG(DMU, DCHUBBUB_GLOBAL_TIMER_CNTL)}, {"SOFT_RESET", REG(DMU, DCHUBBUB_SOFT_RESET)},
        {"DMCUB_CNTL", REG(DMU, DMCUB_CNTL)}, {"DMCUB_SCRATCH0", REG(DMU, DMCUB_SCRATCH0)},
        {"DMCUB_INBOX1_BASE", REG(DMU, DMCUB_INBOX1_BASE_ADDRESS)}, {"DMCUB_INBOX1_SIZE", REG(DMU, DMCUB_INBOX1_SIZE)},
        {"DMCUB_INBOX1_RPTR", REG(DMU, DMCUB_INBOX1_RPTR)}, {"DMCUB_INBOX1_WPTR", REG(DMU, DMCUB_INBOX1_WPTR)},
        {"DMCUB_CW4_OFFSET", REG(DMU, DMCUB_REGION3_CW4_OFFSET)}, {"DMCUB_CW4_HIGH", REG(DMU, DMCUB_REGION3_CW4_OFFSET_HIGH)},
        {"DMCUB_CW4_BASE", REG(DMU, DMCUB_REGION3_CW4_BASE_ADDRESS)}, {"DMCUB_CW4_TOP", REG(DMU, DMCUB_REGION3_CW4_TOP_ADDRESS)},
        {"DMCUB_FAULT_ADDR", REG(DMU, DMCUB_INST_FETCH_FAULT_ADDR)},
    };
    for (const auto &r : one) printf("  %-18s [0x%05x] 0x%08x\n", r.name, r.reg, g.rd(r.reg));
#define ROW(block, name) \
    do { \
        printf("  %-40s", #block " " #name); \
        for (unsigned i = 0; i < 6; ++i) printf(" %08x", g.rd(DCN_REG(block, name, i))); \
        printf("\n"); \
    } while (0)
    // DC_HPD_SENSE: a monitor (or anything that pulls hot-plug detect up) is connected to this pin
    for (unsigned i = 0; i < 6; ++i)
        if (g.rd(DCN_REG(HPD, DC_HPD_INT_STATUS, i)) >> 1 & 1) printf("  A monitor is connected to HPD pin %u\n", i + 1);
    ROW(HPD, DC_HPD_INT_STATUS);
    ROW(HPD, DC_HPD_CONTROL);
    ROW(OTG, OTG_CONTROL);
    ROW(OTG, OTG_CLOCK_CONTROL);
    ROW(OTG, OTG_BLANK_CONTROL);
    ROW(OTG, OTG_H_TOTAL);
    ROW(OTG, OTG_H_BLANK_START_END);
    ROW(OTG, OTG_H_SYNC_A);
    ROW(OTG, OTG_V_TOTAL);
    ROW(OTG, OTG_V_BLANK_START_END);
    ROW(OTG, OTG_V_SYNC_A);
    ROW(HUBP, DCHUBP_CNTL);
    ROW(HUBP, HUBP_CLK_CNTL);
    ROW(HUBP, DCSURF_SURFACE_CONFIG);
    ROW(HUBP, DCSURF_ADDR_CONFIG);
    ROW(HUBP, DCSURF_TILING_CONFIG);
    ROW(HUBP, DCSURF_PRI_VIEWPORT_START);
    ROW(HUBP, DCSURF_PRI_VIEWPORT_DIMENSION);
    ROW(HUBPREQ, DCSURF_SURFACE_PITCH);
    ROW(HUBPREQ, VMID_SETTINGS_0);
    ROW(HUBPREQ, DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH);
    ROW(HUBPREQ, DCSURF_PRIMARY_SURFACE_ADDRESS);
    ROW(HUBPREQ, DCSURF_SURFACE_INUSE_HIGH);
    ROW(HUBPREQ, DCSURF_SURFACE_INUSE);
    ROW(HUBPREQ, DCSURF_SURFACE_CONTROL);
    ROW(HUBPREQ, DCSURF_FLIP_CONTROL);
    ROW(HUBPREQ, DCN_VM_SYSTEM_APERTURE_LOW_ADDR);
    ROW(HUBPREQ, DCN_VM_SYSTEM_APERTURE_HIGH_ADDR);
    ROW(HUBPREQ, DCN_VM_MX_L1_TLB_CNTL);
    ROW(DIG, DIG_FE_CNTL);
    ROW(DIG, DIG_BE_CNTL);
    ROW(DIG, DIG_BE_EN_CNTL);
    ROW(DIG, HDMI_CONTROL);
#undef ROW
    return 0;
}

namespace {
constexpr uint64_t kScanout = 16 * kMiB;
void show_scanout(const Gpu &g, uint32_t pipe) {
    const uint64_t mc = g.fbMc + kScanout;
    g.wr(DCN_REG(HUBPREQ, DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH, pipe), uint32_t(mc >> 32)); // the low half latches both
    g.wr(DCN_REG(HUBPREQ, DCSURF_PRIMARY_SURFACE_ADDRESS, pipe), uint32_t(mc));
    const uint32_t hub = DCN_REG(HUBP, DCHUBP_CNTL, pipe), otg = DCN_REG(OTG, OTG_CONTROL, pipe);
    g.wr(hub, g.rd(hub) & ~0x1005u); // HUBP_BLANK_EN, HUBP_DISABLE, HUBP_TTU_DISABLE
    g.wr(otg, g.rd(otg) | 1u);  // OTG_MASTER_EN
}
// Starting may run the pipe dry once; after that it must not. Returns the register whose bit 10 tells.
uint32_t clear_underflow(const Gpu &g, uint32_t pipe) {
    const uint32_t input = REG(DMU, ODM0_OPTC_INPUT_GLOBAL_CONTROL) + pipe * (mmODM1_OPTC_INPUT_GLOBAL_CONTROL - mmODM0_OPTC_INPUT_GLOBAL_CONTROL);
    g.wr(input, g.rd(input) | 1u << 12); // OPTC_UNDERFLOW_CLEAR
    g.wr(input, g.rd(input) & ~(1u << 12));
    return input;
}
} // namespace

// Shows the surface 16 MiB into VRAM. Without `want` in the mode UEFI set: the PSP's start only switches the timing
// generator off; UEFI's timing, HDMI link and scaler setup all stay (macos-on-ampere navi-si-10). Without a mode of UEFI's
// (no monitor at power-on), or with one this code can't show, or if own is true, it sets 1920x1080 itself: a monitor
// connected later then just shows the desktop.
int gfx10_modeset(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, bool own, const ModeRequest &want,
                  wf_display *follow) {
    Gpu g(bus);
    if (!open_gpu(g, false)) return 1;
    int pipe = -1;
    for (unsigned i = 0; i < 6 && pipe < 0; ++i)
        if (g.rd(DCN_REG(OTG, OTG_H_TOTAL, i)) && g.rd(DCN_REG(HUBP, DCSURF_PRI_VIEWPORT_DIMENSION, i))) pipe = int(i);
    uint32_t w = 0, h = 0, pitch = 0;
    const auto shown = [&] {
        const uint32_t size = g.rd(DCN_REG(HUBP, DCSURF_PRI_VIEWPORT_DIMENSION, pipe));
        w = size & 0xffff, h = size >> 16, pitch = g.rd(DCN_REG(HUBPREQ, DCSURF_SURFACE_PITCH, pipe)) & 0x3fff;
        const uint32_t format = g.rd(DCN_REG(HUBP, DCSURF_SURFACE_CONFIG, pipe));
        if (format == 8 && uint64_t(pitch) * h * 4 <= kSurfaceBytes && pitch >= w) return true;
        printf("UEFI's surface is %ux%u, pitch %u, format 0x%x: not one this code shows\n", w, h, pitch, format);
        return false;
    };
    if (pipe < 0) printf("UEFI set no display mode on this card\n");
    windfall::Mode mode = *windfall::cta_mode(16); // 1920x1080 at 60 Hz
    windfall::Monitor monitor;
    std::vector<uint8_t> edid;
    bool listed = false;
    if (follow && !want.width && !own) {
        Hdmi port{};
        if (open_hdmi(g, vbios, port) && monitor_there(g, port) && read_monitor(g, port, monitor, edid)) {
            windfall::Monitor fits = monitor;
            fits.modes.clear();
            for (const windfall::Mode &m : usable_modes(monitor)) // the host's own port has no scrambling without a monitor
                if (m.clock <= kUnscrambledMax) fits.modes.push_back(m);
            listed = windfall::shared_mode({fits}, 0, mode);
        }
    }
    if (want.width) {
        Hdmi port{};
        if (!open_hdmi(g, vbios, port) || !monitor_there(g, port) || !read_monitor(g, port, monitor, edid))
            return printf("No monitor to take a mode from\n"), 1;
        for (const windfall::Mode &m : usable_modes(monitor)) {
            const uint32_t hz = (m.millihertz() + 500) / 1000;
            if (m.hdisplay != want.width || m.vdisplay != want.height || (want.hz && hz != want.hz)) continue;
            if (!listed || m.millihertz() > mode.millihertz()) mode = m;
            listed = true;
        }
        if (!listed) return printf("The monitor does not list %ux%u%s\n", want.width, want.height, want.hz ? " at that rate" : ""), 1;
    }
    if (own || listed || pipe < 0 || !shown()) {
        if (pipe > 0) return printf("UEFI's mode runs on pipe %d, not pipe 0\n", pipe), 1;
        if (!set_mode(g, fwDir, vbios, mode, listed ? &monitor : nullptr)) return 1;
        pipe = 0;
        if (!shown()) return 1;
        if (follow && mode.clock <= kUnscrambledMax) {
            *follow = {};
            follow->count = 1;
            follow->modes[0] = {mode.clock, mode.hdisplay, mode.hsync_start, mode.hsync_end, mode.htotal,
                                mode.vdisplay, mode.vsync_start, mode.vsync_end, mode.vtotal,
                                uint32_t(mode.nhsync) | uint32_t(mode.nvsync) << 1};
            windfall::one_mode_edid(edid.empty() ? nullptr : edid.data(), mode, follow->edid);
        }
    }
    const uint32_t bars[8] = {0xffffffff, 0xffffff00, 0xff00ffff, 0xff00ff00, 0xffff00ff, 0xffff0000, 0xff0000ff, 0xff000000};
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            const bool edge = !x || !y || x == w - 1 || y == h - 1;
            const uint32_t gray = x * 255 / w;
            g.vw(kScanout + (uint64_t(y) * pitch + x) * 4,
                 edge ? 0xffff0000 : y < h * 3 / 4 ? bars[x * 8 / w] : 0xff000000 | gray * 0x10101);
        }
    g.flush();
    show_scanout(g, uint32_t(pipe));
    sleep_us(100000);
    const uint32_t input = clear_underflow(g, uint32_t(pipe));
    print_display(g, "after the mode");
    const bool on = g.rd(DCN_REG(OTG, OTG_CONTROL, pipe)) >> 16 & 1, dry = g.rd(input) >> 10 & 1; // OPTC_UNDERFLOW_OCCURRED_STATUS
    printf("%ux%u test pattern on pipe %d: %s%s\n", w, h, pipe, on ? "the timing generator runs" : "NOT shown",
           dry ? ", but the pipe RUNS DRY" : "");
    return on && !dry ? 0 : 1;
}

int gfx10_display_watch(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const DisplayHost &host, unsigned rounds) {
    Gpu g(bus);
    Hdmi port{};
    if (!open_gpu(g, false) || !open_hdmi(g, vbios, port)) return 1;
    std::vector<uint8_t> known;
    std::vector<windfall::Mode> modes;
    windfall::Monitor monitor;
    // The mode on the card now, as far as its registers tell: a rate near 60 Hz is a guess that UEFI's and our own fit
    windfall::Mode now{};
    uint32_t frameW = 0, frameH = 0;
    const auto same = [](const windfall::Mode &a, const windfall::Mode &b) {
        return a.clock == b.clock && a.hdisplay == b.hdisplay && a.vdisplay == b.vdisplay && a.htotal == b.htotal && a.vtotal == b.vtotal;
    };
    const auto set = [&](const windfall::Mode &m) {
        host.hold();
        const bool ok = set_mode(g, fwDir, vbios, m, &monitor);
        if (ok) show_scanout(g, 0), now = m, frameW = m.hdisplay, frameH = m.vdisplay;
        host.shown(now.millihertz());
        if (ok) {
            sleep_us(100000);
            const uint32_t input = clear_underflow(g, 0);
            sleep_us(100000);
            if (g.rd(input) >> 10 & 1) printf("The pipe RUNS DRY\n");
        }
        fflush(stdout);
        return ok;
    };
    bool there = false;
    uint32_t served = 0;
    for (unsigned round = 0; !rounds || round < rounds; ++round, sleep_us(100000)) {
        const bool connected = monitor_there(g, port);
        if (!connected && there) printf("The monitor was unplugged\n"), fflush(stdout), there = false;
        if (connected && !there) {
            sleep_us(500000); // the plug may still bounce, and the monitor's memory wake up
            std::vector<uint8_t> edid;
            windfall::Monitor m;
            if (!monitor_there(g, port) || !read_monitor(g, port, m, edid)) continue;
            there = true;
            if (edid == known) { // it forgot that its signal is scrambled
                printf("The same monitor is back\n"), fflush(stdout);
                if (now.clock > kUnscrambledMax) set(now);
                continue;
            }
            std::vector<windfall::Mode> list = usable_modes(m);
            if (list.size() > WF_DISPLAY_MAX_MODES) list.resize(WF_DISPLAY_MAX_MODES);
            printf("%s: %zu modes\n", m.name[0] ? m.name : "A monitor without a name", list.size()), fflush(stdout);
            known = edid;
            if (list.empty()) continue;
            monitor = m, modes = list;
            if (!now.clock && g.rd(REG(DMU, OTG0_OTG_CONTROL)) >> 16 & 1) {
                const uint32_t size = g.rd(REG(DMU, HUBP0_DCSURF_PRI_VIEWPORT_DIMENSION));
                for (const windfall::Mode &a : modes)
                    if (size == (uint32_t(a.vdisplay) << 16 | a.hdisplay) && g.rd(REG(DMU, OTG0_OTG_H_TOTAL)) == a.htotal - 1u &&
                        g.rd(REG(DMU, OTG0_OTG_V_TOTAL)) == a.vtotal - 1u && a.millihertz() / 1000 >= 59 && a.millihertz() / 1000 <= 60)
                        now = a;
                if (now.clock) frameW = now.hdisplay, frameH = now.vdisplay;
            }
            wf_display d{};
            d.count = uint32_t(modes.size());
            memcpy(d.edid, edid.data(), sizeof d.edid);
            for (size_t i = 0; i < modes.size(); ++i) {
                const windfall::Mode &a = modes[i];
                d.modes[i] = {a.clock, a.hdisplay, a.hsync_start, a.hsync_end, a.htotal, a.vdisplay, a.vsync_start, a.vsync_end,
                              a.vtotal, uint32_t(a.nhsync) | uint32_t(a.nvsync) << 1};
            }
            if (!host.modes(d)) return printf("The host takes no display modes\n"), 1;
        }
        const DisplayPick pick = host.wanted();
        if (pick.serial != served) {
            served = pick.serial;
            const windfall::Mode before = now;
            if (pick.index < modes.size() && !same(modes[pick.index], now) && !set(modes[pick.index])) {
                printf("The mode was NOT set%s\n", before.clock ? ": back to the last one" : ""), fflush(stdout);
                if (before.clock) set(before);
            }
        }
        if (served && now.clock && pick.width && pick.height && (pick.width != frameW || pick.height != frameH)) {
            set_frame(g, now, pick.width, pick.height);
            frameW = pick.width, frameH = pick.height; // a size that can't be shown is not tried again
            fflush(stdout);
        }
    }
    return 0;
}

int gfx10_display_edid(const Bus &bus, const Gfx10Vbios &vbios) {
    Gpu g(bus);
    Hdmi port{};
    if (!open_gpu(g, false) || !open_hdmi(g, vbios, port)) return 1;
    printf("HDMI port: link %u, hot-plug pin %u, DDC line %u; %s\n", port.phy, port.hpd + 1, port.ddc + 1,
           monitor_there(g, port) ? "a monitor is connected" : "no monitor");
    windfall::Monitor m;
    std::vector<uint8_t> e;
    const bool ok = read_monitor(g, port, m, e);
    for (size_t i = 0; i < e.size(); ++i) printf("%02x%s", e[i], i % 32 == 31 ? "\n" : "");
    if (!ok) return 1;
    printf("%s: %s, up to %u MHz%s\nModes (* the preferred one):\n", m.name[0] ? m.name : "Unnamed", m.hdmi ? "HDMI" : "DVI",
           m.maxClock / 1000, m.scdc ? ", scrambling" : "");
    for (const windfall::Mode &a : usable_modes(m))
        printf("  %ux%u@%u%s  (%.2f MHz, %.2f Hz)\n", a.hdisplay, a.vdisplay, (a.millihertz() + 500) / 1000,
               a.clock == m.modes[0].clock && a.htotal == m.modes[0].htotal ? " *" : "", a.clock / 1000.0,
               a.millihertz() / 1000.0);
    return 0;
}

int gfx10_display_port(const Bus &bus, const Gfx10Vbios &vbios) {
    Gpu g(bus);
    Hdmi port{};
    if (!open_gpu(g, false) || !open_hdmi(g, vbios, port)) return 1;
    const bool there = monitor_there(g, port);
    printf("Connector 0: HDMI, link %u, DDC line %u, HPD %u%s\n    HPD pin %s\n", port.phy, port.ddc + 1, port.hpd + 1,
           there ? ", monitor present" : "", there ? "HIGH" : "low");
    return 0;
}

bool gfx10_screen(const Bus &bus, const Gfx10Vbios &vbios, Gfx10Screen &out) {
    Gpu g(bus);
    Hdmi port{};
    if (!open_gpu(g, false) || !open_hdmi(g, vbios, port)) return false;
    uint32_t pipe = 0;
    while (pipe < 6 && !(g.rd(DCN_REG(OTG, OTG_CONTROL, pipe)) >> 16 & 1)) ++pipe; // OTG_CURRENT_MASTER_EN_STATE
    if (pipe == 6) return printf("The card shows no picture: run 'modeset' first\n"), false;
    const uint32_t size = g.rd(DCN_REG(HUBP, DCSURF_PRI_VIEWPORT_DIMENSION, pipe));
    out = {pipe, port.hpd, size & 0xffff, size >> 16, g.rd(DCN_REG(HUBPREQ, DCSURF_SURFACE_PITCH, pipe)) & 0x3fff,
           g.rd(DCN_REG(HUBPREQ, REF_FREQ_TO_PIX_FREQ, pipe)) >> 3, // from 2.19
           g.mc(kScanout), uint64_t(g.rd(DCN_REG(HUBPREQ, DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH, pipe))) << 32 |
                               g.rd(DCN_REG(HUBPREQ, DCSURF_PRIMARY_SURFACE_ADDRESS, pipe))};
    if (out.width && out.height && out.pitch >= out.width) return true;
    printf("The card's picture has an odd size: %ux%u, pitch %u\n", out.width, out.height, out.pitch);
    return false;
}

void gfx10_flip(const Bus &bus, const Gfx10Screen &s, uint64_t mc) {
    const Gpu g(bus);
    g.wr(DCN_REG(HUBPREQ, DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH, s.pipe), uint32_t(mc >> 32)); // the low half latches both
    g.wr(DCN_REG(HUBPREQ, DCSURF_PRIMARY_SURFACE_ADDRESS, s.pipe), uint32_t(mc));
}

bool gfx10_flip_pending(const Bus &bus, const Gfx10Screen &s) { // hubp2_is_flip_pending
    const Gpu g(bus);
    return (g.rd(DCN_REG(HUBPREQ, DCSURF_FLIP_CONTROL, s.pipe)) >> 8 & 1) || // SURFACE_FLIP_PENDING
           g.rd(DCN_REG(HUBPREQ, DCSURF_SURFACE_EARLIEST_INUSE, s.pipe)) !=
               g.rd(DCN_REG(HUBPREQ, DCSURF_PRIMARY_SURFACE_ADDRESS, s.pipe));
}

// The values of kernel/windfall_accel.cpp's hw_cursor, after dcn20_hubp.c and dcn20_dpp.c.
void gfx10_cursor(const Bus &bus, const Gfx10Screen &s, uint64_t mc, int32_t x, int32_t y) {
    const Gpu g(bus);
#define CURSOR(name) (REG(DMU, CURSOR0_0_##name) + s.pipe * (mmCURSOR0_1_CURSOR_CONTROL - mmCURSOR0_0_CURSOR_CONTROL))
    // CURSOR_ENABLE, premultiplied, 128 pixels a row, CURSOR_LINES_PER_CHUNK
    constexpr uint32_t on = 1u | 2u << 8 | 1u << 16 | 3u << 24, mode = 7u << 4, premultiplied = 2u << 4;
    constexpr int32_t last = int32_t(kGfx10CursorSide) - 1;
    const uint32_t blend = DCN_REG(CNVC_CUR, CURSOR0_CONTROL, s.pipe);
    if (!mc) {
        g.wr(CURSOR(CURSOR_CONTROL), on & ~1u);
        g.wr(blend, g.rd(blend) & ~1u);
        return;
    }
    // The position is unsigned: a cursor past the left or top edge moves its hot spot instead
    const uint32_t hx = uint32_t(std::clamp(-x, 0, last)), hy = uint32_t(std::clamp(-y, 0, last));
    const uint32_t px = uint32_t(std::max(x, 0)), py = uint32_t(std::max(y, 0));
    g.wr(CURSOR(CURSOR_SURFACE_ADDRESS_HIGH), uint32_t(mc >> 32));
    g.wr(CURSOR(CURSOR_SURFACE_ADDRESS), uint32_t(mc));
    g.wr(CURSOR(CURSOR_SIZE), kGfx10CursorSide << 16 | kGfx10CursorSide);
    g.wr(DCN_REG(HUBPREQ, CURSOR_SETTINGS, s.pipe), 3u << 8); // CURSOR0_CHUNK_HDL_ADJUST
    g.wr(CURSOR(CURSOR_POSITION), px << 16 | py);
    g.wr(CURSOR(CURSOR_HOT_SPOT), hx << 16 | hy);
    g.wr(CURSOR(CURSOR_DST_OFFSET), uint32_t(uint64_t(px) * s.hubPerPixel >> 16));
    g.wr(blend, (g.rd(blend) & ~mode) | premultiplied | 1u);
    g.wr(CURSOR(CURSOR_CONTROL), on);
#undef CURSOR
}

bool gfx10_plugged(const Bus &bus, const Gfx10Screen &s) {
    const Gpu g(bus);
    return g.rd(DCN_REG(HPD, DC_HPD_INT_STATUS, s.hpd)) >> 1 & 1;
}

int gfx10_display_link(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, bool on) {
    Gpu g(bus);
    Hdmi port{};
    if (!open_gpu(g, false) || !open_hdmi(g, vbios, port) || !start_dmub(g, fwDir, vbios)) return 1;
    constexpr uint32_t kHz = 148500; // CEA-861 1920x1080 at 60 Hz, UEFI's mode
    const uint32_t otg = REG(DMU, OTG0_OTG_CONTROL);
    bool ok;
    if (on) {
        ok = set_pixel_clock(g, port, kHz);
        g.wr(otg, g.rd(otg) | 1u); // OTG_MASTER_EN
        ok = ok && set_up_encoder(g, kHz) && transmitter(g, port, true, kHz);
    } else {
        ok = transmitter(g, port, false, 0);
        g.wr(otg, g.rd(otg) & ~1u);
    }
    sleep_us(100000);
    print_display(g, on ? "with the link on" : "with the link off");
    return ok ? 0 : 1;
}

int gfx10_status(const Bus &bus) {
    Gpu g(bus);
    if (!open_gpu(g, true)) return 1;
    print_state(g);
    print_waves(g);
    return 0;
}

int gfx10_firmware_check(const char *fwDir) {
    Firmware fw;
    if (!load_firmware(fwDir, fw)) return 1;
    uint64_t total = 0;
    auto show = [&](const Image &i) {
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

namespace {
// Clients' memory ends below what the card's firmware keeps at the top: training data, discovery table, its own.
uint64_t client_end(const Gpu &g, const Gfx10Vbios &vbios) {
    const uint64_t top = std::max<uint64_t>(16 * kMiB, (uint64_t(vbios.reservedKb) << 10) + 2 * kMiB);
    return std::min(g.bus.vramSize, g.memBytes - top) & ~(kMiB - 1);
}

bool start_and_test(Gpu &g, const char *fwDir, const Gfx10Vbios &vbios, const Gfx10Power &power) {
    Firmware fw;
    if (!load_firmware(fwDir, fw)) return false;
    if (g.bus.vramSize < kWorkEnd) {
        printf("The VRAM BAR is too small (%llu MiB)\n", (unsigned long long)g.bus.vramSize >> 20);
        return false;
    }
    if (!open_gpu(g, false)) return false;
    if (g_ip[GC].major != 10 || g_ip[GC].minor != 3 || g_ip[GC].rev != 2) {
        printf("GC %u.%u.%u is not Navi 22 (10.3.2)\n", g_ip[GC].major, g_ip[GC].minor, g_ip[GC].rev);
        return false;
    }
    // Linux resets the card here (nv_need_reset_on_init): a second start on a running PSP is not defined.
    if (const uint32_t sol = g.rd(REG(MP0, MP0_SMN_C2PMSG_81))) {
        printf("The PSP already runs (C2PMSG_81 0x%08x): reset the card and post it first\n", sol);
        return false;
    }
    print_display(g, "as found");
    if (!start_memory_hubs(g)) return false;
    print_display(g, "after the memory hubs");
    if (!train_memory(g, vbios) || !start_psp_os(g, fw)) return false;
    print_display(g, "after the PSP's start");
    if (!create_psp_ring(g) || !load_all_firmware(g, fw)) return false;
    print_display(g, "after the firmware");
    if (!start_power(g, vbios, power)) return false;
    print_display(g, "after power management");
    golden_settings(g);
    remap_grbm_cam(g);
    set_constants(g);
    if (!start_gfx(g)) return false;
    const uint32_t scratch = REG(GC, SCRATCH_REG0); // gfx_v10_0_ring_test_ring
    g.wr(scratch, 0xcafedead);
    submit(g, {PACKET3(PACKET3_SET_UCONFIG_REG, 1), scratch - PACKET3_SET_UCONFIG_REG_START, 0xdeadbeef});
    const bool ring = wait_reg(g, scratch, ~0u, 0xdeadbeef, 1000);
    printf("Ring test: %s (SCRATCH_REG0 0x%08x)\n", ring ? "passed" : "FAILED", g.rd(scratch));
    if (!ring) print_microcode(g);
    // The second output is near the top of VRAM: it shows that the page table reaches all of it.
    return ring && run(g, "Fence test", {}) && shader_test(g, kShaderOut) &&
           shader_test(g, g.memBytes - 64 * kMiB);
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
    if (!ok) print_waves(g), print_state(g);
    return ok;
}
} // namespace

int gfx10_ring_test(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const Gfx10Power &power) {
    Gpu g(bus);
    const bool ok = start_and_test(g, fwDir, vbios, power);
    if (g.memBytes) {
        printf("State after the %s:\n", ok ? "tests" : "failure");
        print_state(g);
    }
    printf("\n===== Results =====\nRESULT: %s\n", ok ? "the ring, fence and compute shader tests passed" : "FAILED");
    return ok ? 0 : 1;
}

int gfx10_init(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const Gfx10Power &power, Handoff &out) {
    Gpu g(bus);
    if (!start_and_test(g, fwDir, vbios, power)) {
        if (g.memBytes) print_state(g);
        return 1;
    }
    out = {kGfxRing, kRingBytes / 4, g.wptr, kGfxWb + 128, g.fence, g.fbMc, kWorkEnd, client_end(g, vbios) - kWorkEnd,
           10, REG(GC, CP_RB0_RPTR), REG(GC, CP_RB0_WPTR), REG(NBIO, BIF_BX_PF_HDP_MEM_COHERENCY_FLUSH_CNTL),
           REG(HDP, HDP_READ_CACHE_INVALIDATE), g.memBytes >> 20};
    return 0;
}

int gfx10_power(const Bus &bus, const Gfx10Vbios &vbios, const Gfx10Power &power) {
    Gpu g(bus);
    if (!open_gpu(g, false)) return 1;
    uint64_t on = 0;
    if (!g.rd(REG(MP0, MP0_SMN_C2PMSG_81)) || !smu_features(g, on) || on) {
        printf("%s\n", on ? "Power management runs already" : "The card is not started: run gfx-init");
        return 1;
    }
    return start_power(g, vbios, power) && smu_features(g, on) && on && print_metrics(g) ? 0 : 1;
}

void print_profiles(const Gpu &g) {
    const char *const names[] = {"default", "3d", "power saving", "video", "VR", "compute", "custom", "W3D"};
    for (unsigned i = 0; i < WORKLOAD_PPLIB_COUNT; ++i) {
        DpmActivityMonitorCoeffInt_t c;
        if (!read_profile(g, i, c)) continue;
        printf("%-12s hysteresis %u up %u down, %u fps, step %u, active at least %u (type %u), booster %u (type %u), "
               "PD %u ms, limits %x %x %x, error %x, rate %x\n",
               names[i], c.Gfx_ActiveHystLimit, c.Gfx_IdleHystLimit, c.Gfx_FPS, c.Gfx_MinFreqStep, c.Gfx_MinActiveFreq,
               c.Gfx_MinActiveFreqType, c.Gfx_BoosterFreq, c.Gfx_BoosterFreqType, c.Gfx_PD_Data_time_constant,
               c.Gfx_PD_Data_limit_a, c.Gfx_PD_Data_limit_b, c.Gfx_PD_Data_limit_c, c.Gfx_PD_Data_error_coeff,
               c.Gfx_PD_Data_error_rate_coeff);
    }
}

int gfx10_clocks(const Bus &bus, int sclkMHz, int profile) {
    Gpu g(bus);
    if (!open_gpu(g, false)) return 1;
    uint64_t on = 0;
    if (!g.rd(REG(MP0, MP0_SMN_C2PMSG_81)) || !smu_features(g, on) || !(on & f(FEATURE_DPM_GFXCLK_BIT))) {
        printf("No power management runs on this card: start it with gfx-init\n");
        return 1;
    }
    printf("SMU features 0x%llx\n", (unsigned long long)on);
    if (profile == -2) print_profiles(g);
    // WORKLOAD_PPLIB_*_BIT: how eagerly the SMU raises the clocks (sienna_cichlid_set_power_profile_mode)
    if (profile == WORKLOAD_PPLIB_CUSTOM_BIT ? !burst_profile(g)
                                             : profile >= 0 && !smu_call(g, "set the workload profile", PPSMC_MSG_SetWorkloadMask, 1u << profile))
        return 1;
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
    return print_metrics(g) ? 0 : 1;
}

int gfx10_run_kernel(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const char *path, const char *check) {
    Gpu g(bus);
    if (!start_and_test(g, fwDir, vbios, {})) return 1;
    Bus client{};
    client.cookie = &g;
    client.vram = bus.vram;
    client.vramSize = bus.vramSize;
    client.submit = client_submit;
    client.wait = client_wait;
    client.fbMc = g.fbMc;
    client.area = kWorkEnd;
    client.gfx10 = true;
    return gfx_client_run_kernel(client, path, check);
}

} // namespace pectin::amdgpu

// SPDX-License-Identifier: MIT
// Runs gfx9.cpp against a simulated Vega 10: a register file, 8 GiB of VRAM behind a 256 MiB BAR, and just enough of the
// PSP, the memory hubs, the RLC and the command processor to answer it. It checks the order of the steps, the addresses,
// the page tables and the packets, and that the start notices what is wrong with a broken card and leaves it in a safe
// state; it can't tell whether real hardware agrees. The firmware files are made up, and so is the kernel for run-kernel: the
// simulator does a fill itself, from the binding table and the registers that gfx8.cpp's shared code gives it.
// Usage: gfx9_sim DIR [trace]   (DIR receives the firmware files; trace: print a good card's register writes)
#include "gfx9.hpp"
#include "paco.h"
#include "pm/vega10_pm.h"
#include "pm/windfall_pm.h"
#include "sha256.hpp"

#include <algorithm>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

#define __maybe_unused __attribute__((unused))
#include "vega10_ip_offset.h"
#include "asic_reg/df/df_1_7_offset.h"
#include "asic_reg/df/df_1_7_sh_mask.h"
#include "asic_reg/gc/gc_9_0_offset.h"
#include "asic_reg/gc/gc_9_0_sh_mask.h"
#include "asic_reg/hdp/hdp_4_0_offset.h"
#include "asic_reg/mp/mp_9_0_offset.h"
#include "asic_reg/nbio/nbio_6_1_offset.h"
#include "amdgpu/soc15d.h"
#include "amdgpu/psp_gfx_if.h"

namespace {

constexpr uint64_t kMiB = 1u << 20;
constexpr uint64_t kBar = 256 * kMiB, kMem = 8176 * kMiB;
constexpr uint64_t kFbMc = 0xf400000000, kFbPa = 0x40000000; // apart, so that mixing them up shows
constexpr uint32_t kUntouched = 0xa5a5a5a5;                  // what VRAM holds at first
constexpr uint64_t kStray = 1ull << 40;                      // an address of the tests that has no memory

#define REG(ip, name) (ip##_BASE.instance[0].segment[mm##name##_BASE_IDX] + mm##name)
struct Hub {
    uint32_t fbBase, fbOffset, low, high, l1, context, base, start, end, semaphore, request, acknowledge, l2Three, strayLow, faultLow;
};
#define HUB(ip)                                                                                                        \
    {REG(ip, MC_VM_FB_LOCATION_BASE), REG(ip, MC_VM_FB_OFFSET), REG(ip, MC_VM_SYSTEM_APERTURE_LOW_ADDR),               \
     REG(ip, MC_VM_SYSTEM_APERTURE_HIGH_ADDR), REG(ip, MC_VM_MX_L1_TLB_CNTL), REG(ip, VM_CONTEXT0_CNTL),               \
     REG(ip, VM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32), REG(ip, VM_CONTEXT0_PAGE_TABLE_START_ADDR_LO32),                  \
     REG(ip, VM_CONTEXT0_PAGE_TABLE_END_ADDR_LO32), REG(ip, VM_INVALIDATE_ENG17_SEM), REG(ip, VM_INVALIDATE_ENG17_REQ), \
     REG(ip, VM_INVALIDATE_ENG17_ACK), REG(ip, VM_L2_CNTL3), REG(ip, MC_VM_SYSTEM_APERTURE_DEFAULT_ADDR_LSB),          \
     REG(ip, VM_L2_PROTECTION_FAULT_DEFAULT_ADDR_LO32)}
const Hub kGc = HUB(GC);
} // namespace
#include "asic_reg/mmhub/mmhub_1_0_offset.h" // the same names, with this hub's numbers
namespace {
const Hub kMm = HUB(MMHUB);

enum Fault {
    NONE, UNPOSTED, PSP_RUNS, GONE, WRONG_ID, SMALL_BAR, HDP_GONE, GC_SILENT, MM_SILENT, MM_LOCKED, BOOT_DEAD, DRIVER_DEAD, OS_DEAD, NO_PSP_RING,
    PSP_SILENT, REFUSE_FIRMWARE, REFUSE_ASD, SMU_DEAD, DF_GATED, PM_FAILS, SERDES_BUSY, RLC_DEAD, HUNG_RING, LOST_ZERO, HUNG_LATER,
    SHADER_WRONG, LOST_TOP, LOST_STRAY, GONE_LATE, NO_HALT, NO_SAFE, kFaults,
    KERNEL_HANGS, KERNEL_WRONG, KERNEL_GONE // only run-kernel meets these
};
constexpr uint32_t kFillCode[] = {0xbf800f11, 0xbf810000}; // s_nop, s_endpgm: stands for pectin_fill_buffer
struct Expect {
    const char *name, *says; // what the start has to print
    bool started;            // it has to halt the command processor
    int safe;                // and to call vega10_pm_safe so often
};
const Expect kExpect[kFaults] = {
    {"a good card", "RESULT: the ring, fence and compute shader tests passed", false, 0},
    {"a card that is not posted, whose memory size register says otherwise", "The card is not posted", false, 0},
    {"a PSP that already runs", "The PSP already runs", false, 0},
    {"a card that does not answer", "The card does not answer", false, 0},
    {"another card", "is not a Vega 10", false, 0},
    {"a BAR of 128 MiB", "The VRAM BAR is too small", false, 0},
    {"a register that reads as all ones", "reads as all ones: left alone", true, 0},
    {"a GC hub that does not flush", "The GC hub did not flush VMID 0", true, 0},
    {"an MM hub that does not flush", "The MMHUB hub did not flush VMID 0", true, 0},
    {"an MM hub whose semaphore stays taken", "The MMHUB hub did not flush VMID 0", true, 0},
    {"a PSP without a bootloader", "The PSP's bootloader is not ready for the PSP system driver", true, 0},
    {"a PSP that does not take its driver", "PSP system driver          4096 bytes: TIMED OUT", true, 0},
    {"a PSP whose OS never comes up", "PSP secure OS              4096 bytes: TIMED OUT", true, 0},
    {"a PSP that refuses the ring", "PSP ring: FAILED", true, 0},
    {"a PSP that stops answering", "CP PFP                   TIMED OUT", true, 1},
    {"a refused image", "CP ME                    REFUSED (status 0xffff000d)", true, 1},
    {"a refused ASD", "PSP ASD                  REFUSED", true, 1},
    {"an SMU that does not run", "The SMU does not run its firmware", true, 1},
    {"a data fabric that does not answer", "The data fabric's registers don't answer", true, 1},
    {"power management that fails", "Power management did not start", true, 1},
    {"a serial bus that stays busy", "The RLC's serial bus stays busy", true, 1},
    {"an RLC that does not run", "RLC: DOES NOT RUN", true, 1},
    {"a hung ring", "Ring test: FAILED", true, 1},
    {"address 0 unmapped", "Ring test: FAILED", true, 1},
    {"a ring that hangs after its first test", "Fence test: TIMED OUT", true, 1},
    {"a shader with one wrong result", "Compute shader: 4095 of 4096 words right", true, 1},
    {"no page at the top of VRAM", "Compute shader: TIMED OUT", true, 1},
    {"an unmapped address", "Address without memory: TIMED OUT", true, 1},
    {"a card that drops off the bus", "The card does not answer any more: it needs a power cycle", false, 0},
    {"a hung ring that can't be halted", "THE COMMAND PROCESSOR IS NOT HALTED. SWITCH THE CARD OFF", false, 1},
    {"a hung ring at full clock", "the engine clock is not held down. SWITCH THE CARD OFF", true, 1},
};

struct Firmware { // what the PSP has to get, in this order
    std::vector<uint32_t> driver, os, asd;
    std::vector<std::pair<uint32_t, std::vector<uint32_t>>> ip;
} g_firmware;

// From a hang on, the memory that run-kernel's checks use is out of the CPU's reach: the card has to be stopped first, and
// nobody has anything to look for there afterwards. An access ends here, and then goes on.
struct Fence {
    uint8_t *at = nullptr;
    size_t bytes = 0;
    bool stopped = false;
    unsigned before = 0, after = 0; // accesses before and after the card was stopped
} g_fence;
void touched(int, siginfo_t *info, void *) {
    const uint8_t *p = static_cast<uint8_t *>(info->si_addr);
    if (!g_fence.at || p < g_fence.at || p >= g_fence.at + g_fence.bytes) _exit(3);
    ++(g_fence.stopped ? g_fence.after : g_fence.before);
    mprotect(g_fence.at, g_fence.bytes, PROT_READ | PROT_WRITE);
}
void raise_fence(uint32_t *vram) {
    struct sigaction action{};
    action.sa_sigaction = touched, action.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &action, nullptr), sigaction(SIGBUS, &action, nullptr);
    const uintptr_t page = uintptr_t(sysconf(_SC_PAGESIZE)), from = reinterpret_cast<uintptr_t>(vram) + 224 * kMiB;
    g_fence = {};
    g_fence.at = reinterpret_cast<uint8_t *>((from + page - 1) / page * page), g_fence.bytes = 3 * kMiB;
    if (mprotect(g_fence.at, g_fence.bytes, PROT_NONE)) exit(2);
}
void lower_fence() {
    if (g_fence.at) mprotect(g_fence.at, g_fence.bytes, PROT_READ | PROT_WRITE);
    g_fence.at = nullptr;
}

struct Card {
    Fault fault = NONE;
    uint64_t window = kBar; // of VRAM, as the tool is told
    std::vector<uint32_t> vram = std::vector<uint32_t>(kBar / 4, kUntouched);
    std::map<uint64_t, uint32_t> high; // VRAM past the BAR
    struct Late { uint32_t value, old; };
    std::map<uint64_t, Late> late;     // what the card wrote, and the CPU sees only once the HDP's cache is invalidated
    std::map<uint64_t, uint32_t> cache; // what shaders wrote, not yet in memory
    std::map<uint64_t, uint32_t> known; // what shaders read: they see it again until an ACQUIRE_MEM
    std::map<uint32_t, uint32_t> reg, smn;
    std::set<uint32_t> ones; // registers that last read as all ones
    std::set<uint32_t> stale[2]; // VMIDs whose tables a hub has yet to be told of
    uint32_t shMem[16] = {};
    uint64_t rptr = 0;
    uint32_t boot = 0, commands = 0, submissions = 0, lifeReads = 0, pmBytes = 0;
    uint64_t pmTables = 0;
    unsigned problems = 0, dispatches = 0, fills = 0, hangs = 1, goneReads = 0, writes = 0, safe = 0;
    int flushed = 0;
    size_t images = 0;
    bool pspRing = false, tmr = false, asd = false, dpm = false, stalled = false, gone = false, trace = false;

    explicit Card(Fault f) : fault(f) {
        reg[kScratch7] = f == UNPOSTED ? 0 : 0x200;
        reg[REG(NBIO, RCC_PF_0_0_RCC_CONFIG_MEMSIZE)] = uint32_t(kMem / kMiB); // also when not posted
        reg[kMm.fbBase] = reg[kGc.fbBase] = uint32_t(kFbMc >> 24);
        reg[kMm.fbOffset] = reg[kGc.fbOffset] = uint32_t(kFbPa >> 24);
        reg[REG(MP0, MP0_SMN_C2PMSG_35)] = f == BOOT_DEAD ? 0 : 0x80000000;
        reg[REG(MP0, MP0_SMN_C2PMSG_81)] = f == PSP_RUNS ? 2 : 0;
        reg[REG(GC, CP_ME_CNTL)] = 0x15000000, reg[REG(GC, CP_MEC_CNTL)] = 0x50000000; // halted
        reg[REG(GC, RLC_CNTL)] = 1;
        for (const Hub *h : {&kGc, &kMm})
            for (uint32_t i = 0; i < 16; ++i) reg[h->context + i] = 0x7ffe80; // off, and retries on
        reg[REG(DF, DF_CS_AON0_CoherentSlaveModeCtrlA0)] = 9, reg[REG(DF, FabricConfigAccessControl)] = 2;
        reg[REG(DF, DF_PIE_AON0_DfGlobalClkGater)] = 1;
        // What the start has to clear
        reg[kGc.context] = reg[kMm.context] = 0x7ffef8; // a block size
        reg[REG(NBIO, RCC_PF_0_0_RCC_DOORBELL_APER_EN)] = 1, reg[REG(GC, CP_RB_DOORBELL_CONTROL)] = 1u << 30;
        reg[REG(GC, RLC_CGCG_CGLS_CTRL)] = 3;
        for (uint32_t i = 1; i < 16; ++i) reg[REG(GC, GDS_VMID0_SIZE) + 2 * i] = 0x1000;
        gone = f == GONE;
    }
    static constexpr uint32_t kScratch7 = 0x4c7 + 7;

    void bad(const char *what, uint64_t v) {
        ++problems;
        printf("SIM: %s (0x%llx)\n", what, (unsigned long long)v);
    }

    // ---- Memory. Dwords at MC addresses; only VRAM exists.
    bool inside(uint64_t mc) {
        if (mc >= kFbMc && mc - kFbMc + 4 <= kMem && !(mc & 3)) return true;
        bad("the card was given an address outside its VRAM", mc);
        return false;
    }
    uint32_t load(uint64_t mc) {
        if (!inside(mc)) return 0;
        const uint64_t off = mc - kFbMc;
        if (const auto c = cache.find(mc); c != cache.end()) return c->second;
        if (const auto l = late.find(off); l != late.end() && vram[off / 4] == l->second.old) return l->second.value;
        if (off < kBar) return vram[off / 4];
        const auto h = high.find(off);
        return h == high.end() ? 0 : h->second;
    }
    void store(uint64_t mc, uint32_t v) {
        if (!inside(mc)) return;
        const uint64_t off = mc - kFbMc;
        if (off < kBar) late[off] = {v, vram[off / 4]};
        else high[off] = v;
    }
    void see() {
        for (const auto &[off, l] : late)
            if (vram[off / 4] == l.old) vram[off / 4] = l.value;
        late.clear();
    }
    bool untouched(uint64_t mc) { // nobody has written there yet
        const uint64_t off = mc - kFbMc;
        return inside(mc) && (off < kBar ? vram[off / 4] == kUntouched : !high.count(off));
    }
    uint64_t load64(uint64_t mc) { return uint64_t(load(mc + 4)) << 32 | load(mc); }

    // An access without a valid entry stalls the engine behind it for good, as a real copy engine did. The simulator assumes
    // the same of the graphics engine.
    uint64_t stall(uint64_t va) {
        if (fault != LOST_ZERO && fault != LOST_TOP && fault != LOST_STRAY) bad("an access to an unmapped address", va);
        stalled = true;
        return 0;
    }
    // The entry for an address in a VMID's tables and how far its page reaches; 0 without tables.
    uint64_t entry(const Hub &h, uint32_t vmid, uint64_t va, uint64_t *where = nullptr, uint32_t *pageBits = nullptr) {
        const uint32_t cntl = reg[h.context + vmid], depth = cntl >> 1 & 3;
        const uint64_t base = uint64_t(reg[h.base + 2 * vmid + 1]) << 32 | reg[h.base + 2 * vmid];
        const uint64_t end = uint64_t(reg[h.end + 2 * vmid + 1]) << 32 | reg[h.end + 2 * vmid];
        if (!(cntl & 1) || !(base & 1) || va >> 12 > end) return 0;
        if (depth != (vmid ? 3 : 0)) return bad("wrong page table depth", cntl), 0;
        uint64_t table = (base & 0xfffffffff000) - kFbPa + kFbMc;
        for (uint32_t shift = vmid ? 39 : 12;; shift -= 9) {
            const uint64_t at = table + (va >> shift & (vmid ? 511 : ~0ull)) * 8, e = load64(at);
            const bool leaf = e >> 54 & 1;
            if (where) *where = at;
            if (pageBits) *pageBits = shift;
            if (!(e & 1)) return 0;
            if (shift == 12 || (leaf && shift == 21)) return (e & 0x71) == 0x71 ? e : (bad("a page without all rights", e), 0);
            if (leaf || shift == 21) return bad("a directory entry that does not end where it has to", e), 0;
            table = (e & 0xfffffffff000) - kFbPa + kFbMc;
        }
    }
    uint64_t virt(uint32_t vmid, uint64_t va) { // GPU address to MC address, as the GC hub does it
        if (!(reg[kGc.l1] & 1) || (reg[kGc.l1] >> 3 & 3) != 3) bad("the hub's TLB is not set up", reg[kGc.l1]);
        if (stale[0].count(vmid)) bad("a hub uses tables it has not been told of", vmid);
        if (!vmid && va >> 18 >= reg[kGc.low] && va >> 18 <= reg[kGc.high]) return va;
        uint32_t bits = 0;
        const uint64_t e = entry(kGc, vmid, va, nullptr, &bits);
        if (!e) return stall(va);
        return (e & 0xfffffffff000) - kFbPa + kFbMc + (va & ((1ull << bits) - 1));
    }
    void lose(uint32_t vmid, uint64_t va) { // a table entry that did not reach the memory
        uint64_t at = 0;
        entry(kGc, vmid, va, &at);
        store(at, 0), store(at + 4, 0);
    }
    // No VMID may have an invalid entry on any level. VMID 1 reaches all of VRAM at its own address and nothing else.
    void check_tables() {
        for (const Hub *h : {&kGc, &kMm}) {
            if (reg[h->low] != kFbMc >> 18 || reg[h->high] != (kFbMc + kMem - 1) >> 18) bad("wrong system aperture", reg[h->low]);
            uint64_t guard = 0;
            for (uint32_t vmid = 0; vmid < 16; ++vmid) {
                if (reg[h->context + vmid] >> 7 & 1) bad("a VMID that retries faults for ever", vmid);
                if (!(reg[h->context + vmid] & 1)) { bad("a VMID without tables", vmid); continue; }
                const uint64_t end = uint64_t(reg[h->end + 2 * vmid + 1]) << 32 | reg[h->end + 2 * vmid];
                if (reg[h->start + 2 * vmid] || end != (vmid ? (1ull << 36) - 1 : (512 * kMiB >> 12) - 1)) bad("wrong range of a VMID", end);
                const auto page = [&](uint64_t va) { return entry(*h, vmid, va) & 0xfffffffff000; };
                if (!vmid) {
                    guard = page(0);
                    for (uint64_t va = 0; va < 512 * kMiB; va += 4096)
                        if (!guard || page(va) != guard) { bad("VMID 0 has an unmapped page", va); break; }
                    continue;
                }
                std::set<uint64_t> seen;
                const uint64_t root = uint64_t(reg[h->base + 2 * vmid + 1]) << 32 | reg[h->base + 2 * vmid];
                const std::function<void(uint64_t, uint32_t, uint64_t)> walk = [&](uint64_t table, uint32_t shift, uint64_t va) {
                    for (uint32_t i = 0; i < 512; ++i) {
                        const uint64_t e = load64(table - kFbPa + kFbMc + i * 8), at = va + (uint64_t(i) << shift);
                        const uint64_t to = e & 0xfffffffff000;
                        if (!(e & 1)) return bad("an entry that is not valid", at);
                        if (shift > 21) {
                            // Shared directories of guard pages need one look
                            const bool vram = vmid == 1 && at < kFbMc + kMem && at + (1ull << shift) > kFbMc;
                            if (vram || seen.insert(to).second) walk(to, shift - 9, at);
                            continue;
                        }
                        const bool vram = vmid == 1 && at >= kFbMc && at < kFbMc + kMem;
                        if ((e & 0x71) != 0x71 || !(e >> 54 & 1) || to != (vram ? at - kFbMc + kFbPa : guard))
                            return bad(vram ? "VRAM is not at its address" : "a page that is not the guard page", at);
                    }
                };
                walk(root & 0xfffffffff000, 39, 0);
            }
        }
        for (uint32_t vmid = 0; vmid < 16; ++vmid)
            if (!(shMem[vmid] & SH_MEM_CONFIG__RETRY_DISABLE_MASK) || (shMem[vmid] >> SH_MEM_CONFIG__ALIGNMENT_MODE__SHIFT & 3) != 3)
                bad("shaders of a VMID retry faults", vmid);
    }

    // What Linux 6.18 leaves in registers that nothing else in this simulator reads
    void check_registers() {
        const auto is = [&](const char *what, uint32_t r, uint32_t want, uint32_t mask = ~0u) {
            if ((reg[r] & mask) != want) bad(what, reg[r]);
        };
        for (const Hub *h : {&kGc, &kMm}) {
            const uint64_t guard = entry(*h, 0, 0);
            if ((guard >> 57 & 3) != 3) bad("a guard page of VMID 0 that is cached", guard);
            is("accesses past the aperture don't go to the guard page", h->strayLow, uint32_t(guard >> 12));
            is("faults don't go to the guard page", h->faultLow, uint32_t(guard >> 12));
            is("a block size in VMID 0, which has one level", h->context, 0, 0x78);
            is("wrong VM_L2_CNTL3", h->l2Three, 0x80130009, 0x801f803f);
        }
        is("wrong HDP base", REG(HDP, HDP_NONSURFACE_BASE), uint32_t(kFbMc >> 8));
        is("wrong HDP base", REG(HDP, HDP_NONSURFACE_BASE_HI), uint32_t(kFbMc >> 40));
        is("the VGA aperture still hides VRAM", 0xca, 0x10, 0x10); // VGA_HDP_CONTROL
        for (uint32_t r : {0x14043u, 0x54843u, 0x94043u, 0xd5843u}) is("wrong ECC mode of a memory channel", r, 0x1002); // 4 of 16
        is("doorbells are on", REG(NBIO, RCC_PF_0_0_RCC_DOORBELL_APER_EN), 0, 1);
        is("the RLC's clock gating is on", REG(GC, RLC_CGCG_CGLS_CTRL), 0);
        is("wrong VMID for SPM", REG(GC, RLC_SPM_MC_CNTL), 0xf, 0xf);
        for (uint32_t i = 1; i < 16; ++i) is("GDS memory for a VMID", REG(GC, GDS_VMID0_SIZE) + 2 * i, 0);
        // Of the golden settings, how addresses map to the memory and the shader engines
        is("wrong golden setting", REG(GC, GB_ADDR_CONFIG), 0x2a114042);
        is("wrong golden setting", REG(GC, GB_ADDR_CONFIG_READ), 0x2a114042);
        is("wrong golden setting", REG(GC, TCP_CHAN_STEER_HI), 0x4a2c0e68);
        is("wrong golden setting", REG(GC, TCP_CHAN_STEER_LO), 0xb5d3f197);
        is("wrong golden setting", REG(MMHUB, DAGB1_WRCLI2), 2);
        is("wrong golden setting", REG(GC, TD_CNTL), 0x800);
        for (const uint32_t r : {REG(GC, CP_RB0_RPTR_ADDR), REG(GC, CP_RB_WPTR_POLL_ADDR_LO)}) load(uint64_t(reg[r + 1]) << 32 | reg[r]);
    }

    // ---- PSP
    void trigger() { // the card is about to read what the CPU wrote
        if (!flushed) bad("CPU writes were not flushed to VRAM", 0);
        flushed = 0;
    }
    bool same(uint64_t mc, const std::vector<uint32_t> &want) {
        for (size_t i = 0; i < want.size(); ++i)
            if (load(mc + i * 4) != want[i]) return false;
        return true;
    }
    void bootloader(uint32_t cmd) {
        trigger();
        reg[REG(MP0, MP0_SMN_C2PMSG_35)] = 0;
        const bool os = cmd == 0x20000;
        if (cmd != (boot ? 0x20000u : 0x10000u)) bad("bootloader steps out of order", cmd);
        if (!same(uint64_t(reg[REG(MP0, MP0_SMN_C2PMSG_36)]) << 20, os ? g_firmware.os : g_firmware.driver)) bad("the bootloader got the wrong image", cmd);
        boot = cmd;
        if (os) reg[REG(MP0, MP0_SMN_C2PMSG_81)] = 1; // more in rd()
        else if (fault != DRIVER_DEAD) reg[REG(MP0, MP0_SMN_C2PMSG_35)] = 0x80000000;
    }
    void psp_control(uint32_t cmd) {
        const uint32_t lo = reg[REG(MP0, MP0_SMN_C2PMSG_69)], hi = reg[REG(MP0, MP0_SMN_C2PMSG_70)];
        if (reg[REG(MP0, MP0_SMN_C2PMSG_81)] != 2) bad("a command before the PSP's OS is up", cmd);
        uint32_t &answer = reg[REG(MP0, MP0_SMN_C2PMSG_64)];
        answer = 0x80000000 | cmd;
        if (cmd == GFX_CTRL_CMD_ID_GBR_IH_SET) {
            if (!(lo == 3 && hi == 0x15244b) && !(lo == 4 && hi == 0x11216b)) bad("odd interrupt route", hi);
        } else if (cmd == 2u << 16) {
            if (reg[REG(MP0, MP0_SMN_C2PMSG_71)] != 0x1000 || pspRing) bad("odd PSP ring", reg[REG(MP0, MP0_SMN_C2PMSG_71)]);
            load(uint64_t(hi) << 32 | lo), load((uint64_t(hi) << 32 | lo) + 0xffc);
            if (fault == NO_PSP_RING) answer |= 5;
            else pspRing = true, reg[REG(MP0, MP0_SMN_C2PMSG_67)] = 0;
        } else bad("unknown PSP control command", cmd);
    }
    void psp_ring(uint32_t wptr) {
        trigger();
        if (!pspRing) return bad("a PSP command without a ring", wptr);
        const uint64_t ring = uint64_t(reg[REG(MP0, MP0_SMN_C2PMSG_70)]) << 32 | reg[REG(MP0, MP0_SMN_C2PMSG_69)];
        const auto copy = [&](void *to, uint64_t mc, size_t bytes) {
            for (size_t i = 0; i < bytes; i += 4) {
                const uint32_t v = load(mc + i);
                memcpy(static_cast<uint8_t *>(to) + i, &v, 4);
            }
        };
        psp_gfx_rb_frame f;
        copy(&f, ring + (wptr * 4 + 0x1000 - sizeof f) % 0x1000, sizeof f);
        const uint64_t at = uint64_t(f.cmd_buf_addr_hi) << 32 | f.cmd_buf_addr_lo;
        psp_gfx_cmd_resp cmd;
        copy(&cmd, at, sizeof cmd);
        uint32_t status = 0;
        if (++commands != f.fence_value) bad("PSP fences out of order", f.fence_value);
        switch (cmd.cmd_id) {
        case GFX_CMD_ID_SETUP_TMR: {
            const auto &t = cmd.cmd.cmd_setup_tmr;
            const uint64_t mc = uint64_t(t.buf_phy_addr_hi) << 32 | t.buf_phy_addr_lo;
            const uint64_t pa = uint64_t(t.system_phy_addr_hi) << 32 | t.system_phy_addr_lo;
            if (tmr || commands != 1) bad("trusted memory is not the first command", commands);
            if (mc & 0xfffff || t.buf_size != 0x400000 || !t.bitfield.virt_phy_addr) bad("trusted memory misplaced", mc);
            if (pa - kFbPa != mc - kFbMc) bad("trusted memory's physical address is wrong", pa);
            load(mc), load(mc + t.buf_size - 4);
            tmr = true;
            break;
        }
        case GFX_CMD_ID_LOAD_IP_FW: {
            const auto &l = cmd.cmd.cmd_load_ip_fw;
            const uint64_t mc = uint64_t(l.fw_phy_addr_hi) << 32 | l.fw_phy_addr_lo;
            if (!tmr) bad("firmware before the trusted memory", l.fw_type);
            if (images >= g_firmware.ip.size()) { bad("too many images", l.fw_type); break; }
            const auto &[type, want] = g_firmware.ip[images++];
            if (l.fw_type != type || l.fw_size != want.size() * 4 || mc & 0xfff || !same(mc, want)) bad("the wrong image", l.fw_type);
            if (fault == REFUSE_FIRMWARE && type == GFX_FW_TYPE_CP_ME) status = 0xffff000d;
            if (type == GFX_FW_TYPE_SMU && fault != SMU_DEAD) smn[0x3b10028] = 1;
            break;
        }
        case GFX_CMD_ID_LOAD_ASD: {
            const auto &l = cmd.cmd.cmd_load_ta;
            if (images != g_firmware.ip.size() || asd) bad("the ASD is not the last image", images);
            if (l.app_len != g_firmware.asd.size() * 4 || !same(uint64_t(l.app_phy_addr_hi) << 32 | l.app_phy_addr_lo, g_firmware.asd))
                bad("the wrong ASD", l.app_len);
            if (fault == REFUSE_ASD) status = 0xffff0007;
            asd = true;
            break;
        }
        default: bad("unknown PSP command", cmd.cmd_id);
        }
        if (fault == PSP_SILENT && commands == 5) return;
        store(at + offsetof(psp_gfx_cmd_resp, resp) + offsetof(psp_gfx_resp, status), status);
        store(uint64_t(f.fence_addr_hi) << 32 | f.fence_addr_lo, f.fence_value);
    }

    // ---- Command processor
    void dispatch(uint32_t vmid, uint32_t groups, uint32_t initiator) {
        ++dispatches;
        if (fault == GONE_LATE) gone = stalled = true;
        if (stalled) return;
        const uint64_t code = uint64_t(reg[REG(GC, COMPUTE_PGM_HI)]) << 40 | uint64_t(reg[REG(GC, COMPUTE_PGM_LO)]) << 8;
        const uint64_t out = uint64_t(reg[REG(GC, COMPUTE_USER_DATA_1)]) << 32 | reg[REG(GC, COMPUTE_USER_DATA_0)];
        const uint32_t threads = reg[REG(GC, COMPUTE_NUM_THREAD_X)], one = reg[REG(GC, COMPUTE_PGM_RSRC1)];
        const uint32_t two = reg[REG(GC, COMPUTE_PGM_RSRC2)];
        if (vmid != 1) bad("a shader outside VMID 1", vmid);
        uint32_t i = 0;
        while (i < 64 && load(virt(vmid, code + i * 4)) != 0xbf810000) ++i; // s_endpgm
        if (stalled) return;
        if (i == 64) return bad("no shader at COMPUTE_PGM", code);
        if (!(initiator & COMPUTE_DISPATCH_INITIATOR__COMPUTE_SHADER_EN_MASK)) bad("odd dispatch", initiator);
        if (load(virt(vmid, code)) == kFillCode[0]) return fill(vmid, groups);
        if ((one & COMPUTE_PGM_RSRC1__VGPRS_MASK) < 1 || (two & (COMPUTE_PGM_RSRC2__USER_SGPR_MASK | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK)) !=
                (2u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK))
            bad("the shader does not get its registers", two);
        for (const uint32_t r : {REG(GC, COMPUTE_STATIC_THREAD_MGMT_SE0), REG(GC, COMPUTE_STATIC_THREAD_MGMT_SE1),
                                 REG(GC, COMPUTE_STATIC_THREAD_MGMT_SE2), REG(GC, COMPUTE_STATIC_THREAD_MGMT_SE3)})
            if (reg[r] != ~0u) bad("a shader engine may not run the shader", r);
        for (i = 0; i < groups * threads && !stalled; ++i)
            if (const uint64_t mc = virt(vmid, out + i * 4); mc) {
                if (untouched(mc)) bad("the shader's output was not cleared first", mc);
                cache[mc] = fault == SHADER_WRONG && i == 100 ? 0 : 0xc0de0000 | i;
            }
    }
    // pectin_fill_buffer with paco.h's ABI
    void fill(uint32_t vmid, uint32_t groups) {
        ++fills;
        if ((fault == KERNEL_HANGS || fault == KERNEL_GONE) && fills == hangs) {
            stalled = true;
            gone = fault == KERNEL_GONE;
            raise_fence(vram.data());
            return;
        }
        const auto user = [&](uint32_t i) { return reg[REG(GC, COMPUTE_USER_DATA_0) + i]; };
        const auto read = [&](uint64_t va) {
            const uint64_t mc = virt(vmid, va);
            return mc ? known.try_emplace(mc, load(mc)).first->second : 0;
        };
        const auto write = [&](uint64_t va, uint32_t v) {
            if (const uint64_t mc = virt(vmid, va)) cache[mc] = known[mc] = v;
        };
        const uint32_t two = reg[REG(GC, COMPUTE_PGM_RSRC2)], local = reg[REG(GC, COMPUTE_NUM_THREAD_X)];
        constexpr uint32_t ids = COMPUTE_PGM_RSRC2__TGID_X_EN_MASK | COMPUTE_PGM_RSRC2__TGID_Y_EN_MASK | COMPUTE_PGM_RSRC2__TGID_Z_EN_MASK;
        if ((two & COMPUTE_PGM_RSRC2__USER_SGPR_MASK) >> COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT != PACO_USER_SGPRS || (two & ids) != ids)
            bad("the kernel does not get its registers", two);
        if (reg[REG(GC, COMPUTE_START_X)] || reg[REG(GC, COMPUTE_START_Y)] || reg[REG(GC, COMPUTE_START_Z)]) bad("a grid that does not start at 0", 0);
        if (reg[REG(GC, COMPUTE_RESOURCE_LIMITS)] || reg[REG(GC, COMPUTE_TMPRING_SIZE)]) bad("limits or scratch for a kernel without them", 0);
        for (const uint32_t r : {REG(GC, COMPUTE_STATIC_THREAD_MGMT_SE0), REG(GC, COMPUTE_STATIC_THREAD_MGMT_SE1),
                                 REG(GC, COMPUTE_STATIC_THREAD_MGMT_SE2), REG(GC, COMPUTE_STATIC_THREAD_MGMT_SE3)})
            if (reg[r] != ~0u) bad("a shader engine may not run the kernel", r);
        if (user(2) != groups || user(3) != 1 || user(4) != 1 || user(5) != groups * local || user(6) != 1 || user(7) != 1)
            bad("the kernel gets the wrong grid", user(2));
        const uint64_t table = uint64_t(user(1)) << 32 | user(0);
        for (const uint64_t at : {table, uint64_t(reg[REG(GC, COMPUTE_PGM_LO)]) << 8 | uint64_t(reg[REG(GC, COMPUTE_PGM_HI)]) << 40})
            if (at < kFbMc + 224 * kMiB || at >= kFbMc + kBar) bad("a kernel outside the clients' memory", at);
        const auto buffer = [&](uint32_t slot) { return uint64_t(read(table + slot * 16 + 4)) << 32 | read(table + slot * 16); };
        const uint64_t to = buffer(0), params = buffer(1);
        const uint32_t first = read(params), end = first + read(params + 4), value = read(params + 8);
        for (uint32_t i = 0; i < groups * local && i * 4 < end && !stalled; ++i) {
            uint32_t mask = 0;
            for (uint32_t b = 0; b < 4; ++b)
                if (i * 4 + b >= first && i * 4 + b < end) mask |= 0xffu << 8 * b;
            if (fault == KERNEL_WRONG && i == 200) mask = 0;
            write(to + i * 4, (read(to + i * 4) & ~mask) | (value & mask));
        }
    }
    void packets(uint32_t vmid, uint64_t &left, const std::function<uint32_t()> &next) {
        while (left && !stalled) {
            const uint32_t h = next(), op = h >> 8 & 0xff, n = (h >> 16 & 0x3fff) + 1;
            if (stalled) return;
            if (h >> 30 != 3) return bad("not a type 3 packet", h);
            if (op == PACKET3_NOP && n == 0x4000) continue;
            if (n > left) return bad("a packet runs past the end of its buffer", h);
            std::vector<uint32_t> b(n);
            for (uint32_t &v : b) v = next();
            const auto set = [&](uint32_t base) {
                for (uint32_t i = 1; i < n; ++i) reg[base + (b[0] & 0xffff) + i - 1] = b[i];
            };
            const auto length = [&](uint32_t want) {
                if (n != want) bad("a packet of the wrong length", h);
                return n == want;
            };
            switch (op) {
            case PACKET3_SET_UCONFIG_REG: set(PACKET3_SET_UCONFIG_REG_START); break;
            case PACKET3_SET_SH_REG: set(PACKET3_SET_SH_REG_START); break;
            case PACKET3_SET_CONTEXT_REG: set(PACKET3_SET_CONTEXT_REG_START); break;
            case PACKET3_DISPATCH_DIRECT:
                if (length(4)) dispatch(vmid, b[0] * b[1] * b[2], b[3]);
                if (!(h & 2)) bad("a dispatch that is not marked as compute", h);
                break;
            case PACKET3_RELEASE_MEM:
                if (!length(7)) break;
                if (b[0] & EOP_TC_WB_ACTION_EN) {
                    for (const auto &[mc, v] : cache) store(mc, v);
                    cache.clear();
                }
                if (b[1] >> 29 != 1 || b[1] >> 24 & 7) bad("a fence with an interrupt or another size", b[1]);
                if (const uint64_t mc = virt(vmid, uint64_t(b[3]) << 32 | b[2]); mc) store(mc, b[4]);
                break;
            case PACKET3_ACQUIRE_MEM: {
                constexpr uint32_t all = PACKET3_ACQUIRE_MEM_CP_COHER_CNTL_SH_ICACHE_ACTION_ENA(1) | PACKET3_ACQUIRE_MEM_CP_COHER_CNTL_SH_KCACHE_ACTION_ENA(1) |
                                         PACKET3_ACQUIRE_MEM_CP_COHER_CNTL_TC_ACTION_ENA(1) | PACKET3_ACQUIRE_MEM_CP_COHER_CNTL_TCL1_ACTION_ENA(1);
                if (length(6) && (b[0] & all) == all && b[1] == ~0u && b[2] == 0xffffff && !b[3] && !b[4]) known.clear();
                break;
            }
            case PACKET3_INDIRECT_BUFFER: {
                if (!length(3)) break;
                uint64_t va = uint64_t(b[1]) << 32 | b[0], rest = b[2] & 0xfffff;
                const uint32_t in = b[2] >> 24 & 0xf;
                if (vmid) bad("a command buffer inside a command buffer", va);
                packets(in, rest, [&] { --rest; const uint64_t mc = virt(in, va); va += 4; return mc ? load(mc) : 0; });
                break;
            }
            case PACKET3_PREAMBLE_CNTL: case PACKET3_CONTEXT_CONTROL: case PACKET3_CLEAR_STATE: case PACKET3_SET_BASE:
            case PACKET3_EVENT_WRITE: break;
            default: bad("unknown packet", h);
            }
        }
    }
    bool halted() {
        return (reg[REG(GC, CP_ME_CNTL)] & 0x15000000) == 0x15000000 && (reg[REG(GC, CP_MEC_CNTL)] & 0x50000000) == 0x50000000;
    }
    void command_processor() {
        const uint32_t wptr = reg[REG(GC, CP_RB0_WPTR)], cntl = reg[REG(GC, CP_RB0_CNTL)];
        if (stalled || wptr == rptr) return;
        if (reg[REG(GC, CP_MEC_CNTL)] || reg[REG(GC, CP_ME_CNTL)] & 0x15000000) return; // the ring waits for the MECs too
        if (fault == HUNG_RING || fault == NO_HALT || fault == NO_SAFE || (fault == HUNG_LATER && wptr > 0x500)) { stalled = true; return; }
        if (images != g_firmware.ip.size()) bad("the ring starts without firmware", images);
        if (!(reg[REG(GC, RLC_CNTL)] & 1) || !dpmDone) bad("the ring starts before the RLC and power management", wptr);
        if (reg[REG(GC, GRBM_GFX_INDEX)] != 0xe0000000 || reg[REG(GC, GRBM_GFX_CNTL)]) bad("the ring starts with one engine or VMID selected", 0);
        if (reg[REG(GC, CP_RB_DOORBELL_CONTROL)] >> 30 & 1) bad("a doorbell nobody rings", 0);
        const uint64_t ring = (uint64_t(reg[REG(GC, CP_RB0_BASE_HI)]) << 32 | reg[REG(GC, CP_RB0_BASE)]) << 8;
        const uint32_t dwords = 2u << (cntl & CP_RB0_CNTL__RB_BUFSZ_MASK);
        if (!virt(0, 0)) return; // the CE reads address 0 when a ring starts
        uint64_t left = wptr - rptr;
        if (left > dwords) bad("more packets than the ring holds", left);
        packets(0, left, [&] { --left; return load(virt(0, ring + (rptr++ % dwords) * 4)); });
    }
    bool dpmDone = false;

    // ---- Registers
    uint32_t rd(uint32_t r) {
        goneReads += gone && (r == REG(GC, SQ_IND_DATA) || r == REG(GC, CP_PFP_INSTR_PNTR)); // not those that wait for the fence
        const uint32_t v = gone ? ~0u : look(r);
        if (v == ~0u) ones.insert(r);
        else ones.erase(r);
        if (trace) printf("R %x %08x\n", r, v);
        return v;
    }
    uint32_t look(uint32_t r) {
        if (r == 1) { // MM_DATA
            const uint64_t off = uint64_t(reg[6]) << 31 | (reg[0] & 0x7fffffff);
            if (!(reg[0] >> 31)) bad("MM_INDEX without its VRAM bit", reg[0]);
            return load(kFbMc + off);
        }
        const bool df = r == REG(DF, DF_CS_AON0_CoherentSlaveModeCtrlA0) || r == REG(DF, FabricConfigAccessControl) ||
                        r == REG(DF, DF_PIE_AON0_DfGlobalClkGater);
        if (df && (dpm || fault == DF_GATED)) return ~0u;
        if (r == REG(MP0, MP0_SMN_C2PMSG_81) && reg[r] == 1 && fault != OS_DEAD && ++lifeReads > 50) reg[r] = 2;
        if (r == REG(HDP, HDP_MISC_CNTL) && fault == HDP_GONE) return ~0u;
        if (r == REG(NBIO, PCIE_DATA2)) return smn[reg[REG(NBIO, PCIE_INDEX2)]];
        if (r == REG(GC, RLC_SERDES_CU_MASTER_BUSY)) return fault == SERDES_BUSY;
        if (r == kMm.semaphore) { // the first read takes it
            if (fault == MM_LOCKED || reg[r]) return 0;
            reg[r] = 1;
            return 1;
        }
        return reg[r];
    }
    void hub(uint32_t r, uint32_t v) {
        for (const Hub *h : {&kGc, &kMm}) {
            std::set<uint32_t> &old = stale[h == &kMm];
            if (r >= h->context && r < h->context + 16) old.insert(r - h->context);
            if (r >= h->base && r < h->base + 32) old.insert((r - h->base) / 2);
            if (r != h->request) continue;
            if (h == &kMm && !reg[h->semaphore] && fault != MM_LOCKED) bad("the MM hub is asked without its semaphore", v);
            const uint32_t vmids = v & 0xffff;
            if ((v >> 18 & 0x1f) != 0x1f) bad("a flush that leaves something out", v);
            for (uint32_t i = 0; i < 16; ++i)
                if (vmids >> i & 1) old.erase(i);
            reg[h->acknowledge] = (h == &kGc ? fault == GC_SILENT : fault == MM_SILENT) ? 0 : vmids;
            if (h == &kGc && vmids == 2 && fault == LOST_TOP) lose(1, kFbMc + kMem - 64 * kMiB);
            if (h == &kGc && vmids == 2 && fault == LOST_STRAY) lose(1, kStray);
            if (h == &kGc && vmids == 1 && fault == LOST_ZERO) lose(0, 0);
        }
    }
    void wr(uint32_t r, uint32_t v) {
        if (trace) printf("W %x %08x\n", r, v);
        ++writes;
        if (gone) return;
        if (ones.count(r)) bad("a register that reads as all ones is written", r);
        if (fault == NO_HALT && stalled && r == REG(GC, CP_ME_CNTL)) return;
        if (fault == RLC_DEAD && r == REG(GC, RLC_CNTL)) v = 0;
        reg[r] = v;
        if (halted()) g_fence.stopped = true;
        if (r == 1) { // MM_DATA
            const uint64_t off = uint64_t(reg[6]) << 31 | (reg[0] & 0x7fffffff);
            if (!(reg[0] >> 31)) bad("MM_INDEX without its VRAM bit", reg[0]);
            if (inside(kFbMc + off)) (off < kBar ? vram[off / 4] : high[off]) = v;
        }
        if (r == REG(NBIO, PCIE_DATA2)) smn[reg[REG(NBIO, PCIE_INDEX2)]] = v;
        if (r == REG(NBIO, BIF_BX_PF0_HDP_MEM_COHERENCY_FLUSH_CNTL)) ++flushed;
        if (r == REG(HDP, HDP_READ_CACHE_INVALIDATE)) see();
        if (r == REG(GC, SH_MEM_CONFIG)) shMem[reg[REG(GC, GRBM_GFX_CNTL)] >> GRBM_GFX_CNTL__VMID__SHIFT & 15] = v;
        hub(r, v);
        if (r == REG(MP0, MP0_SMN_C2PMSG_35)) bootloader(v);
        if (r == REG(MP0, MP0_SMN_C2PMSG_64)) psp_control(v);
        if (r == REG(MP0, MP0_SMN_C2PMSG_67)) psp_ring(v);
        if (r == REG(GC, RLC_CNTL) && v & 1) {
            trigger();
            const uint64_t csb = uint64_t(reg[REG(GC, RLC_CSIB_ADDR_HI)]) << 32 | reg[REG(GC, RLC_CSIB_ADDR_LO)];
            if (!dpmDone || images != g_firmware.ip.size()) bad("the RLC starts too early", v);
            uint64_t left = reg[REG(GC, RLC_CSIB_LENGTH)], at = csb;
            if (left < 500) bad("a clear state that is too short", left);
            const auto now = reg;
            packets(0, left, [&] { --left; at += 4; return load(at - 4); });
            reg = now;
        }
        if (r == REG(GC, CP_RB0_WPTR) && v) ++submissions, trigger();
        if ((r == REG(GC, CP_RB0_WPTR) && v) || (r == REG(GC, CP_MEC_CNTL) && !v)) command_processor();
    }
};

uint32_t card_rd(void *c, uint32_t r) { return static_cast<Card *>(c)->rd(r); }
void card_wr(void *c, uint32_t r, uint32_t v) { static_cast<Card *>(c)->wr(r, v); }

// ---- Firmware files (amdgpu_ucode.h)
uint32_t g_seed = 1;
std::vector<uint32_t> image(uint32_t dwords) {
    std::vector<uint32_t> v(dwords);
    for (uint32_t &x : v) x = g_seed = g_seed * 1664525 + 1013904223;
    return v;
}
std::map<std::string, std::vector<uint8_t>> g_files;
void file(const std::string &name, uint32_t major, uint32_t ip, std::map<uint32_t, uint32_t> fields, const std::vector<uint32_t> &data) {
    std::vector<uint32_t> w(64);
    w.insert(w.end(), data.begin(), data.end());
    w[0] = uint32_t(w.size() * 4), w[1] = 256, w[2] = major, w[3] = ip, w[4] = 0x100, w[5] = uint32_t(data.size() * 4), w[6] = 256;
    for (const auto &[at, v] : fields) w[at / 4] = v;
    std::vector<uint8_t> b(w.size() * 4);
    memcpy(b.data(), w.data(), b.size());
    g_files["vega10_" + name + ".bin"] = b;
}
void save(const std::string &dir) {
    for (const auto &[name, b] : g_files) {
        FILE *f = fopen((dir + "/" + name).c_str(), "wb");
        if (!f || fwrite(b.data(), 1, b.size(), f) != b.size() || fclose(f)) {
            fprintf(stderr, "cannot write %s/%s\n", dir.c_str(), name.c_str());
            exit(2);
        }
    }
}
std::vector<std::string> g_text; // what g_sums points to
std::vector<windfall::amdgpu::Gfx9Sum> g_sums;
void make_firmware(const std::string &dir) {
    const auto both = [](std::vector<uint32_t> a, const std::vector<uint32_t> &b) { return a.insert(a.end(), b.begin(), b.end()), a; };
    Firmware &f = g_firmware;
    f.driver = image(1024), f.os = image(1024), f.asd = image(3000);
    file("sos", 1, 3, {{36, 4096}, {40, 4096}}, both(f.driver, f.os));
    file("asd", 1, 3, {}, f.asd);
    const auto plain = [&](const char *name, uint32_t major, uint32_t ip, uint32_t type) {
        f.ip.push_back({type, image(2000 + 4 * uint32_t(f.ip.size()))});
        file(name, major, ip, {}, f.ip.back().second);
    };
    // Linux's order
    plain("sdma", 1, 4, GFX_FW_TYPE_SDMA0), plain("sdma1", 1, 4, GFX_FW_TYPE_SDMA1), plain("ce", 1, 9, GFX_FW_TYPE_CP_CE);
    plain("pfp", 1, 9, GFX_FW_TYPE_CP_PFP), plain("me", 1, 9, GFX_FW_TYPE_CP_ME);
    for (const char *name : {"mec", "mec2"}) { // the jump table at the end is an image of its own
        const std::vector<uint32_t> code = image(5000), table = image(224);
        f.ip.push_back({GFX_FW_TYPE_CP_MEC, code});
        f.ip.push_back({strcmp(name, "mec") ? GFX_FW_TYPE_CP_MEC_ME2 : GFX_FW_TYPE_CP_MEC_ME1, table});
        file(name, 1, 9, {{36, 5000}, {40, 224}}, both(code, table));
    }
    plain("rlc", 2, 9, GFX_FW_TYPE_RLC_G), plain("acg_smc", 1, 9, GFX_FW_TYPE_SMU);
    plain("uvd", 1, 6, GFX_FW_TYPE_UVD), plain("vce", 1, 3, GFX_FW_TYPE_VCE);
    file("smc", 1, 9, {}, image(2500)); // for other revisions
    save(dir);
    g_text.reserve(2 * g_files.size());
    for (const auto &[name, b] : g_files) {
        g_text.push_back(name), g_text.push_back(windfall::amdgpu::sha256(b));
        g_sums.push_back({g_text[g_text.size() - 2].c_str(), g_text.back().c_str()});
    }
    g_sums.push_back({nullptr, nullptr});
    windfall::amdgpu::gfx9_sums = g_sums.data();
}

// What `f` prints; it goes to stdout too.
std::string printed(const std::string &dir, const std::function<void()> &f) {
    const std::string path = dir + "/output";
    fflush(stdout);
    const int own = dup(1), to = open(path.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0600);
    dup2(to, 1), close(to);
    f();
    fflush(stdout);
    dup2(own, 1), close(own);
    std::string text;
    if (FILE *in = fopen(path.c_str(), "r")) {
        char b[4096];
        for (size_t n; (n = fread(b, 1, sizeof b, in));) text.append(b, n);
        fclose(in);
    }
    fputs(text.c_str(), stdout);
    return text;
}

windfall::amdgpu::Bus bus_of(Card &c) {
    return {&c, card_rd, card_wr, reinterpret_cast<volatile uint8_t *>(c.vram.data()), c.fault == SMALL_BAR ? kBar / 2 : c.window,
            uint16_t(c.fault == WRONG_ID ? 0x6863 : 0x687f), 0xc1};
}
constexpr windfall::amdgpu::Gfx9Vbios kVbios{Card::kScratch7, 0x10000};

bool start(const std::string &dir, Fault f, bool power, bool trace = false) {
    const Expect &e = kExpect[f];
    printf("\n===== Simulated card: %s%s =====\n", e.name, power ? "" : ", without power management");
    Card c{f};
    c.trace = trace;
    c.dpmDone = !power;
    windfall_pm_host host{};
    host.cookie = &c, host.rd = card_rd, host.wr = card_wr;
    int r = 0;
    const std::string text = printed(dir, [&] { r = windfall::amdgpu::gfx9_ring_test(bus_of(c), dir.c_str(), kVbios, power ? &host : nullptr); });
    c.trace = false;
    if ((r == 0) != (f == NONE)) c.bad("the start's result is wrong", uint64_t(r));
    if (text.find(e.says) == std::string::npos) c.bad("the start does not say what is wrong", 0), printf("SIM: missing: %s\n", e.says);
    // A test that fails is the last one
    const char *const tests[] = {"Ring test:", "Fence test:", "Compute shader:", "Address without memory:"};
    for (size_t i = 0; i + 1 < std::size(tests); ++i)
        if (!strncmp(e.says, tests[i], strlen(tests[i])) && text.find(tests[i + 1]) != std::string::npos) c.bad("the tests go on after a failure", i);
    if (f == NONE) {
        c.check_tables();
        c.check_registers();
        if (c.dispatches != 3 || !c.asd || c.halted()) c.bad("the start left something out", c.dispatches);
        if (c.reg[REG(DF, DF_CS_AON0_CoherentSlaveModeCtrlA0)] != 1) // 9 before, with ForceParWrRMW
            c.bad("wrong data fabric mode", c.reg[REG(DF, DF_CS_AON0_CoherentSlaveModeCtrlA0)]);
        for (uint32_t i = 0; i < c.pmBytes / 4; ++i)
            if (c.load(c.pmTables + i * 4) != (0x5a000000 | i)) { c.bad("something else uses power management's memory", i); break; }
        const unsigned before = c.writes;
        const auto mode = c.reg;
        if (windfall::amdgpu::gfx9_status(bus_of(c), kVbios) || c.writes != before || c.reg != mode) c.bad("gfx-status changes something", 0);
        // Without a reset in between, a second start has to refuse and leave the running card alone
        if (!windfall::amdgpu::gfx9_ring_test(bus_of(c), dir.c_str(), kVbios, nullptr) || c.writes != before || c.halted()) c.bad("a second start touches the card", 0);
    }
    if (e.started && !c.halted()) c.bad("the command processor still runs", c.reg[REG(GC, CP_ME_CNTL)]);
    if (c.safe != unsigned(power ? e.safe : 0)) c.bad("the clock is not held down, or without need", c.safe);
    if (f != NONE && !e.started && !e.safe && f != GONE_LATE && c.writes) c.bad("a start that can't work touches the card", c.writes);
    const bool ok = !c.problems;
    printf("SIM %s: %s\n", ok ? "PASS" : "FAIL", e.name);
    return ok;
}

bool firmware_files(const std::string &dir) {
    using windfall::amdgpu::gfx9_firmware_check;
    bool ok = windfall::amdgpu::sha256({'a', 'b', 'c'}) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
    ok = ok && !gfx9_firmware_check(dir.c_str());
    const auto good = g_files;
    const auto broken = [&](const char *what, const char *says, const std::function<void()> &change) {
        printf("\n===== Firmware: %s =====\n", what);
        change();
        save(dir);
        Card c{NONE};
        int r = 0;
        const std::string text = printed(dir, [&] { r = windfall::amdgpu::gfx9_ring_test(bus_of(c), dir.c_str(), kVbios, nullptr); });
        const bool noticed = r && !c.writes && text.find(says) != std::string::npos;
        printf("SIM %s: %s\n", noticed ? "PASS" : "FAIL", what);
        ok = ok && noticed;
        g_files = good;
        save(dir);
    };
    broken("another version of a file", "vega10_me.bin is not the file this start was written with", [] { g_files["vega10_me.bin"][3000] ^= 1; });
    broken("another card's SMU firmware", "vega10_acg_smc.bin is not the file", [] { g_files["vega10_acg_smc.bin"] = g_files["vega10_smc.bin"]; });
    broken("a file for another block", "vega10_ce.bin: header version 1 for block version 4", [] { g_files["vega10_ce.bin"] = g_files["vega10_sdma.bin"]; });
    broken("a file that is cut off", "vega10_sos.bin is not a whole amdgpu firmware file", [] { g_files["vega10_sos.bin"].resize(5000); });
    broken("an empty file", "vega10_rlc.bin is not a whole amdgpu firmware file", [] { g_files["vega10_rlc.bin"].clear(); });
    printf("SIM %s: firmware files\n", ok ? "PASS" : "FAIL");
    return ok;
}

// run-kernel, with a file whose code is kFillCode
bool kernels(const std::string &dir) {
    bool ok = true;
    const std::string path = dir + "/kernel.paco";
    const auto run = [&](const char *what, Fault f, bool power, const char *says, const std::function<void(paco_header &, std::vector<uint32_t> &)> &change,
                         const std::function<bool(const Card &, int, const std::string &)> &good, const char *check = "fill-buffer",
                         const std::function<void(Card &)> &card = nullptr) {
        printf("\n===== run-kernel: %s =====\n", what);
        paco_header h{};
        std::vector<uint32_t> code(std::begin(kFillCode), std::end(kFillCode));
        h.magic = PACO_MAGIC, h.version = PACO_VERSION, h.gfx = PACO_GFX9, h.code_dw = uint32_t(code.size());
        h.local[0] = 64, h.local[1] = h.local[2] = 1, h.user_sgprs = PACO_USER_SGPRS, h.buffer_mask = 3;
        h.rsrc2 = PACO_USER_SGPRS << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK |
                  COMPUTE_PGM_RSRC2__TGID_Y_EN_MASK | COMPUTE_PGM_RSRC2__TGID_Z_EN_MASK;
        if (change) change(h, code);
        FILE *file = fopen(path.c_str(), "wb");
        if (!file || fwrite(&h, sizeof h, 1, file) != 1 || fwrite(code.data(), 4, code.size(), file) != code.size() || fclose(file)) exit(2);
        Card c{f};
        c.dpmDone = !power;
        if (card) card(c);
        windfall_pm_host host{};
        host.cookie = &c, host.rd = card_rd, host.wr = card_wr;
        int r = 0;
        const std::string text = printed(dir, [&] {
            r = windfall::amdgpu::gfx9_run_kernel(bus_of(c), dir.c_str(), kVbios, power ? &host : nullptr, path.c_str(), check);
        });
        lower_fence();
        const bool pass = !c.problems && text.find(says) != std::string::npos && good(c, r, text);
        printf("SIM %s: %s\n", pass ? "PASS" : "FAIL", what);
        ok = ok && pass;
    };
    const auto count = [](const std::string &text, const char *what) {
        size_t n = 0;
        for (size_t at = 0; (at = text.find(what, at)) != std::string::npos; ++at) ++n;
        return n;
    };
    const auto all = [&](const Card &c, int r, const std::string &text) {
        return !r && c.fills == 16 && count(text, ", PASS") == 16 && !c.safe && !const_cast<Card &>(c).halted();
    };
    run("a good card", NONE, true, "fill bytes [403, 40403)", nullptr, all);
    run("a good card, without power management", NONE, false, "fill bytes [403, 40403)", nullptr, all);
    run("a kernel with a wrong word", KERNEL_WRONG, true, "wrong bytes in [800, 803]", nullptr, [&](const Card &c, int r, const std::string &) {
        return r && c.fills == 16 && !c.safe && !const_cast<Card &>(c).halted(); // it did not hang: all cases run
    });
    const auto hangs = [&](unsigned at, bool power, const char *check) {
        const std::string what = std::string("a kernel that hangs, ") + check + ", case " + std::to_string(at) + (power ? "" : ", without power management");
        run(what.c_str(), KERNEL_HANGS, power, "waiting for the fence failed", [&](paco_header &h, std::vector<uint32_t> &) {
            if (!strcmp(check, "copy-bytes")) h.buffer_mask = 7; // it hangs before it does anything: the code doesn't matter
        }, [&](const Card &c, int r, const std::string &text) {
            // The card is stopped before anyone reads or writes its memory again, and nothing is sent behind it
            if (g_fence.before || g_fence.after) printf("SIM: memory used before the stop %u times, after it %u\n", g_fence.before, g_fence.after);
            return r && !g_fence.before && !g_fence.after && g_fence.stopped && c.fills == at && !count(text, "SUBMIT failed") &&
                   c.safe == power && const_cast<Card &>(c).halted() && count(text, "the command processor is halted") == 1 &&
                   count(text, "State after the failure:") == 1 &&
                   text.find("the command processor is halted") < text.find("RESULT: the kernel hung"); // at once, not at the end
        }, check, [&](Card &c) { c.hangs = at; });
    };
    hangs(1, true, "fill-buffer");
    hangs(3, true, "fill-buffer");
    hangs(12, true, "fill-buffer"); // in the second pass
    hangs(1, false, "fill-buffer");
    hangs(1, true, "copy-bytes");
    run("a card that is gone after a kernel", KERNEL_GONE, true, "The card does not answer any more", nullptr, [&](const Card &c, int r, const std::string &) {
        return r && c.fills == 1 && !c.safe && !g_fence.before && !g_fence.after && c.goneReads <= 2; // each may take seconds
    });
    run("a start that fails", HUNG_RING, true, "Ring test: FAILED", nullptr, [&](const Card &c, int r, const std::string &text) {
        return r && !c.fills && c.safe == 1 && const_cast<Card &>(c).halted() && count(text, "State after the failure:") == 1;
    });
    // The card stays as it is: each start needs a reset
    const auto untouched = [](const Card &c, int r, const std::string &) { return r && !c.writes; };
    const auto header = [](const std::function<void(paco_header &)> &f) { return [f](paco_header &h, std::vector<uint32_t> &) { f(h); }; };
    run("a kernel for another GPU", NONE, true, "", header([](paco_header &h) { h.gfx = PACO_GFX8; }), untouched);
    run("a kernel that needs scratch memory", NONE, true, "", header([](paco_header &h) { h.scratch_bytes_per_wave = 1024; }), untouched);
    run("a kernel with a sampler", NONE, true, "", header([](paco_header &h) { h.sampler_mask = 1; }), untouched);
    run("a kernel in waves of 32", NONE, true, "", header([](paco_header &h) { h.user_sgprs |= PACO_WAVE32; }), untouched);
    run("a kernel without a threadgroup size", NONE, true, "", header([](paco_header &h) { h.local[0] = 0; }), untouched);
    run("a BAR that ends where the start's memory does", NONE, true, "", nullptr, untouched, "fill-buffer", [](Card &c) { c.window = 224 * kMiB; });
    run("a kernel for another check", NONE, true, "", nullptr, untouched, "copy-bytes");
    run("a check that does not exist", NONE, true, "", nullptr, untouched, "nothing");
    run("a file that is cut off", NONE, true, "", [](paco_header &, std::vector<uint32_t> &code) { code.pop_back(); }, untouched);
    return ok;
}

// Whether the card is posted comes from the VBIOS's scratch register: the memory size outlives a bus reset.
bool posting() {
    bool ok = true;
    const auto check = [&](const char *what, Fault f, int tables, bool finishes, int want, int wantRuns) {
        printf("\n===== Posting: %s =====\n", what);
        Card c{f};
        if (f == PSP_RUNS && tables < 0) c.reg[Card::kScratch7] = 0;
        int runs = 0;
        const int r = windfall::amdgpu::gfx9_post(bus_of(c), kVbios, [&] {
            ++runs;
            if (finishes) c.reg[Card::kScratch7] = 0x200;
            return tables > 0 ? tables : 0;
        });
        const bool good = !r == !want && runs == wantRuns && !c.writes;
        printf("SIM %s: %s\n", good ? "PASS" : "FAIL", what);
        ok = ok && good;
    };
    check("a cold card", UNPOSTED, 0, true, 0, 1);
    check("a card that is posted", NONE, 0, true, 0, 0);
    check("tables that fail", UNPOSTED, 1, false, 1, 1);
    check("tables that end without a word", UNPOSTED, 0, false, 1, 1);
    check("a PSP that runs on an unposted card", PSP_RUNS, -1, true, 1, 0);
    check("a card that does not answer", GONE, 0, true, 1, 0);
    return ok;
}

} // namespace

// Power management's side, in place of pm/vega10_pm.c
int vega10_pm_start(vega10_pm_dev *dev) {
    Card &c = *static_cast<Card *>(dev->host->cookie);
    if (c.smn[0x3b10028] != 1 || !c.asd) c.bad("power management starts without the SMU's firmware", 0);
    if (c.reg[REG(DF, DF_PIE_AON0_DfGlobalClkGater)] != 13 || c.reg[REG(DF, FabricConfigAccessControl)])
        c.bad("power management starts before the data fabric's clock gating", 0);
    if (!c.halted() || c.submissions) c.bad("power management starts after the ring", 0);
    const uint64_t off = dev->tables_mc - kFbMc;
    if (dev->tables != reinterpret_cast<uint8_t *>(c.vram.data()) + off || off + dev->tables_bytes > kBar || off & 4095 ||
        dev->tables_bytes < VEGA10_PM_TABLE_BYTES || dev->bios_bytes != kVbios.bytes)
        return c.bad("odd memory for power management's tables", off), 1;
    c.pmTables = dev->tables_mc, c.pmBytes = dev->tables_bytes;
    for (uint32_t i = 0; i < c.pmBytes / 4; ++i) {
        if (c.vram[off / 4 + i] != kUntouched) return c.bad("power management's memory is in use", i), 1;
        c.vram[off / 4 + i] = 0x5a000000 | i;
    }
    const int before = c.flushed;
    dev->flush(dev->card), dev->invalidate(dev->card);
    if (c.flushed != before + 1) c.bad("power management's flush does nothing", 0);
    c.flushed = 0;
    c.dpm = c.dpmDone = true;
    if (c.fault == PM_FAILS) return 1;
    dev->running = 1;
    return 0;
}
int vega10_pm_safe(vega10_pm_dev *dev) {
    Card &c = *static_cast<Card *>(dev->host->cookie);
    if (!c.halted() && c.fault != NO_HALT) c.bad("the clock is held down before the command processor is halted", 0);
    if (!c.pspRing) c.bad("the SMU is asked before the PSP has a ring", 0);
    ++c.safe;
    return c.fault == NO_SAFE;
}
extern "C" int windfall_pm_enable(const windfall_pm_host *, int) { return 1; } // gfx8.cpp's, for Polaris

int vega10_pm_clocks(vega10_pm_dev *dev, int sclk, int mclk) {
    return dev->host && dev->bios_bytes == kVbios.bytes && sclk == 900 && mclk == -1 ? 0 : 1;
}

int main(int argc, char **argv) {
    if (argc < 2 || argc > 3) return fprintf(stderr, "usage: gfx9_sim DIR [trace]\n"), 2;
    const std::string dir = argv[1];
    make_firmware(dir);
    if (argc > 2) return start(dir, NONE, true, true) ? 0 : 1;
    unsigned failed = 0;
    failed += !firmware_files(dir);
    failed += !posting();
    failed += !kernels(dir);
    for (int f = 0; f < kFaults; ++f) failed += !start(dir, Fault(f), true);
    failed += !start(dir, NONE, false);
    failed += !start(dir, HUNG_RING, false);
    const windfall_pm_host host{};
    failed += windfall::amdgpu::gfx9_clocks(kVbios, &host, 900, -1) != 0;
    printf("\n%s\n", failed ? "SIM: FAILED" : "SIM: all passed");
    return failed ? 1 : 0;
}

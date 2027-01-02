/* SPDX-License-Identifier: MIT */
/*
 * Glue that runs Linux's Vega 10 powerplay (drivers/gpu/drm/amd/pm/powerplay, MIT licensed, fetched unmodified by
 * fetch.sh) from windfall-amdgpu in user space, next to windfall_pm.c, which does it for Polaris. Register access is
 * SOC15's (amdgpu_device.c, amdgpu_cgs.c, soc15.c, hdp_v4_0.c, gfx_v9_0.c's RLC safe mode; Copyright Advanced Micro
 * Devices, Inc., MIT); the order is amd_powerplay.c's and hwmgr.c's: hwmgr_early_init, hwmgr_sw_init, start_smu,
 * hwmgr_hw_init (inlined, with checks between the steps), then the switch to the performance state.
 *
 * Differences from amdgpu, all deliberate:
 * - Linux's SMU 9 code goes on when the SMU refuses a message or doesn't answer, and then turns DPM on with whatever
 *   the SMU has. Here the first such message ends the start.
 * - Linux trusts the VBIOS's tables. Here their sizes, offsets and indices are checked first, and the voltages after.
 * - The SMU's tables are written in main memory and copied to VRAM in 32-bit stores, then read back.
 * - The PCIe link levels stop at the width and speed the link trained at.
 * - No display is reported, no interrupts are registered, BACO is not built.
 * - A start that fails holds the engine at its lowest clock (vega10_pm_safe).
 */
#include "vega10_pm.h"
#include "amdgpu.h"
#include <drm/amdgpu_drm.h>
#include "amd_pcie.h"
#include "hwmgr.h"
#include "smumgr.h"
#include "hardwaremanager.h"
#include "pp_psm.h"
#include "atomfirmware.h"
#include "ppatomfwctrl.h"
#include "smu9.h"
#include "smu9_driver_if.h"
#include "vega10_hwmgr.h"
#include "vega10_pptable.h"
#include "vega10_ppsmc.h"
#include "vega10_smumgr.h"
#include "vega10_thermal.h"
#include "vega10_inc.h"
#include "soc15_common.h"
#include "vega10_ip_offset.h"
#include "vega10_pm_hooks.h"
#include <setjmp.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

int hwmgr_early_init(struct pp_hwmgr *hwmgr);
int hwmgr_sw_init(struct pp_hwmgr *hwmgr);

/* nbio_v6_1.c's index pair for SMN addresses; nbio 6.1's register that empties the HDP's write buffer is the caller's */
enum { kSmnIndex = 0xe, kSmnData = 0xf };
enum { kSmnMp1Flags = 0x3b10028, kSmnLinkWidth = 0x11140288, kSmnLinkSpeed = 0x11140290 };
/* DPM of the engine, memory and SoC clock, the limits of power and current, and what protects the card from heat */
#define F(bit) (1u << (bit))
#define MUST_RUN (F(FEATURE_DPM_GFXCLK_BIT) | F(FEATURE_DPM_UCLK_BIT) | F(FEATURE_DPM_SOCCLK_BIT) | \
                  F(FEATURE_PPT_BIT) | F(FEATURE_TDC_BIT) | F(FEATURE_THERMAL_BIT) | F(FEATURE_FW_CTF_BIT))

struct smu_table { /* one of the SMU's tables: its place in VRAM and the copies in main memory */
    uint32_t offset, bytes;
    uint8_t *shadow, *written;
};
static struct {
    struct vega10_pm_dev *dev;
    struct amdgpu_device adev;
    struct pci_dev pdev;
    struct atom_context atom;
    struct amd_pp_display_configuration display;
    struct cgs_device cgs;
    struct smu_table table[8];
    uint32_t tables, used, xclk;
    jmp_buf failed; /* where a failure in the middle of Linux's code goes */
    bool trace;     /* WINDFALL_PM_TRACE=1: print every register write, to compare with what amdgpu sends */
    /* the message on its way */
    bool sent, has_pptable;
    uint32_t msg, arg, messages;
    double since;
} g;

static double now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6;
}
static double answer_ms(const struct vega10_pm_dev *d) { return d->answer_ms ? d->answer_ms : 3000; }
static uint32_t rd(const struct vega10_pm_dev *d, uint32_t r) { return d->host->rd(d->host->cookie, r); }
static void wr(const struct vega10_pm_dev *d, uint32_t r, uint32_t v) {
    if (g.trace) printf("pm: w %05x %08x\n", r, v);
    d->host->wr(d->host->cookie, r, v);
}
static uint32_t smn_rd(const struct vega10_pm_dev *d, uint32_t smn) {
    wr(d, kSmnIndex, smn);
    (void)rd(d, kSmnIndex);
    return rd(d, kSmnData);
}

/* The *_BASE structs, as amdgpu uses them: the INST0_SEG0 macros next to them have another base for MP1. */
#define REG(ip, reg) (ip##_BASE.instance[0].segment[reg##_BASE_IDX] + reg)
#define MSG REG(MP1, mmMP1_SMN_C2PMSG_66)
#define ARG REG(MP1, mmMP1_SMN_C2PMSG_82)
#define ANSWER REG(MP1, mmMP1_SMN_C2PMSG_90)

static const char *answer_text(uint32_t v) {
    switch (v) {
    case 0: return "no answer";
    case PPSMC_Result_Failed: return "failed";
    case PPSMC_Result_UnknownCmd: return "unknown message";
    case PPSMC_Result_CmdRejectedPrereq: return "not now";
    case PPSMC_Result_CmdRejectedBusy: return "busy";
    case 0xffffffff: return "the card left the bus";
    default: return "unknown answer";
    }
}

/* ---- What Linux's code calls. The mailbox is watched here, as smu9_smumgr.c ignores the SMU's answers. ---- */

static _Noreturn void give_up(void) { longjmp(g.failed, 1); }

uint32_t amdgpu_device_rreg(struct amdgpu_device *adev, uint32_t reg) {
    (void)adev;
    const uint32_t v = rd(g.dev, reg);
    if (reg != ANSWER) return v;
    if (!v) { /* smu9_wait_for_response polls this */
        if (!g.since) g.since = now_ms();
        if (now_ms() - g.since < answer_ms(g.dev)) return v;
    }
    g.since = 0;
    if (v == PPSMC_Result_OK || (v && v != 0xffffffff && !g.sent)) { /* or how the last start's message ended */
        if (g.sent && g.msg == PPSMC_MSG_TransferTableDram2Smu && g.arg == TABLE_PPTABLE) g.has_pptable = true;
        g.sent = false;
        return v;
    }
    if (g.sent) printf("pm: SMU message 0x%x (0x%x), number %u: %s (0x%x)\n", g.msg, g.arg, g.messages, answer_text(v), v);
    else printf("pm: the SMU is not ready for a message: %s\n", answer_text(v));
    give_up();
}
void amdgpu_device_wreg(struct amdgpu_device *adev, uint32_t reg, uint32_t v) {
    (void)adev;
    if (reg == ARG) g.arg = v;
    if (reg == MSG) {
        if (v == PPSMC_MSG_EnableSmuFeatures && !g.has_pptable) { /* vega10_enable_dpm_tasks goes on after a failure */
            printf("pm: the SMU has no table of clocks and voltages: not turning on 0x%x\n", g.arg);
            give_up();
        }
        g.msg = v;
        g.sent = true;
        ++g.messages;
    }
    wr(g.dev, reg, v);
}
uint32_t amdgpu_device_indirect_rreg(struct amdgpu_device *adev, uint32_t smn) { (void)adev; return smn_rd(g.dev, smn); }
void amdgpu_device_indirect_wreg(struct amdgpu_device *adev, uint32_t smn, uint32_t v) {
    (void)adev;
    wr(g.dev, kSmnIndex, smn);
    (void)rd(g.dev, kSmnIndex);
    wr(g.dev, kSmnData, v);
    (void)rd(g.dev, kSmnData);
}

/* amdgpu_cgs.c, with soc15.c's index pairs */
static uint32_t cgs_rd(struct cgs_device *d, unsigned r) { (void)d; return amdgpu_device_rreg(NULL, r); }
static void cgs_wr(struct cgs_device *d, unsigned r, uint32_t v) { (void)d; amdgpu_device_wreg(NULL, r, v); }
static uint32_t ind_pair(enum cgs_ind_reg space, uint32_t *data) {
    switch (space) {
    case CGS_IND_REG__DIDT: *data = REG(GC, mmDIDT_IND_DATA); return REG(GC, mmDIDT_IND_INDEX);
    case CGS_IND_REG_GC_CAC: *data = REG(GC, mmGC_CAC_IND_DATA); return REG(GC, mmGC_CAC_IND_INDEX);
    case CGS_IND_REG_SE_CAC: *data = REG(GC, mmSE_CAC_IND_DATA); return REG(GC, mmSE_CAC_IND_INDEX);
    default: printf("pm: access to unsupported indirect space %d\n", space); give_up();
    }
}
static uint32_t cgs_rd_ind(struct cgs_device *d, enum cgs_ind_reg space, unsigned index) {
    (void)d;
    if (space == CGS_IND_REG__PCIE) return smn_rd(g.dev, index);
    uint32_t data, idx = ind_pair(space, &data);
    wr(g.dev, idx, index);
    return rd(g.dev, data);
}
static void cgs_wr_ind(struct cgs_device *d, enum cgs_ind_reg space, unsigned index, uint32_t v) {
    (void)d;
    if (space == CGS_IND_REG__PCIE) { amdgpu_device_indirect_wreg(NULL, index, v); return; }
    uint32_t data, idx = ind_pair(space, &data);
    wr(g.dev, idx, index);
    wr(g.dev, data, v);
}
static int cgs_fw(struct cgs_device *d, enum cgs_ucode_id type, struct cgs_firmware_info *info) {
    (void)d;
    if (type != CGS_UCODE_ID_SMU) return -EINVAL;
    info->kptr = &g; /* the PSP has loaded it already; vega10_smu_init only asks if there is one */
    return 0;
}
static const struct cgs_ops vega10_cgs_ops = {cgs_rd, cgs_wr, cgs_rd_ind, cgs_wr_ind, cgs_fw};

/* smu_info's reference clock, in 10 kHz (soc15_get_xclk) */
uint32_t vega10_pm_xclk(void) { return g.xclk; }

/* gfx_v9_0_set_safe_mode, for the DIDT registers. Without a running RLC there is nothing to stop. */
void vega10_pm_rlc_safe_mode(bool on) {
    const uint32_t safe = REG(GC, mmRLC_SAFE_MODE);
    if (!(rd(g.dev, REG(GC, mmRLC_CNTL)) & RLC_CNTL__RLC_ENABLE_F32_MASK)) return;
    wr(g.dev, safe, RLC_SAFE_MODE__CMD_MASK | (on ? 1u << RLC_SAFE_MODE__MESSAGE__SHIFT : 0));
    for (int i = 0; on && rd(g.dev, safe) & RLC_SAFE_MODE__CMD_MASK; ++i) {
        if (i == 1000) { printf("pm: the RLC does not enter its safe mode\n"); give_up(); }
        udelay(100);
    }
}

/* ---- The SMU's tables in VRAM ---- */

static void store_table(struct smu_table *t, bool all) {
    volatile uint32_t *vram = (volatile uint32_t *)(g.dev->tables + t->offset);
    const uint32_t *now = (const uint32_t *)t->shadow;
    uint32_t *old = (uint32_t *)t->written;
    uint32_t bad = 0, changed = 0;
    for (uint32_t i = 0; i < t->bytes / 4; ++i)
        if (all || now[i] != old[i]) vram[i] = now[i], ++changed;
    if (!changed) return;
    __sync_synchronize();
    g.dev->flush(g.dev->card);
    g.dev->invalidate(g.dev->card);
    __sync_synchronize();
    for (uint32_t i = 0; i < t->bytes / 4; ++i)
        if ((all || now[i] != old[i]) && vram[i] != now[i]) ++bad;
    memcpy(t->written, t->shadow, t->bytes);
    if (bad) {
        printf("pm: %u of the %u words written to VRAM at 0x%llx read back wrong\n", bad, changed,
               (unsigned long long)(g.dev->tables_mc + t->offset));
        give_up();
    }
}
int vega10_pm_bo_create(unsigned long size, uint64_t *mc, void **cpu) {
    const uint32_t bytes = (uint32_t)(size + 3) & ~3u, page = (bytes + 4095) & ~4095u;
    if (g.tables == ARRAY_SIZE(g.table) || page > g.dev->tables_bytes - g.used) return -ENOMEM;
    struct smu_table *t = &g.table[g.tables];
    *t = (struct smu_table){g.used, bytes, calloc(1, bytes), calloc(1, bytes)};
    if (!t->shadow || !t->written) return -ENOMEM;
    g.used += page;
    ++g.tables;
    store_table(t, true);
    *mc = g.dev->tables_mc + t->offset;
    *cpu = t->shadow;
    return 0;
}
void amdgpu_asic_flush_hdp(struct amdgpu_device *adev, void *ring) {
    (void)adev; (void)ring;
    for (uint32_t i = 0; i < g.tables; ++i) store_table(&g.table[i], false);
}
void amdgpu_asic_invalidate_hdp(struct amdgpu_device *adev, void *ring) {
    (void)adev; (void)ring;
    g.dev->invalidate(g.dev->card);
    for (uint32_t i = 0; i < g.tables; ++i) {
        const volatile uint32_t *vram = (const volatile uint32_t *)(g.dev->tables + g.table[i].offset);
        for (uint32_t k = 0; k < g.table[i].bytes / 4; ++k)
            ((uint32_t *)g.table[i].shadow)[k] = ((uint32_t *)g.table[i].written)[k] = vram[k];
    }
}

/* ---- Checks of the VBIOS's tables ---- */

/* A data table, or null if it is missing or not all in the VBIOS */
static const uint8_t *data_table(const struct vega10_pm_dev *d, const char *name, int index, uint32_t *bytes) {
    uint16_t off = 0;
    uint8_t f = 0, c = 0;
    const uint32_t bios = d->bios_bytes ? d->bios_bytes : 0x10000;
    if (!d->host->atom_data(d->host->atom, index, &off, NULL, &f, &c) || !off || off + 4u > bios) {
        printf("pm: the VBIOS has no %s table\n", name);
        return NULL;
    }
    *bytes = le16_to_cpu(((const struct atom_common_table_header *)(d->host->bios + off))->structuresize);
    if (*bytes >= 4 && off + *bytes <= bios) return d->host->bios + off;
    printf("pm: the VBIOS's %s table is cut off\n", name);
    return NULL;
}
#define DATA_TABLE(d, name, bytes) data_table(d, #name, GetIndexIntoMasterDataTable(name), bytes)

/* A list in the PowerPlay table: revision, count, then the records. Returns the count, 0 if it doesn't fit. */
static uint32_t list_at(const uint8_t *pp, uint32_t bytes, const char *name, uint32_t off, uint32_t record, uint32_t min,
                        uint32_t max) {
    const uint32_t n = off >= sizeof(ATOM_Vega10_POWERPLAYTABLE) && off + 2 <= bytes ? pp[off + 1] : 0;
    if (n >= min && n <= max && off + 2 + n * record <= bytes) return n;
    printf("pm: the PowerPlay table's list of %s is wrong (at 0x%x, %u entries)\n", name, off, n);
    return 0;
}
static bool index_ok(const char *name, uint32_t i, uint32_t n) {
    if (i < n) return true;
    printf("pm: the PowerPlay table names %s %u of %u\n", name, i, n);
    return false;
}
/* Linux leaves out a level below the one before it, and then its numbers are not the table's any more */
static uint32_t clock_at(const uint8_t *record) { return le32_to_cpu(((const ATOM_Vega10_CLK_Dependency_Record *)record)->ulClk); }
static bool rising(const char *name, const uint8_t *records, uint32_t n, uint32_t record) {
    for (uint32_t i = 1; i < n; ++i)
        if (clock_at(records + i * record) < clock_at(records + (i - 1) * record))
            return printf("pm: the PowerPlay table's %s clock %u is below the one before it\n", name, i), false;
    return true;
}
/* vega10_processpptables.c follows all of these without a look at the table's size */
static bool powerplay_ok(const uint8_t *pp, uint32_t bytes) {
    const ATOM_Vega10_POWERPLAYTABLE *t = (const ATOM_Vega10_POWERPLAYTABLE *)pp;
    if (bytes < sizeof *t || t->sHeader.format_revision != ATOM_Vega10_TABLE_REVISION_VEGA10) {
        printf("pm: not a PowerPlay table of a Vega 10: %u bytes, revision %u\n", bytes, t->sHeader.format_revision);
        return false;
    }
#define LIST(name, field, record, min, max) list_at(pp, bytes, name, le16_to_cpu(t->field), sizeof(record), min, max)
    const uint32_t gfxOff = le16_to_cpu(t->usGfxclkDependencyTableOffset);
    const bool gfx2 = gfxOff < bytes && pp[gfxOff] == 1;
    const uint32_t gfxRecord = gfx2 ? sizeof(ATOM_Vega10_GFXCLK_Dependency_Record_V2) : sizeof(ATOM_Vega10_GFXCLK_Dependency_Record);
    const uint32_t states = LIST("states", usStateArrayOffset, ATOM_Vega10_State, 1, 255);
    const uint32_t soc = LIST("SoC clocks", usSocclkDependencyTableOffset, ATOM_Vega10_CLK_Dependency_Record, 1, NUM_SOCCLK_DPM_LEVELS);
    const uint32_t gfx = list_at(pp, bytes, "engine clocks", gfxOff, gfxRecord, 2, NUM_GFXCLK_DPM_LEVELS);
    const uint32_t mem = LIST("memory clocks", usMclkDependencyTableOffset, ATOM_Vega10_MCLK_Dependency_Record, 1, NUM_UCLK_DPM_LEVELS);
    const uint32_t vddc = LIST("core voltages", usVddcLookupTableOffset, ATOM_Vega10_Voltage_Lookup_Record, 1, 8);
    const uint32_t vmem = LIST("memory voltages", usVddmemLookupTableOffset, ATOM_Vega10_Voltage_Lookup_Record, 1, 4);
    const uint32_t vddci = LIST("memory controller voltages", usVddciLookupTableOffset, ATOM_Vega10_Voltage_Lookup_Record, 1, 4);
    const uint32_t mm = LIST("video clocks", usMMDependencyTableOffset, ATOM_Vega10_MM_Dependency_Record, 1, NUM_UVD_DPM_LEVELS);
    const uint32_t link = LIST("link levels", usPCIETableOffset, ATOM_Vega10_PCIE_Record, NUM_LINK_LEVELS, 8);
    if (!states || !soc || !gfx || !mem || !vddc || !vmem || !vddci || !mm || !link) return false;
    const struct { const char *name; uint32_t off; } display[] = {
        {"display fetch clocks", le16_to_cpu(t->usDcefclkDependencyTableOffset)},
        {"pixel clocks", le16_to_cpu(t->usPixclkDependencyTableOffset)},
        {"display clocks", le16_to_cpu(t->usDispClkDependencyTableOffset)},
        {"display PHY clocks", le16_to_cpu(t->usPhyClkDependencyTableOffset)},
    };
    bool ok = !t->usHardLimitTableOffset || LIST("limits", usHardLimitTableOffset, ATOM_Vega10_Hard_Limit_Record, 1, 255);
#undef LIST
#define AT(off, type) ((const type *)(pp + (off)))
    for (unsigned k = 0; k < ARRAY_SIZE(display); ++k) {
        const uint32_t n = list_at(pp, bytes, display[k].name, display[k].off, sizeof(ATOM_Vega10_CLK_Dependency_Record), 1,
                                   NUM_DSPCLK_LEVELS);
        if (!n) return false;
        for (uint32_t i = 0; i < n; ++i)
            ok &= index_ok("core voltage", AT(display[k].off, ATOM_Vega10_DCEFCLK_Dependency_Table)->entries[i].ucVddInd, vddc);
    }
    const uint32_t memOff = le16_to_cpu(t->usMclkDependencyTableOffset), socOff = le16_to_cpu(t->usSocclkDependencyTableOffset);
    ok &= rising("engine", pp + gfxOff + 2, gfx, gfxRecord) && rising("SoC", pp + socOff + 2, soc, sizeof(ATOM_Vega10_CLK_Dependency_Record)) &&
          rising("memory", pp + memOff + 2, mem, sizeof(ATOM_Vega10_MCLK_Dependency_Record));
    for (uint32_t i = 0; i < soc; ++i)
        ok &= index_ok("core voltage", AT(socOff, ATOM_Vega10_SOCCLK_Dependency_Table)->entries[i].ucVddInd, vddc);
    for (uint32_t i = 0; i < gfx; ++i) /* both kinds of record begin alike */
        ok &= index_ok("core voltage", AT(gfxOff + 2 + i * gfxRecord, ATOM_Vega10_GFXCLK_Dependency_Record)->ucVddInd, vddc);
    for (uint32_t i = 0; i < mem; ++i) {
        const ATOM_Vega10_MCLK_Dependency_Record *m = &AT(memOff, ATOM_Vega10_MCLK_Dependency_Table)->entries[i];
        ok &= index_ok("core voltage", m->ucVddInd, vddc) && index_ok("memory voltage", m->ucVddMemInd, vmem) &&
              index_ok("memory controller voltage", m->ucVddciInd, vddci);
    }
    for (uint32_t i = 0; i < mm; ++i)
        ok &= index_ok("core voltage", AT(le16_to_cpu(t->usMMDependencyTableOffset), ATOM_Vega10_MM_Dependency_Table)->entries[i].ucVddcInd, vddc);
    for (uint32_t i = 0; i < states; ++i) {
        const ATOM_Vega10_State *s = &AT(le16_to_cpu(t->usStateArrayOffset), ATOM_Vega10_State_Array)->states[i];
        ok &= index_ok("engine clock", s->ucGfxClockIndexLow, gfx) && index_ok("engine clock", s->ucGfxClockIndexHigh, gfx) &&
              index_ok("SoC clock", s->ucSocClockIndexLow, soc) && index_ok("SoC clock", s->ucSocClockIndexHigh, soc) &&
              index_ok("memory clock", s->ucMemClockIndexLow, mem) && index_ok("memory clock", s->ucMemClockIndexHigh, mem);
        if (s->ucGfxClockIndexLow > s->ucGfxClockIndexHigh || s->ucSocClockIndexLow > s->ucSocClockIndexHigh ||
            s->ucMemClockIndexLow > s->ucMemClockIndexHigh)
            ok = false, printf("pm: the PowerPlay table's state %u goes from a higher to a lower level\n", i);
    }
    for (uint32_t i = 0; i < link; ++i) { /* pppcielanes.c looks the width up in a list */
        const ATOM_Vega10_PCIE_Record *l = &AT(le16_to_cpu(t->usPCIETableOffset), ATOM_Vega10_PCIE_Table)->entries[i];
        if (!l->ucPCIELaneWidth || l->ucPCIELaneWidth > 16 || l->ucPCIEGenSpeed > 2)
            ok = false, printf("pm: the PowerPlay table's link level %u has %u lanes at speed %u\n", i, l->ucPCIELaneWidth, l->ucPCIEGenSpeed);
    }
    /* Three parts whose size depends on their revision */
    const uint32_t cool = le16_to_cpu(t->usThermalControllerOffset), tune = le16_to_cpu(t->usPowerTuneTableOffset);
    const uint32_t fan = le16_to_cpu(t->usFanTableOffset);
    if (!cool || cool + sizeof(ATOM_Vega10_Thermal_Controller) > bytes) return printf("pm: the PowerPlay table has no thermal controller\n"), false;
    const uint32_t tuneBytes = tune < bytes && pp[tune] == 5 ? sizeof(ATOM_Vega10_PowerTune_Table)
                             : tune < bytes && pp[tune] == 6 ? sizeof(ATOM_Vega10_PowerTune_Table_V2) : sizeof(ATOM_Vega10_PowerTune_Table_V3);
    if (!tune || tune + tuneBytes > bytes || !AT(tune, ATOM_Vega10_PowerTune_Table)->usSocketPowerLimit)
        return printf("pm: the PowerPlay table has no power limits\n"), false;
    if (AT(cool, ATOM_Vega10_Thermal_Controller)->ucFanParameters & ATOM_VEGA10_PP_FANPARAMETERS_NOFAN) return ok;
    const uint32_t fanBytes = fan < bytes && pp[fan] == 10 ? sizeof(ATOM_Vega10_Fan_Table)
                            : fan < bytes && pp[fan] == 11 ? sizeof(ATOM_Vega10_Fan_Table_V2) : sizeof(ATOM_Vega10_Fan_Table_V3);
    if (!fan || fan + fanBytes > bytes || pp[fan] < 10) return printf("pm: the PowerPlay table has no fan curve for the SMU\n"), false;
#undef AT
    return ok;
}

static bool vbios_ok(const struct vega10_pm_dev *d) {
    uint32_t n = 0;
    const uint8_t *t = DATA_TABLE(d, powerplayinfo, &n);
    if (!t || !powerplay_ok(t, n)) return false;
    if (!(t = DATA_TABLE(d, firmwareinfo, &n))) return false;
    if (n < sizeof(struct atom_firmware_info_v3_1) || t[2] != 3 || (t[3] != 1 && t[3] != 2) ||
        (t[3] == 2 && n < sizeof(struct atom_firmware_info_v3_2)))
        return printf("pm: unknown firmwareinfo table: %u bytes, revision %u.%u\n", n, t[2], t[3]), false;
    if (!(t = DATA_TABLE(d, smu_info, &n))) return false;
    if (n < sizeof(struct atom_smu_info_v3_1)) return printf("pm: unknown smu_info table: %u bytes\n", n), false;
    if (!(t = DATA_TABLE(d, asic_profiling_info, &n))) return false;
    if (t[2] != 4 || (t[3] != 1 && t[3] != 2) ||
        n < (t[3] == 1 ? sizeof(struct atom_asic_profiling_info_v4_1) : sizeof(struct atom_asic_profiling_info_v4_2)))
        return printf("pm: unknown asic_profiling_info table: %u bytes, revision %u.%u\n", n, t[2], t[3]), false;
    if (!(t = DATA_TABLE(d, voltageobject_info, &n))) return false;
    for (uint32_t at = 4; at < n;) { /* pp_atomfwctrl_lookup_voltage_type_v4 walks these, and never ends at a size of 0 */
        const struct atom_voltage_object_header_v4 *o = (const struct atom_voltage_object_header_v4 *)(t + at);
        const uint32_t size = at + sizeof *o <= n ? le16_to_cpu(o->object_size) : 0;
        const uint32_t least = !size ? 1 : o->voltage_mode == VOLTAGE_OBJ_SVID2 ? sizeof(struct atom_svid2_voltage_object_v4)
                             : o->voltage_mode != VOLTAGE_OBJ_GPIO_LUT ? sizeof *o
                             : at + sizeof(struct atom_gpio_voltage_object_v4) > n ? n
                             : sizeof(struct atom_gpio_voltage_object_v4) + sizeof(struct atom_voltage_gpio_map_lut) *
                                   ((const struct atom_gpio_voltage_object_v4 *)o)->gpio_entry_num;
        if (size < least || at + size > n) return printf("pm: the voltageobject_info table is wrong at 0x%x\n", at), false;
        at += size;
    }
    return true;
}

/* Every level must ask for a voltage in the range Vega 10 runs at, once Linux has looked the voltages up. */
static bool voltages_ok(const struct pp_hwmgr *hwmgr) {
    const struct phm_ppt_v2_information *ti = (const struct phm_ppt_v2_information *)hwmgr->pptable;
    const struct { const char *name; const struct phm_ppt_v1_clock_voltage_dependency_table *t; } list[] = {
        {"engine", ti->vdd_dep_on_sclk}, {"SoC", ti->vdd_dep_on_socclk}, {"memory", ti->vdd_dep_on_mclk}};
    for (unsigned k = 0; k < ARRAY_SIZE(list); ++k)
        for (uint32_t i = 0; i < list[k].t->count; ++i) {
            const uint32_t mv = list[k].t->entries[i].vddc, mem = list[k].t->entries[i].mvdd;
            if (mv < 700 || mv > 1250 || mem > 1400) {
                printf("pm: %s level %u (%u MHz) asks for %u mV and %u mV for the memory, outside 700-1250 and 1400 mV\n",
                       list[k].name, i, list[k].t->entries[i].clk / 100, mv, mem);
                return false;
            }
        }
    return true;
}

/* ---- One message at a time without Linux's code: before a start, after a failed one and for another process ---- */

static uint32_t wait_answer(const struct vega10_pm_dev *d) {
    const double t0 = now_ms();
    uint32_t v;
    while (!(v = rd(d, ANSWER)) && now_ms() - t0 < answer_ms(d)) usleep(20);
    return v;
}
static bool ask(const struct vega10_pm_dev *d, uint32_t msg, uint32_t arg, uint32_t *out) {
    wait_answer(d); /* the message before; one without an answer is given up, as in Linux */
    wr(d, ANSWER, 0);
    wr(d, ARG, arg);
    wr(d, MSG, msg);
    const uint32_t v = wait_answer(d);
    if (v != PPSMC_Result_OK) return printf("pm: SMU message 0x%x (0x%x): %s (0x%x)\n", msg, arg, answer_text(v), v), false;
    if (out) *out = rd(d, ARG);
    return true;
}
/* 1: the SMU's firmware runs, 0: not yet, -1: the card doesn't answer */
static int smu_runs(const struct vega10_pm_dev *d) {
    const uint32_t v = smn_rd(d, kSmnMp1Flags);
    return v == 0xffffffff ? -1 : !!(v & MP1_FIRMWARE_FLAGS__INTERRUPTS_ENABLED_MASK);
}

/* vega10_fan_ctrl_set_fan_speed_pwm, for a card whose SMU doesn't run the fan */
static bool fan_full(const struct vega10_pm_dev *d) {
    const uint32_t full = REG_GET_FIELD(rd(d, REG(THM, mmCG_FDO_CTRL1)), CG_FDO_CTRL1, FMAX_DUTY100);
    const uint32_t mode = REG(THM, mmCG_FDO_CTRL2);
    if (!full) return false;
    wr(d, REG(THM, mmCG_FDO_CTRL0), REG_SET_FIELD(rd(d, REG(THM, mmCG_FDO_CTRL0)), CG_FDO_CTRL0, FDO_STATIC_DUTY, full));
    wr(d, mode, REG_SET_FIELD(rd(d, mode), CG_FDO_CTRL2, TMIN, 0));
    wr(d, mode, REG_SET_FIELD(rd(d, mode), CG_FDO_CTRL2, FDO_PWM_MODE, FDO_PWM_MODE_STATIC));
    return true;
}

static int safe(struct vega10_pm_dev *dev) {
    const int runs = smu_runs(dev);
    uint32_t on = 0, level = ~0u;
    if (runs < 0) return printf("pm: the card does not answer\n"), -ENODEV;
    if (!runs) return printf("pm: the SMU's firmware does not run: the engine is at its boot clock\n"), 0;
    const bool known = ask(dev, PPSMC_MSG_GetEnabledSmuFeatures, 0, &on);
    if (known && !(on & F(FEATURE_DPM_GFXCLK_BIT)))
        return printf("pm: the SMU does not change clocks: the engine is at its boot clock\n"), 0;
    if ((!known || !(on & F(FEATURE_FAN_CONTROL_BIT))) && fan_full(dev)) printf("pm: the fan runs at full speed\n");
    if (!ask(dev, PPSMC_MSG_SetSoftMinGfxclkByIndex, 0, NULL) || !ask(dev, PPSMC_MSG_SetSoftMaxGfxclkByIndex, 0, NULL))
        return -EIO;
    for (int i = 0; i < 20 && level; ++i) {
        if (!ask(dev, PPSMC_MSG_GetCurrentGfxclkIndex, 0, &level)) return -EIO;
        if (level) usleep(5000);
    }
    if (level) return printf("pm: the engine stays at level %u\n", level), -EIO;
    printf("pm: the engine is held at its lowest clock until the card is reset\n");
    return 0;
}
int vega10_pm_safe(struct vega10_pm_dev *dev) {
    const int r = safe(dev);
    if (r) printf("pm: THE CARD MAY DRAW FULL POWER. Switch the computer off if it gets hot.\n");
    return r;
}

/* ---- The start ---- */

/* The masks of amdgpu_device_get_pcie_info, up to what the card's link trained at */
static void link_masks(void) {
    static const uint32_t width[] = {CAIL_PCIE_LINK_WIDTH_SUPPORT_X1, CAIL_PCIE_LINK_WIDTH_SUPPORT_X2, CAIL_PCIE_LINK_WIDTH_SUPPORT_X4,
                                     CAIL_PCIE_LINK_WIDTH_SUPPORT_X8, CAIL_PCIE_LINK_WIDTH_SUPPORT_X12, CAIL_PCIE_LINK_WIDTH_SUPPORT_X16};
    static const uint32_t speed[] = {CAIL_PCIE_LINK_SPEED_SUPPORT_GEN1, CAIL_PCIE_LINK_SPEED_SUPPORT_GEN2, CAIL_PCIE_LINK_SPEED_SUPPORT_GEN3};
    static const unsigned lanes[] = {1, 2, 4, 8, 12, 16};
    uint32_t w = REG_GET_FIELD(smn_rd(g.dev, kSmnLinkWidth), PCIE_LC_LINK_WIDTH_CNTL, LC_LINK_WIDTH_RD);
    uint32_t s = REG_GET_FIELD(smn_rd(g.dev, kSmnLinkSpeed), PSWUSP0_PCIE_LC_SPEED_CNTL, LC_CURRENT_DATA_RATE);
    if (w < 1 || w > 6) w = 1; /* unknown: the least */
    if (s > 2) s = 0;
    for (uint32_t k = 0; k < w; ++k) g.adev.pm.pcie_mlw_mask |= width[k];
    for (uint32_t k = 0; k <= s; ++k) g.adev.pm.pcie_gen_mask |= speed[k];
    printf("pm: the card's PCIe link: x%u, gen %u\n", lanes[w - 1], s + 1);
}

static uint32_t enabled_by_linux(const struct pp_hwmgr *hwmgr) {
    const struct vega10_hwmgr *data = (const struct vega10_hwmgr *)hwmgr->backend;
    uint32_t mask = 0;
    for (int i = 0; i < GNLD_FEATURES_MAX; ++i)
        if (data->smu_features[i].enabled) mask |= data->smu_features[i].smu_feature_bitmap;
    return mask;
}

/* gfx-init's --sclk-max, --mclk-max and --mclk-high. Nothing runs on the card yet, so it is early enough here. */
static int user_limits(struct pp_hwmgr *hwmgr) {
    const struct windfall_pm_host *h = g.dev->host;
    const struct vega10_dpm_table *t = &((const struct vega10_hwmgr *)hwmgr->backend)->dpm_table;
    const struct { const char *name; enum pp_clock_type type; const struct vega10_single_dpm_table *t; uint32_t max; bool high; } c[] = {
        {"engine", PP_SCLK, &t->gfx_table, h->sclk_max_mhz, false}, {"memory", PP_MCLK, &t->mem_table, h->mclk_max_mhz, h->mclk_high}};
    for (unsigned k = 0; k < ARRAY_SIZE(c); ++k) {
        if (!c[k].max && !c[k].high) continue;
        uint32_t top = 0;
        for (uint32_t i = 0; i < c[k].t->count; ++i)
            if (!c[k].max || c[k].t->dpm_levels[i].value / 100 <= c[k].max) top = i;
        if (hwmgr->hwmgr_func->force_clock_level(hwmgr, c[k].type, c[k].high ? 1u << top : (2u << top) - 1)) return -EINVAL;
        printf("pm: %s clock %s %u MHz\n", c[k].name, c[k].high ? "held at" : "up to", c[k].t->dpm_levels[top].value / 100);
    }
    return 0;
}

/* One line per step, so a log cut short by the card dying shows which step did it. */
#define STEP(text, call)                                                       \
    do {                                                                       \
        printf("pm: " text "\n");                                              \
        const int r_ = (call);                                                 \
        if (r_) { printf("pm: " text ": failed (%d)\n", r_); return r_; }      \
    } while (0)

static int start(void) {
    const struct windfall_pm_host *h = g.dev->host;
    struct amdgpu_device *adev = &g.adev;
    static const struct { int ip; const uint32_t *base; } bases[] = { /* vega10_reg_base_init */
        {GC_HWIP, GC_BASE.instance[0].segment},   {HDP_HWIP, HDP_BASE.instance[0].segment},
        {NBIO_HWIP, NBIO_BASE.instance[0].segment}, {MP1_HWIP, MP1_BASE.instance[0].segment},
        {DF_HWIP, DF_BASE.instance[0].segment},   {SMUIO_HWIP, SMUIO_BASE.instance[0].segment},
        {THM_HWIP, THM_BASE.instance[0].segment}};
    for (unsigned i = 0; i < ARRAY_SIZE(bases); ++i) adev->reg_offset[bases[i].ip][0] = bases[i].base;
    windfall_pm_set_host(h);
    g.pdev = (struct pci_dev){h->device, h->subsystem_vendor, h->subsystem_device, h->revision};
    g.atom.bios = h->bios;
    g.cgs.ops = &vega10_cgs_ops;
    adev->pdev = &g.pdev;
    adev->family = AMDGPU_FAMILY_AI;
    adev->asic_type = CHIP_VEGA10;
    adev->mode_info.atom_context = &g.atom;
    adev->pm.pp_feature = h->pp_feature ? h->pp_feature : 0xfff7bfff; /* amdgpu_pp_feature_mask's default */
    adev->pm.ac_power = true;
    link_masks();
    uint32_t n = 0;
    g.xclk = le32_to_cpu(((const struct atom_smu_info_v3_1 *)DATA_TABLE(g.dev, smu_info, &n))->core_refclk_10khz);
    printf("pm: feature mask 0x%x\n", adev->pm.pp_feature);

    struct pp_hwmgr *hwmgr = calloc(1, sizeof *hwmgr);
    if (!hwmgr) return -ENOMEM;
    /* amd_powerplay_create */
    hwmgr->adev = adev;
    hwmgr->not_vf = true;
    hwmgr->device = &g.cgs;
    hwmgr->chip_family = adev->family;
    hwmgr->chip_id = adev->asic_type;
    hwmgr->feature_mask = adev->pm.pp_feature;
    hwmgr->display_config = &g.display;
    adev->powerplay.pp_handle = hwmgr;
    int r = hwmgr_early_init(hwmgr);
    if (r) return printf("pm: hwmgr_early_init failed (%d)\n", r), r;
    STEP("tables for the SMU in VRAM", hwmgr_sw_init(hwmgr));
    STEP("the SMU's interface", hwmgr->smumgr_funcs->start_smu(hwmgr));
    /* hwmgr_hw_init, step by step */
    STEP("reading the PowerPlay table", hwmgr->pptable_func->pptable_init(hwmgr));
    adev->pm.no_fan = hwmgr->thermal_controller.fanInfo.bNoFan;
    STEP("vega10 backend_init", hwmgr->hwmgr_func->backend_init(hwmgr));
    printf("pm: SMU firmware 0x%08x\n", hwmgr->smu_version);
    if (hwmgr->dyn_state.max_clock_voltage_on_dc.sclk == 0 || hwmgr->dyn_state.max_clock_voltage_on_dc.mclk == 0)
        hwmgr->dyn_state.max_clock_voltage_on_dc = hwmgr->dyn_state.max_clock_voltage_on_ac;
    if (!voltages_ok(hwmgr)) return -EINVAL;
    STEP("power state table", psm_init_power_state_table(hwmgr));
    STEP("ASIC setup", phm_setup_asic(hwmgr));
    STEP("enabling DPM in the SMU", phm_enable_dynamic_state_management(hwmgr));
    STEP("thermal controller and fan", phm_start_thermal_controller(hwmgr));
    STEP("performance states", psm_set_performance_states(hwmgr));
    adev->pm.dpm_enabled = true;
    hwmgr->pm_en = true;
    /* The power limit goes in before the switch, in case the switch is what draws too much. */
    if (h->power_limit_w) {
        const uint32_t most = hwmgr->default_power_limit * (100 + hwmgr->platform_descriptor.TDPODLimit) / 100;
        const uint32_t w = h->power_limit_w < most ? h->power_limit_w : most;
        if ((r = hwmgr->hwmgr_func->set_power_limit(hwmgr, w))) return r;
        printf("pm: package power limit %u W\n", w);
    }
    STEP("switching to the performance state", hwmgr_handle_task(hwmgr, AMD_PP_TASK_COMPLETE_INIT, NULL));
    /* Nothing uses the video blocks: amdgpu turns them off at its end too */
    hwmgr->hwmgr_func->powergate_uvd(hwmgr, true);
    hwmgr->hwmgr_func->powergate_vce(hwmgr, true);
    if ((r = user_limits(hwmgr))) return r;

    uint64_t on = 0;
    const uint32_t want = enabled_by_linux(hwmgr), must = MUST_RUN | (adev->pm.no_fan ? 0 : F(FEATURE_FAN_CONTROL_BIT));
    if ((r = vega10_get_enabled_smc_features(hwmgr, &on))) return r;
    printf("pm: SMU features 0x%08x, asked for 0x%08x\n", (uint32_t)on, want);
    if (must & ~(uint32_t)on) return printf("pm: these must run and don't: 0x%08x\n", must & ~(uint32_t)on), -EIO;
    if (hwmgr->smu_version >> 24 == 5 && !(on & F(FEATURE_ACG_BIT))) printf("pm: the adaptive clock generator is off\n");
    printf("pm: DPM enabled: %u messages, power limit %u W\n", g.messages, h->power_limit_w ? h->power_limit_w : hwmgr->default_power_limit);
    return 0;
}

int vega10_pm_start(struct vega10_pm_dev *dev) {
    uint32_t on = 0;
    dev->running = 0;
    memset(&g, 0, sizeof g);
    g.dev = dev;
    g.trace = getenv("WINDFALL_PM_TRACE") != NULL;
    const int runs = smu_runs(dev);
    if (runs != 1) return printf(runs ? "pm: the card does not answer\n" : "pm: the SMU's firmware does not run\n"), -ENODEV;
    int r = -EIO;
    if (!ask(dev, PPSMC_MSG_GetEnabledSmuFeatures, 0, &on)) goto failed;
    if (on & SMC_DPM_FEATURES) {
        /* The limits of a start that failed can't be read back, but a whole one ends with all of these on. */
        if ((on & MUST_RUN) != MUST_RUN) { printf("pm: an earlier start stopped half way (SMU features 0x%08x): reset the card\n", on); goto failed; }
        printf("pm: DPM is already running (enabled since the card's last reset); not setting it up again\n");
        dev->running = 1;
        return 0;
    }
    r = -EINVAL;
    if (!dev->tables || !dev->tables_mc || dev->tables_mc & 4095 || dev->tables_bytes < VEGA10_PM_TABLE_BYTES) {
        printf("pm: the SMU's tables need 0x%x bytes of VRAM, from a page on\n", VEGA10_PM_TABLE_BYTES);
        goto failed;
    }
    if (!vbios_ok(dev)) goto failed;
    r = setjmp(g.failed) ? -EIO : start();
    if (!r) return dev->running = 1, 0;
failed:
    printf("pm: power management did not start\n");
    vega10_pm_safe(dev);
    return r;
}

/* ---- The clocks command ---- */

/* The clocks of a list whose records begin with one, in MHz */
static uint32_t level_clocks(const uint8_t *pp, uint32_t off, uint32_t record, uint32_t *mhz) {
    uint32_t n = pp[off + 1];
    for (uint32_t i = 0; i < n; ++i) mhz[i] = clock_at(pp + off + 2 + i * record) / 100;
    return n;
}
static uint32_t level_up_to(const uint32_t *mhz, uint32_t n, int most) {
    uint32_t i = n - 1;
    while (i && mhz[i] > (uint32_t)most) --i;
    return i;
}
int vega10_pm_clocks(struct vega10_pm_dev *dev, int sclk_mhz, int mclk_mhz) {
    uint32_t on = 0, bytes = 0, gfx[NUM_GFXCLK_DPM_LEVELS], mem[NUM_UCLK_DPM_LEVELS];
    if (smu_runs(dev) != 1 || !ask(dev, PPSMC_MSG_GetEnabledSmuFeatures, 0, &on) || !(on & F(FEATURE_DPM_GFXCLK_BIT)))
        return printf("No power management runs on this card: start it with gfx-test\n"), 1;
    const uint8_t *pp = DATA_TABLE(dev, powerplayinfo, &bytes);
    if (!pp || !powerplay_ok(pp, bytes)) return 1;
    const ATOM_Vega10_POWERPLAYTABLE *t = (const ATOM_Vega10_POWERPLAYTABLE *)pp;
    const uint32_t gfxOff = le16_to_cpu(t->usGfxclkDependencyTableOffset), memOff = le16_to_cpu(t->usMclkDependencyTableOffset);
    const uint32_t ngfx = level_clocks(pp, gfxOff, pp[gfxOff] == 1 ? sizeof(ATOM_Vega10_GFXCLK_Dependency_Record_V2)
                                                                   : sizeof(ATOM_Vega10_GFXCLK_Dependency_Record), gfx);
    const uint32_t nmem = level_clocks(pp, memOff, sizeof(ATOM_Vega10_MCLK_Dependency_Record), mem);
    printf("SMU features 0x%08x\n", on);
    if (sclk_mhz >= 0) {
        const uint32_t hi = sclk_mhz ? level_up_to(gfx, ngfx, sclk_mhz) : ngfx - 1, lo = sclk_mhz ? hi : 0;
        /* the floor goes first when it falls, the ceiling when it rises: never the one above the other */
        if (!ask(dev, PPSMC_MSG_SetSoftMinGfxclkByIndex, 0, NULL) || !ask(dev, PPSMC_MSG_SetSoftMaxGfxclkByIndex, hi, NULL) ||
            !ask(dev, PPSMC_MSG_SetSoftMinGfxclkByIndex, lo, NULL))
            return 1;
        printf("The engine clock may be %u to %u MHz\n", gfx[lo], gfx[hi]);
    }
    if (mclk_mhz >= 0) {
        const uint32_t hi = mclk_mhz ? level_up_to(mem, nmem, mclk_mhz) : nmem - 1, lo = mclk_mhz ? hi : 0;
        /* vega10_upload_dpm_bootup_level: the highest memory level is held through the SoC clock that it needs */
        const bool top = lo == NUM_UCLK_DPM_LEVELS - 1;
        const uint32_t soc = top ? ((const ATOM_Vega10_MCLK_Dependency_Table *)(pp + memOff))->entries[lo].ucVddInd + 1u : 0;
        if (!ask(dev, PPSMC_MSG_SetSoftMinUclkByIndex, 0, NULL) || !ask(dev, PPSMC_MSG_SetSoftMinSocclkByIndex, soc, NULL) ||
            !ask(dev, PPSMC_MSG_SetSoftMaxUclkByIndex, hi, NULL) ||
            (!top && !ask(dev, PPSMC_MSG_SetSoftMinUclkByIndex, lo, NULL)))
            return 1;
        printf("The memory clock may be %u to %u MHz\n", mem[lo], mem[hi]);
    }
    if (sclk_mhz >= 0 || mclk_mhz >= 0) usleep(100000);
    uint32_t mhz = 0, level = 0, busy = 0, hot = 0, hbm = 0, watts = 0, rpm = 0;
    if (!ask(dev, PPSMC_MSG_GetAverageGfxclkActualFrequency, 0, &mhz) || !ask(dev, PPSMC_MSG_GetCurrentUclkIndex, 0, &level) ||
        !ask(dev, PPSMC_MSG_GetAverageGfxActivity, 0, &busy) || !ask(dev, PPSMC_MSG_GetTemperatureHotspot, 0, &hot) ||
        !ask(dev, PPSMC_MSG_GetTemperatureHBM, 0, &hbm) || !ask(dev, PPSMC_MSG_GetCurrPkgPwr, 0, &watts) ||
        !ask(dev, PPSMC_MSG_GetCurrentRpm, 0, &rpm))
        return 1;
    const uint32_t edge = REG_GET_FIELD(rd(dev, REG(THM, mmCG_MULT_THERMAL_STATUS)), CG_MULT_THERMAL_STATUS, CTF_TEMP);
    printf("  engine %u MHz (average), memory %u MHz, %u%% busy\n", mhz, level < nmem ? mem[level] : 0, busy > 100 ? 100 : busy);
    printf("  %u C at the edge, %u C at the hotspot, %u C in the HBM\n", edge & 0x1ff, hot, hbm);
    /* a VBIOS with a fan stop: the SMU sets a duty of 0 below that temperature, and its speed stays the last one it measured */
    const bool smu_fan = on & F(FEATURE_FAN_CONTROL_BIT);
    if (smu_fan && REG_GET_FIELD(rd(dev, REG(THM, mmCG_FDO_CTRL2)), CG_FDO_CTRL2, FDO_PWM_MODE) == FDO_PWM_MODE_STATIC &&
        !REG_GET_FIELD(rd(dev, REG(THM, mmCG_FDO_CTRL0)), CG_FDO_CTRL0, FDO_STATIC_DUTY))
        printf("  %u W, fan stopped by the SMU\n", watts);
    else
        printf("  %u W, fan %u rpm (%s)\n", watts, rpm, smu_fan ? "run by the SMU" : "not run by the SMU");
    return 0;
}

int vega10_pm_load(struct vega10_pm_dev *dev, int *percent, int *celsius) {
    uint32_t on = 0, busy = 0;
    if (!dev || !dev->host || !percent || !celsius) return 1;
    if (smu_runs(dev) != 1 || !ask(dev, PPSMC_MSG_GetEnabledSmuFeatures, 0, &on) || !(on & F(FEATURE_DPM_GFXCLK_BIT)))
        return 1;
    if (!ask(dev, PPSMC_MSG_GetAverageGfxActivity, 0, &busy)) return 1;
    const uint32_t thm = rd(dev, REG(THM, mmCG_MULT_THERMAL_STATUS));
    if (thm == 0xffffffffu) return 1;
    const uint32_t edge = REG_GET_FIELD(thm, CG_MULT_THERMAL_STATUS, CTF_TEMP) & 0x1ffu;
    if (!edge || edge == 0x1ffu) return 1;
    *percent = (int)(busy > 100u ? 100u : busy);
    *celsius = (int)edge;
    return 0;
}

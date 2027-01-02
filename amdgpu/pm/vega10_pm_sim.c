/* SPDX-License-Identifier: MIT */
/*
 * Runs vega10_pm.c and Linux's Vega 10 powerplay against a simulated card: a register file, the VRAM that holds the
 * SMU's tables, and an SMU that answers messages, takes the tables and keeps the limits it is given. Then the same with
 * broken cards and broken VBIOS tables: whatever fails, the start has to say so and leave the engine at its lowest
 * clock. It checks order, addresses and values; it can't tell whether real hardware agrees. The VBIOS is made up.
 * Usage: vega10_pm_sim [ROM]   (a Vega 10's VBIOS dump: the good card once more, with its tables)
 */
#include "vega10_pm.h"
#include "amdgpu.h"
#include "hwmgr.h"
#include "atomfirmware.h"
#include "ppatomfwctrl.h"
#include "smu9.h"
#include "smu9_driver_if.h"
#include "vega10_pptable.h"
#include "vega10_ppsmc.h"
#include "vega10_inc.h"
#include "soc15_common.h"
#include "vega10_ip_offset.h"
#include <stdarg.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#define REG(ip, reg) (ip##_BASE.instance[0].segment[reg##_BASE_IDX] + reg)
#define F(bit) (1u << (bit))
#define LIMITS (F(FEATURE_PPT_BIT) | F(FEATURE_TDC_BIT) | F(FEATURE_THERMAL_BIT) | F(FEATURE_FW_CTF_BIT))
#define GONE 0xffffffffu

enum { kTables = 0x20000, kRegs = 0x20000, kFanFull = 255, kNever = 1 << 30 };
static const uint64_t kTablesMc = 0xf400000000 + (131ull << 20);

/* pm_udelay and vega10_pm.c wait with it. Nothing here needs time. */
int usleep(useconds_t us) { (void)us; return 0; }

/* ---- The VBIOS ---- */

struct vbios {
    uint8_t *data; /* exactly as long as it is, so that the address sanitizer sees a read past its end */
    uint32_t bytes, pp, ppBytes, fw, smu, avfs, volt, voltBytes;
};
static const uint32_t kGfxMHz[] = {800, 900, 1000, 1100, 1200, 1300, 1400, 1500};
static const uint32_t kMemMHz[] = {200, 500, 700, 900};

static uint32_t put(struct vbios *v, const void *what, uint32_t n) {
    const uint32_t at = v->bytes;
    memcpy(v->data + at, what, n);
    v->bytes += n;
    return at;
}
static uint16_t list(struct vbios *v, uint32_t count, uint8_t revision) {
    const uint8_t head[2] = {revision, (uint8_t)count};
    return (uint16_t)(put(v, head, 2) - v->pp);
}
static uint16_t clocks(struct vbios *v, uint32_t count, uint32_t first, uint32_t step) {
    const uint16_t at = list(v, count, 0);
    for (uint32_t i = 0; i < count; ++i)
        put(v, &(ATOM_Vega10_CLK_Dependency_Record){(first + i * step) * 100, (uint8_t)i}, sizeof(ATOM_Vega10_CLK_Dependency_Record));
    return at;
}
static uint16_t voltages(struct vbios *v, uint32_t count, uint32_t first, uint32_t step) {
    const uint16_t at = list(v, count, 1);
    for (uint32_t i = 0; i < count; ++i) put(v, &(uint16_t){(uint16_t)(first + i * step)}, 2);
    return at;
}
static void size_of_table(struct vbios *v, uint32_t at, uint8_t format, uint8_t content) {
    *(struct atom_common_table_header *)(v->data + at) = (struct atom_common_table_header){(uint16_t)(v->bytes - at), format, content};
}
static struct vbios make_vbios(void) {
    struct vbios v = {calloc(1, 0x10000), 0x100, 0, 0, 0, 0, 0, 0, 0};
    v.fw = put(&v, &(struct atom_firmware_info_v3_1){.bootup_sclk_in10khz = 80000, .bootup_mclk_in10khz = 70000,
               .bootup_vddc_mv = 900, .bootup_vddci_mv = 900, .bootup_mvddc_mv = 1250}, sizeof(struct atom_firmware_info_v3_1));
    size_of_table(&v, v.fw, 3, 1);
    v.smu = put(&v, &(struct atom_smu_info_v3_1){.core_refclk_10khz = 10000, .vr0hot_gpio_bit = 1, .vr1hot_gpio_bit = 2,
                .fw_ctf_gpio_bit = 3}, sizeof(struct atom_smu_info_v3_1));
    size_of_table(&v, v.smu, 3, 1);
    v.avfs = put(&v, &(struct atom_asic_profiling_info_v4_1){.maxvddc = 1200, .minvddc = 800}, sizeof(struct atom_asic_profiling_info_v4_1));
    size_of_table(&v, v.avfs, 4, 1);
    v.volt = put(&v, &(struct atom_common_table_header){0}, 4);
    static const uint8_t kinds[] = {VOLTAGE_TYPE_VDDC, VOLTAGE_TYPE_VDDGFX};
    for (unsigned i = 0; i < 2; ++i)
        put(&v, &(struct atom_svid2_voltage_object_v4){.header = {kinds[i], VOLTAGE_OBJ_SVID2, sizeof(struct atom_svid2_voltage_object_v4)},
            .maxvstep = 8}, sizeof(struct atom_svid2_voltage_object_v4));
    size_of_table(&v, v.volt, 4, 1);
    v.voltBytes = v.bytes - v.volt;

    ATOM_Vega10_POWERPLAYTABLE t = {.ucTableRevision = 1, .usTableSize = sizeof t, .ulPlatformCaps = ATOM_VEGA10_PP_PLATFORM_CAP_POWERPLAY,
        .ulMaxODEngineClock = 200000, .ulMaxODMemoryClock = 120000, .usPowerControlLimit = 50, .usUlvVoltageOffset = 50};
    v.pp = put(&v, &t, sizeof t);
    t.usStateArrayOffset = list(&v, 2, 0);
    put(&v, &(ATOM_Vega10_State){.usClassification = ATOM_PPLIB_CLASSIFICATION_BOOT}, sizeof(ATOM_Vega10_State));
    put(&v, &(ATOM_Vega10_State){7, 0, 7, 0, 3, 0, ATOM_PPLIB_CLASSIFICATION_UI_PERFORMANCE, 0, 0}, sizeof(ATOM_Vega10_State));
    t.usFanTableOffset = (uint16_t)(put(&v, &(ATOM_Vega10_Fan_Table_V2){.ucRevId = 11, .usFanOutputSensitivity = 4800, .usFanAcousticLimitRpm = 2400,
        .usThrottlingRPM = 2400, .usTargetTemperature = 75, .usMinimumPWMLimit = 10, .usTargetGfxClk = 800, .usFanGainEdge = 400,
        .usFanGainHotspot = 400, .usFanGainHbm = 400, .ucFanParameters = 2, .ucFanMinRPM = 5, .ucFanMaxRPM = 40}, sizeof(ATOM_Vega10_Fan_Table_V2)) - v.pp);
    t.usThermalControllerOffset = (uint16_t)(put(&v, &(ATOM_Vega10_Thermal_Controller){.ucRevId = 1, .ucType = ATOM_VEGA10_PP_THERMALCONTROLLER_VEGA10,
        .ucFanParameters = 2, .ucFanMinRPM = 5, .ucFanMaxRPM = 40}, sizeof(ATOM_Vega10_Thermal_Controller)) - v.pp);
    t.usSocclkDependencyTableOffset = clocks(&v, 8, 600, 70);
    t.usMclkDependencyTableOffset = list(&v, 4, 1);
    for (uint8_t i = 0; i < 4; ++i)
        put(&v, &(ATOM_Vega10_MCLK_Dependency_Record){kMemMHz[i] * 100, i, 0, 0}, sizeof(ATOM_Vega10_MCLK_Dependency_Record));
    t.usGfxclkDependencyTableOffset = list(&v, 8, 1);
    for (uint8_t i = 0; i < 8; ++i)
        put(&v, &(ATOM_Vega10_GFXCLK_Dependency_Record_V2){.ulClk = kGfxMHz[i] * 100, .ucVddInd = i, .ucACGEnable = i > 4},
            sizeof(ATOM_Vega10_GFXCLK_Dependency_Record_V2));
    t.usDcefclkDependencyTableOffset = clocks(&v, 5, 600, 70);
    t.usVddcLookupTableOffset = voltages(&v, 8, 800, 50);
    t.usVddmemLookupTableOffset = voltages(&v, 1, 1250, 0);
    t.usVddciLookupTableOffset = voltages(&v, 1, 900, 0);
    t.usMMDependencyTableOffset = list(&v, 8, 1);
    for (uint8_t i = 0; i < 8; ++i)
        put(&v, &(ATOM_Vega10_MM_Dependency_Record){i, 40000 + i * 5000u, 50000 + i * 5000u, 60000 + i * 4000u, 40000}, sizeof(ATOM_Vega10_MM_Dependency_Record));
    t.usPowerTuneTableOffset = (uint16_t)(put(&v, &(ATOM_Vega10_PowerTune_Table_V2){.ucRevId = 6, .usSocketPowerLimit = 180, .usBatteryPowerLimit = 180,
        .usSmallPowerLimit = 180, .usTdcLimit = 250, .usSoftwareShutdownTemp = 89, .usTemperatureLimitHotSpot = 105, .usTemperatureLimitLiquid1 = 65,
        .usTemperatureLimitLiquid2 = 65, .usTemperatureLimitHBM = 95, .usTemperatureLimitVrSoc = 115, .usTemperatureLimitVrMem = 115,
        .usTemperatureLimitPlx = 115, .usTemperatureLimitTedge = 85}, sizeof(ATOM_Vega10_PowerTune_Table_V2)) - v.pp);
    t.usHardLimitTableOffset = list(&v, 1, 0);
    put(&v, &(ATOM_Vega10_Hard_Limit_Record){120000, 180000, 110000, 1200, 900, 1350}, sizeof(ATOM_Vega10_Hard_Limit_Record));
    t.usPCIETableOffset = list(&v, 2, 2);
    put(&v, &(ATOM_Vega10_PCIE_Record){0, 0, 16}, sizeof(ATOM_Vega10_PCIE_Record));
    put(&v, &(ATOM_Vega10_PCIE_Record){0, 2, 16}, sizeof(ATOM_Vega10_PCIE_Record));
    t.usPixclkDependencyTableOffset = clocks(&v, 3, 300, 100);
    t.usDispClkDependencyTableOffset = clocks(&v, 5, 600, 100);
    t.usPhyClkDependencyTableOffset = clocks(&v, 3, 300, 200);
    memcpy(v.data + v.pp, &t, sizeof t);
    size_of_table(&v, v.pp, ATOM_Vega10_TABLE_REVISION_VEGA10, 1);
    v.ppBytes = v.bytes - v.pp;
    v.data = realloc(v.data, v.bytes);
    return v;
}

/* ---- The card ---- */

enum fault { NONE, NO_SMU, OFF_THE_BUS, HALF_STARTED, NO_FAN_CONTROL, NO_LIMITS, WRONG_WORD, STUCK_LEVEL, LOSES_CARD, NO_ACG, ACG_FAILS };
static struct card {
    uint32_t reg[kRegs], smn, link_width, link_speed;
    uint8_t cpu[kTables] __attribute__((aligned(8))), card[kTables]; /* the tables before and after the HDP's buffer */
    uint32_t answer, features, messages;
    uint32_t msg_seen[PPSMC_Message_Count];
    uint64_t dram, tools, table_at[TABLE_COUNT];
    bool has_table;
    PPTable_t table;
    uint32_t gfx_min, gfx_max, mem_min, mem_max, soc_min, watts, busy;
    unsigned problems;
    enum fault fault;
    uint32_t fail_at, fail_with, fail_count; /* from this message on, so many get this answer; 0: none */
    struct vbios bios;
    void *rom; /* atom::Context of a VBIOS dump, or null */
} c;
static bool quiet; /* nothing to see: thousands of starts */

static void bad(const char *format, ...) {
    va_list a;
    va_start(a, format);
    ++c.problems;
    fprintf(stderr, "  sim: ");
    vfprintf(stderr, format, a);
    fprintf(stderr, "\n");
    va_end(a);
}

enum { kLog = 0x19000 }; /* vega10_smu_init's tools_size */
static uint32_t table_bytes(uint32_t id) {
    switch (id) {
    case TABLE_PPTABLE: return sizeof(PPTable_t);
    case TABLE_WATERMARKS: return sizeof(Watermarks_t);
    case TABLE_AVFS: return sizeof(AvfsTable_t);
    case TABLE_AVFS_FUSE_OVERRIDE: return sizeof(AvfsFuseOverride_t);
    default: return 0;
    }
}
static void take_table(uint32_t id) {
    const uint32_t n = table_bytes(id);
    if (!n) { bad("table %u is not one of the SMU's", id); return; }
    if (c.dram % 4096 || c.dram < kTablesMc || c.dram + n > kTablesMc + kTables) {
        bad("table %u at 0x%llx is outside the VRAM for it", id, (unsigned long long)c.dram);
        return;
    }
    c.table_at[id] = c.dram;
    for (uint32_t i = 0; i < TABLE_COUNT; ++i)
        if (i != id && c.table_at[i] && c.table_at[i] < c.dram + n && c.dram < c.table_at[i] + table_bytes(i)) bad("tables %u and %u in one place", id, i);
    if (c.tools && c.dram < c.tools + kLog && c.tools < c.dram + n) bad("table %u is where the SMU writes its log", id);
    const uint8_t *from = c.card + (c.dram - kTablesMc);
    if (memcmp(from, c.cpu + (c.dram - kTablesMc), n)) bad("table %u was sent before it reached VRAM", id);
    if (id == TABLE_PPTABLE) memcpy(&c.table, from, n), c.has_table = true;
}
static uint32_t limit(uint32_t *what, uint32_t v, uint32_t levels, uint32_t low, uint32_t high) {
    if (v >= levels || v < low || v > high) bad("message 0x%x sets level %u, not in %u to %u", c.reg[REG(MP1, mmMP1_SMN_C2PMSG_66)], v, low, high);
    *what = v;
    return PPSMC_Result_OK;
}
static uint32_t message(uint32_t msg, uint32_t *arg) {
    if (msg >= PPSMC_Message_Count) { bad("no message 0x%x", msg); return PPSMC_Result_UnknownCmd; }
    ++c.msg_seen[msg];
    const uint32_t dpm = F(FEATURE_DPM_PREFETCHER_BIT) | F(FEATURE_DPM_GFXCLK_BIT) | F(FEATURE_DPM_UCLK_BIT) | F(FEATURE_DPM_SOCCLK_BIT);
    switch (msg) {
    /* vega10_acg_smc.bin is version 5: Linux then also starts the adaptive clock generator. vega10_smc.bin has none. */
    case PPSMC_MSG_GetSmuVersion: *arg = c.fault == NO_ACG ? 0x001c0800 : 0x051c1300; break;
    case PPSMC_MSG_InitializeAcg: case PPSMC_MSG_RunAcgBtc:
        if (c.fault == NO_ACG) bad("message 0x%x to firmware without the adaptive clock generator", msg);
        if (!c.has_table || c.features & F(FEATURE_DPM_GFXCLK_BIT)) bad("message 0x%x at the wrong time", msg);
        if (msg == PPSMC_MSG_RunAcgBtc) *arg = c.fault != ACG_FAILS; /* whether its calibration worked */
        break;
    case PPSMC_MSG_GetDriverIfVersion: *arg = SMU9_DRIVER_IF_VERSION; break;
    case PPSMC_MSG_ReadSerialNumTop32: case PPSMC_MSG_ReadSerialNumBottom32: *arg = 0; break;
    case PPSMC_MSG_GetEnabledSmuFeatures: *arg = c.features; break;
    case PPSMC_MSG_EnableSmuFeatures:
        if (*arg & dpm && !c.has_table) bad("DPM (0x%x) without a table of clocks", *arg);
        c.features |= *arg;
        if (c.fault == NO_FAN_CONTROL) c.features &= ~F(FEATURE_FAN_CONTROL_BIT);
        if (c.fault == NO_LIMITS) c.features &= ~F(FEATURE_PPT_BIT);
        if (*arg & F(FEATURE_ACG_BIT) && (c.fault == ACG_FAILS || !c.msg_seen[PPSMC_MSG_RunAcgBtc])) bad("the adaptive clock generator without its calibration");
        break;
    case PPSMC_MSG_DisableSmuFeatures: c.features &= ~*arg; break;
    case PPSMC_MSG_SetDriverDramAddrHigh: c.dram = (uint64_t)*arg << 32 | (uint32_t)c.dram; break;
    case PPSMC_MSG_SetDriverDramAddrLow: c.dram = c.dram >> 32 << 32 | *arg; break;
    case PPSMC_MSG_SetToolsDramAddrHigh: c.tools = (uint64_t)*arg << 32 | (uint32_t)c.tools; break;
    case PPSMC_MSG_SetToolsDramAddrLow:
        c.tools = c.tools >> 32 << 32 | *arg;
        if (c.tools < kTablesMc || c.tools + kLog > kTablesMc + kTables) bad("the log at 0x%llx is outside the VRAM for it", (unsigned long long)c.tools);
        break;
    case PPSMC_MSG_TransferTableDram2Smu: take_table(*arg); break;
    case PPSMC_MSG_SetPptLimit: c.watts = *arg; break;
    /* A floor above the ceiling, or the other way round, even between two messages */
    case PPSMC_MSG_SetSoftMinGfxclkByIndex: return limit(&c.gfx_min, *arg, NUM_GFXCLK_DPM_LEVELS, 0, c.gfx_max);
    case PPSMC_MSG_SetSoftMaxGfxclkByIndex: return limit(&c.gfx_max, *arg, NUM_GFXCLK_DPM_LEVELS, c.gfx_min, NUM_GFXCLK_DPM_LEVELS);
    case PPSMC_MSG_SetSoftMinUclkByIndex: return limit(&c.mem_min, *arg, NUM_UCLK_DPM_LEVELS, 0, c.mem_max);
    case PPSMC_MSG_SetSoftMaxUclkByIndex: return limit(&c.mem_max, *arg, NUM_UCLK_DPM_LEVELS, c.mem_min, NUM_UCLK_DPM_LEVELS);
    case PPSMC_MSG_SetSoftMinSocclkByIndex: return limit(&c.soc_min, *arg, NUM_SOCCLK_DPM_LEVELS, 0, NUM_SOCCLK_DPM_LEVELS);
    case PPSMC_MSG_GetCurrentGfxclkIndex: *arg = c.fault == STUCK_LEVEL ? 7 : c.gfx_max; break;
    case PPSMC_MSG_GetCurrentUclkIndex: *arg = c.mem_max; break;
    case PPSMC_MSG_GetAverageGfxclkActualFrequency: *arg = kGfxMHz[c.gfx_max]; break;
    case PPSMC_MSG_GetAverageGfxActivity: *arg = c.busy ? c.busy : 37; break;
    case PPSMC_MSG_GetTemperatureHotspot: *arg = 63; break;
    case PPSMC_MSG_GetTemperatureHBM: *arg = 58; break;
    case PPSMC_MSG_GetCurrPkgPwr: *arg = 44; break;
    case PPSMC_MSG_GetCurrentRpm: *arg = 1234; break;
    /* Taken without an effect here */
    case PPSMC_MSG_SetWorkloadMask: case PPSMC_MSG_ConfigureTelemetry: case PPSMC_MSG_SetFloorSocVoltage:
    case PPSMC_MSG_SetLowGfxclkInterruptThreshold: case PPSMC_MSG_SetHardMinSocclkByIndex: case PPSMC_MSG_SetSoftMaxSocclkByIndex:
    case PPSMC_MSG_SetMinDeepSleepDcefclk: case PPSMC_MSG_SetUclkFastSwitch: case PPSMC_MSG_NumOfDisplays:
    case PPSMC_MSG_SetFanTemperatureTarget: case PPSMC_MSG_ConfigureGfxDidt: case PPSMC_MSG_OverDriveSetPercentage:
    case PPSMC_MSG_SetCustomGfxDpmParameters: case PPSMC_MSG_RunBtc:
        break;
    default: bad("unexpected message 0x%x (0x%x)", msg, *arg);
    }
    return PPSMC_Result_OK;
}

uint32_t sim_rd(void *cookie, uint32_t r) {
    (void)cookie;
    if (c.fault == OFF_THE_BUS) return GONE;
    if (r >= kRegs) { bad("read of register 0x%x", r); return 0; }
    if (r == 0xf) {
        switch (c.smn) {
        case 0x3b10028: return c.fault == NO_SMU ? 0 : MP1_FIRMWARE_FLAGS__INTERRUPTS_ENABLED_MASK;
        case 0x11140288: return c.link_width << PCIE_LC_LINK_WIDTH_CNTL__LC_LINK_WIDTH_RD__SHIFT;
        case 0x11140290: return c.link_speed << PSWUSP0_PCIE_LC_SPEED_CNTL__LC_CURRENT_DATA_RATE__SHIFT;
        default: bad("read of SMN 0x%x", c.smn); return 0;
        }
    }
    if (r == REG(MP1, mmMP1_SMN_C2PMSG_90)) return c.answer;
    return c.reg[r];
}
void sim_wr(void *cookie, uint32_t r, uint32_t v) {
    (void)cookie;
    if (c.fault == OFF_THE_BUS) return;
    if (r >= kRegs) { bad("write of register 0x%x", r); return; }
    if (r == 0xe) { c.smn = v; return; }
    if (r == 0xf) { bad("write of SMN 0x%x", c.smn); return; }
    if (r == REG(MP1, mmMP1_SMN_C2PMSG_90)) { c.answer = v; return; }
    c.reg[r] = v;
    if (r != REG(MP1, mmMP1_SMN_C2PMSG_66)) return;
    if (c.answer) bad("message 0x%x while the last answer is still there", v);
    const uint32_t n = ++c.messages;
    if (c.fail_at && n >= c.fail_at && n - c.fail_at < c.fail_count) {
        if (c.fault == LOSES_CARD) c.fault = OFF_THE_BUS;
        c.answer = c.fail_with;
        return;
    }
    c.answer = message(v, &c.reg[REG(MP1, mmMP1_SMN_C2PMSG_82)]);
}
static void flush(void *card) {
    (void)card;
    int changed = kTables - 1;
    while (changed >= 0 && c.card[changed] == c.cpu[changed]) --changed;
    memcpy(c.card, c.cpu, sizeof c.card);
    if (c.fault == WRONG_WORD && changed >= 0) c.card[changed] ^= 1;
}
static void invalidate(void *card) { (void)card; memcpy(c.cpu, c.card, sizeof c.cpu); }

int sim_atom_exec(void *a, int index, uint32_t *p, int n);
int sim_atom_data(void *a, int index, uint16_t *o, uint16_t *s, uint8_t *f, uint8_t *r);
int sim_atom_cmd(void *a, int index, uint8_t *f, uint8_t *r);
void *sim_atom_create(uint8_t *bios, size_t n);

static int atom_exec(void *a, int index, uint32_t *p, int n) {
    if (c.rom) return sim_atom_exec(a, index, p, n);
    if (index == GetIndexIntoMasterCmdTable(computegpuclockparam)) { /* a divider that tells which clock it is for */
        struct compute_gpu_clock_output_parameter_v1_8 *o = (struct compute_gpu_clock_output_parameter_v1_8 *)p;
        const uint32_t mhz = o->gpuclock_10khz / 100;
        o->dfs_did = 8, o->pll_fb_mult = mhz, o->pll_ss_fbsmult = 0, o->pll_ss_slew_frac = 0, o->pll_ss_enable = 0;
        return 0;
    }
    if (index == GetIndexIntoMasterCmdTable(getsmuclockinfo)) {
        ((struct atom_get_smu_clock_info_output_parameters_v3_1 *)p)->atom_smu_outputclkfreq.smu_clock_freq_hz = 600000000;
        return 0;
    }
    bad("VBIOS command table %d", index);
    return 1;
}
static int atom_data(void *a, int index, uint16_t *o, uint16_t *s, uint8_t *f, uint8_t *r) {
    if (c.rom) return sim_atom_data(a, index, o, s, f, r);
    const uint32_t at = index == GetIndexIntoMasterDataTable(powerplayinfo) ? c.bios.pp
                      : index == GetIndexIntoMasterDataTable(firmwareinfo) ? c.bios.fw
                      : index == GetIndexIntoMasterDataTable(smu_info) ? c.bios.smu
                      : index == GetIndexIntoMasterDataTable(asic_profiling_info) ? c.bios.avfs
                      : index == GetIndexIntoMasterDataTable(voltageobject_info) ? c.bios.volt : 0;
    if (!at) return 0;
    if (o) *o = (uint16_t)at;
    if (at + 4 > c.bios.bytes) return 1; /* a list of tables that names one past the end */
    const struct atom_common_table_header *h = (const struct atom_common_table_header *)(c.bios.data + at);
    if (s) *s = h->structuresize;
    if (f) *f = h->format_revision;
    if (r) *r = h->content_revision;
    return 1;
}
static int atom_cmd(void *a, int index, uint8_t *f, uint8_t *r) {
    if (c.rom) return sim_atom_cmd(a, index, f, r);
    *f = *r = 1;
    return 1;
}

static struct windfall_pm_host host;
static struct vega10_pm_dev dev;
static void new_card(struct vbios bios, enum fault fault) {
    memset(&c, 0, sizeof c);
    c.bios = bios;
    c.fault = fault;
    c.answer = PPSMC_Result_OK; /* the PSP's start of the firmware leaves one */
    c.gfx_max = NUM_GFXCLK_DPM_LEVELS - 1, c.mem_max = NUM_UCLK_DPM_LEVELS - 1;
    c.link_width = 6, c.link_speed = 2; /* x16, gen 3 */
    c.reg[REG(THM, mmCG_FDO_CTRL1)] = kFanFull << CG_FDO_CTRL1__FMAX_DUTY100__SHIFT;
    c.reg[REG(THM, mmCG_MULT_THERMAL_STATUS)] = 41 << CG_MULT_THERMAL_STATUS__CTF_TEMP__SHIFT;
    if (fault == HALF_STARTED) c.features = F(FEATURE_DPM_GFXCLK_BIT) | F(FEATURE_DPM_UCLK_BIT);
    host = (struct windfall_pm_host){.rd = sim_rd, .wr = sim_wr, .atom = &c, .atom_exec = atom_exec, .atom_data = atom_data,
        .atom_cmd_rev = atom_cmd, .bios = bios.data, .device = 0x687f, .revision = 0xc1, .subsystem_vendor = 0x1002, .subsystem_device = 0x0b36};
    dev = (struct vega10_pm_dev){.host = &host, .tables = c.cpu, .tables_mc = kTablesMc, .tables_bytes = kTables, .flush = flush,
        .invalidate = invalidate, .bios_bytes = bios.bytes, .answer_ms = 1};
}

/* The engine can't run fast: DPM is off, or its ceiling is the lowest level, and something turns the fan */
static bool held(void) {
    if (!(c.features & F(FEATURE_DPM_GFXCLK_BIT))) return true;
    const uint32_t mode = REG_GET_FIELD(c.reg[REG(THM, mmCG_FDO_CTRL2)], CG_FDO_CTRL2, FDO_PWM_MODE);
    const uint32_t duty = REG_GET_FIELD(c.reg[REG(THM, mmCG_FDO_CTRL0)], CG_FDO_CTRL0, FDO_STATIC_DUTY);
    return !c.gfx_max && !c.gfx_min && (c.features & F(FEATURE_FAN_CONTROL_BIT) || (mode == 1 && duty == kFanFull));
}

static int failed;
static void check(const char *name, bool pass) {
    if (c.problems) pass = false;
    printf("SIM %s: %s\n\n", pass ? "PASS" : "FAIL", name);
    failed += !pass;
}
static bool expect(const char *what, uint32_t is, uint32_t want) {
    if (is != want) bad("%s is %u, not %u", what, is, want);
    return is == want;
}

/* What a good start of the made-up card must leave in the SMU */
static bool good_table(void) {
    const PPTable_t *t = &c.table;
    bool ok = expect("the power limit", t->SocketPowerLimit, 180) && expect("the current limit", t->TdcLimit, 250) &&
              expect("the edge's limit", t->TedgeLimit, 85) && expect("the hotspot's limit", t->ThotspotLimit, 105) &&
              expect("the HBM's limit", t->ThbmLimit, 95) && expect("the fan's target", t->FanTargetTemperature, 75) &&
              expect("the link's top speed", t->PcieGenSpeed[NUM_LINK_LEVELS - 1], 2) &&
              expect("the link's top width", t->PcieLaneCount[NUM_LINK_LEVELS - 1], 6);
    for (unsigned i = 0; i < NUM_GFXCLK_DPM_LEVELS; ++i) ok &= expect("an engine clock", t->GfxclkLevel[i].FbMult, kGfxMHz[i]);
    for (unsigned i = 0; i < NUM_UCLK_DPM_LEVELS; ++i) ok &= expect("a memory clock", t->UclkLevel[i].FbMult, kMemMHz[i]);
    return ok;
}
static bool good_start(void) {
    const uint32_t must = LIMITS | F(FEATURE_DPM_GFXCLK_BIT) | F(FEATURE_DPM_UCLK_BIT) | F(FEATURE_DPM_SOCCLK_BIT) | F(FEATURE_FAN_CONTROL_BIT);
    return !vega10_pm_start(&dev) && dev.running && (c.features & must) == must && !c.problems;
}

/* Runs one case in a child, as a start leaves memory behind and a broken table may crash it. True if it returns true. */
static bool alone(bool (*run)(uint32_t, uint32_t), uint32_t a, uint32_t b) {
    fflush(stdout);
    const pid_t pid = fork();
    if (pid < 0) return perror("fork"), false;
    if (!pid) {
        alarm(20);
        if (quiet && !freopen("/dev/null", "w", stdout)) _exit(2);
        _exit(run(a, b) && !c.problems ? 0 : 1);
    }
    int status = 0;
    return waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status);
}

static struct vbios bios;
/* Message a of the start gets answer b: 0 once and 1 for ever for none, then the SMU's own */
static bool failed_message(uint32_t a, uint32_t b) {
    new_card(bios, NONE);
    c.fail_at = a, c.fail_with = b == 1 ? 0 : b, c.fail_count = b == 1 ? kNever : 1;
    if (!vega10_pm_start(&dev) || dev.running) return bad("message %u: the start went on", a), false;
    if (b != 1) return held(); /* the SMU answers again: the clock must be down */
    return vega10_pm_safe(&dev); /* it can't be held: this must be said */
}
/* Byte a of the VBIOS's tables is b. The start may go on, or refuse it, and then the clock must be down. */
static bool wrong_byte(uint32_t a, uint32_t b) {
    struct vbios v = bios;
    v.data = malloc(v.bytes);
    memcpy(v.data, bios.data, v.bytes);
    v.data[a] = (uint8_t)b;
    new_card(v, NONE);
    if (vega10_pm_start(&dev)) return !dev.running && held();
    /* what it let through must still be a table with limits */
    return dev.running && c.has_table && c.table.SocketPowerLimit && (c.features & LIMITS) == LIMITS;
}
/* The VBIOS ends after a bytes; with b its tables' sizes don't say so. */
static bool cut_off(uint32_t a, uint32_t b) {
    struct vbios v = bios;
    v.data = malloc(a);
    memcpy(v.data, bios.data, a);
    v.bytes = a;
    if (!b && v.pp + 4 <= a) *(uint16_t *)(v.data + v.pp) = (uint16_t)(a - v.pp);
    new_card(v, NONE);
    return vega10_pm_start(&dev) && !dev.running && held() && !c.has_table;
}

static struct vbios changed(void) {
    struct vbios v = bios;
    v.data = malloc(v.bytes);
    memcpy(v.data, bios.data, v.bytes);
    return v;
}
static bool refused(struct vbios v) {
    new_card(v, NONE);
    return vega10_pm_start(&dev) && !dev.running && held() && !c.msg_seen[PPSMC_MSG_EnableSmuFeatures];
}
static bool has(const char *text, const char *what) {
    if (strstr(text, what)) return true;
    return bad("the clocks command does not say \"%s\"", what), false;
}
/* vega10_pm_clocks, with its text */
static bool clocks_say(int sclk, int mclk, const char *const *want) {
    char name[] = "/tmp/vega10_pm_sim.XXXXXX", text[4096];
    const int fd = mkstemp(name), out = dup(1);
    if (fd < 0 || out < 0) return bad("no temporary file"), false;
    unlink(name);
    fflush(stdout);
    dup2(fd, 1);
    const int r = vega10_pm_clocks(&dev, sclk, mclk);
    fflush(stdout);
    dup2(out, 1);
    close(out);
    const ssize_t n = pread(fd, text, sizeof text - 1, 0);
    close(fd);
    text[n > 0 ? n : 0] = 0;
    fputs(text, stdout);
    bool ok = !r;
    for (; *want; ++want) ok &= has(text, *want);
    return ok;
}
#define SAY(...) ((const char *const[]){__VA_ARGS__, NULL})

static void with_rom(const char *path) {
    static uint8_t rom[0x40000];
    FILE *f = fopen(path, "rb");
    const size_t n = f ? fread(rom, 1, sizeof rom, f) : 0;
    if (f) fclose(f);
    new_card((struct vbios){.data = rom, .bytes = n < 0x10000 ? (uint32_t)n : 0x10000}, NONE);
    if (n) c.rom = sim_atom_create(rom, n);
    if (!c.rom) { check("the VBIOS dump (not one)", false); return; }
    host.atom = c.rom;
    const bool ok = good_start();
    printf("the SMU's table: %u W, %u A, edge %u C, hotspot %u C, HBM %u C; %u messages\n", c.table.SocketPowerLimit, c.table.TdcLimit,
           c.table.TedgeLimit, c.table.ThotspotLimit, c.table.ThbmLimit, c.messages);
    check("a start with the VBIOS dump", ok && !vega10_pm_clocks(&dev, -1, -1) && !vega10_pm_safe(&dev) && held());
}

int main(int argc, char **argv) {
    bios = make_vbios();
    new_card(bios, NONE);
    const bool good = good_start() && good_table() && c.gfx_max == 7 && c.mem_max == 3 && c.watts == 180 && c.features & F(FEATURE_ACG_BIT);
    const uint32_t messages = c.messages;
    check("a good card", good);
    if (!good) return 1;
    check("its clocks, temperatures, fan and power",
          clocks_say(-1, -1, SAY("engine 1500 MHz", "memory 900 MHz, 37% busy", "41 C at the edge, 63 C at the hotspot, 58 C in the HBM",
                                 "44 W, fan 1234 rpm (run by the SMU)")));
    {
        int pct = -1, deg = -1;
        uint8_t *savedBios = host.bios;
        host.bios = NULL; /* load needs no VBIOS */
        check("load without VBIOS", !vega10_pm_load(&dev, &pct, &deg) && pct == 37 && deg == 41);
        c.busy = 142;
        check("load clamps busy over 100%", !vega10_pm_load(&dev, &pct, &deg) && pct == 100 && deg == 41);
        c.busy = 0;
        const uint32_t savedThm = c.reg[REG(THM, mmCG_MULT_THERMAL_STATUS)];
        c.reg[REG(THM, mmCG_MULT_THERMAL_STATUS)] = GONE;
        check("load fails on dead THM register", vega10_pm_load(&dev, &pct, &deg));
        c.reg[REG(THM, mmCG_MULT_THERMAL_STATUS)] = 0;
        check("load fails on zero temperature", vega10_pm_load(&dev, &pct, &deg));
        c.reg[REG(THM, mmCG_MULT_THERMAL_STATUS)] = savedThm;
        const uint32_t savedFeatures = c.features;
        c.features &= ~F(FEATURE_DPM_GFXCLK_BIT);
        check("load fails when GFXCLK DPM is off", vega10_pm_load(&dev, &pct, &deg));
        c.features = savedFeatures;
        c.fault = NO_SMU;
        check("load fails when SMU is not running", vega10_pm_load(&dev, &pct, &deg));
        c.fault = OFF_THE_BUS;
        check("load fails when card left the bus", vega10_pm_load(&dev, &pct, &deg));
        c.fault = NONE;
        host.bios = savedBios;
    }
    c.reg[REG(THM, mmCG_FDO_CTRL2)] = 1 << CG_FDO_CTRL2__FDO_PWM_MODE__SHIFT; /* the SMU's fan stop: a duty of 0, the speed stays */
    check("a fan that the SMU has stopped", clocks_say(-1, -1, SAY("44 W, fan stopped by the SMU")));
    c.reg[REG(THM, mmCG_FDO_CTRL0)] = 40 << CG_FDO_CTRL0__FDO_STATIC_DUTY__SHIFT;
    check("a fan that the SMU turns", clocks_say(-1, -1, SAY("fan 1234 rpm (run by the SMU)")));
    c.reg[REG(THM, mmCG_FDO_CTRL0)] = c.reg[REG(THM, mmCG_FDO_CTRL2)] = 0;
    check("clocks held", clocks_say(1050, 500, SAY("engine 1000 MHz", "memory 500 MHz")) && c.gfx_min == 2 && c.gfx_max == 2 &&
                         c.mem_min == 1 && c.mem_max == 1);
    check("clocks held at the top", clocks_say(9999, 9999, SAY("engine 1500 MHz", "memory 900 MHz")) && c.gfx_min == 7 && c.mem_max == 3 && c.soc_min);
    check("clocks held lower than before", clocks_say(1050, 500, SAY("engine 1000 MHz", "memory 500 MHz")) && !c.problems && c.gfx_max == 2 && c.mem_max == 1);
    check("clocks free again", clocks_say(0, 0, SAY("800 to 1500 MHz", "200 to 900 MHz")) && !c.gfx_min && c.gfx_max == 7 && !c.mem_min && !c.soc_min);
    { /* a second start changes nothing */
        const uint32_t before = c.msg_seen[PPSMC_MSG_EnableSmuFeatures];
        check("a second start", !vega10_pm_start(&dev) && dev.running && c.gfx_max == 7 && c.msg_seen[PPSMC_MSG_EnableSmuFeatures] == before);
    }
    check("the lowest clock after a later failure", !vega10_pm_safe(&dev) && held() && c.features & F(FEATURE_DPM_GFXCLK_BIT));

    new_card(bios, NO_ACG);
    check("SMU firmware without the adaptive clock generator", good_start() && good_table() && !(c.features & F(FEATURE_ACG_BIT)));
    new_card(bios, ACG_FAILS);
    check("an adaptive clock generator whose calibration fails", good_start() && good_table() && !(c.features & F(FEATURE_ACG_BIT)));

    new_card(bios, NONE);
    host.power_limit_w = 120, host.sclk_max_mhz = 1150, host.mclk_max_mhz = 700, host.mclk_high = 1;
    check("the user's limits", good_start() && c.watts == 120 && c.gfx_max == 3 && !c.gfx_min && c.mem_max == 2 && c.mem_min == 2);
    new_card(bios, NONE);
    host.power_limit_w = 1000;
    check("a power limit above the VBIOS's", good_start() && c.watts == 270);
    new_card(bios, NONE);
    c.link_width = 1, c.link_speed = 1;
    check("a link with one lane", good_start() && expect("speed", c.table.PcieGenSpeed[1], 1) && expect("width", c.table.PcieLaneCount[1], 1));
    {
        struct vbios v = changed();
        const uint32_t at = v.pp + ((ATOM_Vega10_POWERPLAYTABLE *)(v.data + v.pp))->usThermalControllerOffset;
        ((ATOM_Vega10_Thermal_Controller *)(v.data + at))->ucFanParameters = ATOM_VEGA10_PP_FANPARAMETERS_NOFAN;
        new_card(v, NONE);
        check("a card without a fan", !vega10_pm_start(&dev) && dev.running);
    }

    static const struct { enum fault fault; const char *name; bool safe; } faults[] = {
        {NO_SMU, "an SMU without firmware", true}, {OFF_THE_BUS, "a card that left the bus", false},
        {HALF_STARTED, "a card whose last start stopped half way", true}, {NO_FAN_CONTROL, "fan control that stays off", true},
        {NO_LIMITS, "a power limit that stays off", true}, {WRONG_WORD, "a table that changes on its way", true}};
    for (unsigned i = 0; i < ARRAY_SIZE(faults); ++i) {
        printf("--- %s\n", faults[i].name);
        new_card(bios, faults[i].fault);
        const bool stopped = vega10_pm_start(&dev) && !dev.running;
        check(faults[i].name, stopped && (faults[i].safe ? held() && !vega10_pm_safe(&dev) : vega10_pm_safe(&dev)));
    }
    new_card(bios, NONE);
    c.fault = good_start() ? STUCK_LEVEL : NONE;
    check("an engine clock that does not fall is reported", c.fault == STUCK_LEVEL && vega10_pm_safe(&dev));
    new_card(bios, LOSES_CARD);
    c.fail_at = messages / 2, c.fail_with = GONE, c.fail_count = kNever;
    check("a card that leaves the bus in the middle", vega10_pm_start(&dev) && !dev.running && vega10_pm_safe(&dev));
    new_card(bios, NONE);
    dev.tables_bytes = VEGA10_PM_TABLE_BYTES - 4096;
    check("too little VRAM for the tables", vega10_pm_start(&dev) && held());
    new_card(bios, NONE);
    dev.tables_bytes = VEGA10_PM_TABLE_BYTES;
    check("just enough VRAM for the tables", good_start());

    struct vbios v = changed();
    *(uint16_t *)(v.data + v.pp) -= 1;
    check("a PowerPlay table that is too short", refused(v));
    v = changed(), *(uint16_t *)(v.data + v.pp) = 0xfff0;
    check("a PowerPlay table that is too long", refused(v));
    v = changed(), v.data[v.pp + 2] = 7;
    check("another card's PowerPlay table", refused(v));
    v = changed(), v.pp = 0;
    check("no PowerPlay table", refused(v));
    v = changed(), v.data[v.fw + 2] = 2;
    check("an unknown firmwareinfo table", refused(v));
    v = changed(), *(uint16_t *)(v.data + v.avfs) = 40;
    check("an asic_profiling_info table of the wrong size", refused(v));
    v = changed(), *(uint16_t *)(v.data + v.volt + 6) = 0;
    check("a voltage object of size 0", refused(v));
    v = changed(), v.data[v.pp + ((ATOM_Vega10_POWERPLAYTABLE *)(v.data + v.pp))->usGfxclkDependencyTableOffset + 1] = 9;
    check("nine engine clocks", refused(v));
    v = changed(), *(uint16_t *)(v.data + v.pp + ((ATOM_Vega10_POWERPLAYTABLE *)(v.data + v.pp))->usVddcLookupTableOffset + 2 + 14) = 1400;
    check("a level that asks for 1400 mV", refused(v));

    /* Every message of the start in turn, and every byte of the tables */
    quiet = true;
    static const struct { uint32_t with; const char *name; } answers[] = {
        {0, "no answer to one message"}, {1, "no answer from one message on"}, {PPSMC_Result_Failed, "a message that fails"},
        {PPSMC_Result_UnknownCmd, "a message the SMU does not know"}, {PPSMC_Result_CmdRejectedBusy, "a busy SMU"}};
    for (unsigned k = 0; k < ARRAY_SIZE(answers); ++k) {
        unsigned wrong = 0;
        c.problems = 0;
        for (uint32_t n = 1; n <= messages; ++n)
            if (!alone(failed_message, n, answers[k].with)) printf("  wrong at message %u\n", n), ++wrong;
        printf("each of %u messages:\n", messages);
        check(answers[k].name, !wrong);
    }
    unsigned wrong = 0;
    static const uint8_t bytes[] = {0, 1, 0x7f, 0xff};
    for (uint32_t at = 0x100; at < bios.bytes; ++at)
        for (unsigned k = 0; k < ARRAY_SIZE(bytes); ++k)
            if (!alone(wrong_byte, at, bytes[k])) printf("  wrong: byte 0x%x is 0x%02x (PowerPlay table + 0x%x)\n", at, bytes[k], at - bios.pp), ++wrong;
    check("wrong bytes in the VBIOS's tables", !wrong);
    wrong = 0;
    for (uint32_t n = 0x104; n < bios.bytes; ++n)
        for (uint32_t k = 0; k < 2; ++k)
            if (!alone(cut_off, n, k)) printf("  wrong: cut at 0x%x\n", n), ++wrong;
    check("a VBIOS that is cut off", !wrong);
    quiet = false;

    if (argc > 1) with_rom(argv[1]);
    else printf("no VBIOS dump given: a real card's tables are not tested\n");
    printf("%s\n", failed ? "SIMULATION FAILED" : "all simulated cards behaved as expected");
    return failed ? 1 : 0;
}

/*
 * Glue that runs Linux's SMU7 powerplay (drivers/gpu/drm/amd/pm/powerplay,
 * MIT licensed, fetched unmodified by fetch.sh) from windfall-amdgpu in user
 * space. It stands in for amdgpu's device structure, CGS register access, the
 * ATOM interpreter entry points and the few kernel services powerplay calls,
 * then follows amd_powerplay.c / hwmgr.c: amd_powerplay_create,
 * hwmgr_early_init, hwmgr_sw_init, the SoftRegisters lookup from
 * polaris10_start_smu, and hwmgr_hw_init (inlined, with a voltage check).
 *
 * Differences from amdgpu, all deliberate:
 * - SMC firmware and CP microcode are already loaded by gfx8.cpp, so
 *   start_smu/request_smu_load_fw are not called.
 * - AVFS is off (no PP_AVFS_MASK): BTC would have had to run right after the
 *   SMC started, before the CP microcode load. Voltages come from the
 *   PowerPlay/EVV tables instead.
 * - PCIe DPM is off (no PP_PCIE_DPM_MASK): the SMC must not retrain the link
 *   to the Pi's root complex on its own.
 * - One 60 Hz display is always reported, so the SMC switches memory clocks in
 *   vertical blank (with none, the card's HDMI picture tore at each switch).
 *   No interrupts are registered.
 * - The PCIe width mask stops at the width the link trained at (x1 on the
 *   Pi 5, x8 for the RX 460, x16 for the RX 580 on the Altra), as amdgpu's
 *   platform cap does; the SMC's link levels must not ask for another width.
 */
#include "windfall_pm.h"
#include "vega10_pm_hooks.h"
#include "amdgpu.h"
#include <drm/amdgpu_drm.h>
#include "amd_pcie.h"
#include "pp_debug.h"
#include "hwmgr.h"
#include "smumgr.h"
#include "hardwaremanager.h"
#include "smu7_hwmgr.h"
#include "smu7_powertune.h"
#include "pp_psm.h"
#include "smu7_smumgr.h"
#include "smu74.h"
#include "smu7_ppsmc.h"
#include "atombios.h"
#include "smu/smu_7_1_3_d.h"
#include "smu/smu_7_1_3_sh_mask.h"
#include "bif/bif_5_0_d.h"
#include "gca/gfx_8_0_d.h"
#include <unistd.h>
#include <stdlib.h>

int smu7_init_function_pointers(struct pp_hwmgr *hwmgr);
int hwmgr_early_init(struct pp_hwmgr *hwmgr);
int hwmgr_sw_init(struct pp_hwmgr *hwmgr);

struct windfall_cgs {
    struct cgs_device base;
    const struct windfall_pm_host *host;
};

static const struct windfall_pm_host *g_host;
void windfall_pm_set_host(const struct windfall_pm_host *host) { g_host = host; }

void pm_udelay(unsigned us) { usleep(us); }

static uint32_t rd(uint32_t r) { return g_host->rd(g_host->cookie, r); }
static int g_trace; /* WINDFALL_PM_TRACE=1: print every register write, to compare with what amdgpu sends */
static void wr(uint32_t r, uint32_t v) {
    if (g_trace) printf("pm: w %05x %08x\n", r, v);
    g_host->wr(g_host->cookie, r, v);
}

static uint32_t cgs_rd(struct cgs_device *d, unsigned off) { (void)d; return rd(off); }
static void cgs_wr(struct cgs_device *d, unsigned off, uint32_t v) { (void)d; wr(off, v); }

/* vi.c: vi_smc_rreg/wreg (SMC_IND_INDEX_11), vi_pcie_rreg/wreg, vi_didt_rreg/wreg */
static uint32_t ind_pair(enum cgs_ind_reg space, uint32_t *data) {
    switch (space) {
    case CGS_IND_REG__SMC: *data = mmSMC_IND_DATA_11; return mmSMC_IND_INDEX_11;
    case CGS_IND_REG__PCIE: *data = mmPCIE_DATA; return mmPCIE_INDEX;
    case CGS_IND_REG__DIDT: *data = mmDIDT_IND_DATA; return mmDIDT_IND_INDEX;
    default: *data = 0; return 0;
    }
}
static uint32_t cgs_rd_ind(struct cgs_device *d, enum cgs_ind_reg space, unsigned index) {
    (void)d;
    uint32_t data, idx = ind_pair(space, &data);
    if (!idx) { printf("pm: read of unsupported indirect space %d\n", space); return 0; }
    wr(idx, index);
    if (space == CGS_IND_REG__PCIE) (void)rd(idx);
    return rd(data);
}
static void cgs_wr_ind(struct cgs_device *d, enum cgs_ind_reg space, unsigned index, uint32_t v) {
    (void)d;
    uint32_t data, idx = ind_pair(space, &data);
    if (!idx) { printf("pm: write of unsupported indirect space %d\n", space); return; }
    wr(idx, index);
    if (space == CGS_IND_REG__PCIE) (void)rd(idx);
    wr(data, v);
    if (space == CGS_IND_REG__PCIE) (void)rd(data);
}
static int cgs_fw(struct cgs_device *d, enum cgs_ucode_id type, struct cgs_firmware_info *info) {
    (void)d; (void)type; (void)info;
    return -EINVAL; /* firmware is loaded by gfx8.cpp */
}
static const struct cgs_ops windfall_cgs_ops = {cgs_rd, cgs_wr, cgs_rd_ind, cgs_wr_ind, cgs_fw};

/* ATOM entry points used by ppatomctrl.c */
int amdgpu_atom_execute_table(struct atom_context *ctx, int index, uint32_t *params, int params_size) {
    (void)ctx;
    return g_host->atom_exec(g_host->atom, index, params, params_size);
}
bool amdgpu_atom_parse_data_header(struct atom_context *ctx, int index, uint16_t *size, uint8_t *frev, uint8_t *crev,
                                   uint16_t *data_start) {
    (void)ctx;
    uint16_t off = 0, sz = 0;
    uint8_t f = 0, c = 0;
    if (!g_host->atom_data(g_host->atom, index, &off, &sz, &f, &c)) return false;
    if (size) *size = sz;
    if (frev) *frev = f;
    if (crev) *crev = c;
    if (data_start) *data_start = off;
    return true;
}
bool amdgpu_atom_parse_cmd_header(struct atom_context *ctx, int index, uint8_t *frev, uint8_t *crev) {
    (void)ctx;
    return g_host->atom_cmd_rev(g_host->atom, index, frev, crev);
}

/* vi.c vi_get_xclk */
uint32_t amdgpu_asic_get_xclk(struct amdgpu_device *adev) {
    if (adev->family == AMDGPU_FAMILY_AI) return vega10_pm_xclk();
    uint32_t ref = adev->clock.spll.reference_freq;
    if (cgs_rd_ind(NULL, CGS_IND_REG__SMC, ixCG_CLKPIN_CNTL_2) & CG_CLKPIN_CNTL_2__MUX_TCLK_TO_XCLK_MASK) return 1000;
    if (cgs_rd_ind(NULL, CGS_IND_REG__SMC, ixCG_CLKPIN_CNTL) & CG_CLKPIN_CNTL__XTALIN_DIVIDE_MASK) return ref / 4;
    return ref;
}
void amdgpu_gfx_rlc_enter_safe_mode(struct amdgpu_device *adev, int xcc) {
    (void)xcc;
    if (adev->family == AMDGPU_FAMILY_AI) vega10_pm_rlc_safe_mode(true);
}
void amdgpu_gfx_rlc_exit_safe_mode(struct amdgpu_device *adev, int xcc) {
    (void)xcc;
    if (adev->family == AMDGPU_FAMILY_AI) vega10_pm_rlc_safe_mode(false);
}

/* smu7_init allocates SMU DRAM buffers for firmware loading, which is done already. */
int amdgpu_bo_create_kernel(struct amdgpu_device *a, unsigned long size, int align, uint32_t domain,
                            struct amdgpu_bo **bo, uint64_t *gpu, void **cpu) {
    (void)align; (void)domain;
    if (a->family == AMDGPU_FAMILY_AI) {
        const int r = vega10_pm_bo_create(size, gpu, cpu);
        *bo = r ? NULL : (struct amdgpu_bo *)*cpu;
        return r;
    }
    *cpu = calloc(1, size);
    *bo = (struct amdgpu_bo *)*cpu;
    *gpu = 0;
    return *cpu ? 0 : -ENOMEM;
}
void amdgpu_bo_free_kernel(struct amdgpu_bo **bo, uint64_t *gpu, void **cpu) {
    free(*cpu);
    *cpu = NULL; *bo = NULL; *gpu = 0;
}
int amdgpu_ucode_init_bo(struct amdgpu_device *a) { (void)a; return 0; }

/* smu7_baco.c is not built (no BACO here). */
bool smu7_baco_get_capability(struct pp_hwmgr *hwmgr) { (void)hwmgr; return false; }
int smu7_baco_get_state(struct pp_hwmgr *hwmgr, enum BACO_STATE *state) { (void)hwmgr; *state = BACO_STATE_OUT; return 0; }
int smu7_baco_set_state(struct pp_hwmgr *hwmgr, enum BACO_STATE state) { (void)hwmgr; (void)state; return -EINVAL; }

int amdgpu_dpm = 1; /* module parameter default */
static struct amdgpu_device g_adev;
static struct pci_dev g_pdev;
static struct atom_context g_atom;
static struct amd_pp_display_configuration g_display;
static struct windfall_cgs g_cgs;
static struct pp_hwmgr *g_hwmgr;

/* FirmwareInfo usReferenceClock, as amdgpu_atombios_get_clock_info */
static uint32_t reference_clock(void) {
    uint16_t off = 0;
    uint8_t f = 0, c = 0;
    if (!g_host->atom_data(g_host->atom, GetIndexIntoMasterTable(DATA, FirmwareInfo), &off, NULL, &f, &c)) return 2700;
    const ATOM_FIRMWARE_INFO *fw = (const ATOM_FIRMWARE_INFO *)(g_host->bios + off);
    return le16_to_cpu(fw->usReferenceClock);
}

void windfall_pm_dump(struct pp_hwmgr *hwmgr);

/* What amdgpu reports for one 60 Hz display. 500 us of blank is less than any mode we set has (1080p60: 667), and
 * more than the 450 us under which smu7 stops switching memory clocks. */
static void report_display(void) {
    g_display.num_display = 1;
    g_display.vrefresh = 60;
    g_display.min_vblank_time = 500;
    g_display.crtc_index = 0;
}

/* With DPM already running (set up before the last Pi reboot, maybe without a display), tell the SMC directly what
 * smu7's display_config_changed and set_power_state would: switch memory clocks in vertical blank, then HasDisplay. */
static void tell_smc_display(struct pp_hwmgr *hwmgr, uint32_t soft_regs) {
    const uint32_t frame_us = 1000000 / g_display.vrefresh;
    const uint32_t pre_vbi_us = frame_us - 200 - g_display.min_vblank_time;
    uint32_t gap = cgs_read_ind_register(hwmgr->device, CGS_IND_REG__SMC, ixCG_DISPLAY_GAP_CNTL);
    gap = PHM_SET_FIELD(gap, CG_DISPLAY_GAP_CNTL, DISP_GAP, DISPLAY_GAP_VBLANK_OR_WM);
    cgs_write_ind_register(hwmgr->device, CGS_IND_REG__SMC, ixCG_DISPLAY_GAP_CNTL, gap);
    cgs_write_ind_register(hwmgr->device, CGS_IND_REG__SMC, ixCG_DISPLAY_GAP_CNTL2,
                           pre_vbi_us * (amdgpu_asic_get_xclk(&g_adev) / 100));
    cgs_write_ind_register(hwmgr->device, CGS_IND_REG__SMC,
                           soft_regs + smum_get_offsetof(hwmgr, SMU_SoftRegisters, PreVBlankGap), 0x64);
    cgs_write_ind_register(hwmgr->device, CGS_IND_REG__SMC,
                           soft_regs + smum_get_offsetof(hwmgr, SMU_SoftRegisters, VBlankTimeout), frame_us - pre_vbi_us);
    if (hwmgr->feature_mask & PP_VBI_TIME_SUPPORT_MASK) {
        const uint32_t x2 = frame_us * 2 / 100;
        smum_send_msg_to_smc_with_parameter(hwmgr, (PPSMC_Msg)PPSMC_MSG_SetVBITimeout, x2 < 280 ? 280 : x2, NULL);
    }
    if (smum_send_msg_to_smc(hwmgr, (PPSMC_Msg)PPSMC_HasDisplay, NULL))
        printf("pm: the SMC refused HasDisplay\n");
    else
        printf("pm: told the running SMC about the display (memory clock switches in vertical blank)\n");
}

/* Every engine and memory level must ask for a voltage in the range Polaris
 * parts run at. EVV and leakage lookups go through VBIOS tables and fuses; a
 * misread there would otherwise reach the voltage regulator. */
static bool voltages_sane(struct pp_hwmgr *hwmgr) {
    const struct phm_ppt_v1_information *ti = (const struct phm_ppt_v1_information *)hwmgr->pptable;
    const struct phm_ppt_v1_clock_voltage_dependency_table *t[2] = {ti ? ti->vdd_dep_on_sclk : NULL,
                                                                    ti ? ti->vdd_dep_on_mclk : NULL};
    for (int k = 0; k < 2; ++k) {
        if (!t[k] || !t[k]->count) { printf("pm: no %s clock levels in the PowerPlay table\n", k ? "memory" : "engine"); return false; }
        for (unsigned i = 0; i < t[k]->count; ++i) {
            const unsigned mv = t[k]->entries[i].vddc;
            if (mv < 700 || mv > 1200) {
                windfall_pm_dump(hwmgr);
                printf("pm: %s level %u (%u MHz) asks for %u mV, outside 700-1200 mV; not enabling DPM\n",
                       k ? "memory" : "engine", i, t[k]->entries[i].clk / 100, mv);
                return false;
            }
        }
    }
    return true;
}

int windfall_pm_enable(const struct windfall_pm_host *host, int verbose) {
    (void)verbose;
    g_host = host;
    g_trace = getenv("WINDFALL_PM_TRACE") != NULL;
    g_cgs.base.ops = &windfall_cgs_ops;
    g_cgs.host = host;
    g_pdev.device = host->device;
    g_pdev.revision = host->revision;
    g_pdev.subsystem_vendor = host->subsystem_vendor;
    g_pdev.subsystem_device = host->subsystem_device;
    g_atom.bios = host->bios;
    g_adev.pdev = &g_pdev;
    g_adev.family = AMDGPU_FAMILY_VI;
    const int chip = polaris_chip(host->device, host->revision);
    g_adev.asic_type = chip == 10 ? CHIP_POLARIS10 : chip == 12 ? CHIP_POLARIS12 : CHIP_POLARIS11;
    g_adev.mode_info.atom_context = &g_atom;
    g_adev.clock.spll.reference_freq = reference_clock();
    /* amdgpu_device_get_pcie_info: gen1-3; widths up to the one the link trained at (the RX 460 is x8, the
     * RX 580 x16). A narrower cap goes into the SMC's link levels, and the RX 580 left the bus as soon as
     * the SMC changed engine level with x8 there. */
    g_adev.pm.pcie_gen_mask = CAIL_PCIE_LINK_SPEED_SUPPORT_GEN1 | CAIL_PCIE_LINK_SPEED_SUPPORT_GEN2 |
                              CAIL_PCIE_LINK_SPEED_SUPPORT_GEN3 | CAIL_ASIC_PCIE_LINK_SPEED_SUPPORT_GEN1 |
                              CAIL_ASIC_PCIE_LINK_SPEED_SUPPORT_GEN2 | CAIL_ASIC_PCIE_LINK_SPEED_SUPPORT_GEN3;
    {
        /* LC_LINK_WIDTH_RD: 1 x1, 2 x2, 3 x4, 4 x8, 5 x12, 6 x16 */
        static const uint32_t widths[] = {
            CAIL_PCIE_LINK_WIDTH_SUPPORT_X1 | CAIL_ASIC_PCIE_LINK_WIDTH_SUPPORT_X1,
            CAIL_PCIE_LINK_WIDTH_SUPPORT_X2 | CAIL_ASIC_PCIE_LINK_WIDTH_SUPPORT_X2,
            CAIL_PCIE_LINK_WIDTH_SUPPORT_X4 | CAIL_ASIC_PCIE_LINK_WIDTH_SUPPORT_X4,
            CAIL_PCIE_LINK_WIDTH_SUPPORT_X8 | CAIL_ASIC_PCIE_LINK_WIDTH_SUPPORT_X8,
            CAIL_PCIE_LINK_WIDTH_SUPPORT_X12 | CAIL_ASIC_PCIE_LINK_WIDTH_SUPPORT_X12,
            CAIL_PCIE_LINK_WIDTH_SUPPORT_X16 | CAIL_ASIC_PCIE_LINK_WIDTH_SUPPORT_X16,
        };
        static const unsigned lanes[] = {1, 2, 4, 8, 12, 16};
        unsigned rd = (cgs_rd_ind(NULL, CGS_IND_REG__PCIE, ixPCIE_LC_LINK_WIDTH_CNTL) >> 4) & 7;
        if (rd < 1 || rd > 6) rd = 4; /* unknown: x8, what this code assumed before */
        g_adev.pm.pcie_mlw_mask = 0;
        for (unsigned k = 0; k < rd; ++k) g_adev.pm.pcie_mlw_mask |= widths[k];
        printf("pm: PCIe link trained at x%u\n", lanes[rd - 1]);
    }
    /* amdgpu_pp_feature_mask default (0xfff7bfff), without AVFS and PCIe DPM (see above) */
    g_adev.pm.pp_feature = 0xfff7bfff & ~(PP_AVFS_MASK | PP_PCIE_DPM_MASK);
    if (host->pp_feature) g_adev.pm.pp_feature = host->pp_feature;
    printf("pm: feature mask 0x%x\n", g_adev.pm.pp_feature);
    g_adev.pm.ac_power = true;
    g_adev.gmc.vram_width = host->vram_width;
    g_adev.gmc.vram_type = AMDGPU_VRAM_TYPE_GDDR5;

    struct pp_hwmgr *hwmgr = calloc(1, sizeof *hwmgr);
    if (!hwmgr) return -ENOMEM;
    g_hwmgr = hwmgr;
    /* amd_powerplay_create */
    hwmgr->adev = &g_adev;
    hwmgr->not_vf = true;
    hwmgr->device = &g_cgs.base;
    hwmgr->chip_family = g_adev.family;
    hwmgr->chip_id = g_adev.asic_type;
    hwmgr->feature_mask = g_adev.pm.pp_feature;
    hwmgr->display_config = &g_display;
    g_adev.powerplay.pp_handle = hwmgr;

    int r = hwmgr_early_init(hwmgr);
    if (r) { printf("pm: hwmgr_early_init failed (%d)\n", r); return r; }
    r = hwmgr_sw_init(hwmgr);
    if (r) { printf("pm: hwmgr_sw_init failed (%d)\n", r); return r; }
    /* polaris10_start_smu with the SMC already running: SoftRegisters lookup only. */
    struct smu7_smumgr *smu = (struct smu7_smumgr *)hwmgr->smu_backend;
    smu7_read_smc_sram_dword(hwmgr, SMU7_FIRMWARE_HEADER_LOCATION + offsetof(SMU74_Firmware_Header, SoftRegisters),
                             &smu->soft_regs_start, 0x40000);
    smu7_read_smc_sram_dword(hwmgr, SMU7_FIRMWARE_HEADER_LOCATION + offsetof(SMU74_Firmware_Header, Version),
                             &hwmgr->smu_version, 0x40000);
    printf("pm: SMC firmware version 0x%x, soft registers at 0x%x\n", hwmgr->smu_version, smu->soft_regs_start);
    report_display();
    if (smum_is_dpm_running(hwmgr)) {
        printf("pm: DPM is already running (enabled since the last reboot); not setting it up again\n");
        tell_smc_display(hwmgr, smu->soft_regs_start);
        return 0;
    }
    /* hwmgr_hw_init, step by step, with a check of the voltages before the
     * SMC is given them. */
    /* One line per step, so a log cut short by the card dying shows which step did it. */
    printf("pm: reading the PowerPlay table\n");
    r = hwmgr->pptable_func->pptable_init(hwmgr);
    if (r) { printf("pm: reading the PowerPlay table failed (%d)\n", r); return r; }
    g_adev.pm.no_fan = hwmgr->thermal_controller.fanInfo.bNoFan;
    printf("pm: smu7 backend_init\n");
    r = hwmgr->hwmgr_func->backend_init(hwmgr);
    if (r) { printf("pm: smu7 backend_init failed (%d)\n", r); return r; }
    if (hwmgr->dyn_state.max_clock_voltage_on_dc.sclk == 0 || hwmgr->dyn_state.max_clock_voltage_on_dc.mclk == 0)
        hwmgr->dyn_state.max_clock_voltage_on_dc = hwmgr->dyn_state.max_clock_voltage_on_ac;
    if (!voltages_sane(hwmgr)) return -EINVAL;
    printf("pm: power state table and ASIC setup\n");
    r = psm_init_power_state_table(hwmgr);
    if (!r) r = phm_setup_asic(hwmgr);
    if (r) { printf("pm: power state table / ASIC setup failed (%d)\n", r); return r; }
    printf("pm: enabling DPM in the SMC\n");
    r = phm_enable_dynamic_state_management(hwmgr);
    if (r) { printf("pm: enabling DPM failed (%d)\n", r); return r; }
    printf("pm: thermal controller and performance states\n");
    r = phm_start_thermal_controller(hwmgr);
    r |= psm_set_performance_states(hwmgr);
    if (r) { printf("pm: thermal controller / performance state setup failed (%d)\n", r); return r; }
    g_adev.pm.dpm_enabled = true;
    hwmgr->pm_en = true;
    /* amdgpu's pp_late_init: leave the boot state for the performance
     * state, which enables every engine and memory level in the SMC. */
    /* The package power limit goes in before the switch, in case the switch is what draws too much. */
    if (host->power_limit_w) {
        const struct smu7_hwmgr *data = (const struct smu7_hwmgr *)hwmgr->backend;
        if (!(data->power_containment_features & POWERCONTAINMENT_FEATURE_PkgPwrLimit))
            printf("pm: power containment is off on this card; --power-limit ignored\n");
        else if (hwmgr->hwmgr_func->set_power_limit(hwmgr, host->power_limit_w))
            printf("pm: setting the power limit failed\n");
        else
            printf("pm: package power limit %u W\n", host->power_limit_w);
    }
    /* smu7 clamps a state's levels to the DC limits only on DC power, so the caps go there: the SMC
     * never gets the levels above them, not even for the moment of the switch. */
    if (host->sclk_max_mhz || host->mclk_max_mhz) {
        struct phm_clock_and_voltage_limits *dc = &hwmgr->dyn_state.max_clock_voltage_on_dc;
        *dc = hwmgr->dyn_state.max_clock_voltage_on_ac;
        if (host->sclk_max_mhz && host->sclk_max_mhz * 100 < dc->sclk) dc->sclk = host->sclk_max_mhz * 100;
        if (host->mclk_max_mhz && host->mclk_max_mhz * 100 < dc->mclk) dc->mclk = host->mclk_max_mhz * 100;
        g_adev.pm.ac_power = false;
        printf("pm: clocks capped before the switch: engine %u MHz, memory %u MHz\n", dc->sclk / 100, dc->mclk / 100);
    }
    printf("pm: switching to the performance state\n");
    r = hwmgr_handle_task(hwmgr, AMD_PP_TASK_COMPLETE_INIT, NULL);
    if (r) { printf("pm: switching to the performance state failed (%d)\n", r); return r; }
    /* The card only runs compute here. amdgpu's COMPUTE profile (what ROCm
     * selects) keeps the engine on its top two levels and lets memory
     * clock up at low activity; the SMC still enforces the power and
     * temperature limits and runs the fan curve. Short bursty work such as
     * token generation otherwise never looks busy enough to leave level 0. */
    {
        long mode[1] = {PP_SMC_POWER_PROFILE_COMPUTE};
        if (hwmgr->hwmgr_func->set_power_profile_mode(hwmgr, mode, 0))
            printf("pm: selecting the compute power profile failed; clocks follow load\n");
        else
            printf("pm: compute power profile (engine on its top two levels)\n");
    }
    /* Optional limits (gfx-init --mclk-high, --sclk-max MHZ; --power-limit W is set above).
     * The RX 580 in Jeff's DEG-I dock dropped off the bus twice under a
     * sustained llama.cpp load at ~78 C; these show whether capping power
     * keeps it on. */
    {
        const struct smu7_hwmgr *data = (const struct smu7_hwmgr *)hwmgr->backend;
        const uint32_t mcount = data->dpm_table.mclk_table.count, scount = data->dpm_table.sclk_table.count;
        if (host->mclk_high && mcount && hwmgr->hwmgr_func->force_clock_level &&
            !hwmgr->hwmgr_func->force_clock_level(hwmgr, PP_MCLK, 1u << (mcount - 1)))
            printf("pm: memory pinned to its top level (%u MHz)\n",
                   data->dpm_table.mclk_table.dpm_levels[mcount - 1].value / 100);
        /* The compute profile also pins the engine to its top two levels, which at an uncapped
         * 145 W kept the RX 580 at 1150-1200 MHz and ~80 W while idle. Token generation ramps
         * fine from the lower levels with the profile's activity settings (25 t/s at 1100 MHz
         * with all levels allowed), so all levels up to the cap stay enabled. */
        const uint32_t sclkMax = host->sclk_max_mhz ? host->sclk_max_mhz : 0xffffffffu;
        if (scount && hwmgr->hwmgr_func->force_clock_level) {
            uint32_t mask = 0, top = 0;
            for (uint32_t i = 0; i < scount; ++i)
                if (data->dpm_table.sclk_table.dpm_levels[i].value / 100 <= sclkMax) {
                    mask |= 1u << i;
                    top = data->dpm_table.sclk_table.dpm_levels[i].value / 100;
                }
            if (!mask) mask = 1, top = data->dpm_table.sclk_table.dpm_levels[0].value / 100;
            if (!hwmgr->hwmgr_func->force_clock_level(hwmgr, PP_SCLK, mask))
                printf("pm: engine limited to levels 0x%x (top %u MHz)\n", mask, top);
        }
    }
    if (verbose) windfall_pm_dump(hwmgr);
    printf("pm: DPM enabled\n");
    return 0;
}

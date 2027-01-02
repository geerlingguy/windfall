// SPDX-License-Identifier: MIT
#pragma once
// Vega 10 BACO (Bus Alive, Chip Off) enter and exit sequences, keeping the PCIe / Thunderbolt link trained across a
// full chip reset. Follows Linux v6.18 drivers/gpu/drm/amd/pm/powerplay/hwmgr/vega10_baco.c (pre_baco_tbl,
// enter_baco_tbl, exit_baco_tbl, clean_baco_tbl) and smu9_baco.c (smu9_get_bamaco_support, smu9_baco_get_state).
// Register offsets and masks come from vega10_ip_offset.h, nbio_6_1_{offset,sh_mask}.h, thm_9_0_{offset,sh_mask}.h,
// and vega10_ppsmc.h (fetched by amdgpu/pm/fetch.sh).
#include <cstdint>

#ifndef __maybe_unused
#define __maybe_unused __attribute__((unused))
#endif
#include "vega10_ip_offset.h"
#include "asic_reg/nbio/nbio_6_1_offset.h"
#include "asic_reg/nbio/nbio_6_1_sh_mask.h"
#include "asic_reg/thm/thm_9_0_offset.h"
#include "asic_reg/thm/thm_9_0_sh_mask.h"
#include "pm/powerplay/inc/vega10_ppsmc.h"

namespace windfall::amdgpu {

constexpr uint32_t kVega10BacoCapIndex = 0x12074u;     // smu9_baco.c: smu9_get_bamaco_support
constexpr uint32_t kVega10BacoCapData = 0x12075u;
constexpr uint32_t kVega10BacoCapValue = 0xfff0003bu;

inline constexpr uint32_t vega10_baco_reg_nbio(uint32_t seg, uint32_t off) { return NBIO_BASE.instance[0].segment[seg] + off; }
inline constexpr uint32_t vega10_baco_reg_thm(uint32_t seg, uint32_t off) { return THM_BASE.instance[0].segment[seg] + off; }

enum : uint32_t {
    kVega10RccBifStrap0 = NBIO_BASE__INST0_SEG2 + mmRCC_BIF_STRAP0,
    kVega10BifDoorbellCntl = NBIO_BASE__INST0_SEG2 + mmBIF_DOORBELL_CNTL,
    kVega10BifFbEn = NBIO_BASE__INST0_SEG2 + mmBIF_FB_EN,
    kVega10BacoCntl = NBIO_BASE__INST0_SEG2 + mmBACO_CNTL,
    kVega10BiosScratch6 = NBIO_BASE__INST0_SEG1 + mmBIOS_SCRATCH_6,
    kVega10BiosScratch7 = NBIO_BASE__INST0_SEG1 + mmBIOS_SCRATCH_7,
    kVega10ThmBacoCntl = THM_BASE__INST0_SEG0 + mmTHM_BACO_CNTL,
};

// True when BACO_CNTL.BACO_MODE is set. All-ones (dead link) is not BACO.
template <class Read> bool vega10_in_baco(Read rd) {
    const uint32_t v = rd(kVega10BacoCntl);
    return v != 0xffffffffu && (v & BACO_CNTL__BACO_MODE_MASK) != 0;
}

// smu9_get_bamaco_support: checks RSMU capability handshake and RCC_BIF_STRAP0.STRAP_PX_CAPABLE.
template <class Read, class Write> bool vega10_baco_supported(Read rd, Write wr) {
    wr(kVega10BacoCapIndex, kVega10BacoCapValue);
    const uint32_t cap = rd(kVega10BacoCapData);
    if (cap != 1u) return false;
    const uint32_t strap = rd(kVega10RccBifStrap0);
    return strap != 0xffffffffu && (strap & RCC_BIF_STRAP0__STRAP_PX_CAPABLE_MASK) != 0;
}

namespace detail {

template <class Read, class Write> void baco_rmw(Read rd, Write wr, uint32_t reg, uint32_t mask, bool set) {
    const uint32_t v = rd(reg);
    wr(reg, set ? (v | mask) : (v & ~mask));
}

template <class Read, class Sleep>
bool baco_wait(Read rd, Sleep sleep_ms, uint32_t reg, uint32_t mask, uint32_t want, uint32_t timeout_ms) {
    for (uint32_t waited = 0;; ++waited) {
        const uint32_t v = rd(reg);
        if (v == 0xffffffffu) return false;
        if ((v & mask) == want) return true;
        if (waited >= timeout_ms) return false;
        sleep_ms(1);
    }
}

} // namespace detail

// Enters BACO: caller must already have quiesced engines, freed active VRAM users, and disabled SMU features.
// Rolls back pre_baco_tbl if PPSMC_MSG_EnterBaco is refused. Returns true when BACO_MODE is asserted.
template <class Read, class Write, class SmuMsg, class Sleep>
bool vega10_baco_enter(Read rd, Write wr, SmuMsg smu_msg, Sleep sleep_ms, uint32_t timeout_ms = 5000) {
    if (vega10_in_baco(rd) || !vega10_baco_supported(rd, wr)) return false;

    const uint32_t orig_doorbell = rd(kVega10BifDoorbellCntl);
    const uint32_t orig_fb_en = rd(kVega10BifFbEn);
    const uint32_t orig_baco = rd(kVega10BacoCntl);
    if (orig_doorbell == 0xffffffffu || orig_fb_en == 0xffffffffu || orig_baco == 0xffffffffu) return false;

    // pre_baco_tbl (vega10_baco.c)
    detail::baco_rmw(rd, wr, kVega10BifDoorbellCntl, BIF_DOORBELL_CNTL__DOORBELL_MONITOR_EN_MASK, true);
    wr(kVega10BifFbEn, 0);
    detail::baco_rmw(rd, wr, kVega10BacoCntl, BACO_CNTL__BACO_DSTATE_BYPASS_MASK, true);
    detail::baco_rmw(rd, wr, kVega10BacoCntl, BACO_CNTL__BACO_RST_INTR_MASK_MASK, true);

    if (!smu_msg(PPSMC_MSG_EnterBaco, 0)) {
        wr(kVega10BacoCntl, orig_baco);
        wr(kVega10BifFbEn, orig_fb_en);
        wr(kVega10BifDoorbellCntl, orig_doorbell);
        return false;
    }

    // enter_baco_tbl (vega10_baco.c)
    if (!detail::baco_wait(rd, sleep_ms, kVega10ThmBacoCntl, THM_BACO_CNTL__SOC_DOMAIN_IDLE_MASK,
                           THM_BACO_CNTL__SOC_DOMAIN_IDLE_MASK, timeout_ms))
        return false;
    detail::baco_rmw(rd, wr, kVega10BacoCntl, BACO_CNTL__BACO_EN_MASK, true);
    detail::baco_rmw(rd, wr, kVega10BacoCntl, BACO_CNTL__BACO_BIF_LCLK_SWITCH_MASK, true);
    detail::baco_rmw(rd, wr, kVega10BacoCntl, BACO_CNTL__BACO_DUMMY_EN_MASK, true);
    detail::baco_rmw(rd, wr, kVega10ThmBacoCntl, THM_BACO_CNTL__BACO_SOC_VDCI_RESET_MASK, true);
    detail::baco_rmw(rd, wr, kVega10ThmBacoCntl, THM_BACO_CNTL__BACO_SMNCLK_MUX_MASK, true);
    detail::baco_rmw(rd, wr, kVega10ThmBacoCntl, THM_BACO_CNTL__BACO_ISO_EN_MASK, true);
    detail::baco_rmw(rd, wr, kVega10ThmBacoCntl, THM_BACO_CNTL__BACO_AEB_ISO_EN_MASK, true);
    detail::baco_rmw(rd, wr, kVega10ThmBacoCntl, THM_BACO_CNTL__BACO_ANA_ISO_EN_MASK, true);
    detail::baco_rmw(rd, wr, kVega10ThmBacoCntl, THM_BACO_CNTL__BACO_SOC_REFCLK_OFF_MASK, true);
    detail::baco_rmw(rd, wr, kVega10BacoCntl, BACO_CNTL__BACO_POWER_OFF_MASK, true);
    sleep_ms(5);
    detail::baco_rmw(rd, wr, kVega10ThmBacoCntl, THM_BACO_CNTL__BACO_RESET_EN_MASK, true);
    detail::baco_rmw(rd, wr, kVega10ThmBacoCntl, THM_BACO_CNTL__BACO_PWROKRAW_CNTL_MASK, false);
    return detail::baco_wait(rd, sleep_ms, kVega10BacoCntl, BACO_CNTL__BACO_MODE_MASK, BACO_CNTL__BACO_MODE_MASK,
                             timeout_ms);
}

// Exits BACO (exit_baco_tbl + clean_baco_tbl). Only NBIF and THM_BACO_CNTL are accessed.
// Leaves BIOS_SCRATCH_6 and BIOS_SCRATCH_7 cleared so the card takes a full cold POST afterward.
template <class Read, class Write, class Sleep>
bool vega10_baco_exit(Read rd, Write wr, Sleep sleep_ms, uint32_t timeout_ms = 5000) {
    if (!vega10_in_baco(rd)) return false;

    sleep_ms(20); // HW requires >= 20 ms between regulator off and on (vega10_baco_set_state)
    detail::baco_rmw(rd, wr, kVega10BacoCntl, BACO_CNTL__BACO_POWER_OFF_MASK, false);
    sleep_ms(10);
    detail::baco_rmw(rd, wr, kVega10ThmBacoCntl, THM_BACO_CNTL__BACO_SOC_REFCLK_OFF_MASK, false);
    detail::baco_rmw(rd, wr, kVega10ThmBacoCntl, THM_BACO_CNTL__BACO_ANA_ISO_EN_MASK, false);
    detail::baco_rmw(rd, wr, kVega10ThmBacoCntl, THM_BACO_CNTL__BACO_AEB_ISO_EN_MASK, false);
    detail::baco_rmw(rd, wr, kVega10ThmBacoCntl, THM_BACO_CNTL__BACO_ISO_EN_MASK, false);
    detail::baco_rmw(rd, wr, kVega10ThmBacoCntl, THM_BACO_CNTL__BACO_PWROKRAW_CNTL_MASK, true);
    detail::baco_rmw(rd, wr, kVega10ThmBacoCntl, THM_BACO_CNTL__BACO_SMNCLK_MUX_MASK, false);
    detail::baco_rmw(rd, wr, kVega10ThmBacoCntl, THM_BACO_CNTL__BACO_SOC_VDCI_RESET_MASK, false);
    detail::baco_rmw(rd, wr, kVega10ThmBacoCntl, THM_BACO_CNTL__BACO_EXIT_MASK, true);
    detail::baco_rmw(rd, wr, kVega10ThmBacoCntl, THM_BACO_CNTL__BACO_RESET_EN_MASK, false);
    if (!detail::baco_wait(rd, sleep_ms, kVega10ThmBacoCntl, THM_BACO_CNTL__BACO_EXIT_MASK, 0, timeout_ms))
        return false;
    detail::baco_rmw(rd, wr, kVega10ThmBacoCntl, THM_BACO_CNTL__BACO_SB_AXI_FENCE_MASK, false);
    detail::baco_rmw(rd, wr, kVega10BacoCntl, BACO_CNTL__BACO_DUMMY_EN_MASK, false);
    detail::baco_rmw(rd, wr, kVega10BacoCntl, BACO_CNTL__BACO_BIF_LCLK_SWITCH_MASK, false);
    detail::baco_rmw(rd, wr, kVega10BacoCntl, BACO_CNTL__BACO_EN_MASK, false);
    if (!detail::baco_wait(rd, sleep_ms, kVega10BacoCntl, BACO_CNTL__BACO_MODE_MASK, 0, timeout_ms)) return false;

    // clean_baco_tbl (vega10_baco.c)
    wr(kVega10BiosScratch6, 0);
    wr(kVega10BiosScratch7, 0);
    return true;
}

} // namespace windfall::amdgpu

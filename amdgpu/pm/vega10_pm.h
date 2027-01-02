/* SPDX-License-Identifier: MIT */
/* What the start of a Vega 10 (gfx9.cpp) and its power management (SMU 9) agree on. */
#pragma once
#include "windfall_pm.h"
#ifdef __cplusplus
extern "C" {
#endif
#define VEGA10_PM_TABLE_BYTES 0x1d000 /* what the SMU's five tables take, in pages of 4 KiB */
struct vega10_pm_dev {
    const struct windfall_pm_host *host; /* registers, VBIOS and the user's limits */
    /* VRAM for the tables the SMU reads and writes: the CPU's view of it and its GPU address, a multiple of 4096.
     * The SMU keeps using it: nothing else may be there until the card is reset. */
    volatile uint8_t *tables;
    uint64_t tables_mc;
    uint32_t tables_bytes;
    void *card;                          /* for the next two */
    void (*flush)(void *card);           /* CPU stores reach VRAM */
    void (*invalidate)(void *card);      /* CPU loads see what the card wrote */
    int running;                         /* vega10_pm_start sets it: the SMU controls the clocks */
    uint32_t bios_bytes;                 /* size of host->bios, 0: 64 KiB */
    uint32_t answer_ms;                  /* how long the SMU may take for an answer, 0: 3000 */
};
/* After the PSP loaded the RLC's and the SMU's firmware and the data fabric's clock gating is on (its registers don't
 * answer any more once DPM runs); before the RLC and the gfx ring start. Returns 0 on success. After a failure it has
 * called vega10_pm_safe. */
int vega10_pm_start(struct vega10_pm_dev *dev);
/* A start that failed, at any point after the PSP's ring exists, also if vega10_pm_start itself failed or never ran: the
 * lowest engine clock from now on. The command processor is halted already. Uses only registers. Returns 0 if the
 * engine is at its boot clock or held at its lowest level; otherwise the card may draw full power: switch it off. */
int vega10_pm_safe(struct vega10_pm_dev *dev);
/* Prints clocks, temperatures, fan and power of a card whose power management runs, from any process. sclk_mhz and
 * mclk_mhz: hold the highest level up to this clock, 0: free it again, below 0: leave it. */
int vega10_pm_clocks(struct vega10_pm_dev *dev, int sclk_mhz, int mclk_mhz);
/* Reads busy percentage (0..100) and edge temperature (C) without needing the VBIOS. Returns 0 on success. */
int vega10_pm_load(struct vega10_pm_dev *dev, int *percent, int *celsius);
#ifdef __cplusplus
}
#endif

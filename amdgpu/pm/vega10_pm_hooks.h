/* SPDX-License-Identifier: MIT */
/* Between windfall_pm.c, which has the functions that Linux's code calls, and vega10_pm.c. */
#pragma once
#include "windfall_pm.h"
#include <stdbool.h>
void windfall_pm_set_host(const struct windfall_pm_host *host); /* for the ATOM calls */
uint32_t vega10_pm_xclk(void);
void vega10_pm_rlc_safe_mode(bool on);
int vega10_pm_bo_create(unsigned long size, uint64_t *mc, void **cpu);

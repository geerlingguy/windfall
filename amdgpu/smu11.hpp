// SPDX-License-Identifier: MIT
#pragma once
// The interface of the SMU's firmware (Linux v6.18, MIT, Copyright Advanced Micro Devices, Inc.): Navi 22's
// (sienna_cichlid), or with GFX10_1 Navi 14's (navi10). What only differs in its name goes by Navi 22's here.
#if GFX10_1
#include "pm/swsmu/inc/pmfw_if/smu11_driver_if_navi10.h"
#include "pm/swsmu/inc/pmfw_if/smu_v11_0_ppsmc.h"
#define PPSMC_MSG_GetRunningSmuFeaturesLow PPSMC_MSG_GetEnabledSmuFeaturesLow
#define PPSMC_MSG_GetRunningSmuFeaturesHigh PPSMC_MSG_GetEnabledSmuFeaturesHigh
#define PPSMC_MSG_RunDcBtc PPSMC_MSG_RunBtc
using Metrics = SmuMetrics_t; // of Navi 14 firmware after 53.31.0 (navi1x_get_smu_metrics_data)
#else
#include "pm/swsmu/inc/pmfw_if/smu11_driver_if_sienna_cichlid.h"
#include "pm/swsmu/inc/pmfw_if/smu_v11_0_7_ppsmc.h"
using Metrics = SmuMetrics_V2_t; // of Navi 22 firmware from 65.45.0 on (sienna_cichlid_get_smu_metrics_data)
#endif

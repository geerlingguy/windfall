// SPDX-License-Identifier: MIT
// The tables that the GuC reads when it starts. Names and layout are those of Linux 6.18's xe driver (MIT).
#pragma once
#include <cstddef>
#include <cstdint>

namespace windfall::intel {

// xe_guc_fwif.h
struct RegisterSet {
    uint32_t address;
    uint16_t count, reserved;
};
struct Ads { // guc_ads
    RegisterSet registers[16][32];
    uint32_t reserved0, policies, system, reserved1, control;
    uint32_t goldenContext[16], engineStateSize[16];
    uint32_t privateData, faultQueues;
    uint32_t captureInstance[2][16], captureClass[2][16], captureGlobal[2];
    uint32_t workaroundsLow, workaroundsHigh, workaroundsSize, reserved[11];
};
struct Policies { // guc_policies
    uint32_t queueDepth[16], promoteTime, valid, workItems, flags, reserved[4];
};
struct System { // guc_gt_system_info
    uint8_t engines[16][32];
    uint32_t enabled[16], generic[16];
};
#pragma pack(push, 4)
struct FaultQueues { // guc_um_init_params
    uint64_t timeout;
    uint32_t reserved[6];
    struct {
        uint64_t vram;
        uint32_t ggtt, size, reserved[4];
    } queues[3];
};
struct Tables { // __guc_ads_blob
    Ads ads;
    Policies policies;
    System system;
    uint32_t usage[16][32][8];
    FaultQueues faults;
};
#pragma pack(pop)
static_assert(sizeof(FaultQueues) == 128 && offsetof(Tables, faults) == 4572 + 96 + 640 + 16384);
static_assert(offsetof(Ads, privateData) == 4244 && sizeof(Ads) == 4572 && sizeof(Policies) == 96 && sizeof(System) == 640);

} // namespace windfall::intel

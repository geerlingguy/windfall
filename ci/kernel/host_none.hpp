// SPDX-License-Identifier: MIT
#pragma once
// CI: no optional part, the smallest module.
#include "windfall_abi.h"
#include "kpi_stub.hpp"
#define WF_HOST_CAPS 0
#define WF_HOST_IOGPU 1
#define WF_HOST_PROGRAM_AGP 0
#define WF_HOST_LATE_POST 0
#define WF_HOST_LOG "[windfall] "
namespace windfall::host {
inline uint64_t bus_addr(uint64_t phys) { return phys; }
inline bool before_register() { return true; }
struct RegisterGuard {};
} // namespace windfall::host

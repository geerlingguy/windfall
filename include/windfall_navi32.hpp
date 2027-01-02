// SPDX-License-Identifier: MIT
#pragma once
#include <stdint.h>

namespace windfall::amdgpu {
// amdgpu.ids: 747e is shared with the RX 7800 XT, RX 7800M and RX 7700.
constexpr bool is_navi32(uint16_t device, uint8_t revision) {
    return device == 0x7470 || (device == 0x747e && revision == 0xff);
}
} // namespace windfall::amdgpu

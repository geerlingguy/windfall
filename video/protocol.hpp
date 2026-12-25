// SPDX-License-Identifier: MIT
#pragma once
// How a program asks `windfall-amdgpu video` to encode. One connection to its socket is one stream. The service owns the
// stream's buffers in VRAM; the program maps VRAM itself, writes its pictures there (NV12) and reads the coded ones back.
// The program writes the parameter sets too (vcn::headers): the service's pictures come without.
#include <cstdint>

#include "vcn_encode.hpp"

namespace windfall::video {

constexpr const char *kSocket = "/var/run/org.windfall.video.sock";
constexpr uint32_t kVersion = 1, kSlots = 3; // pictures of one stream that may be on their way

enum What : uint32_t { OPEN = 1, ENCODE = 2 }; // OPEN comes first, and once
struct Request {
    uint32_t version = kVersion, what = 0;
    uint32_t slot = 0, key = 0; // ENCODE: which picture, and whether it has to be a key frame
    vcn::Format format{};       // OPEN
};
struct Reply {
    uint32_t ok = 0;
    uint32_t bytes = 0, key = 0;                    // ENCODE
    uint64_t input[kSlots]{}, bitstream[kSlots]{}; // OPEN: offsets in VRAM; vcn::Layout has the sizes
};

} // namespace windfall::video

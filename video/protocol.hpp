// SPDX-License-Identifier: MIT
#pragma once
// How a program asks `windfall-amdgpu video` to encode or decode. One connection to its socket is one stream. The service
// owns the stream's buffers in VRAM; the program maps VRAM itself, writes its pictures there and reads the results back.
// Encoding: NV12 in. The program writes the parameter sets too (vcn::headers): the service's pictures come without.
// Decoded pictures come through shared memory if the card reaches RAM, because the CPU reads VRAM slowly.
// Decoding: slices in, each with a start code. The program reads the headers (stream.hpp) and keeps track of references.
#include <cstdint>

#include "vcn_decode.hpp"

namespace windfall::video {

constexpr const char *kSocket = "/var/run/org.windfall.video.sock";
constexpr uint32_t kVersion = 3, kSlots = 3; // pictures of one stream that may be on their way

enum What : uint32_t { OPEN = 1, ENCODE = 2, OPEN_DECODER = 3, DECODE = 4 }; // one of the OPENs comes first, and once
struct Request {
    uint32_t version = kVersion, what = 0;
    uint32_t slot = 0, key = 0; // which buffers; ENCODE: whether it has to be a key frame
    vcn::Format format{};       // OPEN
    vcn::CodedFormat coded{};   // OPEN_DECODER
}; // DECODE: a vcn::Picture follows
struct Reply {
    uint32_t ok = 0;
    uint32_t bytes = 0, key = 0;                    // ENCODE
    uint64_t pictures[kSlots]{}, bitstream[kSlots]{}; // the OPENs: offsets in VRAM; vcn::Layout or CodedLayout has the sizes
    uint32_t shared = 0, unused = 0; // OPEN_DECODER: 1: a file descriptor follows, and the pictures are in what it maps
};

} // namespace windfall::video

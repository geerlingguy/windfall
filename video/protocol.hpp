// SPDX-License-Identifier: MIT
#pragma once
// How a program asks the card's service (`windfall-amdgpu video`, `windfall-nvidia serve`) to encode or decode. One connection to
// its socket is one stream. The service owns the stream's buffers in VRAM; the program maps VRAM itself, writes its pictures there
// and reads the results back. Decoded pictures come through shared memory if the card reaches RAM, because the CPU reads VRAM
// slowly. With an Nvidia card, and on a Mac with a card in a dock, everything goes through shared memory.
// Encoding: NV12 in. A program may ask for the next picture before the answer to an earlier one, one per slot; answers keep the order.
// The service's pictures come without parameter sets. The program writes them itself (vcn::headers), unless the
// answer to OPEN brings some.
// Decoding: slices in, each with a start code. The program reads the headers (stream.hpp) and keeps track of references.
#include <cstdint>
#include <cstdlib>

#include "vcn_decode.hpp"

namespace windfall::video {

constexpr const char *kSocket = "/var/run/org.windfall.video.sock";
// WINDFALL_VIDEO_SOCKET: another one, for a service that doesn't run as root (hosts/mac)
inline const char *socket_path() {
    const char *other = getenv("WINDFALL_VIDEO_SOCKET");
    return other && *other ? other : kSocket;
}
// A sandboxed app reaches no socket but one in its own container, which is what macOS gives it as HOME
constexpr const char *kDoor = "/tmp/windfall.sock";
constexpr uint32_t kDoorBytes = 104; // sockaddr_un's
constexpr uint32_t kVersion = 4, kSlots = 3; // pictures of one stream that may be on their way

enum Shared : uint32_t { NOTHING = 0, PICTURES = 1, EVERYTHING = 2 }; // PICTURES: the program can only read them
enum What : uint32_t { OPEN = 1, ENCODE = 2, OPEN_DECODER = 3, DECODE = 4, DOOR = 5 }; // one of the OPENs comes first, and once
// DOOR, only `windfall-amdgpu video`, from its own user: a path of kDoorBytes follows, and the service listens there too, until it ends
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
    uint32_t shared = 0;     // the OPENs: not NOTHING: a file descriptor follows, and the offsets of what is shared are in what it maps
    uint32_t parameters = 0; // OPEN: so many bytes of parameter sets follow then, with start codes
};

} // namespace windfall::video

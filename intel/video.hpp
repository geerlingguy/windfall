// SPDX-License-Identifier: MIT
// The card's video engines at work. decode.hpp says what they are told. They belong to the video part, which has a GuC of its own; a
// copy engine of the graphics part brings the pictures out of their tiles.
#pragma once
#include "decode.hpp"
#include "displays.hpp"

#include <atomic>
#include <mutex>

namespace windfall::intel {

// Use it from any thread. `part` belongs to it from then on. Before Shared::handoff(), if there is one
class VideoEngines {
public:
    // vram, bytes: what sessions get pieces of, in whole 2 MiB. copies: the number of a context of the graphics part's that nobody else has
    VideoEngines(Guc &part, Guc &graphics, uint32_t copies, uint64_t vram, uint64_t bytes);
    size_t decoders() const { return engines_.size(); }
    void through(std::function<void(uint32_t)> kernel) { copier_.through(std::move(kernel)); } // after the handoff, and {} before the GuC is taken back
    Bus &bus() { return bus_; }

    // Commands at an offset in VRAM, with their end. False: `problem` says why
    bool run(uint32_t which, uint64_t commands, std::string &problem);
    // An NV12 or P010 surface to rows, in host memory (a bus address) or VRAM. All in bytes and lines
    struct Surface { uint64_t vram; uint32_t pitch, rows; };
    struct Rows { uint64_t address; uint32_t pitch, rows; bool host; };
    bool copy(const Surface &from, const Rows &to, uint32_t width, uint32_t height, std::string &problem);
    static uint64_t address(uint64_t vram) { return Shared::kAddress + vram; } // for the engines
    uint64_t busy_us() const { return busy_; }

private:
    struct Engine {
        std::unique_ptr<Queue> queue;
        std::mutex mutex{};
        std::atomic<bool> lost{false};
    };
    static constexpr uint32_t kTimeout = 2000000; // us
    Bus &bus_;
    Guc &part_;
    std::mutex partMutex_, copyMutex_;
    Space space_;
    Copier copier_;
    std::vector<std::unique_ptr<Engine>> engines_;
    std::atomic<uint64_t> busy_{0};
};

// Where sessions get their memory from
struct VideoMemory {
    struct Piece {
        uint64_t address = 0; // an offset in VRAM, or on the bus; a multiple of 4 KiB
        uint8_t *cpu = nullptr; // host memory. Without one the pictures take the slow way out of VRAM
        uint64_t handle = 0;
    };
    std::function<bool(uint64_t bytes, bool host, Piece &)> allocate;
    std::function<void(const Piece &)> release;
};

class DecodeSession {
public:
    DecodeSession(VideoEngines &engines, const VideoMemory &memory, uint32_t which, const vcn::CodedFormat &format);
    ~DecodeSession();
    DecodeSession(const DecodeSession &) = delete;
    bool open();
    // The slices as video/stream.hpp makes them; the picture comes as vcn::CodedLayout has it
    bool decode(const uint8_t *slices, const vcn::Picture &picture, uint8_t *out);
    const std::string &problem() const { return problem_; } // of the last picture; it can be there although one came out
    const vcn::CodedLayout &layout() const { return out_; }
    uint64_t card_us() const { return card_; }
    uint64_t copy_us() const { return copy_; } // the part of card_us() that brought pictures out

private:
    static constexpr uint32_t kStatus = 0, kCommands = 0x1000, kCommandBytes = 1 << 20; // then the slices, then decode.hpp's
    void write(uint64_t at, const void *data, size_t bytes);
    VideoEngines &engines_;
    const VideoMemory &memory_;
    const uint32_t which_;
    const vcn::CodedFormat f_;
    const Decode decoder_;
    const vcn::CodedLayout out_;
    const uint64_t slicesAt_ = kCommands + kCommandBytes + Queue::kAhead, sessionAt_;
    VideoMemory::Piece vram_, host_;
    std::string problem_;
    uint64_t card_ = 0, copy_ = 0;
};

// Decodes each file to FILE.yuv, in the order of showing. Returns how many went wrong
uint32_t decode_files(VideoEngines &engines, const VideoMemory &memory, const std::vector<std::string> &files);

} // namespace windfall::intel

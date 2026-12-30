// SPDX-License-Identifier: MIT
// The monitors on the host's own ports, while the card draws the desktop (the Pi 5): the card's copy engine writes each finished
// frame into the hidden one of the host's two buffers in RAM, and the host shows it. The pointer is the host's own.
#pragma once
#include "mirror.hpp"

namespace windfall::nvidia {

class HostMonitors {
public:
    struct Target {
        uint64_t picture = 0; // on the bus, 32-bit XRGB
        uint32_t width = 0, height = 0, pitch = 0, index = 0;
        uint32_t surface = 0; // the IOSurface that WindowServer swapped in last
    };
    enum class Answer { Yes, Wait, NoMonitor };
    struct Host {
        std::function<Answer(uint32_t display, Target &)> target; // the hidden buffer
        std::function<bool(uint32_t display, uint32_t index)> flip;
        std::function<uint64_t(uint64_t)> push; // these three as Mirror's
        std::function<bool(uint64_t)> done;
        std::function<Mirror::Drawn(uint32_t surface)> drawn;
        std::function<void(uint32_t display, uint32_t slots)> holds;
    };
    static constexpr uint32_t kBuffers = 4; // to add to those of the card's monitors, for each display

    HostMonitors(Compute &compute, Bus &bus, uint32_t count, Host host); // after Compute::start(), before share()
    // about once a millisecond. pictures: where the renderer's buffers are, so far apart
    void tick(uint64_t pictures, uint64_t step);
    uint64_t copies() const { return copies_; }

private:
    struct One {
        uint64_t address[2] = {}, from[2] = {}, size[2] = {}; // the host's two buffers, as the card sees them
        Compute::Buffer commands;
        uint64_t sequence = 0;                 // of the copy that runs, or 0
        uint32_t index = 0, next = 0, shown = 0; // slots, from 1; 0: none
        uint32_t rest = 0;                     // ticks until it is asked again
        bool said = false;
    };
    void tick(uint32_t display, uint64_t pictures, uint64_t step);
    uint64_t reach(One &o, const Target &t);

    Compute &c_;
    Bus &bus_;
    Host host_;
    std::vector<One> all_;
    uint64_t copies_ = 0;
};

} // namespace windfall::nvidia

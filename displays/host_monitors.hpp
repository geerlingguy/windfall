// SPDX-License-Identifier: MIT
// The monitors on the host's own ports, while the card draws the desktop (the Pi 5): the card's copy engine writes each finished
// frame into the hidden one of the host's two buffers in RAM, and the host shows it. The pointer is the host's own.
#pragma once
#include "mirror.hpp"

namespace windfall::displays {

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
        std::function<Mirror::Drawn(uint32_t surface)> drawn; // as Mirror's
        std::function<void(uint32_t display, uint32_t slots)> holds;
    };
    static constexpr uint32_t kBuffers = 4; // to add to those of the card's monitors, for each display

    HostMonitors(std::vector<std::unique_ptr<Copier>> copiers, Host host); // one for each display
    // about once a millisecond. pictures: where the renderer's buffers are, so far apart
    void tick(uint64_t pictures, uint64_t step);
    bool monitor() const; // a port has one
    uint64_t copies() const { return copies_; }

private:
    struct One {
        std::unique_ptr<Copier> copier;
        bool copying = false;
        uint32_t index = 0, next = 0, shown = 0; // slots, from 1; 0: none
        uint32_t rest = 0;                     // ticks until it is asked again
        bool said = false;
        bool there = false; // a monitor
    };
    void tick(uint32_t display, uint64_t pictures, uint64_t step);

    Host host_;
    std::vector<One> all_;
    uint64_t copies_ = 0;
};

} // namespace windfall::displays

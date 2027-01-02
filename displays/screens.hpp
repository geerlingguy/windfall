// SPDX-License-Identifier: MIT
// A display of the host's for each of several monitors on the card. A monitor that is plugged in gets the first free display; one that
// is unplugged takes its display along, unless no other monitor is left, on the host's own ports either: that one waits for the next.
// Monitors beyond the displays stay dark. The displays share their buffers: the renderer may draw any one's frame into any that no
// monitor shows.
#pragma once
#include "screen.hpp"

#include <functional>
#include <memory>
#include <vector>

namespace windfall::displays {

class Screens {
public:
    // For each display: one that is shown, one that is next, one that is being drawn or copied, and one more because a frame stays
    // until its framebuffer gets another
    static constexpr uint32_t kBuffers = 4;
    using Host = std::function<ScreenHost(uint32_t display, const Screen &screen)>; // a new one for each monitor
    Screens(Heads &heads, const Allocate &allocate, uint32_t count, Host host, Screen::Port port = Screen::Any, uint32_t more = 0); // more: buffers for others
    void tick(); // about once a millisecond
    void elsewhere(bool monitor) { memory_->elsewhere = monitor; } // the host's own port has one, with a display of its own
    uint32_t lit() const; // the displays that have a monitor, as bits
    const Screen &screen(uint32_t display) const { return *all_[display].screen; }
    uint32_t vram_mib() const { return uint32_t(memory_->buffers >> 20); }
    uint32_t buffer_mib() const { return memory_->mib; }
    uint32_t buffers() const { return memory_->count; } // of all displays
    uint32_t frames() const;

private:
    struct One {
        std::unique_ptr<Screen> screen;
        bool lit = false;
    };
    void end(uint32_t display, const char *why);
    void look_for_monitors();

    Heads &d_;
    Host host_;
    Screen::Port port_;
    std::shared_ptr<ScreenMemory> memory_;
    std::function<std::unique_ptr<Screen>(uint32_t)> make_;
    std::vector<One> all_;
    uint32_t ticks_ = 0, looks_, frames_ = 0; // looks: so many more, one a second
};

} // namespace windfall::displays

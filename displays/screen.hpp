// SPDX-License-Identifier: MIT
// The macOS desktop on a monitor on the card's HDMI or DisplayPort. The renderer copies each frame into one of three buffers in VRAM
// (MALUM_GPU_SCANOUT, renderer/metal/rwa/malum_gpud.c), the kernel says which one belongs to the framebuffer that WindowServer
// swapped in last and where the pointer is (WF_SEL_SCREEN), and this shows it. macOS offers the monitor's modes and picks one.
#pragma once
#include "card.hpp"
#include "windfall_abi.h"

#include <functional>
#include <memory>

namespace windfall::displays {

struct ScreenHost { // the kernel; each throws std::runtime_error if it doesn't answer
    struct Pick { uint32_t serial, index, width, height; }; // serial: changes with each; the size: of the frames
    struct State { uint32_t slot; int32_t x, y; bool pointer, off = false; }; // slot: + 1, 0 for none yet; off: no signal to the monitor
    std::function<void(const wf_display &)> modes; // a monitor is there
    std::function<Pick()> wanted;
    std::function<void()> hold;            // a mode change begins
    std::function<void(uint32_t)> shown;   // and is over; the rate in mHz
    std::function<State(uint64_t)> state;  // the argument: where in VRAM the pointer's picture goes
    // A stock Mac (nvidia/mac_screen.hpp), which draws a display of its own for the monitor: which of its modes to use, for good
    std::function<size_t(const std::vector<Mode> &)> choose;
    // Or none: always the frame that was swapped in. Otherwise the buffer to turn to from the one shown, or 0 (wf_ahead_next())
    std::function<uint32_t(uint32_t reads, uint32_t shown, uint32_t swapped)> next;
    std::function<void(uint32_t)> taken; // no buffer but this slot's is on the monitor any more
    // A host with a display for each of several monitors (Screens); all may be missing
    std::function<void(uint32_t)> holds; // the buffers that are on the monitor or about to be, as bits: nothing may draw there
    std::function<void()> gone;          // the monitor was unplugged, so the display goes away
    bool modesFirst = false;             // the display exists only once modes() was called
};

// The buffers in VRAM, for one screen or shared by several
struct ScreenMemory {
    ScreenMemory(const Allocate &allocate, uint32_t mib, uint32_t count, uint32_t screens = 1);
    uint32_t others(uint32_t head) const { // the outputs that the other screens have
        uint32_t ids = 0;
        for (uint32_t i = 0; i < Heads::kMost; i++) ids |= i == head ? 0 : taken[i];
        return ids;
    }
    bool last(uint32_t head) const { return !elsewhere && !others(head); } // macOS would have no display without this screen's
    uint32_t black() const { return screens > 1 ? count + 1 : 1; } // a slot that is black at first; with several screens, always
    uint32_t mib, count, screens;
    uint64_t buffers = 0, glyphs = 0, cleared = 0; // cleared: so much of the black buffer
    uint32_t taken[Heads::kMost] = {}; // by each screen: an output's id
    bool elsewhere = false; // a monitor on the host's own port shows a display too
};

class Screen {
public:
    static constexpr uint32_t kBuffers = 3, kBufferMiB = 32; // or what the constructor is told
    static constexpr uint32_t kGlyphs = 3; // the pointer's picture, and room for mirror.cpp to make one
    enum Port { Hdmi, DisplayPort, Any }; // Any: the first with a monitor
    Screen(Heads &heads, const Allocate &allocate, uint32_t bufferMiB = kBufferMiB, uint32_t buffers = kBuffers);
    Screen(Heads &heads, std::shared_ptr<ScreenMemory> memory, uint32_t head); // one of several
    // Looks for a monitor, and shows black in a mode for the host's frames. False: there is none, or no mode fits
    bool begin(ScreenHost host, Port port = Hdmi);
    bool no_monitor() const { return !output_.id; } // begin() found none: it may be called again
    void tick(); // about once a millisecond
    bool waits() const { return gone_ && !withdrawn_; } // for a monitor, after its own was pulled out
    bool withdrawn() const { return withdrawn_; } // none came, and another screen or the host's own port has one: this one is over, and its display gone
    void withdraw(); // throws nothing. The host's last display stays
    uint32_t vram_mib() const { return uint32_t(memory_->buffers >> 20); } // where the renderer's buffers start
    uint64_t glyph() const { return glyph_; } // and the pointer's picture
    uint64_t buffer_bytes() const { return uint64_t(memory_->mib) << 20; }
    uint32_t buffers() const { return memory_->count; }
    uint32_t first_buffer() const { return memory_->screens > 1 ? head_ * kBuffers : 0; } // of the three that only this screen uses while the host's picture is copied
    uint32_t black() const { return memory_->black(); }
    uint32_t frames() const { return frames_; }
    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }
    uint32_t pitch() const; // in bytes
    const Monitor &monitor() const { return output_.monitor; }

private:
    Picture picture(uint32_t slot) const;
    bool set(const Mode &mode);
    void take(const Output &output); // and its modes
    const Output *find(const std::vector<Output> &outputs) const;
    void draw_black();
    void offer(); // the monitor's modes, to macOS
    void hold(uint32_t slots);
    void look_for_monitor(bool told); // told: by the firmware, that something changed on this port
    bool fits(uint32_t width, uint32_t height) const;

    Heads &d_;
    std::shared_ptr<ScreenMemory> memory_;
    const uint32_t head_ = 0;
    ScreenHost host_;
    Port port_ = Hdmi;
    Output output_;
    std::vector<Mode> modes_;
    Mode now_{};
    uint64_t glyph_ = 0;
    uint32_t width_ = 0, height_ = 0; // of the frames
    uint32_t before_ = 0; // the buffer that the monitor may still read while it turns to `shown_`
    uint32_t shown_ = 0, told_ = 0, served_ = 0, ticks_ = 0, frames_ = 0, changed_ = 0;
    uint32_t held_ = 0, goneAt_ = 0, wokeAt_ = 0; // held: as host_.holds has it
    bool offered_ = false, dark_ = false; // dark: DisplayPort's link doesn't train, tried again when the monitor answers; or no mode fits
    bool off_ = false; // macOS turned the display off
    bool told_none_ = false;
    bool withdrawn_ = false;
    bool gone_ = false; // the monitor was pulled out: the next one may be another
    ScreenHost::State last_{};
};

} // namespace windfall::displays

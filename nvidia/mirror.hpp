// SPDX-License-Identifier: MIT
// The host's own display on a monitor on the card, for a host whose GPU draws the desktop into RAM (the Pi 5: WF_SEL_SCANOUT).
// The card's copy engine fetches each new picture straight from the host's framebuffer, on a channel of this program's own, and
// Screen shows it. The host's pointer is a plane of its own, so its picture is copied beside, and the card's display engine moves it.
#pragma once
#include "screen.hpp"

#include <functional>

namespace windfall::nvidia {

class Mirror {
public:
    // What the host's display shows now; addresses on the bus
    struct View {
        uint64_t picture = 0; // 32-bit XRGB; 0: only the card draws this display, whose size and rate are the monitor's mode
        uint32_t width = 0, height = 0, pitch = 0, flips = 0, rate = 0; // rate: in mHz, or 0
        bool swaps = false;   // the host counts its flips, so without one the picture is the same
        uint64_t pointer = 0; // premultiplied ARGB; 0: none
        int32_t x = 0, y = 0; // in the display's pixels, also while it enlarges a smaller picture
        uint32_t pointerWidth = 0, pointerHeight = 0, pointerPitch = 0;
        bool off = false;     // macOS turned the display off: its monitor gets no signal
        uint32_t surface = 0; // the IOSurface that WindowServer swapped in last; 0: unknown
        uint32_t modeWidth = 0, modeHeight = 0; // of a display that mirrors another one: its own size, while the rest is the other's
        View mirroring(const View &other) const {
            View v = other;
            v.modeWidth = width, v.modeHeight = height, v.rate = rate, v.off = off;
            return v;
        }
    };
    // Whether the card draws the desktop itself (windfall_desktop.h), and into which of Screen's buffers it drew the surface
    struct Drawn { bool runs = false; uint32_t slot = 0, width = 0, height = 0; }; // slot: from 1; 0: none, so what is shown stays
    struct Host { // of one of its displays
        std::function<bool(View &)> look;         // false: nothing is shown
        std::function<uint64_t(uint64_t)> push;   // one entry for the ring (wf_nv_entry); its number
        std::function<bool(uint64_t)> done;       // whether that one has run
        std::function<Drawn(uint32_t surface)> drawn; // or none: only copies
        std::function<void(const wf_display &)> modes; // or none: the host can't take the monitor's size
        // or none; for a host with a display for each of several monitors, which exists only while modes() has one for it
        std::function<void(uint32_t)> holds; // as ScreenHost's
        std::function<void()> gone;
        bool own = false; // only the card draws it, and it takes the monitor's modes as they are
    };
    static constexpr uint32_t kGlyphBytes = WF_GLYPH_SIDE * WF_GLYPH_SIDE * 4;

    Mirror(Compute &compute, Bus &bus, Host host, const Mode &size = {}); // after Compute::start(), before share(). size: for the desktop, or 0
    ScreenHost screen_host(const Screen &screen);   // for screen.begin(), and again for its next one
    uint64_t copies() const { return copies_; }

private:
    static constexpr uint32_t kViews = 4; // framebuffers that stay mapped
    struct Range {
        uint64_t address = 0, from = 0, size = 0, used = 0;
    };
    template <size_t N> uint64_t reach(Range (&ranges)[N], uint64_t most, uint64_t bus, uint64_t size); // 0: too large
    ScreenHost::State state(uint64_t glyph);
    ScreenHost::Pick wanted();
    bool look(View &view); // with the size that is drawn: the host doesn't know that of the card's frames
    void point_at(ScreenHost::State &state, const View &view) const;

    Compute &c_;
    Bus &bus_;
    Host host_;
    Mode size_{};
    const Screen *screen_ = nullptr;
    std::vector<wf_mode> modes_;
    Compute::Buffer commands_;
    Range pictures_[kViews], pointers_[kViews];
    uint64_t uses_ = 0, copies_ = 0, sequence_ = 0; // sequence: of the copy that runs, or 0
    uint32_t next_ = 0, slot_ = 1, taken_ = 0;      // next: the slot that copy fills, or 0; slot: to show; taken: on the monitor
    uint32_t width_ = 0, height_ = 0, serial_ = 1;
    uint32_t modeWidth_ = 0, modeHeight_ = 0, rate_ = 0; // what the monitor should run at; rate 0: any
    uint32_t displayWidth_ = 0, displayHeight_ = 0; // the largest picture since the monitor's size was offered
    View last_{};                                   // that was copied
    uint64_t pictureAt_ = 0, pointerAt_ = 0;        // when, in microseconds
    Drawn drawn_;            // runs: the renderer has the buffers, so nothing is copied into them. The size: of its last known frame
    bool said_ = false;
    bool any_ = false, flips_ = false, pointer_ = false; // pointer: its picture is on the card
};

} // namespace windfall::nvidia

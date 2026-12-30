// SPDX-License-Identifier: MIT
#include "screen.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <utility>

namespace windfall::nvidia {
namespace {
bool same(const Mode &a, const Mode &b) { return a.clock == b.clock && a.htotal == b.htotal && a.vtotal == b.vtotal && a.hdisplay == b.hdisplay && a.vdisplay == b.vdisplay; }
constexpr uint32_t kWaking = 10240; // ticks in which a monitor may be silent after its standby
constexpr uint32_t kPatience = 2048; // ticks, about 2 s, for a cable that moves to another port
uint32_t pitch_of(uint32_t width) { return (width + 63) / 64 * 64 * 4; } // as the renderer's
} // namespace

bool Screen::fits(uint32_t width, uint32_t height) const { return width && height && uint64_t(pitch_of(width)) * height <= uint64_t(memory_->mib) << 20; }
uint32_t Screen::pitch() const { return pitch_of(width_); }

ScreenMemory::ScreenMemory(Compute &c, uint32_t mib, bool far, uint32_t count, uint32_t screens) : mib(mib), count(count), screens(screens) {
    const uint32_t all = std::max(count, black());
    const auto area = c.show_area(uint64_t(all) * mib << 20, uint64_t(screens) * Screen::kGlyphs * WF_GLYPH_SIDE * WF_GLYPH_SIDE * 4, far);
    buffers = area.pictures, glyphs = area.rest;
}
Screen::Screen(Compute &compute, Display &display, uint32_t bufferMiB, bool far, uint32_t buffers)
    : Screen(display, std::make_shared<ScreenMemory>(compute, bufferMiB, far, buffers), 0) {}
Screen::Screen(Display &display, std::shared_ptr<ScreenMemory> memory, uint32_t head)
    : d_(display), memory_(std::move(memory)), head_(head), glyph_(memory_->glyphs + uint64_t(head) * kGlyphs * WF_GLYPH_SIDE * WF_GLYPH_SIDE * 4) {}
Display::Picture Screen::picture(uint32_t slot) const { return {memory_->buffers + (uint64_t(slot - 1) * memory_->mib << 20), width_, height_, pitch_of(width_)}; }
void Screen::draw_black() {
    const Display::Picture p = picture(black());
    if (memory_->screens == 1) return d_.draw_black(p);
    // Only once, and enough for most sizes at the start: the CPU does it, and the other screens stand still
    const uint64_t most = uint64_t(memory_->mib) << 20, size = std::min(most, std::max<uint64_t>(uint64_t(p.pitch) * p.height, 2560 * 1440 * 4));
    if (size > memory_->cleared) d_.draw_black({p.vram + memory_->cleared, 1, 1, uint32_t(size - memory_->cleared)});
    memory_->cleared = std::max(memory_->cleared, size);
}
void Screen::hold(uint32_t slots) {
    if (host_.holds && held_ != slots) host_.holds(slots);
    held_ = slots;
}
void Screen::withdraw() {
    withdrawn_ = true;
    memory_->taken[head_] = 0;
    for (const auto f : {+[](Screen &s) { s.d_.hide(s.head_); }, +[](Screen &s) { s.hold(0); }, +[](Screen &s) { if (s.host_.gone && s.memory_->others(s.head_)) s.host_.gone(); }})
        try {
            f(*this);
        } catch (const Error &e) {
            printf("%s\n", e.what()), fflush(stdout);
        }
}

bool Screen::set(const Mode &m) {
    if (width_ > m.hdisplay || height_ > m.vdisplay) return false; // the display engine only enlarges
    host_.hold();
    now_ = m;
    if (!shown_ && memory_->screens > 1) draw_black(); // perhaps larger than the last
    try {
        d_.show(output_, m, picture(shown_ ? shown_ : black()), head_);
        dark_ = false;
    } catch (const Error &e) {
        host_.shown(m.millihertz()); // macOS doesn't wait for the monitor
        if (!output_.display_port()) throw;
        if (!dark_) printf("the monitor stays dark for now: %s\n", e.what()), fflush(stdout);
        return dark_ = true;
    }
    last_ = {}; // the pointer is hidden again
    host_.shown(m.millihertz());
    printf("the desktop, %ux%u, is on %s at %ux%u, %.2f Hz\n", width_, height_, output_.name().c_str(), m.hdisplay, m.vdisplay, m.millihertz() / 1e3);
    if (const DpLink link = d_.link(head_); link.lanes) printf("its link: %u lanes at %.2f Gbit/s\n", link.lanes, link.rate * 0.27);
    printf(d_.sound(head_) ? "the monitor can play sound\n" : "the monitor has no sound\n");
    fflush(stdout);
    return true;
}

const Display::Output *Screen::find(const std::vector<Display::Output> &outputs) const {
    const auto o = std::find_if(outputs.begin(), outputs.end(), [&](const auto &x) { return !(memory_->others(head_) & x.id) && x.connected && x.monitorKnown && (port_ == Any || x.hdmi_port() == (port_ == Hdmi)); });
    return o == outputs.end() ? nullptr : &*o;
}
void Screen::take(const Display::Output &o) {
    output_ = o;
    memory_->taken[head_] = o.id;
    modes_.clear();
    for (const Mode &m : output_.monitor.modes)
        if (output_.can_send(m) && fits(m.hdisplay, m.vdisplay) && m.hdisplay >= 640 && m.vdisplay >= 480 && modes_.size() < WF_DISPLAY_MAX_MODES) modes_.push_back(m);
}

// A monitor that is pulled out, and the next one, which may be another or on another port. The card goes on sending its picture
// meanwhile
void Screen::look_for_monitor(bool told) {
    if (!gone_) {
        if (d_.connected(output_) && (!told || d_.same_monitor(output_))) return;
        gone_ = true, goneAt_ = ticks_;
        printf("the monitor %s is gone from %s\n", output_.monitor.name, output_.name().c_str()), fflush(stdout);
        return;
    }
    try {
        const auto outputs = d_.outputs(memory_->others(head_));
        const auto *const o = find(outputs);
        if (!o) return;
        if (o->id == output_.id && !memcmp(o->edid, output_.edid, sizeof o->edid)) {
            set(now_); // it may have forgotten its link, or that it can play sound
        } else {
            take(*o);
            printf("the monitor %s is on %s now\n", output_.monitor.name, output_.name().c_str()), fflush(stdout);
            offered_ = modes_.empty(); // macOS gets its modes, and picks one
            bool lit = false;
            for (const bool exactly : {true, false})
                for (const Mode &m : modes_)
                    if (!lit && (!exactly || (m.hdisplay == width_ && m.vdisplay == height_))) lit = set(m);
            if (!lit) d_.hide(head_), dark_ = true;
        }
        gone_ = false;
    } catch (const Error &e) { // pulled out again, or not ready yet
        printf("the monitor isn't ready: %s\n", e.what()), fflush(stdout);
    }
}

bool Screen::begin(ScreenHost host, Port port) {
    host_ = std::move(host), port_ = port;
    const auto outputs = d_.outputs(memory_->others(head_));
    const auto *const o = find(outputs);
    if (!o) {
        if (!std::exchange(told_none_, true)) printf("no %smonitor on %s\n", memory_->others(head_) ? "other " : "", port == Hdmi ? "HDMI" : port == DisplayPort ? "DisplayPort" : "the card");
        return false;
    }
    take(*o);
    if (host_.choose) {
        if (modes_.empty()) return printf("no picture on the card: %s has no mode that this can send\n", output_.monitor.name), false;
        const Mode m = modes_[std::min(host_.choose(modes_), modes_.size() - 1)];
        width_ = m.hdisplay, height_ = m.vdisplay;
        draw_black();
        d_.pointer_image(glyph_, head_);
        return set(m);
    }
    if (modes_.empty() && host_.modesFirst) return printf("no picture on the card: %s has no mode that this can send\n", output_.monitor.name), memory_->taken[head_] = 0, false;
    if (host_.modesFirst) offer();
    const ScreenHost::Pick pick = host_.wanted();
    served_ = pick.serial;
    width_ = pick.width;
    height_ = pick.height;
    if (!fits(width_, height_)) return printf("no picture on the card: macOS draws %ux%u\n", width_, height_), false;
    draw_black();
    d_.pointer_image(glyph_, head_);
    if (pick.index < modes_.size() && set(modes_[pick.index])) return true;
    for (const bool exactly : {true, false})
        for (const Mode &m : modes_)
            if ((!exactly || (m.hdisplay == width_ && m.vdisplay == height_)) && set(m)) return true;
    if (memory_->screens > 1 && !modes_.empty()) { // black until macOS draws what fits
        if (!offered_) offer();
        now_ = modes_[0];
        return dark_ = true;
    }
    printf("no picture on the card: no mode of %s's is as large as macOS's %ux%u\n", output_.monitor.name, width_, height_);
    return false;
}

void Screen::offer() {
    offered_ = true;
    wf_display d{};
    d.count = uint32_t(modes_.size());
    memcpy(d.edid, output_.edid, sizeof d.edid);
    for (size_t i = 0; i < modes_.size(); i++) {
        const Mode &m = modes_[i];
        d.modes[i] = {m.clock, m.hdisplay, m.hsync_start, m.hsync_end, m.htotal, m.vdisplay, m.vsync_start, m.vsync_end, m.vtotal, uint32_t(m.nhsync) | uint32_t(m.nvsync) << 1};
    }
    host_.modes(d);
}

void Screen::tick() {
    if (!now_.clock) return;
    const ScreenHost::State s = host_.state(glyph_);
    if (s.off != off_) {
        off_ = s.off;
        printf("%s: macOS turned the display %s\n", output_.monitor.name, off_ ? "off" : "on"), fflush(stdout);
        if (off_) d_.hide(head_), d_.standby(output_), last_ = {};
        else wokeAt_ = std::max(ticks_, 1u), set(now_);
    }
    if (off_) return;
    if (host_.next && before_ && (dark_ || d_.settled(head_))) before_ = 0;
    const uint32_t reads = 1u << shown_ | 1u << before_; // bit 0: none
    const uint32_t next = host_.next ? host_.next(reads, shown_, s.slot) : s.slot;
    if (next && next <= std::max(memory_->count, black()) && next != shown_) {
        hold(held_ | 1u << (next - 1));
        if (dark_ || d_.flip(picture(next), head_)) before_ = shown_, shown_ = next, frames_ += !dark_;
    }
    if ((s.pointer != last_.pointer || (s.pointer && (s.x != last_.x || s.y != last_.y))) && !dark_ && d_.pointer(s.pointer, s.x, s.y, head_)) last_ = s;
    changed_ |= d_.changed(head_);
    // Asking whether there is a monitor takes 50 ms over HDMI, three frames, so while one shows a picture, that's done only when
    // the firmware tells of a change. DisplayPort's link is quicker to look at: that's also done every 32 s
    const bool ask = ++ticks_ % 1024 == 0, seldom = d_.tells() && ticks_ % 32768;
    const bool told = ask && changed_ & output_.id;
    if (ask) changed_ = 0;
    if (ask && (gone_ || told || !d_.tells())) look_for_monitor(told);
    if (gone_ && ticks_ - goneAt_ >= kPatience && (!wokeAt_ || ticks_ - wokeAt_ >= kWaking) && memory_->others(head_)) {
        printf("the display of %s goes away\n", output_.monitor.name), fflush(stdout);
        return withdraw();
    }
    if (!gone_ && (told || (ticks_ % 2048 == 0 && (dark_ || !seldom))) && d_.lost(output_)) { // a monitor that was off has forgotten its link
        if (!dark_) printf("the monitor has lost its link\n");
        set(now_);
        return;
    }
    if ((host_.taken || host_.holds) && shown_ != told_ && (dark_ || d_.settled(head_))) {
        told_ = shown_;
        hold(1u << (shown_ - 1));
        if (host_.taken) host_.taken(shown_);
    }
    if (host_.choose) return;
    if (!shown_ || gone_ || ticks_ % 16) return;
    if (!offered_) { // only now: macOS draws anew for the monitor's modes, and by now the renderer's frames come here
        offer();
        return;
    }
    const ScreenHost::Pick pick = host_.wanted();
    const Mode want = pick.index < modes_.size() ? modes_[pick.index] : now_;
    const bool small = pick.width > want.hdisplay || pick.height > want.vdisplay; // the last frame that fits stays
    const bool resized = (pick.width != width_ || pick.height != height_) && !small && fits(pick.width, pick.height);
    if (pick.serial == served_ && !resized) return;
    served_ = pick.serial;
    if (resized) width_ = pick.width, height_ = pick.height;
    if (small) printf("%ux%u frames don't fit the mode %ux%u\n", pick.width, pick.height, want.hdisplay, want.vdisplay), fflush(stdout);
    if ((resized || !same(want, now_)) && !set(want)) printf("%ux%u frames don't fit the mode %ux%u\n", width_, height_, want.hdisplay, want.vdisplay), fflush(stdout);
}

} // namespace windfall::nvidia

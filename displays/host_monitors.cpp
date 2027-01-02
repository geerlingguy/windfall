// SPDX-License-Identifier: MIT
#include "host_monitors.hpp"

#include <algorithm>
#include <cstdio>

namespace windfall::displays {
namespace {
constexpr uint32_t kLook = 1000, kBusy = 4; // ticks: until a port is asked again whether it has a monitor, and for a new frame
uint32_t bit(uint32_t slot) { return slot ? 1u << (slot - 1) : 0; }
} // namespace

HostMonitors::HostMonitors(std::vector<std::unique_ptr<Copier>> copiers, Host host) : host_(std::move(host)) {
    for (auto &c : copiers) all_.push_back({std::move(c)});
}

bool HostMonitors::monitor() const {
    return std::any_of(all_.begin(), all_.end(), [](const One &o) { return o.there; });
}

void HostMonitors::tick(uint64_t pictures, uint64_t step) {
    for (uint32_t i = 0; i < all_.size(); i++) tick(i, pictures, step);
}

void HostMonitors::tick(uint32_t display, uint64_t pictures, uint64_t step) {
    One &o = all_[display];
    if (o.copying) {
        if (!o.copier->done()) return;
        o.copying = false;
        // Refused: the host changed its mode meanwhile, so the frame is copied again
        o.shown = host_.flip(display, o.index) ? o.next : 0;
        host_.holds(display, bit(o.shown));
        copies_++;
        return;
    }
    if (o.rest) return void(o.rest--);
    o.rest = kBusy - 1;
    Target t;
    const Answer answer = host_.target(display, t);
    if (answer != Answer::Wait) o.there = answer == Answer::Yes;
    if (answer != Answer::Yes) {
        if (answer == Answer::NoMonitor) {
            if (o.shown) printf("no monitor on the host's port %u any more\n", display + 1), fflush(stdout), host_.holds(display, 0);
            o.shown = 0, o.said = false, o.rest = kLook;
        }
        return;
    }
    Mirror::Drawn d = host_.drawn(t.surface);
    if (!d.slot || d.slot == o.shown || d.width != t.width || d.height != t.height) return; // of another size: WindowServer draws anew
    const uint32_t slot = d.slot;
    host_.holds(display, bit(o.shown) | bit(slot));
    d = host_.drawn(t.surface); // the renderer may have taken the buffer just before
    const uint32_t pitch = (t.width + 63) / 64 * 64 * 4;
    const uint64_t to = d.slot == slot && uint64_t(pitch) * t.height <= step && t.picture && t.index <= 1 && t.pitch >= t.width * 4
                            ? o.copier->host(Copier::Host::Target, t.picture, uint64_t(t.pitch) * t.height)
                            : 0;
    if (!to) return host_.holds(display, bit(o.shown));
    if (!o.said) o.said = true, printf("the card draws the desktop on the host's port %u too, %ux%u\n", display + 1, t.width, t.height), fflush(stdout);
    o.copier->rows(o.copier->vram(pictures + (slot - 1) * step), pitch, to, t.pitch, t.width * 4, t.height);
    o.index = t.index, o.next = slot;
    o.copier->start();
    o.copying = true;
}

} // namespace windfall::displays

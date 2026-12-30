// SPDX-License-Identifier: MIT
#include "host_monitors.hpp"
#include "mac_screen.hpp" // copy_begin, copy_rows

#include <cstdio>

namespace windfall::nvidia {
namespace {
constexpr uint64_t kPage = 4096, kMostPicture = 36 << 20;
constexpr uint32_t kLook = 1000, kBusy = 4; // ticks: until a port is asked again whether it has a monitor, and for a new frame
uint32_t bit(uint32_t slot) { return slot ? 1u << (slot - 1) : 0; }
} // namespace

HostMonitors::HostMonitors(Compute &compute, Bus &bus, uint32_t count, Host host) : c_(compute), bus_(bus), host_(std::move(host)), all_(count) {
    for (One &o : all_) {
        o.commands = c_.host_buffer(kPage);
        for (uint64_t &a : o.address) a = c_.range(kMostPicture);
    }
}

uint64_t HostMonitors::reach(One &o, const Target &t) {
    const uint64_t from = t.picture & ~(kPage - 1), end = (t.picture + uint64_t(t.pitch) * t.height + kPage - 1) & ~(kPage - 1);
    if (!t.picture || t.index > 1 || t.pitch < t.width * 4 || end - from > kMostPicture) return 0;
    const uint32_t i = t.index;
    if (o.from[i] != from || o.size[i] != end - from) { // no copy of this display runs now
        c_.point(o.address[i], from, end - from, o.size[i], true);
        o.from[i] = from, o.size[i] = end - from;
    }
    return o.address[i] + (t.picture - from);
}

void HostMonitors::tick(uint64_t pictures, uint64_t step) {
    for (uint32_t i = 0; i < all_.size(); i++) tick(i, pictures, step);
}

void HostMonitors::tick(uint32_t display, uint64_t pictures, uint64_t step) {
    One &o = all_[display];
    if (o.sequence) {
        if (!host_.done(o.sequence)) return;
        o.sequence = 0;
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
    const uint64_t to = d.slot == slot && uint64_t(pitch) * t.height <= step ? reach(o, t) : 0;
    if (!to) return host_.holds(display, bit(o.shown));
    if (!o.said) o.said = true, printf("the card draws the desktop on the host's port %u too, %ux%u\n", display + 1, t.width, t.height), fflush(stdout);
    auto *const commands = reinterpret_cast<uint32_t *>(o.commands.host.cpu);
    uint32_t dwords = copy_begin(commands, c_.copy_class());
    dwords += copy_rows(commands + dwords, Compute::kVramBase + pictures + (slot - 1) * step, pitch, to, t.pitch, t.width * 4, t.height);
    bus_.sync(commands, dwords * 4);
    o.index = t.index, o.next = slot;
    o.sequence = host_.push(wf_nv_entry(o.commands.address, dwords));
}

} // namespace windfall::nvidia

// SPDX-License-Identifier: MIT
#include "screens.hpp"

#include <algorithm>
#include <cstdio>

namespace windfall::nvidia {
namespace {
constexpr uint32_t kLooks = 8; // a monitor may need some seconds after its cable says that it's there
} // namespace

Screens::Screens(Compute &compute, Display &display, uint32_t count, Host host, Screen::Port port, uint32_t more)
    : d_(display), host_(std::move(host)), port_(port), memory_(std::make_shared<ScreenMemory>(compute, Screen::kBufferMiB, true, count * kBuffers + more, count)),
      make_([this](uint32_t i) { return std::make_unique<Screen>(d_, memory_, i); }), looks_(kLooks) {
    for (uint32_t i = 0; i < count; i++) all_.push_back({make_(i)});
}
uint32_t Screens::lit() const {
    uint32_t bits = 0;
    for (size_t i = 0; i < all_.size(); i++) bits |= uint32_t(all_[i].lit) << i;
    return bits;
}
uint32_t Screens::frames() const {
    uint32_t n = frames_;
    for (const One &o : all_) n += o.screen->frames();
    return n;
}
void Screens::end(uint32_t i, const char *why) {
    if (why) printf("display %u has no picture on the card: %s\n", i + 1, why), fflush(stdout);
    if (!all_[i].screen->withdrawn()) all_[i].screen->withdraw();
    frames_ += all_[i].screen->frames();
    all_[i] = {make_(i)};
}

void Screens::look_for_monitors() {
    if (looks_) looks_--;
    for (uint32_t i = 0; i < all_.size(); i++) {
        One &o = all_[i];
        if (o.lit) continue;
        try {
            o.lit = o.screen->begin(host_(i, *o.screen), port_);
            if (o.lit) printf("display %u is on the monitor %s\n", i + 1, o.screen->monitor().name), fflush(stdout);
            else if (o.screen->no_monitor()) return; // nor is there one for the next display
            else end(i, nullptr);
        } catch (const Error &e) {
            end(i, e.what());
        }
        return; // the others get their frames first
    }
}

void Screens::tick() {
    bool waits = false;
    for (uint32_t i = 0; i < all_.size(); i++) {
        One &o = all_[i];
        if (!o.lit) {
            if (d_.changed(i)) looks_ = kLooks;
            continue;
        }
        try {
            o.screen->tick();
            if (o.screen->withdrawn()) end(i, nullptr), looks_ = kLooks; // its monitor may be on the port of another
        } catch (const Error &e) {
            end(i, e.what());
        }
        waits |= o.lit && o.screen->waits(); // it takes the next monitor itself
    }
    // Looking costs a picture that is on a few frames. Without one it costs nothing, and the firmware may not tell of a sleepy monitor
    const uint32_t every = looks_ || !lit() ? 1024 : d_.tells() ? 0 : 8192;
    if (ticks_++ % 1024 == 0 && every && (ticks_ - 1) % every == 0 && !waits) look_for_monitors();
}

} // namespace windfall::nvidia

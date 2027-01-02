// SPDX-License-Identifier: MIT
#include "desktop.hpp"

#include <algorithm>
#include <cerrno>
#include <cinttypes>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <utility>

#include <fcntl.h>
#include <pwd.h>
#include <sys/mman.h>
#include <unistd.h>

namespace windfall::displays {
namespace {
// For WindowServer's renderer, which runs as _windowserver
wf_desktop *open_frames(uint32_t vramMib, uint32_t stepMib, uint32_t buffers) {
    const passwd *const user = getpwnam("_windowserver");
    unlink(WF_DESKTOP_PATH);
    const int fd = user ? open(WF_DESKTOP_PATH, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW, 0600) : -1;
    void *p = MAP_FAILED;
    if (fd >= 0 && !ftruncate(fd, sizeof(wf_desktop))) p = mmap(nullptr, sizeof(wf_desktop), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    const int error = errno;
    if (p != MAP_FAILED) {
        auto *const f = static_cast<wf_desktop *>(p);
        f->version = WF_DESKTOP_VERSION, f->vram_mib = vramMib, f->step_mib = stepMib, f->buffers = buffers, f->server = getpid();
        __atomic_store_n(&f->magic, WF_DESKTOP_MAGIC, __ATOMIC_SEQ_CST);
        if (!fchown(fd, user->pw_uid, user->pw_gid)) return close(fd), f;
        munmap(p, sizeof(wf_desktop));
    }
    if (fd >= 0) close(fd), unlink(WF_DESKTOP_PATH);
    printf("the card can't draw the desktop itself: %s: %s\n", WF_DESKTOP_PATH, strerror(error));
    return nullptr;
}

bool look_at(Kernel &kernel, int display, Mirror::View &v) {
    uint64_t o[8] = {};
    const uint32_t n = kernel.scanout(o, display);
    if (n < 4 || !(display < 0 ? o[0] : o[1])) return false; // one of several may have no picture in RAM
    v = {.picture = o[0], .width = uint32_t(o[1]), .height = uint32_t(o[1] >> 32), .pitch = uint32_t(o[2]), .flips = uint32_t(o[3]), .swaps = n >= 8 && o[7],
         .pointer = o[4], .x = int32_t(uint32_t(o[5])), .y = int32_t(uint32_t(o[5] >> 32)),
         .pointerWidth = uint32_t(o[6] & 0xffff), .pointerHeight = uint32_t(o[6] >> 16 & 0xffff), .pointerPitch = uint32_t(o[6] >> 32),
         .off = (o[3] & WF_SCANOUT_OFF) != 0, .surface = n >= 8 ? uint32_t(o[7]) : 0};
    if (!o[0]) v.rate = std::exchange(v.flips, 0);
    return true;
}

std::unique_ptr<HostMonitors> make_host_monitors(std::vector<std::unique_ptr<Copier>> copiers, Kernel &kernel, Frames &all) {
    HostMonitors::Host host;
    host.target = [&kernel, &all](uint32_t display, HostMonitors::Target &t) {
        uint64_t o[5] = {};
        const HostMonitors::Answer answer = kernel.target(display, o);
        if (answer != HostMonitors::Answer::Yes) return answer;
        t = {o[0], uint32_t(o[1]), uint32_t(o[1] >> 32), uint32_t(o[2]), uint32_t(o[3]), uint32_t(o[4])};
        Mirror::View other;
        if (const int i = all.follows(int(display)); i >= 0 && look_at(kernel, i, other)) t.surface = other.surface;
        return answer;
    };
    host.flip = [&kernel](uint32_t display, uint32_t index) { return kernel.flip(display, index); };
    host.drawn = [&all](uint32_t surface) { return all.drawn(surface); };
    host.holds = [&all](uint32_t display, uint32_t slots) { all.hold(WF_DISPLAYS + display, slots); };
    return std::make_unique<HostMonitors>(std::move(copiers), host);
}
} // namespace

void Frames::open(uint32_t vramMib, uint32_t stepMib, uint32_t buffers) {
    file = open_frames(vramMib, stepMib, buffers);
    for (uint32_t i = 0; i < WF_DESKTOP_DISPLAYS; i++) hold(i, shown[i]);
}
void Frames::close() {
    if (!file) return;
    __atomic_store_n(&file->magic, 0u, __ATOMIC_SEQ_CST);
    unlink(WF_DESKTOP_PATH);
    munmap(std::exchange(file, nullptr), sizeof(wf_desktop));
}
void Frames::hold(uint32_t display, uint32_t slots) {
    shown[display] = slots;
    if (file) __atomic_store_n(&file->shown[display], slots, __ATOMIC_SEQ_CST);
}
Mirror::Drawn Frames::drawn(uint32_t surface) const {
    const pid_t renderer = file ? __atomic_load_n(&file->renderer, __ATOMIC_SEQ_CST) : 0;
    if (renderer <= 0 || (kill(renderer, 0) && errno == ESRCH)) return {};
    Mirror::Drawn d{true};
    d.slot = wf_desktop_find(file, surface, &d.width, &d.height);
    return d;
}
int Frames::follows(int display) const {
    const uint32_t n = file && uint32_t(display) < WF_DESKTOP_DISPLAYS ? __atomic_load_n(&file->follows[display], __ATOMIC_SEQ_CST) : 0;
    if (!n || n > WF_DESKTOP_DISPLAYS || __atomic_load_n(&file->follows[n - 1], __ATOMIC_SEQ_CST)) return -1; // that one shows its own
    return int(n) - 1;
}

std::unique_ptr<Mirror> make_mirror(std::unique_ptr<Copier> copier, Kernel &kernel, uint64_t caps, const Mode &size, Frames &all, int display, uint32_t place, bool own) {
    Mirror::Host host;
    host.look = [&kernel, &all, display](Mirror::View &v) {
        if (!look_at(kernel, display, v)) return false;
        Mirror::View other;
        if (const int o = all.follows(display); o >= 0 && look_at(kernel, o, other)) v = v.mirroring(other);
        return true;
    };
    host.drawn = [&all](uint32_t surface) { return all.drawn(surface); };
    if (caps & WF_CAP_DISPLAY) host.modes = [&kernel, display](const wf_display &d) { uint64_t out[2]; kernel.display(WF_DISPLAY_MODES, display < 0 ? 0 : uint64_t(display), &d, out); };
    host.holds = [&all, place](uint32_t slots) { all.hold(place, slots); };
    host.own = own;
    if (display >= 0) host.gone = [&kernel, display] { uint64_t out[2]; kernel.display(WF_DISPLAY_GONE, uint64_t(display), nullptr, out); };
    return std::make_unique<Mirror>(std::move(copier), host, size);
}

Desktop::Desktop(Heads &heads, const Allocate &allocate, Kernel &kernel, uint64_t caps, bool drawn, const Mode &size) : kernel_(kernel), caps_(caps), size_(size) {
    unlink(WF_DESKTOP_PATH);
    uint64_t out[2] = {};
    kernel.display(WF_DISPLAY_COUNT, 0, nullptr, out);
    first_ = drawn && out[0] > out[1] ? uint32_t(out[1]) : 0;
    own_ = first_ || !out[1];
    count_ = uint32_t(std::clamp<uint64_t>((own_ ? out[0] : out[1]) - first_, 1, WF_DISPLAYS));
    screens_ = std::make_unique<Screens>(heads, allocate, count_, [this](uint32_t i, const Screen &s) { return mirrors_.at(i)->screen_host(s); }, Screen::Any,
                                         std::min(first_, Frames::kHostPorts) * HostMonitors::kBuffers + (caps & WF_CAP_VGA ? SecondScreen::kBuffers : 0));
}
Desktop::~Desktop() {
    if (second_) second_->stop();
    frames_.close();
}
void Desktop::open(const Copiers &make, const SecondScreen::Host *second) {
    for (uint32_t i = 0; i < count_; i++) mirrors_.push_back(make_mirror(make(false), kernel_, caps_, size_, frames_, int(first_ + i), i, own_));
    std::vector<std::unique_ptr<Copier>> writers;
    for (uint32_t i = 0; i < std::min(first_, Frames::kHostPorts); i++) writers.push_back(make(true));
    if (first_) hostMonitors_ = make_host_monitors(std::move(writers), kernel_, frames_);
    if (!second || first_ || !(caps_ & WF_CAP_VGA)) return;
    SecondScreen::Host host = *second;
    host.drawn = [this] {
        Mirror::View v;
        const int other = frames_.follows(0);
        return look_at(kernel_, other >= 0 ? other : 0, v) ? frames_.drawn(v.surface) : Mirror::Drawn{true};
    };
    host.holds = [this](uint32_t slots) { frames_.hold(WF_DISPLAYS, slots); };
    second_ = std::make_unique<SecondScreen>(make(true), host);
}
void Desktop::tick() {
    screens_->elsewhere(hostMonitors_ && frames_.file && hostMonitors_->monitor());
    screens_->tick();
    if (hostMonitors_ && frames_.file) hostMonitors_->tick(uint64_t(screens_->vram_mib()) << 20, uint64_t(screens_->buffer_mib()) << 20);
    if (second_ && frames_.file) second_->tick(uint64_t(screens_->vram_mib()) << 20, uint64_t(screens_->buffer_mib()) << 20);
    // macOS cleans up /private/tmp once its clock is set, and a new renderer has to find the file
    if (++ticks_ % 1024 == 0 && frames_.file && access(WF_DESKTOP_PATH, F_OK)) frames_.close(), tried_ = false;
    if (!tried_ && (hostMonitors_ || screens_->lit())) tried_ = true, frames_.open(screens_->vram_mib(), screens_->buffer_mib(), screens_->buffers());
}
void Desktop::end() {
    printf("%u frames on the card's monitors\n", screens_->frames());
    if (hostMonitors_) printf("%" PRIu64 " frames on the host's own monitors\n", hostMonitors_->copies());
    if (second_) second_->stop(), printf("%" PRIu64 " frames on the host's second screen\n", second_->copies());
    for (const auto &m : mirrors_) printf("%" PRIu64 " pictures copied\n", m->copies());
    frames_.close();
}

} // namespace windfall::displays

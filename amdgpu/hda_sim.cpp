// SPDX-License-Identifier: MIT
// Checks hda.hpp and sound_ring.hpp against a simulated HD Audio controller with an AMD-like codec, an Nvidia-like one and an Intel-like one. ci/hda_sim.sh runs it.
// The controller's memory is a page that every register access goes through step() for, so it runs in its own thread.
#include "hda.hpp"
#include "sound_ring.hpp"

#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <thread>
#include <vector>

namespace {

struct Controller {
    alignas(4096) uint8_t regs[16384] = {};
    alignas(4096) uint8_t ram[windfall::Hda::kRamBytes] = {};
    // The driver's view goes through a CPU cache that the controller doesn't snoop: `cpu`, and what of it is not dirty
    alignas(4096) uint8_t cpu[sizeof ram] = {}, same[sizeof ram] = {};
    void clean(const volatile void *p, uint32_t bytes) {
        const size_t from = size_t(static_cast<const volatile uint8_t *>(p) - cpu);
        if (from + bytes > sizeof ram) return bad("cleaning outside the memory", uint32_t(from));
        for (size_t l = from & ~size_t(63); l < from + bytes; l += 64) {
            if (memcmp(cpu + l, same + l, 64)) memcpy(ram + l, cpu + l, 64);
            memcpy(same + l, ram + l, 64), memcpy(cpu + l, same + l, 64);
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }
    static constexpr uint64_t kBus = 0x1080000000; // above 4 GiB, as on the Pi
    std::atomic<bool> quit{false}, dead{false}, monitor{true}, silent{false};
    std::atomic<int> problems{0};
    uint32_t vendor = 0x1002aa01, port = 0;       // port: 1 is DisplayPort, for Nvidia's ELD
    std::vector<uint8_t> packet;                  // the infoframe
    std::map<uint32_t, uint32_t> set; // node << 16 | verb: the last payload
    bool shown = false;
    uint32_t at_ = 0, rirb = 0, sink = 0, answers = 0;
    std::thread thread;

    volatile uint32_t &r32(uint32_t r) { return *reinterpret_cast<volatile uint32_t *>(regs + r); }
    volatile uint16_t &r16(uint32_t r) { return *reinterpret_cast<volatile uint16_t *>(regs + r); }
    void bad(const char *what, uint32_t v) { printf("  SIM PROBLEM: %s (0x%x)\n", what, v), ++problems; }
    uint8_t *at(uint32_t low) {
        const uint64_t a = uint64_t(r32(low + 4)) << 32 | r32(low);
        if (a < kBus || a >= kBus + sizeof ram) return bad("an address outside the memory", uint32_t(a)), ram;
        return ram + (a - kBus);
    }
    uint32_t answer(uint32_t c) { // node 1: the function group; 2 and 4: converters; 3 and 5: their pins
        const uint32_t node = c >> 20 & 0x7f, id = (c >> 16 & 15) == 2 || (c >> 16 & 15) == 3 ? c >> 16 & 15 : c >> 8 & 0xfff;
        const uint32_t v = id < 16 ? c & 0xffff : c & 0xff;
        if (c >> 28) bad("a command for another codec", c);
        if (vendor >> 16 == 0x8086) { // hides its outputs at first, and has no ELD
            if (node == 2 && id == 0xf81) return 0;
            if (node == 2 && id == 0x781) return shown = v == 3, v;
            if (node == 1 && id == 0xf00 && v == 4 && !shown) return 2 << 16;
            if (id == 0xf2f) return 0;
            if (id == 0x735) return set[node << 16 | id] = v, 0;
        }
        const bool pin = node == 3 || node == 5;
        if (id == 0xf00) {
            if (node == 0 && v == 0) return vendor;
            if (node == 0 && v == 4) return 1 << 16 | 1;
            if (node == 1 && v == 5) return 1;
            if (node == 1 && v == 4) return 2 << 16 | 4;
            if (v == 9) return pin ? 4u << 20 | 0x381 : 0x221;
            if (v == 14 && pin) return 1;
            return 0;
        }
        if (id == 0xf02) return node - 1;
        if (id == 0xf09) return node == 5 && monitor ? (silent ? 2u : 3u) << 30 : 0;
        if (id == 0xf06 || id == 0xf07) return set[node << 16 | (id - 0x800)];
        const bool amdOnly = (id >= 0x771 && id <= 0x77a) || (id >= 0x780 && id <= 0x789) || id == 0xf81;
        const bool others = id == 0xf2f || id == 0x72d || id == 0x734 || (id >= 0x730 && id <= 0x732);
        if (vendor >> 16 == 0x1002 ? others : amdOnly) return bad("another maker's verb", id), 0;
        if (id == 0xf2f) {
            static constexpr uint8_t kName[] = {'D', 'E', 'L', 'L', 7};
            const uint32_t b = v == 4 ? 3 << 5 | 5 : v == 5 ? 1 << 4 | port << 2 : v >= 20 && v < 25 ? kName[v - 20] : 0;
            return 1u << 31 | b;
        }
        if (id == 0x730 && v == 0) return at_ = 0, 0;
        if (id == 0x731) {
            if (set[node << 16 | 0x732]) bad("the packet changes while it is sent", v);
            if (at_ == 0) packet.clear();
            return ++at_, packet.push_back(uint8_t(v)), 0;
        }
        if (id == 0x780) return sink = v, 0;
        if (id == 0xf81) return sink == 2 ? 4 : sink >= 5 && sink < 9 ? uint32_t("LG\1K"[sink - 5]) : 0;
        set[node << 16 | id] = v;
        return 0;
    }
    void run() {
        while (!quit) {
            std::this_thread::yield();
            if (dead) continue;
            if (!(r32(8) & 1)) r16(14) = 0;
            else r16(14) = 1;
            if (r16(0x4a) & 0x8000 && !(regs[0x4c] & 2)) { while (r16(0x4a) & 0x8000 && !quit) std::this_thread::yield(); }
            if (r16(0x58) & 0x8000) r16(0x58) = 0, rirb = 0, answers = 0;
            if (regs[0x5d] == 5) regs[0x5d] = 0, answers = 0; // the driver clears by writing ones
            if (regs[0x5d] & 1) continue;                     // its count of answers is reached: it waits for that
            if (regs[0x4c] & 2 && regs[0x5c] & 2) {
                const uint16_t want = r16(0x48) & 255, rp = r16(0x4a) & 255;
                if (rp != want) {
                    const uint8_t next = uint8_t(rp + 1);
                    std::atomic_thread_fence(std::memory_order_seq_cst);
                    uint32_t c;
                    memcpy(&c, at(0x40) + 4 * next, 4);
                    const uint32_t a[2] = {answer(c), 0};
                    rirb = (rirb + 1) & 255;
                    r16(0x4a) = next;
                    r16(0x58) = uint16_t(rirb);
                    // The answer and the flag show up after the pointer, as the Pi may see them
                    std::this_thread::sleep_for(std::chrono::microseconds(50));
                    memcpy(at(0x50) + 8 * rirb, a, 8);
                    std::atomic_thread_fence(std::memory_order_seq_cst);
                    std::this_thread::sleep_for(std::chrono::microseconds(50));
                    if (++answers == (r16(0x5a) & 255)) regs[0x5d] = 1;
                }
            }
        }
    }
    Controller() { r16(0) = 0x1401; thread = std::thread([this] { run(); }); }
    ~Controller() { quit = true, thread.join(); }
};

bool check_controller() {
    auto c = std::make_unique<Controller>();
    windfall::Hda hda({c->regs, c->cpu, Controller::kBus, [](uint32_t us) { std::this_thread::sleep_for(std::chrono::microseconds(us)); },
                       [&](const volatile void *p, uint32_t n) { c->clean(p, n); }});
    if (!hda.open()) return false;
    for (int i = 0; i < 300; ++i) // more commands than the ring holds
        if (hda.monitor() != 1) return printf("the monitor is on the second output\n"), false;
    char name[19];
    hda.name(1, name);
    if (strcmp(name, "LG?K")) return printf("its name reads '%s'\n", name), false;
    if (!hda.start(1)) return false;
    const uint32_t sd = 0x80 + 0x20 * 4;
    const uint32_t *d = reinterpret_cast<uint32_t *>(c->at(sd + 24));
    const auto is = [&](uint32_t node, uint32_t verb, uint32_t v) {
        const auto f = c->set.find(node << 16 | verb);
        return (f != c->set.end() && f->second == v) || (printf("node %u, verb 0x%x is not 0x%x\n", node, verb, v), false);
    };
    bool ok = c->regs[sd] == 2 && c->regs[sd + 2] == 0x10 && c->r32(sd + 8) == 65536 && c->r16(sd + 12) == 3 && c->r16(sd + 18) == 0x11;
    for (uint32_t i = 0; i < 4; ++i)
        ok &= (uint64_t(d[4 * i + 1]) << 32 | d[4 * i]) == Controller::kBus + 16384 * i && d[4 * i + 2] == 16384 && !d[4 * i + 3];
    if (!ok) return printf("the stream is set up wrong\n"), false;
    if (!is(4, 2, 0x11) || !is(4, 0x706, 0x10) || !is(4, 0x70d, 1) || !is(5, 0x707, 0x40) || !is(5, 0x777, 1) || !is(5, 0x701, 0)) return false;
    for (uint32_t i = 0; i < 40; ++i) hda.ring()[(16370 + i) % 16384 * 2] = int16_t(i + 1);
    hda.written(16384 * 5 + 16370, 16384 * 6 + 26); // across the ring's end
    for (uint32_t i = 0; i < 40; ++i)
        if (reinterpret_cast<int16_t *>(c->ram)[(16370 + i) % 16384 * 2] != int16_t(i + 1)) return printf("sample %u is not in RAM\n", i), false;
    c->set[4 << 16 | 0x70d] = 7;
    hda.keep(); // nothing to do
    if (!is(4, 0x70d, 7)) return false;
    c->set[4 << 16 | 0x706] = c->set[5 << 16 | 0x707] = 0; // a new mode
    hda.keep();
    if (!is(4, 0x70d, 1) || !is(4, 0x706, 0x10) || !is(5, 0x707, 0x40) || !(c->regs[sd] & 2)) return false;
    c->r32(sd + 4) = 65532;
    if (hda.position() != 16383) return false;
    hda.stop();
    c->monitor = false;
    if (c->regs[sd] & 2 || !is(4, 0x706, 0) || hda.monitor() != -1 || hda.lost()) return printf("it does not stop\n"), false;
    c->dead = true;
    return hda.monitor() == -1 && hda.lost() && !c->problems;
}

// An Nvidia card's codec: the monitor's name and connector come from its ELD, and the infoframe is ours to send
bool check_nvidia(bool dp) {
    auto c = std::make_unique<Controller>();
    c->vendor = 0x10de009f, c->port = dp;
    windfall::Hda hda({c->regs, c->cpu, Controller::kBus, [](uint32_t us) { std::this_thread::sleep_for(std::chrono::microseconds(us)); },
                       [&](const volatile void *p, uint32_t n) { c->clean(p, n); }});
    if (!hda.open()) return false;
    c->silent = true; // connected, but without an ELD
    if (hda.monitor() != -1) return printf("a monitor without sound counts\n"), false;
    c->silent = false;
    if (hda.monitor() != 1) return false;
    char name[19];
    bool port = !dp;
    hda.name(1, name), hda.port(1, port);
    if (strcmp(name, "DELL?") || port != dp) return printf("its name reads '%s', DisplayPort %d\n", name, port), false;
    if (!hda.start(1)) return false;
    hda.keep();
    const auto set = [&](uint32_t node, uint32_t verb) { return c->set[node << 16 | verb]; };
    if (set(4, 2) != 0x11 || set(4, 0x706) != 0x10 || set(4, 0x72d) != 1 || set(5, 0x707) != 0x40 || set(5, 0x732) != 0xc0) return printf("the output is set up wrong\n"), false;
    uint8_t sum = 0;
    for (const uint8_t b : c->packet) sum = uint8_t(sum + b);
    const auto &p = c->packet;
    if (p.size() != 14 || p[1] != (dp ? 0x1b : 1) || p[2] != (dp ? 0x44 : 10) || p[4] != 1 || sum) return printf("the infoframe is wrong\n"), false;
    hda.stop();
    return p[0] == 0x84 && !c->problems;
}

// An Intel card's: whoever asks knows the connector
bool check_intel(bool dp) {
    auto c = std::make_unique<Controller>();
    c->vendor = 0x8086281e;
    windfall::Hda hda({c->regs, c->cpu, Controller::kBus, [](uint32_t us) { std::this_thread::sleep_for(std::chrono::microseconds(us)); },
                       [&](const volatile void *p, uint32_t n) { c->clean(p, n); }});
    c->silent = true;
    if (!hda.open() || hda.monitor() != 1 || hda.pin(1) != 5) return printf("it doesn't find the monitor\n"), false;
    char name[19] = "x";
    bool port = dp;
    hda.name(1, name), hda.port(1, port);
    if (name[0] || port != dp || !hda.start(1, dp)) return false;
    const auto set = [&](uint32_t node, uint32_t verb) { return c->set[node << 16 | verb]; };
    if (set(4, 2) != 0x11 || set(4, 0x706) != 0x10 || set(5, 0x707) != 0x40 || set(5, 0x701) || set(3, 0x701) != 1 || set(5, 0x732) != 0xc0) return printf("the output is set up wrong\n"), false;
    const auto &p = c->packet;
    hda.stop();
    return p.size() == 14 && p[0] == 0x84 && (dp ? p[1] == 0x1b && p[2] == 0x44 && p[3] == 1 && !p[4] : p[1] == 1 && p[3] == 0x70 && p[4] == 1) && !c->problems;
}

// An hour is too long for CI: 60 seconds in 2 ms steps, by a controller clock 200 ppm fast that moves 64 bytes at a time.
bool check_clock() {
    auto s = std::make_unique<wf_sound>();
    std::vector<int16_t> out(WF_SOUND_FRAMES * 2);
    windfall::SoundClock clock;
    constexpr double kTicks = 54e6, kRate = WF_SOUND_RATE * 1.0002; // the Pi's timer
    uint64_t now = 1000000000, written = 0;
    const uint64_t t0 = now;
    clock.start(*s, kTicks, now);
    double worst = 0;
    uint32_t seed = s->seed;
    for (unsigned i = 0; i < 30000; ++i) {
        const uint64_t late = i % 97 == 0 ? 54000 : 0; // now and then 1 ms late
        now = t0 + uint64_t(i + 1) * 108000 + late;
        const double true_ = double(now - t0) / kTicks * kRate;
        const uint64_t place = uint64_t(true_) / 16 * 16;
        for (; written < place + WF_SOUND_SAFETY + 512; ++written) // the plug-in, ahead: a ramp that tells every frame apart
            s->ring[written % WF_SOUND_FRAMES * 2] = float(double(written % 30011) / 32767.0), s->ring[written % WF_SOUND_FRAMES * 2 + 1] = -2;
        if (!clock.tick(uint32_t(place % WF_SOUND_FRAMES), now, out.data())) return printf("the clock stalls\n"), false;
        for (uint32_t k = 0; k < 96; k += 5) { // what plays next is there
            const uint64_t f = place + k;
            if (out[f % WF_SOUND_FRAMES * 2] != int(f % 30011) || out[f % WF_SOUND_FRAMES * 2 + 1] != -32767)
                return printf("frame %llu plays %d\n", static_cast<unsigned long long>(f), out[f % WF_SOUND_FRAMES * 2]), false;
        }
        if (s->sequence & 1) return false;
        if (i > 5000) { // the time stamps against the real clock
            const double at = double(t0) + double(s->zeroFrame) / kRate * kTicks;
            worst = std::max(worst, std::fabs(double(s->zeroTime) - at) / kTicks * 1e6);
        }
    }
    printf("time stamps off by up to %.0f us, %llu frames\n", worst, static_cast<unsigned long long>(clock.frames()));
    if (worst > 500 || s->seed != seed) return false;
    // Nobody writes any more: silence, not the last third of a second again
    for (unsigned i = 0; i < 400; ++i) {
        now += 108000;
        clock.tick(uint32_t(uint64_t(double(now - t0) / kTicks * kRate) % WF_SOUND_FRAMES), now, out.data());
    }
    for (const int16_t v : out)
        if (v) return printf("an old sample stays\n"), false;
    // The next app joins the clock while it runs
    const uint64_t join = s->consumed + 600;
    s->ring[join % WF_SOUND_FRAMES * 2] = 1;
    bool heard = false;
    for (unsigned i = 0; i < 20; ++i) {
        now += 5 * 54000; // the pace without a player
        clock.tick(uint32_t(uint64_t(double(now - t0) / kTicks * kRate) % WF_SOUND_FRAMES), now, out.data());
        if (clock.frames() < join) heard |= out[join % WF_SOUND_FRAMES * 2] == 32767;
    }
    if (!heard) return printf("the next sound is lost\n"), false;
    // The thread sleeps for 1.5 seconds: the count goes on in the right lap
    now += uint64_t(1.5 * kTicks);
    const double real = double(now - t0) / kTicks * kRate;
    clock.tick(uint32_t(uint64_t(real) % WF_SOUND_FRAMES), now, out.data());
    if (std::fabs(double(clock.frames()) - real) > 32) return printf("a lap is lost\n"), false;
    // A controller that stops is noticed
    const uint32_t stuck = uint32_t(uint64_t(real) % WF_SOUND_FRAMES);
    bool alive = true;
    unsigned steps = 0;
    for (; alive && steps < 3000; ++steps) alive = clock.tick(stuck, now += 108000, out.data());
    return !alive && steps > 1400 && steps < 1600;
}

} // namespace

int main() {
    int failed = 0;
    const auto check = [&](const char *name, bool pass) { printf("SIM %s: %s\n", pass ? "PASS" : "FAIL", name), failed += !pass; };
    check("the sound controller", check_controller());
    check("an Nvidia card's, on HDMI", check_nvidia(false));
    check("an Nvidia card's, on DisplayPort", check_nvidia(true));
    check("an Intel card's, on HDMI", check_intel(false));
    check("an Intel card's, on DisplayPort", check_intel(true));
    check("the clock and the samples", check_clock());
    return failed != 0;
}

// SPDX-License-Identifier: MIT
// `windfall-amdgpu audio`: owns the card's sound controller, and serves the Core Audio plug-in (sound/plugin.c) over XPC.
// Everything but the copying runs on the main queue.
#include "sound_mac.hpp"
#include "hda.hpp"
#include "sound_ring.hpp"

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <dispatch/dispatch.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <pthread.h>
#include <string>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>
#include <xpc/xpc.h>

namespace {

constexpr uid_t kCoreAudio = 202; // _coreaudiod, which runs the plug-in

// The Pi's PCIe doesn't snoop, and macOS maps HOSTALLOC's memory cached even when asked for write-combining
void clean(const volatile void *p, uint32_t bytes) {
    const uintptr_t end = uintptr_t(p) + bytes;
    for (uintptr_t a = uintptr_t(p) & ~uintptr_t(63); a < end; a += 64) __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

class Sound {
public:
    explicit Sound(const SoundCard &c)
        : card(c), hda({c.regs, c.ram, c.bus, [](uint32_t us) { usleep(us); }, clean}) {
        mach_timebase_info_data_t base;
        mach_timebase_info(&base);
        ticks = 1e9 * base.denom / base.numer;
        void *p = mmap(nullptr, sizeof(wf_sound), PROT_READ | PROT_WRITE, MAP_ANON | MAP_SHARED, -1, 0);
        if (p == MAP_FAILED) exit(1);
        shared = static_cast<wf_sound *>(p);
    }

    void serve() {
        xpc_connection_t listener = xpc_connection_create_mach_service(WF_SOUND_SERVICE, dispatch_get_main_queue(),
                                                                       XPC_CONNECTION_MACH_SERVICE_LISTENER);
        xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
          if (xpc_get_type(peer) == XPC_TYPE_CONNECTION) accept(static_cast<xpc_connection_t>(peer));
          else printf("Sound: launchd does not give this process its service\n"), exit(1);
        });
        xpc_connection_resume(listener);
        dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
        dispatch_source_set_timer(timer, DISPATCH_TIME_NOW, NSEC_PER_SEC, NSEC_PER_SEC / 5);
        dispatch_source_set_event_handler(timer, ^{ look(); });
        dispatch_resume(timer);
        signal(SIGTERM, SIG_IGN);
        dispatch_source_t term = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, dispatch_get_main_queue());
        dispatch_source_set_event_handler(term, ^{
          stop(); // or the card would go on reading the ring
          exit(0);
        });
        dispatch_resume(term);
    }

private:
    const SoundCard card;
    windfall::Hda hda;
    windfall::SoundClock clock;
    wf_sound *shared = nullptr;
    double ticks = 0;
    std::vector<xpc_connection_t> peers;
    std::atomic<xpc_connection_t> player{nullptr};
    std::string name; // the monitor's; empty: none
    bool dp = false, open = false;
    int output = -1;
    unsigned away = 0, wait = 0; // seconds without a monitor, and until the next try
    pthread_t thread{};
    bool threaded = false;
    std::atomic<bool> run{false}, stalled{false};

    // Once a second. A monitor that is gone for less than three seconds (a new mode, say) counts as there.
    void look() {
        if (stalled.exchange(false)) {
            printf("Sound: the controller stopped reading\n");
            stop(), leave(), open = false, wait = 10;
        }
        bool now = false;
        if (card.dock && !card.connected(card.cookie, now)) {
            stop(), leave(), open = false, wait = 0;
            return;
        }
        if (wait) return void(--wait);
        if (!open && !(open = hda.open())) return void(wait = 10);
        char text[19] = {};
        int found = -1;
        if (card.connected(card.cookie, now) && (found = hda.monitor()) >= 0) {
            hda.name(found, text), hda.port(found, now);
            if (card.monitor) card.monitor(card.cookie, hda.pin(found), text, now);
        }
        if (hda.lost()) {
            stop(), leave(), open = false, wait = 5;
            return;
        }
        if (found < 0) {
            if (!name.empty() && ++away >= 3) stop(), leave();
            return;
        }
        away = 0;
        const std::string is = text[0] ? text : "Display";
        if (is == name && now == dp && found == output) return threaded ? hda.keep() : void(begin());
        if (!name.empty()) stop(), leave(); // another monitor: another device
        name = is, dp = now, output = found;
        printf("Sound: %s, on %s\n", name.c_str(), dp ? "DisplayPort" : "HDMI");
        begin();
        tell();
    }
    void leave() {
        if (name.empty()) return;
        printf("Sound: %s is gone\n", name.c_str());
        name.clear(), output = -1, away = 0;
        tell();
    }
    void describe(xpc_object_t to) const {
        if (name.empty()) return;
        xpc_dictionary_set_string(to, "name", name.c_str());
        xpc_dictionary_set_bool(to, "dp", dp);
    }
    void tell() {
        xpc_object_t m = xpc_dictionary_create(nullptr, nullptr, 0);
        describe(m);
        for (xpc_connection_t p : peers) xpc_connection_send_message(p, m);
        xpc_release(m);
    }

    void accept(xpc_connection_t peer) {
        const uid_t user = xpc_connection_get_euid(peer);
        const bool welcome = user == 0 || user == kCoreAudio;
        if (!welcome) printf("Sound: refused a connection from user %u\n", user);
        else xpc_retain(peer), peers.push_back(peer);
        xpc_connection_set_target_queue(peer, dispatch_get_main_queue());
        xpc_connection_set_event_handler(peer, ^(xpc_object_t event) {
          if (!welcome) return;
          if (xpc_get_type(event) == XPC_TYPE_DICTIONARY) return answer(peer, event);
          const auto at = std::find(peers.begin(), peers.end(), peer);
          if (at == peers.end()) return;
          if (player == peer) player = nullptr;
          peers.erase(at);
          xpc_release(peer);
        });
        xpc_connection_resume(peer);
        if (!welcome) xpc_connection_cancel(peer);
    }
    void answer(xpc_connection_t peer, xpc_object_t message) {
        const char *what = xpc_dictionary_get_string(message, "do");
        xpc_object_t reply = xpc_dictionary_create_reply(message);
        if (!what || !reply) return;
        if (!strcmp(what, "hello")) {
            xpc_object_t memory = xpc_shmem_create(shared, sizeof *shared);
            xpc_dictionary_set_value(reply, "memory", memory);
            xpc_release(memory);
            describe(reply);
        } else if (!strcmp(what, "start")) {
            const bool ok = threaded;
            if (ok) player = peer, printf("Sound: playing\n");
            xpc_dictionary_set_bool(reply, "ok", ok);
        } else if (!strcmp(what, "stop")) {
            if (player == peer) player = nullptr, printf("Sound: silent\n");
            xpc_dictionary_set_bool(reply, "ok", true);
        }
        xpc_connection_send_message(peer, reply);
        xpc_release(reply);
    }

    // Runs as long as the monitor is there: many stay mute for a moment after a stream starts, longer than a short sound.
    // Without a player the ring holds silence.
    bool begin() {
        stop();
        if (name.empty() || !open) return false;
        memset(shared->ring, 0, sizeof shared->ring);
        memset(const_cast<int16_t *>(hda.ring()), 0, windfall::Hda::kRingBytes);
        if (!hda.start(output, dp)) return false;
        clock.start(*shared, ticks, mach_absolute_time());
        run = true;
        threaded = !pthread_create(&thread, nullptr, [](void *self) -> void * { return static_cast<Sound *>(self)->copy(), nullptr; }, this);
        if (!threaded) stop();
        return threaded;
    }
    void stop() {
        run = false;
        if (threaded) pthread_join(thread, nullptr), printf("Sound: stopped after %llu frames\n", static_cast<unsigned long long>(clock.frames()));
        if (threaded && open) hda.stop();
        threaded = false, player = nullptr;
    }
    void copy() { // every 2 ms; every 5 without a player, still within WF_SOUND_LEAD
        pthread_setname_np("windfall sound");
        const auto ms = [&](double v) { return uint32_t(v * ticks / 1000); };
        thread_time_constraint_policy_data_t policy{ms(2), ms(0.3), ms(1), true};
        thread_policy_set(mach_thread_self(), THREAD_TIME_CONSTRAINT_POLICY, reinterpret_cast<thread_policy_t>(&policy),
                          THREAD_TIME_CONSTRAINT_POLICY_COUNT);
        uint64_t next = mach_absolute_time();
        while (run) {
            const uint64_t now = mach_absolute_time();
            const uint64_t before = clock.written();
            const bool moves = clock.tick(hda.position(), now, hda.ring());
            hda.written(before, clock.written());
            if (!moves) {
                stalled = true;
                return;
            }
            next = std::max(next + ms(player ? 2 : 5), now);
            mach_wait_until(next);
        }
    }
};

} // namespace

void run_sound(const SoundCard &card) {
    static Sound sound(card);
    sound.serve();
    dispatch_main();
}

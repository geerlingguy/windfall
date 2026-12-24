// SPDX-License-Identifier: MIT
#pragma once
// Moves samples from the Core Audio plug-in's ring to the controller's, and tells the plug-in the time. The plug-in
// writes ahead of the clock, and tick() runs every 2 ms. No operating system calls here either.
#include "sound_shared.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace windfall {

class SoundClock {
public:
    // `ticks`: the host clock's per second
    void start(wf_sound &s, double ticks, uint64_t now) {
        shared = &s, perFrame = nominal = ticks / WF_SOUND_RATE;
        last = played = copied = 0, lastTime = moved = now;
        zero = double(now), zeroFrame = 0;
        __atomic_store_n(&s.consumed, 0, __ATOMIC_RELEASE);
        publish(true);
    }

    // `position`: the controller's place in its ring. False once that has not moved for three seconds.
    bool tick(uint32_t position, uint64_t now, volatile int16_t *out) {
        uint64_t step = (position + WF_SOUND_FRAMES - last) % WF_SOUND_FRAMES;
        const double due = double(now - lastTime) / nominal;
        // After a long sleep the ring may have gone round more than once
        if (due > WF_SOUND_FRAMES / 2.0) step += uint64_t(std::max(0.0, std::round((due - double(step)) / WF_SOUND_FRAMES))) * WF_SOUND_FRAMES;
        last = position, lastTime = now;
        if (step) moved = now;
        played += step;
        copy(out);
        if (step && played - zeroFrame >= WF_SOUND_FRAMES) follow(now);
        return double(now - moved) < nominal * WF_SOUND_RATE * 3;
    }
    uint64_t frames() const { return played; }
    uint64_t written() const { return copied; } // up to here `out` has samples

private:
    wf_sound *shared = nullptr;
    double nominal = 0, perFrame = 0, zero = 0; // host ticks; `zero` is when frame zeroFrame played
    uint32_t last = 0;
    uint64_t played = 0, copied = 0, zeroFrame = 0, lastTime = 0, moved = 0;

    void copy(volatile int16_t *out) {
        const uint64_t end = played + WF_SOUND_LEAD;
        if (copied < played) copied = played; // late: what the controller has passed is lost
        for (; copied < end; ++copied) {
            const uint32_t at = uint32_t(copied % WF_SOUND_FRAMES) * 2;
            for (uint32_t c = 0; c < 2; ++c) {
                const float v = shared->ring[at + c];
                out[at + c] = int16_t(std::lrintf(std::fmin(std::fmax(v, -1.0f), 1.0f) * 32767.0f)); // NaN gives -1
                shared->ring[at + c] = 0; // or an app that stops would repeat its last third of a second
            }
        }
        __atomic_store_n(&shared->consumed, copied, __ATOMIC_RELEASE);
    }
    // The controller's place jumps a little: follow it slowly, and jump only when it did.
    void follow(uint64_t now) {
        const uint64_t frame = played - played % WF_SOUND_FRAMES;
        const double seen = double(now) - double(played - frame) * perFrame;
        const double guess = zero + double(frame - zeroFrame) * perFrame, off = seen - guess;
        const bool jump = std::fabs(off) > nominal * WF_SOUND_RATE / 200 && zeroFrame; // 5 ms
        if (jump || !zeroFrame) zero = seen, perFrame = nominal;
        else {
            zero = guess + off / 8;
            perFrame += off / 64 / WF_SOUND_FRAMES;
            perFrame = std::fmin(std::fmax(perFrame, nominal * 0.999), nominal * 1.001);
        }
        zeroFrame = frame;
        publish(jump);
    }
    void publish(bool jump) { // a sequence lock: odd while it changes
        const uint32_t n = shared->sequence;
        __atomic_store_n(&shared->sequence, n + 1, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        __atomic_store_n(&shared->zeroFrame, zeroFrame, __ATOMIC_RELAXED);
        __atomic_store_n(&shared->zeroTime, uint64_t(zero), __ATOMIC_RELAXED);
        if (jump) __atomic_store_n(&shared->seed, shared->seed + 1, __ATOMIC_RELAXED);
        __atomic_store_n(&shared->sequence, n + 2, __ATOMIC_RELEASE);
    }
};

} // namespace windfall

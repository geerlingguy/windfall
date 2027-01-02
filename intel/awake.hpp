// SPDX-License-Identifier: MIT
// What a caller has to hold while it uses the graphics part's registers. Names and steps are those of Linux 6.18's xe driver (MIT).
#pragma once
#include "xe2.hpp"

#include <utility>
#include <vector>

namespace windfall::intel {

inline constexpr uint32_t FORCEWAKE_ACK_GT_MTL = 0xdfc, FORCEWAKE_GT = 0xa188;
inline constexpr uint32_t FORCEWAKE_ACK_RENDER = 0xd84, FORCEWAKE_RENDER = 0xa278; // the engines, and the cores
inline constexpr uint32_t GUC_HOST_INTERRUPT = 0x1901f0, MED_GUC_HOST_INTERRUPT = 0x190304; // how the GuCs are told of a message
inline constexpr uint32_t kWake = 1, kWakeMask = 1 << 16;
inline constexpr uint32_t STEER_SEMAPHORE = 0xfd0, MTL_MCR_SELECTOR = 0xfd4, MCR_MULTICAST = 1u << 31;

template <class F> inline bool wait(Bus &bus, uint32_t us, F done) {
    const uint64_t end = bus.now_us() + us;
    while (!done()) {
        if (bus.now_us() >= end) return done();
        bus.delay_us(10);
    }
    return true;
}

// The graphics part's registers answer only while it's awake (xe_force_wake.c)
class Awake {
public:
    explicit Awake(Bus &bus, bool engines = false) : bus_(bus) {
        wake(FORCEWAKE_GT, FORCEWAKE_ACK_GT_MTL);
        if (engines) wake(FORCEWAKE_RENDER, FORCEWAKE_ACK_RENDER);
    }
    void wake(uint32_t request, uint32_t answer) { // another part of it
        awake_.push_back({request, answer});
        bus_.wr32(request, kWakeMask | kWake);
        uint32_t ack = 0;
        const bool woken = wait(bus_, 50000, [&] { return (ack = bus_.rd32(answer)) & kWake; });
        if (woken && ack != ~0u) return;
        sleep();
        fail("the graphics part doesn't wake up (0x%08x)", ack);
    }
    ~Awake() { sleep(); }
    Awake(const Awake &) = delete;

private:
    void sleep() {
        for (; !awake_.empty(); awake_.pop_back()) {
            bus_.wr32(awake_.back().first, kWakeMask);
            wait(bus_, 50000, [&] { return !(bus_.rd32(awake_.back().second) & kWake); });
        }
    }
    Bus &bus_;
    std::vector<std::pair<uint32_t, uint32_t>> awake_; // what was asked for, and where the answer is
};

// Registers that exist once per unit: instance 0 is there for all that are read here (xe2lpg_instance0_steering_table). The
// card's firmware uses the same selector, hence the semaphore (xe_gt_mcr.c).
class Steered {
public:
    explicit Steered(Bus &bus) : bus_(bus) {
        if (!wait(bus_, 1000, [&] { return bus_.rd32(STEER_SEMAPHORE) == 1; })) fail("the steering semaphore isn't free");
        bus_.wr32(MTL_MCR_SELECTOR, MCR_MULTICAST);
    }
    ~Steered() { bus_.wr32(STEER_SEMAPHORE, 1); }
    Steered(const Steered &) = delete;
    uint32_t rd32(uint32_t reg) { return bus_.rd32(reg); }             // instance 0
    void wr32(uint32_t reg, uint32_t value) { bus_.wr32(reg, value); } // all instances

private:
    Bus &bus_;
};

} // namespace windfall::intel

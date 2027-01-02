// SPDX-License-Identifier: MIT
// Gives a card that runs to macOS's kernel, for the jobs of every program (include/windfall_intel.h): one address space with all
// of the VRAM in it, and one queue on the render engine.
#pragma once
#include "work.hpp"

#include <array>

namespace windfall::intel {

class Shared {
public:
    explicit Shared(Guc &guc, const Details &details); // runs an empty job, so that the GuC has the queue on the card
    using Handoff = std::array<uint64_t, 14>;          // windfall_intel.h. From then on only the kernel talks to the GuC
    Handoff handoff();
    void returned(); // the kernel has stopped
    const Engine &engine() const { return queue_.engine(); }
    static constexpr uint64_t kAddress = 1ull << 40;    // of VRAM's first byte
    static constexpr uint64_t kClients = 128ull << 20;  // the programs' part of VRAM starts there, behind the GuC's

private:
    Guc &guc_;
    const uint64_t usable_;
    Space space_;
    Queue queue_;
    uint32_t fence_;
};

// Gives the card jobs as kernel/windfall_accel.cpp does, 700 one after the other, so that both rings go around. Returns microseconds for each
double test_shared(Guc &guc, const Details &details);

} // namespace windfall::intel

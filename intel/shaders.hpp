// SPDX-License-Identifier: MIT
// Runs compute shaders on the card: kernels that windfall-aco compiled for PACO_XE2 (amdgpu/paco.h).
#pragma once
#include "../amdgpu/paco_xe2.h"
#include "work.hpp"

#include <memory>

namespace windfall::intel {

// Gives the render engine and every compute engine the shaders of first.ll, uncached and then through the card's caches. Checks
// all that they write, and throws Error when something is wrong. Returns a line for each engine
std::vector<std::string> first_shaders(Guc &guc, const Details &details);

// For looking into hangs: one job that never ends, of launches as a language model has them, small and with threads that wait for each
// other. It goes on beside what other contexts do, without a word to the GuC. In the environment: WINDFALL_STORM=render or compute,
// the engine, and of these after commas: plain (no waiting and no threadgroup memory), free (no RESOURCE_BARRIER between the
// launches), limits (on threads beside drawing, as Mesa has on the compute engine), progress (the launches' forward progress
// guarantee), alone (one threadgroup on a core at a time), still (commands only, no launches)
class Storm {
public:
    Storm(Guc &guc, const Details &details, const char *how); // while the GuC takes messages from here
    std::string look(); // each second or so: what it does, or empty. Throws once a round takes over 2 s
    void end();         // ends the job, before the queue goes
    const Engine &engine() const { return queue_->engine(); }

private:
    Guc &guc_;
    std::unique_ptr<Space> space_;
    std::unique_ptr<Queue> queue_;
    uint32_t memory_ = 0, jump_ = 0;
    uint64_t last_ = 0, moved_ = 0, rounds_ = 0, hz_;
};

} // namespace windfall::intel

// SPDX-License-Identifier: MIT
// Runs compute shaders on the card: kernels that windfall-aco compiled for PACO_XE2 (amdgpu/paco.h).
#pragma once
#include "../amdgpu/paco_xe2.h"
#include "work.hpp"

namespace windfall::intel {

// Gives the render engine and every compute engine the shaders of first.ll, uncached and then through the card's caches. Checks
// all that they write, and throws Error when something is wrong. Returns a line for each engine
std::vector<std::string> first_shaders(Guc &guc, const Details &details);

} // namespace windfall::intel

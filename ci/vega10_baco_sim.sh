#!/bin/sh
# SPDX-License-Identifier: MIT
# Builds and runs vega10_baco_sim: Vega 10 BACO enter/exit against a simulated NBIF/THM register file. No hardware needed.
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
linux="${WINDFALL_LINUX_PM:-$root/build/linux-pm-v6.18}"
"$root/amdgpu/pm/fetch.sh" "$linux"
amd="$linux/drivers/gpu/drm/amd"
mkdir -p "$root/build"
${CXX:-clang++} -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -I"$root/amdgpu" -I"$root/include" \
    -isystem "$amd/include" -isystem "$amd" "$root/amdgpu/vega10_baco_sim.cpp" -o "$root/build/vega10_baco_sim"
"$root/build/vega10_baco_sim"

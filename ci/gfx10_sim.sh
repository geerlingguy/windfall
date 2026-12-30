#!/bin/sh
# SPDX-License-Identifier: MIT
# Builds and runs gfx10_sim: the Navi 22 and Navi 14 bring-up code against a simulated card each. No firmware or
# hardware needed.
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
linux="${WINDFALL_LINUX_PM:-$root/build/linux-pm-v6.18}"
"$root/amdgpu/pm/fetch.sh" "$linux"
amd="$linux/drivers/gpu/drm/amd"
fw=$(mktemp -d)
trap 'rm -rf "$fw"' EXIT
mkdir -p "$root/build"
for navi14 in 0 1; do
    sim="$root/build/gfx10_sim"
    [ $navi14 = 0 ] || sim="$root/build/gfx10_1_sim"
    ${CXX:-clang++} -std=c++20 -O1 -g -Wall -Wextra -fsanitize=address,undefined -DGFX10_1=$navi14 -I"$root/amdgpu" \
        -I"$root/include" -isystem "$amd/include" -isystem "$amd" "$root/amdgpu/gfx10.cpp" "$root/amdgpu/gfx10_sim.cpp" -o "$sim"
    "$sim" "$fw"
    "$sim" "$fw" pi
done

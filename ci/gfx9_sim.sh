#!/bin/sh
# SPDX-License-Identifier: MIT
# Builds and runs gfx9_sim: the Vega 10 bring-up code against a simulated card. No firmware or hardware needed.
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
linux="${WINDFALL_LINUX_PM:-$root/build/linux-pm-v6.18}"
"$root/amdgpu/pm/fetch.sh" "$linux"
amd="$linux/drivers/gpu/drm/amd"
fw=$(mktemp -d)
trap 'rm -rf "$fw"' EXIT
mkdir -p "$root/build"
"$root/ci/compile.sh" "$root/build/gfx9_sim" -DWINDFALL_SIM_CLOCK -std=c++20 -O1 -g -Wall -Wextra -fsanitize=address,undefined -I"$root/amdgpu" -I"$root/include" \
    -isystem "$amd/include" -isystem "$amd" -pthread -- "$root/amdgpu/gfx9.cpp" "$root/amdgpu/gfx8.cpp" "$root/amdgpu/video_server.cpp" \
    "$root/amdgpu/gfx9_sim.cpp"
"$root/build/gfx9_sim" "$fw"

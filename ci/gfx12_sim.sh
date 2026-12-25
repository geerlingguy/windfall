#!/bin/sh
# SPDX-License-Identifier: MIT
# Builds and runs gfx12_sim: the Navi 48 bring-up code against a simulated card. No firmware or hardware needed.
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
linux="${WINDFALL_LINUX_PM:-$root/build/linux-pm-v6.18}"
"$root/amdgpu/pm/fetch.sh" "$linux"
amd="$linux/drivers/gpu/drm/amd"
fw=$(mktemp -d)
trap 'rm -rf "$fw"' EXIT
mkdir -p "$root/build"
${CXX:-clang++} -std=c++20 -O1 -g -Wall -Wextra -fsanitize=address,undefined -I"$root/amdgpu" -I"$root/include" \
    -isystem "$amd/include" -isystem "$amd" "$root/amdgpu/gfx12.cpp" "$root/amdgpu/gfx12_sim.cpp" "$root/amdgpu/video_server.cpp" -pthread \
    -o "$root/build/gfx12_sim"
"$root/build/gfx12_sim" "$fw"
"$root/ci/check_streams.sh" "$fw"

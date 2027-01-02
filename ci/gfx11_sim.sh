#!/bin/sh
# SPDX-License-Identifier: MIT
# Builds and runs gfx11_sim: the Navi 32 and Navi 33 bring-up code against a simulated card each. No firmware or
# hardware needed.
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
linux="${WINDFALL_LINUX_PM:-$root/build/linux-pm-v6.18}"
"$root/amdgpu/pm/fetch.sh" "$linux"
amd="$linux/drivers/gpu/drm/amd"
fw=$(mktemp -d)
trap 'rm -rf "$fw"' EXIT
mkdir -p "$root/build"
for navi33 in 0 1; do
    sim="$root/build/gfx11_sim"
    [ $navi33 = 0 ] || sim="$root/build/navi33_sim"
    "$root/ci/compile.sh" "$sim" -DWINDFALL_SIM_CLOCK -std=c++20 -O1 -g -Wall -Wextra -fsanitize=address,undefined -DNAVI33=$navi33 -I"$root/amdgpu" -I"$root/displays" \
        -I"$root/include" -isystem "$amd/include" -isystem "$amd" -pthread -- "$root"/displays/*.cpp "$root/amdgpu/gfx11.cpp" "$root/amdgpu/gfx11_sim.cpp" \
        "$root/amdgpu/video_server.cpp"
    "$sim" "$fw"
done
"$root/ci/check_streams.sh" "$fw"

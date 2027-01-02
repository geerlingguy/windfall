#!/bin/sh
# SPDX-License-Identifier: MIT
# Builds and runs gsp_sim: the Nvidia bring-up code against a simulated card. No firmware or hardware needed.
# Usage: ci/nvidia_sim.sh [FWDIR]   with FWDIR (nvidia/fetch_firmware.sh) it loads the real firmware files too
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "$root/build"
"$root/ci/compile.sh" "$root/build/gsp_sim" -std=c++20 -O1 -g -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=undefined -I"$root/include" -I"$root/amdgpu" -I"$root/displays" -I"$root/kernel" -- \
    "$root/nvidia/gsp.cpp" "$root/nvidia/compute.cpp" "$root/nvidia/display.cpp" "$root/displays/card.cpp" "$root/displays/screen.cpp" "$root/displays/mirror.cpp" "$root/displays/screens.cpp" "$root/displays/host_monitors.cpp" "$root/displays/second_screen.cpp" "$root/nvidia/sensors.cpp" "$root/nvidia/video.cpp" "$root/nvidia/video_test.cpp" "$root/video/service.cpp" "$root/nvidia/shared_test.cpp" "$root/nvidia/gsp_sim.cpp"
# All of its checks, in four parts
"$root/ci/side_by_side.sh" "'$root/build/gsp_sim' --ga106" "'$root/build/gsp_sim' --pi5" "'$root/build/gsp_sim' --ad103" "'$root/build/gsp_sim' --gb202"
if [ $# -gt 0 ]; then "$root/build/gsp_sim" "$1"; fi

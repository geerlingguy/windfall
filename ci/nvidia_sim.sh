#!/bin/sh
# SPDX-License-Identifier: MIT
# Builds and runs gsp_sim: the Nvidia bring-up code against a simulated card. No firmware or hardware needed.
# Usage: ci/nvidia_sim.sh [FWDIR]   with FWDIR (nvidia/fetch_firmware.sh) it loads the real firmware files too
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "$root/build"
${CXX:-clang++} -std=c++20 -O1 -g -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=undefined -I"$root/include" -I"$root/amdgpu" -I"$root/kernel" \
    "$root/nvidia/gsp.cpp" "$root/nvidia/compute.cpp" "$root/nvidia/display.cpp" "$root/nvidia/screen.cpp" "$root/nvidia/mirror.cpp" "$root/nvidia/screens.cpp" "$root/nvidia/host_monitors.cpp" "$root/nvidia/sensors.cpp" "$root/nvidia/video.cpp" "$root/nvidia/video_test.cpp" "$root/nvidia/video_service.cpp" "$root/nvidia/shared_test.cpp" "$root/nvidia/gsp_sim.cpp" -o "$root/build/gsp_sim"
"$root/build/gsp_sim"
if [ $# -gt 0 ]; then "$root/build/gsp_sim" "$1"; fi

#!/bin/sh
# SPDX-License-Identifier: MIT
# Builds and runs gfx11_sim: the Navi 32 bring-up code against a simulated card. No firmware or hardware needed.
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
linux="${WINDFALL_LINUX_PM:-$root/build/linux-pm-v6.18}"
"$root/amdgpu/pm/fetch.sh" "$linux"
amd="$linux/drivers/gpu/drm/amd"
fw=$(mktemp -d)
trap 'rm -rf "$fw"' EXIT
mkdir -p "$root/build"
${CXX:-clang++} -std=c++20 -O1 -g -Wall -Wextra -fsanitize=address,undefined -I"$root/amdgpu" -I"$root/include" \
    -isystem "$amd/include" -isystem "$amd" "$root/amdgpu/gfx11.cpp" "$root/amdgpu/gfx11_sim.cpp" "$root/amdgpu/video_server.cpp" -pthread \
    -o "$root/build/gfx11_sim"
"$root/build/gfx11_sim" "$fw"
# The encoder's headers, read by a real decoder; and the pictures of the stream that has any.
if command -v ffmpeg >/dev/null; then
    for s in baseline service7 service11; do
        ffmpeg -v error -xerror -i "$fw/$s.h264" -f rawvideo -pix_fmt nv12 -y "$fw/decoded.nv12"
        cmp "$fw/decoded.nv12" "$fw/$s.nv12"
    done
    for s in baseline.h264 high.h264 main.hevc; do
        ffmpeg -v trace -i "$fw/$s" -c copy -bsf:v trace_headers -f null - >"$fw/$s.log" 2>&1
        grep -q "slice_qp_delta" "$fw/$s.log"
        if grep "Failed to read" "$fw/$s.log"; then exit 1; fi
    done
    echo "ffmpeg reads the streams"
else
    echo "No ffmpeg: the streams stay unread"
fi

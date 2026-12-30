#!/bin/sh
# SPDX-License-Identifier: MIT
# What gfx11_sim and gfx12_sim leave in DIR: the encoder's headers, read by a real decoder; and the pictures of the streams
# that have any. Usage: ci/check_streams.sh DIR
set -eu
fw=$1
if command -v ffmpeg >/dev/null; then
    for s in baseline service7 service11 service23; do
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

#!/bin/sh
# SPDX-License-Identifier: MIT
# Builds windfall-nvidia, the bring-up tool for Nvidia GA10x cards.
# Usage: nvidia/build.sh [linux|malum|pi5|mac] [OUT]
#   linux  for Linux (the default)
#   pi5    on a Mac with the Command Line Tools, for macOS on the Raspberry Pi 5
#   mac    on a Mac, for a stock Mac with hosts/mac's driver extension
#   malum  for macOS (Malum) from Linux, without Apple's SDK (ZIG=path/to/zig)
set -eu
here=$(cd "$(dirname "$0")" && pwd)
mode=linux
case ${1:-} in linux | malum | pi5 | mac) mode=$1; shift ;; esac
out=${1:-"$here/../build/windfall-nvidia"}
mkdir -p "$(dirname "$out")"
# Instructions that the Pi 5 and the Altra lack are emulated by their hosts, but not on the card's memory: no stlur, ldapur, eor3.
set -- -std=c++20 -O2 -Wall -Wextra -I"$here/../include" -I"$here/../amdgpu" -I"$here/../displays" "$here/gsp.cpp" "$here/compute.cpp" "$here/display.cpp" "$here/../displays/card.cpp" "$here/../displays/screen.cpp" "$here/../displays/mirror.cpp" "$here/../displays/screens.cpp" "$here/../displays/host_monitors.cpp" "$here/../displays/second_screen.cpp" "$here/../displays/desktop.cpp" "$here/sensors.cpp" "$here/video.cpp" "$here/video_test.cpp" "$here/../video/service.cpp" "$here/shared_test.cpp" "$here/windfall_nvidia.cpp" -o "$out"
if [ "$mode" = malum ]; then
    "${ZIG:?set ZIG to zig}" c++ -target aarch64-macos.15.0 -mcpu=apple_m1-rcpc_immo-sha3 -DWINDFALL_MALUM "$@" "$here/../amdgpu/IOKit.tbd"
elif [ "$mode" = pi5 ]; then
    xcrun clang++ -arch arm64 -mmacosx-version-min=14.0 -mcpu=cortex-a76 -DWINDFALL_MALUM -DWINDFALL_PI5 "$@" -framework IOKit -framework CoreFoundation
    codesign -s - -f "$out"
elif [ "$mode" = mac ]; then
    xcrun clang++ -arch arm64 -mmacosx-version-min=26.0 -DWINDFALL_MALUM -DWINDFALL_MAC -fobjc-arc "$@" "$here/desktop.cpp" "$here/../amdgpu/desktop_mac.mm" \
        -framework IOKit -framework Foundation -framework CoreGraphics -framework CoreMedia -framework CoreVideo -framework ScreenCaptureKit
else
    ${CXX:-$(command -v clang++ || echo g++)} "$@"
fi
echo "built $out"

#!/bin/sh
# SPDX-License-Identifier: MIT
# Builds windfall-intel. Usage: intel/build.sh [linux|malum] [OUT]
#   linux  for Linux (the default)
#   malum  for macOS (Malum) from Linux, without Apple's SDK (ZIG=path/to/zig)
set -eu
here=$(cd "$(dirname "$0")" && pwd)
mode=linux
case ${1:-} in linux | malum) mode=$1; shift ;; esac
out=${1:-"$here/../build/windfall-intel"}
mkdir -p "$(dirname "$out")"
set -- -std=c++20 -O2 -Wall -Wextra -I"$here/../include" -I"$here/../amdgpu" -I"$here/../displays" "$here/xe2.cpp" "$here/guc.cpp" "$here/work.cpp" "$here/shaders.cpp" "$here/share.cpp" "$here/display.cpp" "$here/video.cpp" "$here/../video/service.cpp" "$here/../displays/card.cpp" "$here/windfall_intel.cpp" -o "$out"
if [ "$mode" = malum ]; then # without the instructions that the Altra lacks: no stlur, ldapur, eor3
    "${ZIG:?set ZIG to zig}" c++ -target aarch64-macos.15.0 -mcpu=apple_m1-rcpc_immo-sha3 -DWINDFALL_MALUM "$@" "$here/../displays/screen.cpp" "$here/../displays/screens.cpp" "$here/../displays/mirror.cpp" "$here/../displays/host_monitors.cpp" "$here/../displays/second_screen.cpp" "$here/../displays/desktop.cpp" "$here/../amdgpu/IOKit.tbd"
else
    ${CXX:-$(command -v clang++ || echo g++)} "$@"
fi
echo "built $out"

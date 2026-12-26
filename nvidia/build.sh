#!/bin/sh
# SPDX-License-Identifier: MIT
# Builds windfall-nvidia, the bring-up tool for Nvidia GA10x cards.
# Usage: nvidia/build.sh [linux|malum] [OUT]
#   linux  for Linux (the default)
#   malum  for macOS (Malum) from Linux, without Apple's SDK (ZIG=path/to/zig)
set -eu
here=$(cd "$(dirname "$0")" && pwd)
mode=linux
case ${1:-} in linux | malum) mode=$1; shift ;; esac
out=${1:-"$here/../build/windfall-nvidia"}
mkdir -p "$(dirname "$out")"
set -- -std=c++20 -O2 -Wall -Wextra "$here/gsp.cpp" "$here/compute.cpp" "$here/windfall_nvidia.cpp" -o "$out"
if [ "$mode" = malum ]; then
    "${ZIG:?set ZIG to zig}" c++ -target aarch64-macos.15.0 -DWINDFALL_MALUM -I"$here/../include" -I"$here/../amdgpu" "$@" "$here/../amdgpu/IOKit.tbd"
else
    ${CXX:-$(command -v clang++ || echo g++)} "$@"
fi
echo "built $out"

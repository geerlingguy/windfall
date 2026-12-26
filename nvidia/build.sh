#!/bin/sh
# SPDX-License-Identifier: MIT
# Builds windfall-nvidia, the bring-up tool for Nvidia GA10x cards. Linux only so far.
# Usage: nvidia/build.sh [OUT]
set -eu
here=$(cd "$(dirname "$0")" && pwd)
out=${1:-"$here/../build/windfall-nvidia"}
mkdir -p "$(dirname "$out")"
cxx=${CXX:-$(command -v clang++ || echo g++)}
$cxx -std=c++20 -O2 -Wall -Wextra "$here/gsp.cpp" "$here/compute.cpp" "$here/windfall_nvidia.cpp" -o "$out"
echo "built $out"

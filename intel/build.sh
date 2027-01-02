#!/bin/sh
# SPDX-License-Identifier: MIT
# Builds windfall-intel for Linux. Usage: intel/build.sh [OUT]
set -eu
here=$(cd "$(dirname "$0")" && pwd)
out=${1:-"$here/../build/windfall-intel"}
mkdir -p "$(dirname "$out")"
${CXX:-$(command -v clang++ || echo g++)} -std=c++20 -O2 -Wall -Wextra "$here/xe2.cpp" "$here/guc.cpp" "$here/work.cpp" "$here/shaders.cpp" "$here/share.cpp" "$here/windfall_intel.cpp" -o "$out"
echo "built $out"

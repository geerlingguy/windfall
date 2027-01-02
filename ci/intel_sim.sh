#!/bin/sh
# SPDX-License-Identifier: MIT
# Builds and runs xe2_sim: the Intel bring-up code against a simulated card. No firmware or hardware needed.
# Usage: ci/intel_sim.sh [GUC.bin]   with linux-firmware's xe/bmg_guc_70.bin it reads that too
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "$root/build"
"$root/ci/compile.sh" "$root/build/xe2_sim" -std=c++20 -O1 -g -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=undefined -I"$root/include" -I"$root/amdgpu" -I"$root/displays" -- \
    "$root/intel/xe2.cpp" "$root/intel/guc.cpp" "$root/intel/work.cpp" "$root/intel/shaders.cpp" "$root/intel/share.cpp" "$root/intel/display.cpp" "$root/displays/card.cpp" "$root/intel/display_sim.cpp" "$root/intel/xe2_sim.cpp"
"$root/build/xe2_sim" "$@"

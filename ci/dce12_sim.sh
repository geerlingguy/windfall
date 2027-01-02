#!/bin/sh
# SPDX-License-Identifier: MIT
# Builds and runs dce12_sim: showing frames on a Vega 10 (DCE 12.0) card, against a simulated display engine. No hardware needed.
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "$root/build"
${CXX:-clang++} -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -I"$root/amdgpu" -I"$root/include" \
    "$root/amdgpu/dce12_sim.cpp" -o "$root/build/dce12_sim"
"$root/build/dce12_sim"

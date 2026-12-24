#!/bin/sh
# SPDX-License-Identifier: MIT
# Runs the sound code (amdgpu/hda.hpp, amdgpu/sound_ring.hpp) against a simulated HD Audio controller.
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
"${CXX:-clang++}" -std=c++20 -O1 -g -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=undefined -pthread \
    "$root/amdgpu/hda_sim.cpp" -o "$out/sim"
timeout 60 "$out/sim"

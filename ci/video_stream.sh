#!/bin/sh
# SPDX-License-Identifier: MIT
# Builds and runs video/stream_test.cpp: the reader of H.264 and HEVC headers. No hardware needed.
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "$root/build"
${CXX:-clang++} -std=c++20 -O1 -g -Wall -Wextra -fsanitize=address,undefined -I"$root/amdgpu" "$root/video/stream_test.cpp" -o "$root/build/stream_test"
"$root/build/stream_test"

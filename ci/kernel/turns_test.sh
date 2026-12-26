#!/bin/sh
# SPDX-License-Identifier: MIT
# Builds and runs turns_test: clients sharing the kernel module's ring, on a simulated card. Needs a C++20 compiler.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
cp "$here/host_all.hpp" "$out/windfall_host_impl.hpp"
${CXX:-clang++} -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=undefined -fno-sanitize-recover=undefined -I"$out" -I"$here" \
    -I"$root/include" -I"$root/kernel" "$root/kernel/windfall_accel.cpp" "$here/turns_test.cpp" -o "$out/turns_test"
"$out/turns_test"

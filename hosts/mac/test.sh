#!/bin/sh
# SPDX-License-Identifier: MIT
# The Mac driver extension's own logic against a made-up card, on any computer. Usage: hosts/mac/test.sh
set -eu
here=$(cd "$(dirname "$0")" && pwd)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
${CXX:-clang++} -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -I"$here/../../include" \
    "$here/test_accel.cpp" -o "$out/test"
"$out/test"

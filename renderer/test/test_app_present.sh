#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# An app's command buffer counts as scheduled only once the surface it draws into has its pixels,
# and it lets go of the app's handlers once they ran; one that comes later runs at once.
# Runs its handlers' methods, -schedule and -execute as they are in MalumAppMetal.m, with stand-ins around them (needs clang and GCC's libobjc).
set -euo pipefail
cd "$(dirname "$0")"
out="$(mktemp -d)"
trap 'rm -rf "$out"' EXIT
sed -n '/^static void app_handler/,/^- (void)__waitUntilCompletedAsync/p' ../metal/MalumAppMetal.m > "$out/execute.inc"
sed -n '/^- (void)schedule {/,/^- (void)enqueue/p' ../metal/MalumAppMetal.m | sed '$d' >> "$out/execute.inc"
clang -Wall -fobjc-runtime=gcc -fblocks -I"$out" -isystem "$(gcc -print-file-name=include)" test_app_present.m -o "$out/t" \
  -L"$(dirname "$(gcc -print-file-name=libobjc.so)")" -lobjc -lpthread
"$out/t"

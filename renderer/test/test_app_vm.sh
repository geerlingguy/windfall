#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# What the plug-in lets VFX and CoreVideo believe about virtual machines, in one and outside one (needs clang).
set -euo pipefail
cd "$(dirname "$0")"
out="$(mktemp -d)"
trap 'rm -rf "$out"' EXIT
clang -Wall -Wextra -O1 -I../metal test_app_vm.c -o "$out/t"
"$out/t"
"$out/t" vm

#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Run a group of metal2vulkan's public cases on one Metal device, with what setup.sh built.
# usage: run.sh GROUP DEVICE [COUNT]
#        run.sh identity DEVICE        print the device, and run nothing on it
#   GROUP   simple, compute, graphics, mesh or out-of-bounds (see README.md)
#   DEVICE  part of the device's name or class: AppDevice (what apps get) or WindfallDevice
#   COUNT   only the first COUNT cases
# Cases already run are skipped, so a second call goes on where the first one stopped.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="${M2V_ROOT:-$HOME/m2v}"
export M2V_METAL_DEVICE="$2" M2V_TOOLS="$ROOT/tools" AIR_LLVM="$ROOT/llvm/bin" AIR_COMPILE="$ROOT/tools/compile-air"
export METAL2VULKAN_LLVM_AS="$ROOT/tools/llvm-as-new"
export CARGO_MANIFEST_DIR="$ROOT/src/crates/metal2vulkan-validation"
tool="$ROOT/src/target/debug/corpus-metal"
if [ "$1" = identity ]; then exec "$tool" --identity; fi
ids="$(python3 "$HERE/cases.py" list "$ROOT/src" "$1" ${3:+"$3"})"
# shellcheck disable=SC2086 # one argument per word
exec "$tool" --batch --device-type gpu --environment-id "windfall-$2" --out "$ROOT/runs/$2-$1" --gpu-wait-timeout 20 $ids

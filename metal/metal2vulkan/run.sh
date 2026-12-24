#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Run a group of metal2vulkan's public cases on one Metal device, one process per case.
# usage: run.sh GROUP DEVICE [COUNT]
#   GROUP   compute, fragment, vertex, mesh or out-of-bounds (see cases.py)
#   DEVICE  default (what apps draw with), headless (the compute device) or part of a name
#   COUNT   only the simplest COUNT cases
# Cases already run are skipped, so a second call goes on where the first one stopped. The batch
# stops at the first hang, and refuses to go on until ~/.local/state/m2v-gpu/hang is removed.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="${M2V_ROOT:-$HOME/m2v}"
export M2V_METAL_DEVICE="$2" M2V_TOOLS="$ROOT/tools" AIR_LLVM="$ROOT/llvm/bin" AIR_COMPILE="$ROOT/tools/compile-air"
export CARGO_MANIFEST_DIR="$ROOT/src/crates/metal2vulkan-validation"
ids=()
while read -r id; do
    ids+=(--case-id "$id")
done < <(python3 "$HERE/cases.py" list "$ROOT/src" "$1" | head -n "${3:-100000}")
exec "$ROOT/src/target/debug/corpus-metal" --batch --device-type gpu --environment-id "windfall-$2" \
    --out "$ROOT/runs/$2-$1" --gpu-wait-timeout 20 "${ids[@]}"

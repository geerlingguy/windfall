#!/bin/bash
# SPDX-License-Identifier: MIT
# Host test of built-in values that a Metal program declares outside its kernels, as Blender does, after aco/build.sh: each
# gives the same GPU code as the kernel argument (builtins.py). No GPU needed.
# Usage: LLVM_CONFIG=llvm-config-21 aco/test/builtins.sh
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="${WINDFALL_ACO_BUILD:-$HERE/../../build/windfall-aco}"
BIN="$("${LLVM_CONFIG:-llvm-config}" --bindir)"
OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT
python3 "$HERE/builtins.py" "$OUT/b.ll" "$HERE/textures.ll" > "$OUT/names"
"$BIN/llvm-as" "$OUT/b.ll" -o "$OUT/b.air"
FAMILIES=(8 9 12)
if grep -q /libnak.a "$ROOT/mesa.libs"; then FAMILIES+=(sm86); fi
FAILED=0
for gfx in "${FAMILIES[@]}"; do
    good=0
    while read -r name; do
        for way in arg call; do
            "$ROOT/windfall-aco" --gfx "$gfx" --air "$OUT/b.air" --kernel "${way}_$name" --local 8,8,1 -o "$OUT/$way.paco" > "$OUT/$way.log" 2>&1 ||
                { cat "$OUT/$way.log"; rm -f "$OUT/$way.paco"; }
        done
        if [ -s "$OUT/arg.paco" ] && cmp "$OUT/arg.paco" "$OUT/call.paco"; then good=$((good + 1)); else echo "$name ($gfx): FAIL"; FAILED=1; fi
        rm -f "$OUT"/*.paco
    done < "$OUT/names"
    echo "GPU family $gfx: $good built-in values the same both ways"
done
exit "$FAILED"

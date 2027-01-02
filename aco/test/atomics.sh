#!/bin/bash
# SPDX-License-Identifier: MIT
# Host test of compare-exchange (atomics.ll), after aco/build.sh: the reported success is the found value compared with
# the expected one, and nothing else. No GPU needed.
# Usage: LLVM_CONFIG=llvm-config-21 aco/test/atomics.sh
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="${WINDFALL_ACO_BUILD:-$HERE/../../build/windfall-aco}"
BIN="$("${LLVM_CONFIG:-llvm-config}" --bindir)"
OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT
FAILED=0

"$BIN/llvm-as" "$HERE/atomics.ll" -o "$OUT/atomics.air"
expect() { # GFX level, kernel, expected value in the GPU code, windfall-aco arguments...
    local gfx="$1" kernel="$2" want="$3" code found made
    shift 3
    code="$("$ROOT/windfall-aco" --gfx "$gfx" --air "$OUT/atomics.air" --kernel "$kernel" --local 64,1,1 "$@" --disasm -o "$OUT/k.paco" 2>&1 | tr -d '\0')" || true
    # %14:v[2] = flat_atomic_cmpswap ..., then %15:vcc = v_cmp_eq_i32 7, %14:v[2], then v_cndmask_b32 0, 1, %15:vcc
    found="$(sed -nE 's/.* (%[0-9]+):v\[[0-9]+\] = [a-z_]*(cmpswap|cmpst|cmpstore)_?.*/\1/p' <<< "$code")"
    made="$(sed -nE "s/.* (%[0-9]+):.* = v_cmp_eq_[iu]32 $want, ${found:-none}:.*/\1/p" <<< "$code")"
    if [ -n "$made" ] && grep -q "v_cndmask_b32 0, 1, $made:" <<< "$code"; then
        echo "$kernel (GFX$gfx): PASS"
    else
        echo "$kernel (GFX$gfx): FAIL"
        echo "$code"
        FAILED=1
    fi
}
for gfx in 8 9 10 11 12; do
    expect "$gfx" exchange_device 7
    expect "$gfx" exchange_group 7 --tg 0=16
    expect "$gfx" exchange_float 0x40e00000
done
exit "$FAILED"

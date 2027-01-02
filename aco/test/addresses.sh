#!/bin/bash
# SPDX-License-Identifier: MIT
# Host test of kernels that find buffers' addresses in memory (argument buffers: addresses.ll), after aco/build.sh: they
# compile for every family, say what they read and write, and compute the right addresses. No GPU needed.
# Usage: LLVM_CONFIG=llvm-config-21 aco/test/addresses.sh
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="${WINDFALL_ACO_BUILD:-$HERE/../../build/windfall-aco}"
BIN="$("${LLVM_CONFIG:-llvm-config}" --bindir)"
OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT
FAILED=0
FAMILIES=(8 9 10 11 12)
if grep -q /libnak.a "$ROOT/mesa.libs"; then FAMILIES+=(sm86 sm120); fi

"$BIN/llvm-as" "$HERE/addresses.ll" -o "$OUT/addresses.air"
report() { # name, ok (0 or 1), details
    if [ "$2" = 1 ]; then echo "$1: PASS"; else echo "$1: FAIL"; echo "$3"; FAILED=1; fi
}
compile() { # family, kernel, options...
    local gfx="$1" kernel="$2"
    shift 2
    "$ROOT/windfall-aco" --gfx "$gfx" --air "$OUT/addresses.air" --kernel "$kernel" --local 64,1,1 "$@" -o "$OUT/k.paco" 2>&1 | tr -d '\0' || true
}
summary() { # kernel, how its summary ends: slot 1 is written if the kernel stores to it, or takes its address and stores through one
    local gfx code ok
    for gfx in "${FAMILIES[@]}"; do
        code="$(compile "$gfx" "$1")"
        ok=0
        [[ "$code" == *", buffers 0x3, writes $2" ]] && ok=1
        report "$1 ($gfx)" "$ok" "$code"
    done
}
summary store '0x0, follows addresses, writes through addresses'
summary read '0x2, follows addresses'
summary vectors '0x0, follows addresses, writes through addresses'
summary atomics '0x0, follows addresses, writes through addresses'
summary list '0x2, follows addresses'
summary either '0x2, follows addresses, writes through addresses'
summary copies '0x2, follows addresses, writes through addresses'
summary integer '0x0, follows addresses, writes through addresses'
summary plain '0x2'
summary maybe '0x2, follows addresses, writes through addresses'
summary cases '0x2, follows addresses'
summary extras '0x2'

nir() { # kernel, what its NIR for GFX10 must have, how many lines
    local code got
    code="$(compile 10 "$1" --nir)"
    got="$(grep -cE "$2" <<< "$code" || true)"
    report "$1, $2" "$([ "$got" = "$3" ] && echo 1 || echo 0)" "$got (want: $3)
$code"
}
nir store '64 .*load_const \(0xfffffffffffffffc' 1                # a step back is negative in 64 bits
nir store '@load_global_amd .*access=readonly\|reorderable, ' 1  # args.b is constant memory
nir vectors '32x4 .*@load_global_amd \((%[0-9]+), .*base=(0|16), access=none' 2 # neighbours share an address
nir atomics '@global_atomic_amd .*base=0, atomic_op=iadd' 1
nir atomics '@global_atomic_swap_amd .*base=4, atomic_op=cmpxchg' 1 # adds a float
nir atomics '@global_atomic_swap_amd .*base=8, atomic_op=cmpxchg' 1
nir list '64 .*pack_64_2x32_split' 4                              # whole addresses go round the loop
nir maybe '^ *if ' 1                                              # around the store through a pointer that may be null
nir maybe '@(store_ssbo|store_global)' 2
nir falling '@load_global_amd .*base=6588416' 0                   # 4 GiB too high if the negative rest is widened by itself
nir falling '32 .*load_const \(0x00648800' 1
nir rising '@load_global_amd .*base=6327296' 1                    # neighbours can still share the rest
nir copies '32x4 .*@load_global_amd .*access=none' 1

if [[ " ${FAMILIES[*]} " == *" sm86 "* ]]; then
    # an Nvidia card stops at a vector that isn't aligned, and nobody knows where an address from memory points
    code="$(compile sm86 vectors --disasm)"
    [[ "$code" == *st.global* ]] && ! grep -qE '(ld|st)\.global.*\.b128 ' <<< "$code" && ok=1 || ok=0
    report "vectors (sm86), element by element" "$ok" "$code"
fi
exit "$FAILED"

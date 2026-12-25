#!/bin/bash
# SPDX-License-Identifier: MIT
# Host test of kernels that call linked visible functions (MTLLinkedFunctions), after aco/build.sh: the functions'
# arithmetic is in the kernel's GPU code, without a call. No GPU needed.
# Usage: LLVM_CONFIG=llvm-config-21 aco/test/linked.sh
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="${WINDFALL_ACO_BUILD:-$HERE/../../build/windfall-aco}"
BIN="$("${LLVM_CONFIG:-llvm-config}" --bindir)"
OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT
FAILED=0

kernel() { # callee, parameter types, arguments
    sed "s/CALLEE/$1/g; s/PARAMS/$2/; s/ARGS/$3/" "$HERE/linked.ll" | "$BIN/llvm-as" -o "$OUT/call_$1.air"
}
kernel twice "float" "float %x"
kernel first "float, float" "float %x, float 7.0" # one more than it takes
kernel outer "float" "float %x"                   # calls twice
"$BIN/llvm-as" "$HERE/linked_functions.ll" -o "$OUT/functions.air"

report() { # name, ok (0 or 1), details
    if [ "$2" = 1 ]; then
        echo "$1: PASS"
    else
        echo "$1: FAIL"
        echo "$3"
        FAILED=1
    fi
}
compile() { # kernel, linked functions...
    local kernel="$1" f args=()
    shift
    for f in "$@"; do args+=(--link "$f=$OUT/functions.air"); done
    "$ROOT/windfall-aco" --air "$OUT/$kernel.air" --kernel "$kernel" ${args[@]+"${args[@]}"} --disasm -o "$OUT/k.paco" 2>&1 | tr -d '\0'
}
expect() { # kernel, float instructions wanted in its code, linked functions...
    local kernel="$1" want="$2" code got ok=0
    shift 2
    if code="$(compile "$kernel" "$@")"; then
        got="$(grep -oE '\bv_(add|mul|mac|mad|ma)[a-z]*_f32[^;/]*' <<< "$code" | sed 's/  *$//' || true)"
        grep -qE "$want" <<< "$got" && [[ "$code" != *swappc* ]] && ok=1
    fi
    report "$kernel" "$ok" "$code"
}
expect call_twice '^v_(add|mul)' twice
expect call_first '^v_add.*1\.0' first
expect call_outer '4\.0' outer twice

# A function the pipeline doesn't link stops only the kernels that call it.
code="$(compile call_outer outer twice first)" && ok=1 || ok=0
report "an unused linked function" "$ok" "$code"
code="$(compile call_outer outer)" && ok=0 || ok=1
[[ "$code" == *"calls visible function twice, which the pipeline does not link"* ]] || ok=0
report "a missing linked function is named" "$ok" "$code"
exit "$FAILED"

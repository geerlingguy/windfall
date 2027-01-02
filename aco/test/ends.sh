#!/bin/bash
# SPDX-License-Identifier: MIT
# Host test of where a kernel's stores can end (paco_write_end), after aco/build.sh: the driver reads back a buffer only up
# to there, so an end that is too low would leave the CPU with old bytes. No GPU needed.
# Usage: LLVM_CONFIG=llvm-config-21 aco/test/ends.sh
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="${WINDFALL_ACO_BUILD:-$HERE/../../build/windfall-aco}"
BIN="$("${LLVM_CONFIG:-llvm-config}" --bindir)"
OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT
FAILED=0
FAMILIES=(8 9 12)
if grep -q /libnak.a "$ROOT/mesa.libs"; then FAMILIES+=(sm86); fi

# %x, %y: the thread's place in the grid; %m: a number from memory; the last line's %at: where in %o, in words of 4 bytes
check() { # name, how the kernel gets %at, the end for 3x5 threadgroups of 8x4 threads, options...
    local name="$1" gfx got
    {
        grep '^target' "$HERE/atomics.ll"
        echo "define void @k(ptr addrspace(1) %a, ptr addrspace(1) %o, <3 x i32> %t) {"
        echo "entry:"
        echo "  %x = extractelement <3 x i32> %t, i64 0"
        echo "  %y = extractelement <3 x i32> %t, i64 1"
        echo "  %m = load i32, ptr addrspace(1) %a, align 4"
        echo "$2"
        echo "  %p = getelementptr inbounds i32, ptr addrspace(1) %o, i64 %at"
        echo "  store i32 1, ptr addrspace(1) %p, align 4"
        echo "  ret void"
        echo "}"
        echo '!air.kernel = !{!0}'
        echo '!0 = !{ptr @k, !1, !2}'
        echo '!1 = !{}'
        echo '!2 = !{!3, !4, !5}'
        echo '!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"a"}'
        echo '!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"o"}'
        echo '!5 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint3", !"air.arg_name", !"t"}'
    } > "$OUT/k.ll"
    "$BIN/llvm-as" "$OUT/k.ll" -o "$OUT/k.air"
    for gfx in "${FAMILIES[@]}"; do
        if [ "${4:-}" = --wide ] && [ "$gfx" != sm86 ]; then continue; fi # AMD's 64-bit offsets are in halves by then: no end
        got="$("$ROOT/windfall-aco" --gfx "$gfx" --air "$OUT/k.air" --kernel k --local 8,4,1 --groups 3,5,1 "${@:4}" -o "$OUT/k.paco" 2>&1 | grep '^buffer' || true)"
        if [ "$got" = "buffer 1: stores $3" ]; then echo "$name ($gfx): PASS"; else echo "$name ($gfx): FAIL: $got (want: $3)"; FAILED=1; fi
    done
}
# x is below 24, y below 20
check 'one word for each thread' '  %at = zext i32 %x to i64' 'end at 96'
check 'rows' '  %r = mul i32 %y, 24
  %s = add i32 %r, %x
  %at = zext i32 %s to i64' 'end at 1920'
check 'a signed index' '  %r = mul nsw i32 %x, 100
  %s = add nsw i32 %r, 7
  %at = sext i32 %s to i64' 'end at 9232'
check 'masked' '  %s = and i32 %m, 255
  %at = zext i32 %s to i64' 'end at 1024'
check 'one of two' '  %s = icmp eq i32 %m, 0
  %u = shl i32 %y, 3
  %v = select i1 %s, i32 %x, i32 %u
  %at = zext i32 %v to i64' 'end at 676'
check 'an index from memory' '  %at = zext i32 %m to i64' 'anywhere'
check 'plus a number from memory' '  %s = add i32 %x, %m
  %at = zext i32 %s to i64' 'anywhere'
check 'a masked signed index' '  %s = and i32 %x, 1023
  %r = mul i32 %s, 3
  %at = sext i32 %r to i64' 'end at 12280'
check 'a loop' '  br label %loop
loop:
  %n = phi i32 [ %x, %entry ], [ %next, %loop ]
  %next = add i32 %n, 5
  %more = icmp ult i32 %next, %m
  br i1 %more, label %loop, label %done
done:
  %at = zext i32 %n to i64' 'anywhere'
# with 64-bit offsets a number that may be negative has no end
check 'signed, 64 bits' '  %r = mul i32 %x, 100
  %at = sext i32 %r to i64' 'end at 9204' --wide
check 'perhaps negative, 64 bits' '  %r = mul i32 %x, 200000000
  %at = sext i32 %r to i64' 'anywhere' --wide
# a step back has no useful end: as large as any buffer
check 'backwards' '  %r = sub i32 23, %x
  %at = zext i32 %r to i64' 'anywhere'
[ "$FAILED" = 0 ] || exit 1

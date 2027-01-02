#!/bin/bash
# SPDX-License-Identifier: MIT
# Host test of offsets over 4 GiB into a buffer, after aco/build.sh: with --wide (paco_kernel.wide) an address 12.5 GiB behind
# the binding must survive, straight, through a loop, a select and a pointer kept in thread memory. No GPU needed.
# Usage: LLVM_CONFIG=llvm-config-21 aco/test/wide.sh
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="${WINDFALL_ACO_BUILD:-$HERE/../../build/windfall-aco}"
BIN="$("${LLVM_CONFIG:-llvm-config}" --bindir)"
OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT
FAILED=0
FAR=13421772800 # 12.5 GiB: 0x320000000
{
    grep '^target' "$HERE/atomics.ll"
    cat << EOF
define void @straight(ptr addrspace(1) %a, ptr addrspace(1) %o, i32 %i) {
  %n = zext i32 %i to i64
  %b = getelementptr inbounds i8, ptr addrspace(1) %a, i64 $FAR
  %p = getelementptr inbounds float, ptr addrspace(1) %b, i64 %n
  %v = load float, ptr addrspace(1) %p, align 4
  %q = getelementptr inbounds float, ptr addrspace(1) %o, i64 %n
  store float %v, ptr addrspace(1) %q, align 4
  ret void
}
define void @loop(ptr addrspace(1) %a, ptr addrspace(1) %o, i32 %i) {
entry:
  %n = zext i32 %i to i64
  %b = getelementptr inbounds i8, ptr addrspace(1) %a, i64 $FAR
  br label %loop
loop:
  %p = phi ptr addrspace(1) [ %b, %entry ], [ %pn, %loop ]
  %k = phi i32 [ 0, %entry ], [ %kn, %loop ]
  %s = phi float [ 0.0, %entry ], [ %sn, %loop ]
  %v = load float, ptr addrspace(1) %p, align 4
  %sn = fadd float %s, %v
  %pn = getelementptr inbounds float, ptr addrspace(1) %p, i64 %n
  %kn = add i32 %k, 1
  %more = icmp ult i32 %kn, 100
  br i1 %more, label %loop, label %done
done:
  %q = getelementptr inbounds float, ptr addrspace(1) %o, i64 %n
  store float %sn, ptr addrspace(1) %q, align 4
  ret void
}
define void @select(ptr addrspace(1) %a, ptr addrspace(1) %o, i32 %i) {
  %n = zext i32 %i to i64
  %b = getelementptr inbounds i8, ptr addrspace(1) %a, i64 $FAR
  %odd = trunc i32 %i to i1
  %c = select i1 %odd, ptr addrspace(1) %b, ptr addrspace(1) %o
  %p = getelementptr inbounds float, ptr addrspace(1) %c, i64 %n
  %v = load float, ptr addrspace(1) %p, align 4
  %q = getelementptr inbounds float, ptr addrspace(1) %o, i64 %n
  store float %v, ptr addrspace(1) %q, align 4
  ret void
}
define void @memory(ptr addrspace(1) %a, ptr addrspace(1) %o, i32 %i) {
  %m = alloca [2 x ptr addrspace(1)], align 8
  %n = zext i32 %i to i64
  %b = getelementptr inbounds i8, ptr addrspace(1) %a, i64 $FAR
  %m1 = getelementptr inbounds [2 x ptr addrspace(1)], ptr %m, i64 0, i64 1
  store ptr addrspace(1) %o, ptr %m, align 8
  store ptr addrspace(1) %b, ptr %m1, align 8
  %odd = and i64 %n, 1
  %mi = getelementptr inbounds [2 x ptr addrspace(1)], ptr %m, i64 0, i64 %odd
  %c = load ptr addrspace(1), ptr %mi, align 8
  %p = getelementptr inbounds float, ptr addrspace(1) %c, i64 %n
  %v = load float, ptr addrspace(1) %p, align 4
  %q = getelementptr inbounds float, ptr addrspace(1) %o, i64 %n
  store float %v, ptr addrspace(1) %q, align 4
  ret void
}
; a buffer's address plus a thread's offset plus one that is the same for all threads
define void @uniform(ptr addrspace(1) %a, ptr addrspace(1) %o, i32 %i) {
  %n = zext i32 %i to i64
  %x = load i64, ptr addrspace(1) %a, align 8
  %y = mul i64 %n, %x
  %pp = getelementptr inbounds i8, ptr addrspace(1) %a, i64 8
  %u = load i64, ptr addrspace(1) %pp, align 8
  %b = getelementptr inbounds i8, ptr addrspace(1) %a, i64 %y
  %p = getelementptr inbounds float, ptr addrspace(1) %b, i64 %u
  %v = load float, ptr addrspace(1) %p, align 4
  %q = getelementptr inbounds float, ptr addrspace(1) %o, i64 %n
  store float %v, ptr addrspace(1) %q, align 4
  ret void
}
!air.kernel = !{!1, !2, !3, !5, !9}
!0 = !{}
!1 = !{ptr @straight, !0, !4}
!2 = !{ptr @loop, !0, !4}
!3 = !{ptr @select, !0, !4}
!5 = !{ptr @memory, !0, !4}
!9 = !{ptr @uniform, !0, !4}
EOF
    grep -E '^!(4|6|7|8) = ' "$HERE/atomics.ll"
} > "$OUT/wide.ll"
"$BIN/llvm-as" "$OUT/wide.ll" -o "$OUT/wide.air"

levels=(8 9 10 11 12)
if grep -q /libnak.a "$ROOT/mesa.libs"; then levels+=(sm86 sm120); fi
for gfx in "${levels[@]}"; do
    for kernel in straight loop select memory; do
        for wide in "" --wide; do
            "$ROOT/windfall-aco" --gfx "$gfx" --air "$OUT/wide.air" --kernel "$kernel" --local 64,1,1 $wide --nir -o "$OUT/k.paco" > "$OUT/nir" 2>&1 ||
                { cat "$OUT/nir"; FAILED=1; }
            # the constant, whole or without what the load adds itself, or its upper half: chosen, or next to a buffer's number
            found=no; if grep -qE '0x0*3[02]0000000|bcsel .*\(0x3\)|0x00030100' "$OUT/nir"; then found=yes; fi
            want=no; if [ -n "$wide" ]; then want=yes; fi
            if [ "$found" = "$want" ]; then echo "$kernel (GFX$gfx${wide:+, wide}): PASS"
            else echo "$kernel (GFX$gfx${wide:+, wide}): FAIL, offset kept: $found"; FAILED=1; fi
        done
    done
done
# LEA.HI with a uniform register as its third source: the card stops there ("Illegal Instruction Encoding")
for gfx in "${levels[@]}"; do
    case $gfx in sm*) ;; *) continue ;; esac
    "$ROOT/windfall-aco" --gfx "$gfx" --air "$OUT/wide.air" --kernel uniform --local 32,4,1 --wide --disasm -o "$OUT/k.paco" > "$OUT/code"
    lea="$(grep -cE ' = lea.*\.hi ' "$OUT/code" || true)" bad="$(od -An -v -tx4 -w4 "$OUT/k.paco" | grep -c 'e11$' || true)"
    if [ "$lea" != 0 ] && [ "$bad" = 0 ]; then echo "uniform (GFX$gfx): PASS"; else echo "uniform (GFX$gfx): FAIL, $lea LEA.HI, $bad of them refused"; FAILED=1; fi
done
exit "$FAILED"

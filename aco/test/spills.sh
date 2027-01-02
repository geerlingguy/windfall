#!/bin/bash
# SPDX-License-Identifier: MIT
# Host test of a kernel that needs more registers than there are, after aco/build.sh. From GFX9 on, ACO spills vector
# registers to threadgroup memory: the kernel's header must reserve it, or the card drops those stores. No GPU needed.
# Usage: LLVM_CONFIG=llvm-config-21 aco/test/spills.sh
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="${WINDFALL_ACO_BUILD:-$HERE/../../build/windfall-aco}"
BIN="$("${LLVM_CONFIG:-llvm-config}" --bindir)"
OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT
FAILED=0

# reverse: reads 270 words of b, then writes them back in the opposite order, so all are live at once
{
    grep '^target' "$HERE/atomics.ll"
    echo 'define void @reverse(ptr addrspace(1) %b, i32 %i) {'
    echo '  %n = mul i32 %i, 270'
    for k in $(seq 0 269); do
        printf '  %%x%d = add i32 %%n, %d\n  %%z%d = zext i32 %%x%d to i64\n' "$k" "$k" "$k" "$k"
        printf '  %%p%d = getelementptr inbounds i32, ptr addrspace(1) %%b, i64 %%z%d\n' "$k" "$k"
    done
    for k in $(seq 0 269); do printf '  %%v%d = load i32, ptr addrspace(1) %%p%d, align 4\n' "$k" "$k"; done
    for k in $(seq 0 269); do printf '  store i32 %%v%d, ptr addrspace(1) %%p%d, align 4\n' "$k" $((269 - k)); done
    echo '  ret void'
    echo '}'
    cat <<'LL'
!air.kernel = !{!1}
!0 = !{}
!1 = !{ptr @reverse, !0, !2}
!2 = !{!3, !4}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"b"}
!4 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
LL
} > "$OUT/spills.ll"
"$BIN/llvm-as" "$OUT/spills.ll" -o "$OUT/spills.air"
# waves of 32 lanes keep these in scratch memory
export WINDFALL_WAVE=64
for gfx in 9 10 11 12; do
    "$ROOT/windfall-aco" --gfx "$gfx" --air "$OUT/spills.air" --kernel reverse --local 64,1,1 --disasm -o "$OUT/k.paco" > "$OUT/code" 2>&1 || true
    if ! grep -aq 'ds_write_addtid' "$OUT/code"; then
        echo "reverse (GFX$gfx): FAIL, it doesn't spill to threadgroup memory, so it tests nothing"
        tail -n 5 "$OUT/code"
        FAILED=1
    elif python3 -I - "$OUT/k.paco" <<'PY'
import struct, sys
h = struct.unpack_from("<19I", open(sys.argv[1], "rb").read())
rsrc2, lds = h[3], h[10]  # paco_header in amdgpu/paco.h
sys.exit(not 0 < lds <= (rsrc2 >> 15 & 0x1ff) * 512)
PY
    then
        echo "reverse (GFX$gfx): PASS"
    else
        echo "reverse (GFX$gfx): FAIL, no room for the spilled registers"
        FAILED=1
    fi
done
# RDNA4: spill rather than have fewer than 6 waves (aco-min-waves.patch)
export WINDFALL_WAVE=32
for run in "0 256" " 240" "8 192"; do
    waves=${run% *} most=${run#* }
    got=$(env ${waves:+WINDFALL_MIN_WAVES="$waves"} "$ROOT/windfall-aco" --gfx 12 --air "$OUT/spills.air" --kernel reverse --local 64,1,1 -o "$OUT/k.paco" 2>&1 |
        sed -n 's/.* \([0-9]*\) VGPRs.*/\1/p')
    if [ "$got" = "$most" ]; then echo "registers for ${waves:-the usual} waves: PASS"
    else echo "registers for ${waves:-the usual} waves: FAIL, $got instead of $most"; FAILED=1; fi
done
exit "$FAILED"

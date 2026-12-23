#!/bin/bash
# SPDX-License-Identifier: MIT
# Host tests of textures and threads_per_grid in compute kernels, after aco/build.sh: layouts and descriptors (texture_test.c), and the GPU
# code of the kernels in textures.ll. No GPU needed.
# Usage: LLVM_CONFIG=llvm-config-21 aco/test/test.sh
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="${WINDFALL_ACO_BUILD:-$HERE/../../build/pectin-aco}"
LLVM_CONFIG="${LLVM_CONFIG:-llvm-config}"
BIN="$("$LLVM_CONFIG" --bindir)"
OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT

mapfile -t LIBS < "$ROOT/mesa.libs"
LLVM_LIB="$("$LLVM_CONFIG" --libdir)"
cc -std=gnu11 -O1 -Wall -Wextra -I"$HERE/.." -c "$HERE/texture_test.c" -o "$OUT/texture_test.o"
# shellcheck disable=SC2046
c++ -o "$OUT/texture_test" "$OUT/texture_test.o" "$ROOT/libpaco.a" "${LIBS[@]}" \
    -L"$LLVM_LIB" $("$LLVM_CONFIG" --link-shared --libs) -Wl,-rpath,"$LLVM_LIB" -lexpat -lz -lpthread -lm
"$OUT/texture_test"

"$BIN/llvm-as" "$HERE/textures.ll" -o "$OUT/textures.air"
"$ROOT/pectin-aco" --air "$OUT/textures.air" --all
# Each kernel's image instructions, in order. "glc" on the reads of accumulate and fenced: they must see its own writes.
# No "d16" anywhere: Polaris returns 16-bit texels unpacked, which this ACO doesn't expect.
disassemble() { # $OUT/k.paco
    python3 -I - "$OUT/k.paco" <<'PY' | "$BIN/llvm-mc" -arch=amdgcn -mcpu=gfx803 -disassemble 2>/dev/null
import struct, sys
d = open(sys.argv[1], "rb").read()
print(" ".join(f"0x{b:02x}" for b in d[76:76 + 4 * struct.unpack_from("<I", d, 16)[0]]))
PY
}
expect() {
    local kernel="$1" want="$2" got
    "$ROOT/pectin-aco" --air "$OUT/textures.air" --kernel "$kernel" --local 8,8,1 -o "$OUT/k.paco" > /dev/null
    got="$(disassemble | awk '/image_/ { s = $1; if (/ glc/) s = s "+glc"; if (/ da/) s = s "+da"; if (/ d16/) s = s "+d16"; printf "%s%s", sep, s; sep = " " }')"
    if [ "$got" = "$want" ]; then
        echo "$kernel: PASS"
    else
        echo "$kernel: FAIL, image instructions: $got (want: $want)"
        FAILED=1
    fi
}
FAILED=0
expect copy_2d "image_load image_store"
expect copy_half "image_load image_store"
expect copy_array "image_load+da image_store+da"
expect sample_arg "image_sample_lz image_store"
expect sample_expr "image_sample_lz image_store"
expect sample_3d "image_sample_lz image_store"
expect size_uint ""
expect size_level ""
expect accumulate "image_load+glc image_store image_load+glc image_store"
expect fenced "image_load+glc image_store image_load+glc image_store"
# threads_per_grid is s[5:7] (amdgpu/paco.h), stored as it is
"$ROOT/pectin-aco" --air "$OUT/textures.air" --kernel grid_size --local 8,8,1 -o "$OUT/k.paco" > /dev/null
CODE="$(disassemble)"
if [ "$(grep -oE 'v_mov_b32_e32 v[0-9]+, s[567]$' <<< "$CODE" | grep -oE 's[567]$' | sort -u | tr '\n' ' ')" = "s5 s6 s7 " ] &&
    [[ "$CODE" != *mul* ]]; then
    echo "grid_size: PASS"
else
    echo "grid_size: FAIL"
    echo "$CODE"
    FAILED=1
fi
# GFX8's 64- and 128-bit LDS stores need the alignment the AIR only claims
"$ROOT/pectin-aco" --air "$OUT/textures.air" --kernel unaligned_tg --local 8,8,1 --tg 0=1296 -o "$OUT/k.paco" > /dev/null
CODE="$(disassemble)"
if grep -q 'ds_write' <<< "$CODE" && ! grep -qE 'ds_write_b(64|128)' <<< "$CODE"; then
    echo "unaligned_tg: PASS"
else
    echo "unaligned_tg: FAIL"
    echo "$CODE"
    FAILED=1
fi
# mix() needs lowering before ACO, which only prints an error for what it can't select and goes on
"$ROOT/pectin-aco" --air "$OUT/textures.air" --kernel mix_floats --local 8,8,1 -o "$OUT/k.paco" > "$OUT/mix.log" 2>&1 || true
if [ -s "$OUT/k.paco" ] && ! grep -q 'ACO ERROR' "$OUT/mix.log" && grep -qE 'v_(ma[cd]|mul)_f32' <<< "$(disassemble)"; then
    echo "mix_floats: PASS"
else
    echo "mix_floats: FAIL"
    cat "$OUT/mix.log"
    FAILED=1
fi
exit "$FAILED"

#!/bin/bash
# SPDX-License-Identifier: MIT
# Host tests of textures and threads_per_grid in compute kernels, after aco/build.sh: layouts and descriptors (texture_test.c), and the GPU
# code of the kernels in textures.ll. No GPU needed.
# Usage: LLVM_CONFIG=llvm-config-21 aco/test/test.sh
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="${WINDFALL_ACO_BUILD:-$HERE/../../build/windfall-aco}"
LLVM_CONFIG="${LLVM_CONFIG:-llvm-config}"
BIN="$("$LLVM_CONFIG" --bindir)"
OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT

mapfile -t LIBS < "$ROOT/mesa.libs"
LLVM_LIB="$("$LLVM_CONFIG" --libdir)"
cc -std=gnu11 -O1 -Wall -Wextra -I"$HERE/.." -I"$HERE/../../amdgpu" -c "$HERE/texture_test.c" -o "$OUT/texture_test.o"
# shellcheck disable=SC2046
c++ -o "$OUT/texture_test" "$OUT/texture_test.o" -Wl,--start-group "$ROOT/libpaco.a" "${LIBS[@]}" -Wl,--end-group \
    -L"$LLVM_LIB" $("$LLVM_CONFIG" --link-shared --libs) -Wl,-rpath,"$LLVM_LIB" -lexpat -lz -lpthread -lm
"$OUT/texture_test" 8
"$OUT/texture_test" 9
"$OUT/texture_test" 10
"$OUT/texture_test" 10.1
"$OUT/texture_test" 12

# Intel
cc -std=gnu11 -O1 -Wall -Wextra -I"$HERE/.." -I"$HERE/../../amdgpu" -c "$HERE/xe_texture_test.c" -o "$OUT/xe_texture_test.o"
# shellcheck disable=SC2046
c++ -o "$OUT/xe_texture_test" "$OUT/xe_texture_test.o" -Wl,--start-group "$ROOT/libpaco.a" "${LIBS[@]}" -Wl,--end-group \
    -L"$LLVM_LIB" $("$LLVM_CONFIG" --link-shared --libs) -Wl,-rpath,"$LLVM_LIB" -lexpat -lz -lpthread -lm
"$OUT/xe_texture_test"

"$BIN/llvm-as" "$HERE/textures.ll" -o "$OUT/textures.air"
"$ROOT/windfall-aco" --air "$OUT/textures.air" --all
"$ROOT/windfall-aco" --gfx 10 --air "$OUT/textures.air" --all
"$ROOT/windfall-aco" --gfx 10.1 --air "$OUT/textures.air" --all
"$ROOT/windfall-aco" --gfx 11 --air "$OUT/textures.air" --all
"$ROOT/windfall-aco" --gfx 1102 --air "$OUT/textures.air" --all
"$ROOT/windfall-aco" --gfx 12 --air "$OUT/textures.air" --all
"$ROOT/windfall-aco" --gfx xe2 --air "$OUT/textures.air" --all
if grep -q /libnak.a "$ROOT/mesa.libs"; then # Nvidia
    cc -std=gnu11 -O1 -Wall -Wextra -I"$HERE/.." -I"$HERE/../../amdgpu" -isystem "$ROOT/mesa/include" -isystem "$ROOT/mesa/src" -isystem "$ROOT/mesa-build/src" \
        -isystem "$ROOT/mesa-build/src/nouveau/nil" -DHAVE_ENDIAN_H -c "$HERE/nv_texture_test.c" -o "$OUT/nv_texture_test.o"
    # shellcheck disable=SC2046
    c++ -o "$OUT/nv_texture_test" "$OUT/nv_texture_test.o" -Wl,--start-group "$ROOT/libpaco.a" "${LIBS[@]}" -Wl,--end-group \
        -L"$LLVM_LIB" $("$LLVM_CONFIG" --link-shared --libs) -Wl,-rpath,"$LLVM_LIB" -lexpat -lz -lpthread -lm
    "$BIN/llvm-as" "$HERE/atomics.ll" -o "$OUT/atomics.air"
    for gfx in sm86 sm120; do
        "$OUT/nv_texture_test" "$gfx"
        "$ROOT/windfall-aco" --gfx "$gfx" --air "$OUT/textures.air" --all
        "$ROOT/windfall-aco" --gfx "$gfx" --air "$OUT/atomics.air" --all
    done
fi
GFX=8
# Each kernel's image instructions, in order. "glc" on the reads of accumulate and fenced: they must see its own writes.
# No "d16" anywhere: Polaris returns 16-bit texels unpacked, which this ACO doesn't expect.
disassemble() { # $OUT/k.paco
    local cpu=gfx803 wave=()
    [ "$GFX" = 8 ] || { cpu=gfx1031; wave=(-mattr=+wavefrontsize64); }
    [ "$GFX" != 10.1 ] || cpu=gfx1012
    [ "$GFX" != 9 ] || { cpu=gfx900; wave=(); }
    python3 -I - "$OUT/k.paco" <<'PY' | "$BIN/llvm-mc" -arch=amdgcn -mcpu="$cpu" ${wave[@]+"${wave[@]}"} -disassemble 2>/dev/null
import struct, sys
d = open(sys.argv[1], "rb").read()
print(" ".join(f"0x{b:02x}" for b in d[76:76 + 4 * struct.unpack_from("<I", d, 16)[0]]))
PY
}
expect() {
    local kernel="$1" want="$2" got
    "$ROOT/windfall-aco" --gfx "$GFX" --air "$OUT/textures.air" --kernel "$kernel" --local 8,8,1 -o "$OUT/k.paco" > /dev/null
    got="$(disassemble | awk '/image_/ { s = $1; if (/ glc/) s = s "+glc"; if (/ da/) s = s "+da"; if (/ d16/) s = s "+d16"; if (match($0, /SQ_RSRC_IMG_[A-Z0-9_]+/)) s = s "+" substr($0, RSTART + 12, RLENGTH - 12); printf "%s%s", sep, s; sep = " " }')"
    if [ "$got" = "$want" ]; then
        echo "$kernel (GFX$GFX): PASS"
    else
        echo "$kernel (GFX$GFX): FAIL, image instructions: $got (want: $want)"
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
# GFX10 names the dimension in the instruction instead of "da"
for GFX in 10 10.1; do
    expect copy_2d "image_load+2D image_store+2D"
    expect copy_half "image_load+2D image_store+2D"
    expect copy_array "image_load+2D_ARRAY image_store+2D_ARRAY"
    expect sample_arg "image_sample_lz+2D image_store+2D"
    expect sample_expr "image_sample_lz+2D image_store+2D"
    expect sample_3d "image_sample_lz+3D image_store+2D"
    expect size_uint ""
    expect size_level ""
    expect accumulate "image_load+glc+2D image_store+2D image_load+glc+2D image_store+2D"
    expect fenced "image_load+glc+2D image_store+2D image_load+glc+2D image_store+2D"
done
# GFX9 refuses textures and samplers: the kernel must not run with another family's descriptors
{
    grep '^target' "$HERE/textures.ll"
    cat <<'LL'
define void @sampler_alone(ptr addrspace(1) %b, ptr addrspace(2) %s) {
  store float 1.0, ptr addrspace(1) %b, align 4
  ret void
}
!air.kernel = !{!1}
!0 = !{}
!1 = !{ptr @sampler_alone, !0, !2}
!2 = !{!3, !4}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"b"}
!4 = !{i32 1, !"air.sampler", !"air.location_index", i32 1, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"s"}
LL
} > "$OUT/sampler.ll"
"$BIN/llvm-as" "$OUT/sampler.ll" -o "$OUT/sampler.air"
"$ROOT/windfall-aco" --air "$OUT/sampler.air" --kernel sampler_alone --local 8,8,1 -o "$OUT/k.paco" > /dev/null
for kernel in copy_2d sample_3d size_uint sampler_alone; do
    file=textures
    [ "$kernel" != sampler_alone ] || file=sampler
    rm -f "$OUT/k.paco"
    if ! "$ROOT/windfall-aco" --gfx 9 --air "$OUT/$file.air" --kernel "$kernel" --local 8,8,1 -o "$OUT/k.paco" > "$OUT/log" 2>&1 &&
        grep -q 'not supported on GFX9 yet' "$OUT/log" && [ ! -e "$OUT/k.paco" ]; then
        echo "$kernel (GFX9) refused: PASS"
    else
        echo "$kernel (GFX9) refused: FAIL"
        cat "$OUT/log"
        FAILED=1
    fi
done
GFX=8
# threads_per_grid is s[5:7] (amdgpu/paco.h), stored as it is
"$ROOT/windfall-aco" --air "$OUT/textures.air" --kernel grid_size --local 8,8,1 -o "$OUT/k.paco" > /dev/null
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
"$ROOT/windfall-aco" --air "$OUT/textures.air" --kernel unaligned_tg --local 8,8,1 --tg 0=1296 -o "$OUT/k.paco" > /dev/null
CODE="$(disassemble)"
if grep -q 'ds_write' <<< "$CODE" && ! grep -qE 'ds_write_b(64|128)' <<< "$CODE"; then
    echo "unaligned_tg: PASS"
else
    echo "unaligned_tg: FAIL"
    echo "$CODE"
    FAILED=1
fi
# A constant offset of -1 on a vector loaded in pieces: the next pieces' must not wrap to 0 and lose the carry
"$ROOT/windfall-aco" --gfx 10 --air "$OUT/textures.air" --kernel bytes_below --local 64,1,1 -o "$OUT/k.paco" > /dev/null
GFX=10
CODE="$(disassemble)"
if [ "$(grep -c 'global_load_ubyte' <<< "$CODE")" -ge 2 ] && ! grep -qE 's_add_u32 s[0-9]+, s[0-9]+, 0$' <<< "$CODE"; then
    echo "bytes_below: PASS"
else
    echo "bytes_below: FAIL"
    echo "$CODE"
    FAILED=1
fi
# mix() and dot() need lowering before ACO, which only prints an error for what it can't select and goes on
for GFX in 8 9 10 10.1; do
    for kernel in mix_floats dot_floats; do
        rm -f "$OUT/k.paco"
        "$ROOT/windfall-aco" --gfx "$GFX" --air "$OUT/textures.air" --kernel "$kernel" --local 8,8,1 -o "$OUT/k.paco" > "$OUT/alu.log" 2>&1 || true
        if [ -s "$OUT/k.paco" ] && ! grep -q 'ACO ERROR' "$OUT/alu.log" && grep -qE 'v_(ma[cd]|mul|fma|fmac)(_legacy)?_f32' <<< "$(disassemble)"; then
            echo "$kernel (GFX$GFX): PASS"
        else
            echo "$kernel (GFX$GFX): FAIL"
            cat "$OUT/alu.log"
            FAILED=1
        fi
    done
done
exit "$FAILED"

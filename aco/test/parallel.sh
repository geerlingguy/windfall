#!/bin/bash
# SPDX-License-Identifier: MIT
# Host test of compiling several kernels at once, and of the cache of compiled kernels on disk, after aco/build.sh
# (parallel_test.c). No GPU needed.
# Usage: LLVM_CONFIG=llvm-config-21 aco/test/parallel.sh
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="${WINDFALL_ACO_BUILD:-$HERE/../../build/windfall-aco}"
LLVM_CONFIG="${LLVM_CONFIG:-llvm-config}"
BIN="$("$LLVM_CONFIG" --bindir)"
OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT

mapfile -t LIBS < "$ROOT/mesa.libs"
LLVM_LIB="$("$LLVM_CONFIG" --libdir)"
cc -std=gnu11 -O1 -Wall -Wextra -I"$HERE/.." -I"$HERE/../../amdgpu" -I"$HERE/../../compiler" -c "$HERE/parallel_test.c" -o "$OUT/parallel_test.o"
# shellcheck disable=SC2046
c++ -o "$OUT/parallel_test" "$OUT/parallel_test.o" -Wl,--start-group "$ROOT/libpaco.a" "${LIBS[@]}" -Wl,--end-group \
    -L"$LLVM_LIB" $("$LLVM_CONFIG" --link-shared --libs) -Wl,-rpath,"$LLVM_LIB" -lexpat -lz -lpthread -lm
KERNELS=()
for f in textures atomics; do
    "$BIN/llvm-as" "$HERE/$f.ll" -o "$OUT/$f.air"
    while read -r k; do KERNELS+=("$OUT/$f.air:$k"); done < <(sed -n 's/^define void @\([a-z0-9_]*\)(.*/\1/p' "$HERE/$f.ll")
done
FAMILIES=(8 12)
if grep -q /libnak.a "$ROOT/mesa.libs"; then FAMILIES+=(sm86 sm120); fi
FAILED=0
for gfx in "${FAMILIES[@]}"; do
    mkdir "$OUT/cache-$gfx"
    echo "GPU family $gfx"
    "$OUT/parallel_test" "$gfx" "$OUT/cache-$gfx" "${KERNELS[@]}" || FAILED=1
done
exit "$FAILED"

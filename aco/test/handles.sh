#!/bin/bash
# SPDX-License-Identifier: MIT
# Host test of kernels that find textures in memory (argument buffers) or pick samplers from a constant list (handles.ll), after
# aco/build.sh: they compile for every family, AMD's loop over the textures that a wave's threads pick, and what isn't
# supported is refused with its reason. No GPU needed.
# Usage: LLVM_CONFIG=llvm-config-21 aco/test/handles.sh
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="${WINDFALL_ACO_BUILD:-$HERE/../../build/windfall-aco}"
BIN="$("${LLVM_CONFIG:-llvm-config}" --bindir)"
OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT
FAILED=0
AMD=(8 10 11 12)
NVIDIA=()
if grep -q /libnak.a "$ROOT/mesa.libs"; then NVIDIA=(sm86 sm120); fi

"$BIN/llvm-as" "$HERE/handles.ll" -o "$OUT/handles.air"
check() { # gfx, kernel, patterns that the output must have, each with how many lines...
    local gfx="$1" kernel="$2" code got bad=""
    shift 2
    code="$("$ROOT/windfall-aco" --gfx "$gfx" --air "$OUT/handles.air" --kernel "$kernel" --local 64,1,1 --disasm -o "$OUT/k.paco" 2>&1 | tr -d '\0' || true)"
    while [ $# -gt 0 ]; do
        got="$(grep -cE "$1" <<< "$code" || true)"
        [ "$got" = "$2" ] || bad+="$got lines of '$1' (want: $2)"$'\n'
        shift 2
    done
    if [ -z "$bad" ]; then echo "$kernel ($gfx): PASS"; else echo "$kernel ($gfx): FAIL"; echo "$bad$code"; FAILED=1; fi
}
MEMORY='buffers 0x3, writes 0x2, follows addresses, textures from memory$'
for gfx in "${AMD[@]}"; do
    # one loop: the texture's two halves and the sampler's number are the first thread's; its descriptor is loaded unless the handle is 0
    check "$gfx" pick "$MEMORY" 1 'v_readfirstlane_b32' 3 's_load_(dwordx8|b256)' 1 'image_sample' 1 'kind:.*loop-header' 1
    check "$gfx" solid "$MEMORY" 1 'v_readfirstlane_b32' 2 's_load_(dwordx8|b256)' 1 'image_sample' 1
    check "$gfx" listed 'buffers 0x2, writes 0x2$' 1 'v_readfirstlane_b32' 1 'image_sample' 1
    check "$gfx" ask "$MEMORY" 1 'image_load' 1
done
for gfx in ${NVIDIA[@]+"${NVIDIA[@]}"}; do
    # each thread's own texture and sampler in one register, no loop
    check "$gfx" pick "$MEMORY" 1 'tex\.2d.* bindless ' 1 '^ *bra ' 0
    check "$gfx" solid "$MEMORY" 1 'tex\.3d.* bindless ' 1
    check "$gfx" listed 'buffers 0x2, writes 0x2$' 1 'tex\.2d.* bindless ' 1
    check "$gfx" ask "$MEMORY" 1 'tld.* bindless ' 1
done
check 9 pick 'not supported on GFX9 yet' 1
for gfx in "${AMD[@]}" ${NVIDIA[@]+"${NVIDIA[@]}"}; do
    check "$gfx" write "writing a texture from an argument buffer isn't supported yet" 1
    check "$gfx" cube 'unfiltered reads of a cube texture from an argument buffer' 1
    check "$gfx" bicubic 'filter::bicubic with a texture from an argument buffer' 1
done
exit "$FAILED"

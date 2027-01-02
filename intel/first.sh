#!/bin/bash
# SPDX-License-Identifier: MIT
# Compiles first.ll and matrix kernels of llama.cpp's into first_shaders.hpp, after aco/build.sh. The card's tests need neither LLVM nor Mesa that way.
# It needs clang++ for the matrix kernels (CLANG).
# Usage: LLVM_CONFIG=llvm-config-21 intel/first.sh
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=${WINDFALL_ACO_BUILD:-$here/../build/windfall-aco}
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
"$("${LLVM_CONFIG:-llvm-config}" --bindir)/llvm-as" "$here/first.ll" -o "$out/first.air"
python3 -I "$here/multiply.py" source >"$out/multiply.cpp"
"${CLANG:-clang++}" -std=c++20 -target spir64 -O2 -fno-exceptions -fno-rtti -ffreestanding -fno-vectorize -fno-slp-vectorize -Wno-unknown-attributes \
    -S -emit-llvm "$out/multiply.cpp" -o - | python3 -I "$here/multiply.py" air >"$out/multiply.ll"
"$("${LLVM_CONFIG:-llvm-config}" --bindir)/llvm-as" "$out/multiply.ll" -o "$out/multiply.air"
while read -r name size more; do
    file=$out/first.air
    case $name in multiply|vector|stream*) file=$out/multiply.air ;; esac
    # shellcheck disable=SC2086
    WINDFALL_CHECK=1 WINDFALL_TRY=1 "$root/windfall-aco" --gfx xe2 --air "$file" --kernel "$name" --local "$size" $more -o "$out/$name.paco" >"$out/log" || { cat "$out/log"; exit 1; }
    echo "$name" >>"$out/names"
done <<'KERNELS'
numbers 64,1,1
places 8,4,2
shared 64,1,1 --tg 0=256
steps 32,1,1
count 64,1,1
private 64,1,1
matrix 32,1,1
products 32,1,1
paint 8,8,1
look 8,8,1
speed 64,1,1
multiply 1024,1,1
vector 64,1,1
streamq4 64,1,1
streamq6 64,1,1
streamq8 64,1,1
waits 256,1,1 --tg 0=12288
KERNELS
mapfile -t libs <"$root/mesa.libs"
llvm=$("${LLVM_CONFIG:-llvm-config}" --libdir)
cc -std=gnu11 -O1 -Wall -Wextra -I"$here/../aco" -I"$here/../amdgpu" -c "$here/first_texture.c" -o "$out/first_texture.o"
# shellcheck disable=SC2046
c++ -o "$out/first_texture" "$out/first_texture.o" -Wl,--start-group "$root/libpaco.a" "${libs[@]}" -Wl,--end-group \
    -L"$llvm" $("${LLVM_CONFIG:-llvm-config}" --link-shared --libs) -Wl,-rpath,"$llvm" -lexpat -lz -lpthread -lm
"$out/first_texture" >"$out/texture"
python3 -I - "$out" >"$here/first_shaders.hpp" <<'PYTHON'
import struct, sys
from pathlib import Path
out = Path(sys.argv[1])
print("// SPDX-License-Identifier: MIT\n// Made by first.sh from first.ll and multiply.py: PACO files (amdgpu/paco.h) for Battlemage. Don't edit.\n#pragma once\n#include <cstdint>\n\nnamespace windfall::intel {\n")
for name in (out / "names").read_text().split():
    data = (out / f"{name}.paco").read_bytes()
    words = struct.unpack(f"<{len(data) // 4}I", data)
    print(f"inline constexpr uint32_t k{name.capitalize()}[] = {{")
    for i in range(0, len(words), 12):
        print("    " + " ".join(f"0x{w:x}," for w in words[i:i + 12]))
    print("};")
print((out / "texture").read_text() + "\n} // namespace windfall::intel")
PYTHON
echo "wrote $here/first_shaders.hpp"

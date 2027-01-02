#!/bin/bash
# SPDX-License-Identifier: MIT
# Compiles first.ll into first_shaders.hpp, after aco/build.sh. The card's tests need neither LLVM nor Mesa that way.
# Usage: LLVM_CONFIG=llvm-config-21 intel/first.sh
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=${WINDFALL_ACO_BUILD:-$here/../build/windfall-aco}
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
"$("${LLVM_CONFIG:-llvm-config}" --bindir)/llvm-as" "$here/first.ll" -o "$out/first.air"
while read -r name size more; do
    # shellcheck disable=SC2086
    "$root/windfall-aco" --gfx xe2 --air "$out/first.air" --kernel "$name" --local "$size" $more -o "$out/$name.paco" >"$out/log" || { cat "$out/log"; exit 1; }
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
speed 64,1,1
KERNELS
python3 -I - "$out" >"$here/first_shaders.hpp" <<'PYTHON'
import struct, sys
from pathlib import Path
out = Path(sys.argv[1])
print("// SPDX-License-Identifier: MIT\n// Made by first.sh from first.ll: PACO files (amdgpu/paco.h) for Battlemage. Don't edit.\n#pragma once\n#include <cstdint>\n\nnamespace windfall::intel {\n")
for name in (out / "names").read_text().split():
    data = (out / f"{name}.paco").read_bytes()
    words = struct.unpack(f"<{len(data) // 4}I", data)
    print(f"inline constexpr uint32_t k{name.capitalize()}[] = {{")
    for i in range(0, len(words), 12):
        print("    " + " ".join(f"0x{w:x}," for w in words[i:i + 12]))
    print("};")
print("\n} // namespace windfall::intel")
PYTHON
echo "wrote $here/first_shaders.hpp"

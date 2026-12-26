#!/bin/sh
# SPDX-License-Identifier: MIT
# Makes collatz.hpp from generate.c with Mesa's shader compiler for Nvidia cards (NAK). Only needed after a change there.
# Usage: nvidia/shaders/generate.sh MESA_BUILD   a build directory of Mesa 27.0.0-devel (31ffcd5) with the driver nouveau:
#   meson setup MESA_BUILD MESA -Dvulkan-drivers=nouveau -Dgallium-drivers= -Dbuildtype=release && ninja -C MESA_BUILD
set -eu
here=$(cd "$(dirname "$0")" && pwd)
cd "${1:?usage: generate.sh MESA_BUILD}"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
# The compiler's own flags, from one of its files
flags=$(ninja -t commands src/nouveau/compiler/libnak.a.p/nak_nir.c.o | tail -1 | sed 's/ -MD.*//; s/ -fdiagnostics-color=[a-z]*//')
eval "$flags -Wno-unused -c '$here/generate.c' -o '$work/generate.o'"
# shellcheck disable=SC2046  # Mesa's paths have no spaces
c++ -o "$work/generate" "$work/generate.o" -Wl,--gc-sections -Wl,--start-group \
    $(find src/nouveau/compiler src/nouveau/headers src/nouveau/winsys src/nouveau/nil src/compiler src/util src/c11 -maxdepth 3 -name '*.a') \
    -Wl,--end-group -ldrm -lz -lzstd -lexpat -lm -lpthread -ldl
"$work/generate" >"$work/collatz.hpp"
mv "$work/collatz.hpp" "$here/collatz.hpp"
echo "wrote $here/collatz.hpp"

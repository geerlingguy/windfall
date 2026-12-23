#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Texels an app hands over or asks for: compressed formats count in blocks, and nothing past the app's memory is touched.
# Runs -texels:... as it is in MalumAppMetal.m (needs clang, and GCC's libobjc except on macOS).
set -euo pipefail
cd "$(dirname "$0")"
out="$(mktemp -d)"
trap 'rm -rf "$out"' EXIT
sed -n '/^- (void)texels:/,/^}/p' ../metal/MalumAppMetal.m > "$out/texels.inc"
{ sed -n '/^static NSUInteger ravyn_bpp/,/^}/p' ../metal/MalumAltraMetal.m
  sed -n '/^static uint32_t app_bpp/,/^}/p; /^static int app_block/,/^}/p' ../metal/MalumAppMetal.m; } > "$out/bpp.inc"
if [[ "$(uname)" == Darwin ]]; then runtime=(-lobjc)
else runtime=(-fobjc-runtime=gcc -isystem "$(gcc -print-file-name=include)" -L"$(dirname "$(gcc -print-file-name=libobjc.so)")" -lobjc); fi
clang -Wall -Wno-objc-root-class -I"$out" -I../metal test_app_texels.m -o "$out/t" "${runtime[@]}"
"$out/t"

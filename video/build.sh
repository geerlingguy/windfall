#!/bin/sh
# SPDX-License-Identifier: MIT
# Builds WindfallVideo.dylib on a Mac with the Command Line Tools. Usage: video/build.sh [OUT]
set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/.." && pwd)
out=${1:-"$root/build/WindfallVideo.dylib"}
mkdir -p "$(dirname "$out")"
xcrun clang++ -arch arm64 -mmacosx-version-min=14.0 -std=c++20 -O2 -Wall -Wextra -fvisibility=hidden -dynamiclib \
    -install_name /usr/local/windfall/WindfallVideo.dylib -I"$root/include" -I"$root/amdgpu" "$here/encoder_mac.cpp" "$here/decoder_mac.cpp" \
    -framework CoreFoundation -framework CoreMedia -framework CoreVideo -framework IOKit -framework IOSurface -framework VideoToolbox -o "$out"
codesign -s - -f "$out"
echo "built $out"
# TEMPORARY
xcrun clang++ -arch arm64 -mmacosx-version-min=14.0 -std=c++20 -O2 "$here/probe_mac.cpp" -framework CoreFoundation -framework CoreMedia \
    -framework CoreVideo -framework IOSurface -framework VideoToolbox -o "$(dirname "$out")/video-probe"

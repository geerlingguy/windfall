#!/bin/bash
# SPDX-License-Identifier: MIT
# Builds the package for a stock Mac on an Apple silicon Mac: build/windfall-mac.tar.gz. Needs Xcode, and Homebrew's
# llvm, lld, meson, ninja and python mako, pyyaml, packaging.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
PROJECT="$(cd "$HERE/../.." && pwd)"
export PATH="/opt/homebrew/opt/llvm/bin:/opt/homebrew/opt/lld/bin:$PATH"
OUT="$PROJECT/build/windfall-mac"
rm -rf "${PROJECT:?}/build/windfall-mac"
mkdir -p "$OUT"
"$HERE/build.sh"
"$PROJECT/amdgpu/build.sh" mac "$OUT/windfall-amdgpu"
"$PROJECT/aco/build.sh"
"$PROJECT/metal/build.sh"
cp -R "$PROJECT/build/mac/Windfall.app" "$PROJECT/build/windfall-metal/WindfallMetal.bundle" "$OUT/"
xcrun clang -arch arm64 -mmacosx-version-min=26.0 -O2 -Wall -Wextra -Werror -fobjc-arc -dynamiclib -I"$PROJECT/include" \
    -framework Foundation -framework IOKit -framework Metal -install_name @rpath/windfall-metal-devices.dylib \
    "$HERE/metal_devices.m" -o "$OUT/windfall-metal-devices.dylib"
cp "$PROJECT/build/windfall-metal/windfall-metal-test" "$HERE/windfall-mac" "$HERE/README.md" "$PROJECT/LICENSE" \
    "$PROJECT/LICENSE-MIT" "$OUT/"
sort -u -k2 "$HERE/firmware.sha256" <(grep -v polaris "$PROJECT/package/firmware.sha256") >"$OUT/firmware.sha256"
COPYFILE_DISABLE=1 tar -C "$PROJECT/build" -czf "$PROJECT/build/windfall-mac.tar.gz" windfall-mac
echo "built build/windfall-mac.tar.gz"

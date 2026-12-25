#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Builds the Pi 5 package on an Apple silicon Mac: build/windfall-pi5.tar.gz, for any Pectin or Malum with an add-on
# slot. Needs the Command Line Tools and Homebrew's llvm, lld, meson, ninja and python mako, pyyaml, packaging; no host
# checkout and no kernel. Usage: package/build.sh [--no-desktop]   (without the renderer that draws the desktop)
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
PROJECT="$(cd "$HERE/.." && pwd)"
[ "$(uname)" = Darwin ] || { echo "Run it on a Mac" >&2; exit 1; }
export PATH="/opt/homebrew/opt/llvm/bin:/opt/homebrew/opt/lld/bin:$PATH"
OUT="$PROJECT/build/windfall-pi5"
VERSION="$(cd "$PROJECT" && git describe --always --dirty --tags 2>/dev/null || echo unknown)"
rm -rf "${PROJECT:?}/build/windfall-pi5"
mkdir -p "$OUT"
"$PROJECT/hosts/pi5/build.sh" "$PROJECT/build/pi5-module"
"$PROJECT/amdgpu/build.sh" macos "$OUT/windfall-amdgpu"
"$PROJECT/aco/build.sh"
"$PROJECT/metal/build.sh"
"$PROJECT/video/build.sh" "$OUT/WindfallVideo.dylib"
"$PROJECT/sound/build.sh" "$OUT/WindfallSound.driver"
MALUM_OUT_DIR="$PROJECT/build/addon-desktop" python3 "$PROJECT/renderer/metal/build_altra_metal.py" --addon
if [ "${1:-}" != --no-desktop ]; then
    "$PROJECT/renderer/build.sh" mac
    cp "$PROJECT/build/renderer/malum_gpud" "$OUT/"
fi
xcrun clang -arch arm64 -mmacosx-version-min=14.0 -std=gnu11 -O2 -Wall -Wextra -Werror -I"$PROJECT/include" \
    "$HERE/windfall-image.c" -o "$OUT/windfall-image"
cp "$PROJECT/build/pi5-module/windfall-kernel.so" "$HERE/windfall" "$HERE/firmware.sha256" \
    "$PROJECT/renderer/desktop/windfall-desktop" "$PROJECT/amdgpu/desk-agent.sh" "$PROJECT/amdgpu/desk-auto.sh" \
    "$PROJECT/build/windfall-metal/windfall-metal-test" "$PROJECT/LICENSE" "$PROJECT/LICENSE-MIT" "$OUT/"
cp -R "$PROJECT/build/windfall-metal/WindfallMetal.bundle" "$PROJECT/build/addon-desktop/AddonDesktop.bundle" "$OUT/"
echo "$VERSION" >"$OUT/VERSION"
# macOS's own metadata files would end up in the bundles
COPYFILE_DISABLE=1 tar -C "$PROJECT/build" -czf "$PROJECT/build/windfall-pi5.tar.gz" windfall-pi5
echo "built build/windfall-pi5.tar.gz ($VERSION)"

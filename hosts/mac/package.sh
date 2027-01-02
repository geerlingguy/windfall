#!/bin/bash
# SPDX-License-Identifier: MIT
# Builds the package for a stock Mac on an Apple silicon Mac: build/windfall-mac.tar.gz. Needs Xcode, and Homebrew's
# llvm, lld, meson, ninja and python mako, pyyaml, packaging; for Nvidia cards also rust, bindgen and cbindgen. --3d: also the renderers
# (radeonsi, and Zink on NVK) and the device that draws; the Nvidia one needs Homebrew's libclc, spirv-llvm-translator and spirv-tools too.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
PROJECT="$(cd "$HERE/../.." && pwd)"
export PATH="/opt/homebrew/opt/llvm/bin:/opt/homebrew/opt/lld/bin:$PATH"
OUT="$PROJECT/build/windfall-mac"
rm -rf "${PROJECT:?}/build/windfall-mac"
mkdir -p "$OUT"
"$HERE/build.sh"
"$PROJECT/amdgpu/build.sh" mac "$OUT/windfall-amdgpu"
"$PROJECT/nvidia/build.sh" mac "$OUT/windfall-nvidia"
"$PROJECT/aco/build.sh"
WINDFALL_METAL_ARM64E=no "$PROJECT/metal/build.sh"
cp -R "$PROJECT/build/mac/Windfall.app" "$PROJECT/build/windfall-metal/WindfallMetal.bundle" "$OUT/"
xcrun clang -arch arm64 -arch arm64e -mmacosx-version-min=26.0 -O2 -Wall -Wextra -Werror -fobjc-arc -dynamiclib -I"$PROJECT/include" \
    -framework Foundation -framework IOKit -framework Metal -framework QuartzCore -install_name @rpath/windfall-metal-devices.dylib \
    "$HERE/metal_devices.m" -o "$OUT/windfall-metal-devices.dylib"
"$PROJECT/video/build.sh" "$OUT/WindfallVideo.dylib"
"$PROJECT/sound/build.sh" "$OUT/WindfallSound.driver"
"$HERE/build_keeper.sh" "$OUT/windfall-keeper"
xcrun clang -arch arm64 -mmacosx-version-min=26.0 -O2 -Wall -Wextra -Werror -fobjc-arc -framework ApplicationServices -framework Foundation \
    "$HERE/old_displays.m" -o "$OUT/windfall-old-displays"
cp "$PROJECT/build/windfall-metal/windfall-metal-test" "$HERE/windfall-mac" "$HERE/sign.sh" "$HERE/card.sh" "$HERE/README.md" "$PROJECT/LICENSE" \
    "$PROJECT/LICENSE-MIT" "$PROJECT/ACKNOWLEDGMENTS.md" "$HERE/firmware-nvidia.sha256" "$HERE/firmware-nvidia-ad102.sha256" "$HERE/firmware-nvidia-gb202.sha256" "$OUT/"
# What is linked into the programs, with its license
mkdir "$OUT/licenses"
cp "${WINDFALL_ACO_BUILD:-$PROJECT/build/windfall-aco}/mesa/docs/license.rst" "$OUT/licenses/mesa.rst"
cp /opt/homebrew/opt/llvm/LICENSE.TXT "$OUT/licenses/llvm.txt"
grep -q /libnak.a "${WINDFALL_ACO_BUILD:-$PROJECT/build/windfall-aco}/mesa.libs" ||
    echo "Metal in this package leaves Nvidia cards alone: that needs rustc, bindgen and cbindgen (aco/build.sh)" >&2
if [ "${1:-}" = --3d ]; then
    # Apple's own programs, Chess for one, are arm64e and crash with the slice that is only relabelled
    MALUM_ARM64E=apple MALUM_OUT_DIR="$PROJECT/build/addon-desktop" python3 "$PROJECT/renderer/metal/build_altra_metal.py" --addon
    "$PROJECT/renderer/build.sh" mac
    cp "$PROJECT/build/renderer/malum_gpud" "$OUT/"
    cp /opt/homebrew/opt/zstd/LICENSE "$OUT/licenses/zstd.txt"
    if command -v rustc bindgen cbindgen >/dev/null; then
        WINDFALL_NVIDIA=1 "$PROJECT/renderer/build.sh" mac
        cp "$PROJECT/build/renderer-nvidia/malum_gpud" "$OUT/malum_gpud-nvidia"
        cp /opt/homebrew/opt/spirv-llvm-translator/LICENSE.TXT "$OUT/licenses/spirv-llvm-translator.txt"
        cp /opt/homebrew/opt/spirv-tools/LICENSE "$OUT/licenses/spirv-tools.txt"
    fi
    cp -R "$PROJECT/build/addon-desktop/AddonDesktop.bundle" "$OUT/"
    xcrun clang -arch arm64 -mmacosx-version-min=26.0 -O2 -Wall -Wextra -Werror -fobjc-arc -framework Foundation \
        -framework Metal "$HERE/test_3d.m" -o "$OUT/windfall-3d-test"
    xcrun clang -arch arm64 -mmacosx-version-min=26.0 -O2 -Wall -Wextra -Werror -fobjc-arc -framework AppKit \
        -framework Metal -framework QuartzCore "$HERE/test_window.m" -o "$OUT/windfall-3d-window"
    xcrun clang -arch arm64 -mmacosx-version-min=26.0 -O2 -Wall -Wextra -Werror -fobjc-arc -framework AppKit \
        -framework CoreVideo -framework IOSurface -framework Metal -framework QuartzCore -framework VideoToolbox "$HERE/test_layers.m" -o "$OUT/windfall-3d-layers"
fi
sort -u -k2 "$HERE/firmware.sha256" <(grep -vE 'polaris12' "$PROJECT/package/firmware.sha256") >"$OUT/firmware.sha256"
COPYFILE_DISABLE=1 tar -C "$PROJECT/build" -czf "$PROJECT/build/windfall-mac.tar.gz" windfall-mac
echo "built build/windfall-mac.tar.gz"

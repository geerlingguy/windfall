#!/bin/sh
# SPDX-License-Identifier: MIT
# Builds windfall-amdgpu, the card's bring-up tool (posting, firmware, GFX ring, power management, display).
# Usage: amdgpu/build.sh [macos|malum|mac|linux] [OUT]
#   macos  on a Mac with the Command Line Tools (the default there): everything, the desktop command too
#   malum  for macOS from Linux, without Apple's SDK (ZIG=path/to/zig): no desktop command (Malum, the Altra)
#   mac    on a Mac, for a stock Mac with hosts/mac's driver extension: what malum has, and a desktop command for Navi 48
#   linux  for Linux (the default elsewhere): BARs through sysfs, amdgpu unbound (WINDFALL_PCI=DDDD:BB:DD.F)
set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/.." && pwd)
if [ "$(uname)" = Darwin ]; then mode=${1:-macos}; else mode=${1:-linux}; fi
out=${2:-"$root/build/windfall-amdgpu"}
obj=$(mktemp -d)
trap 'rm -rf "$obj"' EXIT
mkdir -p "$(dirname "$out")"
flags="-O2 -Wall -Wextra -I$here/shim -I$here -I$root/displays -I$root/kernel -I$root/include"
case $mode in
macos)
    cc="xcrun clang -arch arm64 -mmacosx-version-min=14.0"
    cxx="xcrun clang++ -arch arm64 -mmacosx-version-min=14.0"
    libs="-framework IOKit -framework CoreFoundation -framework Foundation -framework CoreGraphics
          -framework CoreMedia -framework CoreVideo -framework ScreenCaptureKit"
    ;;
malum)
    # The Altra has no stlur and ldapur, which Zig uses for macOS by default
    cpu="-mcpu=apple_m1-rcpc_immo-sha3"
    cc="${ZIG:?set ZIG to zig} cc -target aarch64-macos.15.0 $cpu"
    cxx="$ZIG c++ -target aarch64-macos.15.0 $cpu"
    flags="$flags -DWINDFALL_MALUM"
    libs="$here/IOKit.tbd"
    ;;
mac)
    cc="xcrun clang -arch arm64 -mmacosx-version-min=26.0"
    cxx="xcrun clang++ -arch arm64 -mmacosx-version-min=26.0"
    flags="$flags -DWINDFALL_MALUM -DWINDFALL_MAC"
    libs="-framework IOKit -framework CoreFoundation -framework Foundation -framework CoreGraphics
          -framework CoreMedia -framework CoreVideo -framework ScreenCaptureKit"
    ;;
linux)
    cc=${CC:-clang}
    cxx=${CXX:-clang++}
    libs=
    ;;
*) echo "usage: $0 [macos|malum|mac|linux] [OUT]" >&2; exit 2 ;;
esac
# Linux v6.18's headers, SMU7 and SMU9 powerplay (MIT), fetched and checksummed on first build.
linux="${WINDFALL_LINUX_PM:-$root/build/linux-pm-v6.18}"
"$here/pm/fetch.sh" "$linux"
amd="$linux/drivers/gpu/drm/amd"
for src in "$here/windfall_amdgpu.cpp" "$root/kernel/atom_bios.cpp" "$here/gfx8.cpp" "$here/video_server.cpp" "$root"/displays/*.cpp; do
    $cxx -std=c++20 $flags -c "$src" -o "$obj/$(basename "$src" .cpp).o"
done
for src in gfx9 gfx10 gfx11 gfx12; do
    $cxx -std=c++20 $flags -isystem "$amd/include" -isystem "$amd" -c "$here/$src.cpp" -o "$obj/$src.o"
done
$cxx -std=c++20 $flags -DGFX10_1=1 -isystem "$amd/include" -isystem "$amd" -c "$here/gfx10.cpp" -o "$obj/gfx10_1.o" # Navi 14
$cxx -std=c++20 $flags -DNAVI33=1 -isystem "$amd/include" -isystem "$amd" -c "$here/gfx11.cpp" -o "$obj/navi33.o"
case $mode in mac*) $cxx -std=c++20 -fobjc-arc $flags -c "$here/desktop_mac.mm" -o "$obj/desktop_mac.o" ;; esac
if [ "$mode" != linux ]; then
    $cxx -std=c++20 $flags -c "$here/sound_mac.cpp" -o "$obj/sound.o"
fi
# Power management
# atom-types.h takes the byte order from __BIG_ENDIAN, which libc always defines (as a constant): say it here,
# or every ATOM bitfield (the engine PLL's clock input among them) gets the big-endian layout.
pminc="-DATOM_BIG_ENDIAN=0 -I$here/pm/shim -I$here/pm -I$amd/pm/powerplay/inc -I$amd/pm/powerplay/hwmgr -I$amd/pm/powerplay/smumgr"
pminc="$pminc -I$amd/include -I$amd/include/asic_reg -I$amd/amdgpu -I$amd/pm/legacy-dpm -I$linux/include"
for src in "$amd"/pm/powerplay/hwmgr/*.c "$amd"/pm/powerplay/smumgr/*.c "$here"/pm/windfall_pm.c \
    "$here"/pm/vega10_pm.c "$here"/pm/windfall_pm_dump.c "$here"/pm/stubs_other.c; do
    $cc -std=gnu11 -O2 -w $pminc -c "$src" -o "$obj/pm_$(basename "$src" .c).o"
done
# shellcheck disable=SC2086
$cxx "$obj"/*.o $libs -o "$out"
case $mode in mac*) codesign -s - -f "$out" >/dev/null 2>&1 || true ;; esac
echo "built $out"

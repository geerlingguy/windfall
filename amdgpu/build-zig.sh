#!/bin/sh
# SPDX-License-Identifier: MIT
# Builds pectin-amdgpu without the desktop command: for macOS on the Astra (ZIG=path/to/zig, cross-compiled), or for
# Linux (sysfs access, to test on the Astra's Linux with amdgpu unbound).
# Usage: build.sh macos|linux OUT
set -eu
here=$(cd "$(dirname "$0")" && pwd)
mode=$1
out=$2
obj=$(mktemp -d)
trap 'rm -rf "$obj"' EXIT
if [ "$mode" = macos ]; then
  cc="${ZIG:?set ZIG} cc -target aarch64-macos.15.0"
  cxx="$ZIG c++ -target aarch64-macos.15.0"
  def=-DPECTIN_MALUM
  libs="$here/IOKit.tbd"
else
  cc=clang
  cxx=clang++
  def=
  libs=
fi
flags="-O2 -Wall -Wextra $def -I$here/shim -I$here"
for src in pectin_amdgpu atom_bios gfx8; do
  $cxx -std=c++20 $flags -c "$here/$src.cpp" -o "$obj/$src.o"
done
# Power management: Linux v6.18 SMU7 powerplay (MIT), fetched and checksummed on first build.
linux="${PECTIN_LINUX_PM:-$here/../../../../build/linux-pm-v6.18}"
"$here/pm/fetch.sh" "$linux"
amd="$linux/drivers/gpu/drm/amd"
pminc="-I$here/pm/shim -I$here/pm -I$amd/pm/powerplay/inc -I$amd/pm/powerplay/hwmgr -I$amd/pm/powerplay/smumgr"
pminc="$pminc -I$amd/include -I$amd/include/asic_reg -I$linux/include"
for src in "$amd"/pm/powerplay/hwmgr/*.c "$amd"/pm/powerplay/smumgr/*.c "$here"/pm/pectin_pm.c \
    "$here"/pm/pectin_pm_dump.c "$here"/pm/stubs_other.c; do
  $cc -std=gnu11 -O2 -w $pminc -c "$src" -o "$obj/pm_$(basename "$src" .c).o"
done
# shellcheck disable=SC2086
$cxx "$obj"/*.o $libs -o "$out"
echo "built $out"

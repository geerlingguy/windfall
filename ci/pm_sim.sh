#!/bin/sh
# SPDX-License-Identifier: MIT
# Builds pm_sim (power management against a simulated register file) and, given a VBIOS dump, runs it.
# VBIOS dumps stay out of git. Usage: ci/pm_sim.sh [ROM]
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
here="$root/amdgpu"
linux="${WINDFALL_LINUX_PM:-$root/build/linux-pm-v6.18}"
"$here/pm/fetch.sh" "$linux"
obj=$(mktemp -d)
trap 'rm -rf "$obj"' EXIT
cc=${CC:-clang}
cxx=${CXX:-clang++}
amd="$linux/drivers/gpu/drm/amd"
# libc defines __BIG_ENDIAN, which atom-types.h takes for a big-endian host: as in build.sh.
pminc="-DATOM_BIG_ENDIAN=0 -I$here/pm/shim -I$here/pm -I$amd/pm/powerplay/inc -I$amd/pm/powerplay/hwmgr -I$amd/pm/powerplay/smumgr"
pminc="$pminc -I$amd/include -I$amd/include/asic_reg -I$linux/include"
for src in "$amd"/pm/powerplay/hwmgr/*.c "$amd"/pm/powerplay/smumgr/*.c "$here"/pm/windfall_pm.c \
    "$here"/pm/windfall_pm_dump.c "$here"/pm/stubs_other.c "$here"/pm/pm_sim.c; do
    # shellcheck disable=SC2086
    $cc -std=gnu11 -O2 -w $pminc -c "$src" -o "$obj/pm_$(basename "$src" .c).o"
done
for src in "$here/pm/pm_sim_atom.cpp" "$root/kernel/atom_bios.cpp"; do
    $cxx -std=c++20 -O2 -I"$here/shim" -I"$root/kernel" -I"$root/include" -c "$src" -o "$obj/$(basename "$src" .cpp).o"
done
mkdir -p "$root/build"
$cxx "$obj"/*.o -o "$root/build/pm_sim"
echo "built $root/build/pm_sim"
if [ $# -gt 0 ]; then "$root/build/pm_sim" "$1"; fi

#!/bin/sh
# SPDX-License-Identifier: MIT
# Builds pm_sim (Polaris power management against a simulated register file) and, given a VBIOS dump, runs it.
# Then builds and runs vega10_pm_sim (the same for Vega 10, with a made-up VBIOS, and broken cards).
# VBIOS dumps stay out of git. Usage: ci/pm_sim.sh [ROM [VEGA10_ROM]]   ("" for no Polaris dump)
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
pminc="$pminc -I$amd/include -I$amd/include/asic_reg -I$amd/amdgpu -I$amd/pm/legacy-dpm -I$linux/include"
for src in "$amd"/pm/powerplay/hwmgr/*.c "$amd"/pm/powerplay/smumgr/*.c "$here"/pm/windfall_pm.c \
    "$here"/pm/vega10_pm.c "$here"/pm/windfall_pm_dump.c "$here"/pm/stubs_other.c "$here"/pm/pm_sim.c; do
    # shellcheck disable=SC2086
    $cc -std=gnu11 -O2 -w $pminc -c "$src" -o "$obj/pm_$(basename "$src" .c).o"
done
for src in "$here/pm/pm_sim_atom.cpp" "$root/kernel/atom_bios.cpp"; do
    $cxx -std=c++20 -O2 -I"$here/shim" -I"$root/kernel" -I"$root/include" -c "$src" -o "$obj/$(basename "$src" .cpp).o"
done
mkdir -p "$root/build"
$cxx "$obj"/*.o -o "$root/build/pm_sim"
echo "built $root/build/pm_sim"
if [ -n "${1:-}" ]; then "$root/build/pm_sim" "$1"; fi

# With the address sanitizer: broken VBIOS tables must not lead anyone past their end. Linux's code never frees.
# As many side by side as there are processors, and through ccache if there is one, as in compile.sh.
if command -v ccache >/dev/null; then cc="ccache $cc"; fi
vega="$obj/vega10"
mkdir "$vega"
most=$(getconf _NPROCESSORS_ONLN) n=0 pids=
for src in "$amd"/pm/powerplay/hwmgr/*.c "$amd"/pm/powerplay/smumgr/*.c "$here"/pm/windfall_pm.c "$here"/pm/windfall_pm_dump.c \
    "$here"/pm/stubs_other.c "$here/pm/vega10_pm.c" "$here/pm/vega10_pm_sim.c"; do
    case $src in */vega10_pm*.c) check=address,undefined ;; *) check=address ;; esac
    # shellcheck disable=SC2086
    $cc -std=gnu11 -O1 -g -w -fsanitize=$check $pminc -c "$src" -o "$vega/pm_$(basename "$src" .c).o" &
    pids="$pids $!"
    if [ $((n += 1)) -ge "$most" ]; then
        for pid in $pids; do wait "$pid"; done # a failed one ends this script
        n=0 pids=
    fi
done
for pid in $pids; do wait "$pid"; done
$cxx -fsanitize=address,undefined "$vega"/*.o "$obj/pm_sim_atom.o" "$obj/atom_bios.o" -o "$root/build/vega10_pm_sim"
ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=halt_on_error=1 "$root/build/vega10_pm_sim" ${2:+"$2"}

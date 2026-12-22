#!/bin/sh
# SPDX-License-Identifier: MIT
# Builds Windfall's Pi 5 kernel module, which windfall-image puts into an installed Pectin or Malum kernel image.
# Needs clang and ld.lld (LLVM 18 or later), no kernel and no Apple files. Usage: hosts/pi5/build.sh OUT
# The module is an ELF shared object that imports the kernel's functions by their Mach-O names.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
out=${1:?usage: hosts/pi5/build.sh OUT}
mkdir -p "$out"
objs=
for src in "$here/pcie1.cpp" "$here/kpi.cpp" "$root/kernel/windfall_accel.cpp" "$root/kernel/atom_bios.cpp"; do
    obj="$out/$(basename "$src" .cpp).o"
    # -fPIC -fno-plt: every import through one table of addresses. x18 is the kernel's.
    clang++ --target=aarch64-none-elf -std=c++20 -ffreestanding -nostdinc++ -Oz -fno-unroll-loops -ffunction-sections \
        -fdata-sections -mcpu=cortex-a76 -mgeneral-regs-only -mstrict-align -ffixed-x18 -fPIC -fno-plt \
        -fvisibility=hidden -fno-exceptions -fno-rtti -fno-stack-protector -fno-threadsafe-statics \
        -fno-use-cxa-atexit -fno-builtin -fno-asynchronous-unwind-tables -Wall -Wextra -Werror \
        -I"$here" -I"$root/include" -I"$root/kernel" -c "$src" -o "$obj"
    objs="$objs $obj"
done
# shellcheck disable=SC2086
ld.lld -shared -T "$here/module.ld" --gc-sections -u windfall_vtable_checks -e windfall_start -z now \
    --hash-style=sysv --no-undefined-version --build-id=none -s $objs -o "$out/windfall-kernel.so"
echo "built $out/windfall-kernel.so"

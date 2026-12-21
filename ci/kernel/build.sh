#!/bin/sh
# SPDX-License-Identifier: MIT
# Compiles kernel/ for each CI host configuration (hosts/*/ and ci/kernel/host_*.hpp) as a freestanding arm64
# object, as the hosts' kernel builds do; prints each one's code size. Needs clang. Usage: ci/kernel/build.sh
set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
flags="--target=aarch64-none-elf -std=c++20 -ffreestanding -nostdinc++ -nostdlib -Oz -fno-unroll-loops
  -ffunction-sections -fdata-sections -mgeneral-regs-only -ffixed-x18 -fno-pic -fno-exceptions -fno-rtti
  -fno-stack-protector -fno-threadsafe-statics -fno-use-cxa-atexit -fno-builtin -Wall -Wextra -Werror"
for cfg in all none pectin malum; do
    mkdir -p "$out/$cfg"
    if [ "$cfg" = pectin ]; then
        # pectin's own glue, against the stub KPI: its display and platform headers are stood in for
        printf '%s\n' '#pragma once' '#include "kpi_stub.hpp"' 'namespace pectin { using namespace wfci;' \
            'namespace platform { using DeviceDmaRegion = wfci::DmaRegion; constexpr uint64_t phys_to_bcm2712_dma(uint64_t p) { return 1ull << 36 | p; } }' \
            'namespace display { using ScanoutView = wfci::ScanoutView; bool scanout_view(ScanoutView &) noexcept;' \
            'enum class ScanoutResult : uint32_t { kOk = 0, kUnavailable, kBusy, kBadState };' \
            'ScanoutResult scanout_mirror_target(uintptr_t, ScanoutView &) noexcept; void scanout_release(uintptr_t) noexcept;' \
            'ScanoutResult scanout_flip(uintptr_t, uint32_t, uint32_t *) noexcept; } }' \
            > "$out/$cfg/vma2_kpi.hpp"
        : > "$out/$cfg/display_bcm2712.hpp"; : > "$out/$cfg/pcie.hpp"; : > "$out/$cfg/platform.hpp"
        cp "$root/hosts/pectin/windfall_host_impl.hpp" "$out/$cfg/"
    elif [ "$cfg" = malum ]; then
        # Malum's glue, against the stub KPI and a stand-in for its kext lock
        printf '%s\n' '#pragma once' '#include "kpi_stub.hpp"' 'namespace ravyn { using namespace wfci; }' > "$out/$cfg/vma2_kpi.hpp"
        printf '%s\n' '#pragma once' 'namespace altra { struct KextLock { KextLock(); ~KextLock(); }; }' \
            > "$out/$cfg/kext_lock_altra.hpp"
        cp "$root/hosts/malum/windfall_host_impl.hpp" "$out/$cfg/"
    else
        cp "$here/host_$cfg.hpp" "$out/$cfg/windfall_host_impl.hpp"
    fi
    # shellcheck disable=SC2086
    clang++ $flags -I"$out/$cfg" -I"$here" -I"$root/include" -I"$root/kernel" -c "$root/kernel/windfall_accel.cpp" \
        -o "$out/$cfg/accel.o"
    size=$(llvm-size "$out/$cfg/accel.o" 2>/dev/null | awk 'NR == 2 { print $1 }' || echo "?")
    echo "kernel module, host config '$cfg': built, text $size bytes"
done

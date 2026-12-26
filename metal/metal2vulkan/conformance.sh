#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Run metal2vulkan's conformance suite on one Metal device, with the tools that setup.sh got.
# usage: conformance.sh DEVICE OUT [CASE ...]
#   DEVICE  part of the device's name or class: AppDevice (what apps get) or WindfallDevice
#   OUT     gets one line for each case; OUT.log gets the differences
# The first call downloads and builds the suite in ~/m2v/conformance (about 5 GB). Cases already in OUT are skipped, so the
# same call goes on where the last one stopped.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="${M2V_ROOT:-$HOME/m2v}"
REV=a6589e0d141620472ff2b635510da7e7207df69d
[ $# -ge 2 ] || { sed -n '4,8s/^# //p' "$0"; exit 2; }
[ -x "$ROOT/tools/llvm-as-new" ] || "$HERE/setup.sh" "$ROOT"
src="$ROOT/conformance"
if [ ! -d "$src" ]; then
    rm -rf "$src.new"
    git clone -q --filter=blob:none --no-checkout https://github.com/steelbrain/metal2vulkan "$src.new"
    # the old corpus's recordings are 1.5 GB
    git -C "$src.new" sparse-checkout set --no-cone '/*' '!/crates/metal2vulkan-validation/corpus/observations/'
    git -C "$src.new" checkout -q "$REV"
    git -C "$src.new" apply "$HERE/conformance.patch"
    mv "$src.new" "$src"
fi
tool="$src/target/debug/conformance"
if [ ! -x "$tool" ]; then
    # with debug assertions, objc2 stops at Apple's own private methods whose types are newer than it knows
    (cd "$src" && RUSTUP_HOME="$ROOT/rustup" CARGO_HOME="$ROOT/cargo" PATH="$ROOT/cargo/bin:$PATH" CARGO_PROFILE_DEV_DEBUG=0 \
        CARGO_PROFILE_DEV_DEBUG_ASSERTIONS=false cargo build -q -p metal2vulkan-conformance --bin conformance)
fi
export M2V_METAL_DEVICE="$1" M2V_TOOLS="$ROOT/tools" AIR_LLVM="$ROOT/llvm/bin" AIR_COMPILE="$ROOT/tools/compile-air"
export METAL2VULKAN_LLVM_AS="$ROOT/tools/llvm-as-new"
shift
exec python3 "$HERE/conformance.py" "$tool" "$@"

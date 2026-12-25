#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Get metal2vulkan's Metal test runner ready on a Mac with the Command Line Tools but no Xcode.
# Everything goes into one directory (default ~/m2v). It needs about 3 GB while building.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="${1:-$HOME/m2v}"
REV=b9a53082df8e6e95a979919c80d7e5118435c8ef
CONDA=https://conda.anaconda.org/conda-forge/osx-arm64
mkdir -p "$ROOT/tools" "$ROOT/llvm"
cd "$ROOT"

if [ ! -d src ]; then
    git init -q src
    git -C src fetch -q --depth 1 https://github.com/steelbrain/metal2vulkan "$REV"
    git -C src checkout -q FETCH_HEAD
    git -C src apply "$HERE/corpus-metal.patch" "$HERE/no-xcode.patch"
fi

# AIR is LLVM 14 bitcode. Newer LLVM releases can't write it.
fetch() {
    [ -f "$1" ] || curl -fsSLO "$CONDA/$1"
    echo "$2  $1" | shasum -a 256 -c - >/dev/null
    tar xjf "$1" -C llvm
}
fetch llvm-tools-14.0.6-hf6e71e7_1.tar.bz2 91dc605c32d6b76189c34757c27319800e78fd865d0652acdd5b18ac999988af
fetch libllvm14-14.0.6-hf6e71e7_1.tar.bz2 e3b9eee8abc1e3c315094aa6452e01424e3da8aef8dd42093836183d55f5df4b
for tool in llvm-as llvm-dis opt; do
    for lib in libc++.1.dylib libz.1.dylib; do
        install_name_tool -change "@rpath/$lib" "/usr/lib/$lib" "llvm/bin/$tool" 2>/dev/null
    done
    codesign -f -s - "llvm/bin/$tool" 2>/dev/null
done
for lib in libc++.1.dylib libz.1.dylib; do
    install_name_tool -change "@rpath/$lib" "/usr/lib/$lib" llvm/lib/libLLVM-14.dylib 2>/dev/null
done
codesign -f -s - llvm/lib/libLLVM-14.dylib 2>/dev/null
llvm/bin/llvm-as --version | grep "LLVM version"

cp "$HERE/air-tool.py" tools/
chmod +x tools/air-tool.py
for tool in metal metal-as metal-opt metallib; do ln -sf air-tool.py "tools/$tool"; done
clang -O1 -fobjc-arc "$HERE/compile-air.m" -framework Foundation -framework Metal -o tools/compile-air

export RUSTUP_HOME="$ROOT/rustup" CARGO_HOME="$ROOT/cargo" PATH="$ROOT/cargo/bin:$PATH"
if [ ! -x cargo/bin/cargo ]; then
    curl -fsSL https://static.rust-lang.org/rustup/dist/aarch64-apple-darwin/rustup-init -o rustup-init
    chmod +x rustup-init
    ./rustup-init -y -q --no-modify-path --profile minimal --default-toolchain none
fi
cd src
# metal2vulkan's own checks need llvm-as 21 or newer, which Rust's llvm-tools bring.
rustup component add llvm-tools
ln -sf "$(rustc --print sysroot)/lib/rustlib/aarch64-apple-darwin/bin/llvm-as" ../tools/llvm-as-new
CARGO_PROFILE_DEV_DEBUG=0 cargo build -q -p metal2vulkan-validation --bin corpus-metal
echo "Ready: $ROOT/src/target/debug/corpus-metal"

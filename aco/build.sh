#!/bin/bash
# SPDX-License-Identifier: MIT
# Build windfall-aco, the Metal-kernel compiler for AMD GPUs, and libpaco.a
# (the same compiler as a library, for the Metal bundle), on a Mac or Linux.
#
# The AIR front end (compiler/air2nir.c, from pectin) turns AIR into NIR, and
# Mesa's ACO compiler turns that into GCN 3 code. Mesa is the pinned 26.3.3
# archive with mesa/patches, unpacked and built in build/windfall-aco.
# Mesa's Jay does the same for Intel's Battlemage (paco_intel.c).
# With rustc, bindgen and cbindgen it also compiles for Nvidia's GA10x cards, with Mesa's NAK (paco_nak.c), whose Rust
# crates meson downloads. WINDFALL_NAK=0 leaves that out, WINDFALL_NAK=1 fails if it can't be built.
# LLVM: LLVM_CONFIG (default Homebrew's on a Mac, llvm-config elsewhere); 21
# or newer. Linux also needs meson, ninja, python3-mako, libexpat and libdrm.
#
# Usage: aco/build.sh [--reconfigure]
#   then build/windfall-aco/windfall-aco --builtin fill_buffer -o fill.paco
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
PROJECT="$(cd "$HERE/.." && pwd)"
ROOT="${WINDFALL_ACO_BUILD:-$PROJECT/build/windfall-aco}"
INPUTS="${WINDFALL_INPUTS:-$ROOT/inputs}"
DEPS="$PROJECT/mesa"
ARCHIVE="${WINDFALL_MESA_ARCHIVE:-$INPUTS/mesa-26.3.3.tar.xz}"
sha256() { if command -v sha256sum >/dev/null; then sha256sum "$@"; else shasum -a 256 "$@"; fi; }
MESA="$ROOT/mesa"
BUILD="$ROOT/mesa-build"
OBJ="$ROOT/obj"
mkdir -p "$ROOT" "$OBJ"
NAK=1
for tool in rustc bindgen cbindgen; do command -v "$tool" >/dev/null || NAK=0; done
if [ "${WINDFALL_NAK:-$NAK}" != "$NAK" ]; then
    [ "$NAK" = 1 ] || { echo "Nvidia support needs rustc, bindgen and cbindgen" >&2; exit 1; }
    NAK=0
fi
[ "$NAK" = 1 ] || echo "Without rustc, bindgen and cbindgen: Metal will ignore Nvidia cards" >&2

if [ ! -f "$ARCHIVE" ]; then
    mkdir -p "$(dirname "$ARCHIVE")"
    curl -fsSL --retry 3 -o "$ARCHIVE.tmp" https://archive.mesa3d.org/mesa-26.3.3.tar.xz
    mv "$ARCHIVE.tmp" "$ARCHIVE"
fi
hash=$(sha256 "$ARCHIVE" | cut -d' ' -f1)
test "$hash" = 36d5dd6f96244ceb3ab27e93cd20da63c8c57800151d032955d4d7adc81df025 || { echo "Unexpected Mesa 26.3.3 archive" >&2; exit 1; }
# linux-u64.patch only matters on Linux hosts (it is guarded by __linux__).
patches=("$DEPS"/patches/{render,register-pressure,byte-dot,amd-compiler,linux-u64,lds-reads,loop-entries,nak-compiler,nak-unordered,nak-weak-loads,nak-scoreboards,nak-uniform-bases,nak-loop-exits,nak-loop-steps,nak-int-pipes,nak-group-barriers,nak-ready-times,nak-guarded-loads,nak-load-loops,nak-load-fences,nak-lea-high,nak-full-scoreboards,nak-live-sets,nak-next-uses,aco-spill-pairs,nir-many-phis,aco-merge-nodes,aco-code-prefetch,aco-min-waves,nak-spill-less,nak-ray-tracing,nak-phi-copies,nak-loop-spills,nak-more-registers,nak-reuse,nak-near-loads,brw-compiler,jay-partitions}.patch)
revision=$(cat "${patches[@]}" | sha256 | cut -d' ' -f1)
if [[ ! -f "$MESA/.revision" || "$(cat "$MESA/.revision")" != "$revision" ]]; then
    tmp=$(mktemp -d "$ROOT/.mesa.XXXXXX")
    trap 'rm -rf "$tmp"' EXIT
    tar -xf "$ARCHIVE" -C "$tmp" --strip-components 1
    # The ceiling keeps git from treating the unpacked tree as part of this
    # checkout, which makes `git apply` skip files it considers outside it.
    for patch in "${patches[@]}"; do
        (cd "$tmp" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$patch")
    done
    echo "$revision" > "$tmp/.revision"
    rm -rf "$MESA" "$BUILD"
    mv "$tmp" "$MESA"
    trap - EXIT
fi

export PYTHONPATH="$INPUTS/pydeps${PYTHONPATH:+:$PYTHONPATH}"
if [ "$(uname)" = Darwin ]; then LLVM_CONFIG="${LLVM_CONFIG:-/opt/homebrew/opt/llvm/bin/llvm-config}"
else LLVM_CONFIG="${LLVM_CONFIG:-llvm-config}"; fi
if command -v xcrun >/dev/null; then
    SDK="$(xcrun --sdk macosx --show-sdk-path)"
    CC="$(xcrun -f clang)"
    CXX="$(xcrun -f clang++)"
    export SDKROOT="$SDK"
    ARCH=(-arch arm64 -mmacosx-version-min=15.0 -isysroot "$SDK")
    CACHE="" # Meson finds ccache by itself only without a native file that names the compiler
    if command -v ccache > /dev/null; then CACHE="'ccache', "; fi
    # HAVE_TSERVER: addrlib's portable build. Without it, __APPLE__ selects
    # headers from Apple's own AMD driver (addrExtDef.h) that Mesa doesn't ship.
    NATIVE="$ROOT/macos-arm64.native"
    cat > "$NATIVE" <<EOF
[binaries]
c = [$CACHE'$CC']
cpp = [$CACHE'$CXX']
objc = '$CC'
ar = '$(xcrun -f ar)'
pkg-config = '/usr/bin/false'
[built-in options]
c_args = ['-arch', 'arm64', '-mmacosx-version-min=15.0', '-isysroot', '$SDK', '-I$DEPS/compat/include', '-DHAVE_TSERVER']
cpp_args = ['-arch', 'arm64', '-mmacosx-version-min=15.0', '-isysroot', '$SDK', '-I$DEPS/compat/include', '-DHAVE_TSERVER']
c_link_args = ['-arch', 'arm64', '-mmacosx-version-min=15.0', '-isysroot', '$SDK']
cpp_link_args = ['-arch', 'arm64', '-mmacosx-version-min=15.0', '-isysroot', '$SDK']
objc_args = ['-arch', 'arm64', '-mmacosx-version-min=15.0', '-isysroot', '$SDK']
objc_link_args = ['-arch', 'arm64', '-mmacosx-version-min=15.0', '-isysroot', '$SDK']
EOF
    NATIVE_ARGS=(--native-file "$NATIVE")
    COMPAT=(-I"$DEPS/compat/include")
else
    CC="${CC:-cc}"
    CXX="${CXX:-c++}"
    ARCH=()
    NATIVE_ARGS=()
    COMPAT=()
fi

# Reconfigure when the native file (compiler flags) changed since the last setup.
config="$(cat "${NATIVE:-/dev/null}" 2>/dev/null; echo "$revision"; echo "nak $NAK")"
if [ ! -f "$BUILD/build.ninja" ] || [ "${1:-}" = "--reconfigure" ] || [ "$(cat "$BUILD/.windfall-config" 2>/dev/null)" != "$config" ]; then
    rm -rf "$BUILD"
    # shellcheck disable=SC2046
    meson setup "$BUILD" "$MESA" "${NATIVE_ARGS[@]}" --wrap-mode="$([ "$NAK" = 1 ] && echo default || echo nodownload)" \
        -Dnak-compiler="$([ "$NAK" = 1 ] && echo true || echo false)" \
        -Dbuildtype=debugoptimized -Db_ndebug=true -Damd-compiler=true -Damd-use-llvm=false -Dbrw-compiler=true -Dintel-elk=false \
        -Dvulkan-drivers=broadcom -Dgallium-drivers= -Dllvm=disabled -Dplatforms= \
        -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled \
        -Dvulkan-layers= -Dtools= -Dzstd=disabled -Dexpat=enabled -Dxmlconfig=disabled \
        -Dlibunwind=disabled -Dlmsensors=disabled -Dvalgrind=disabled -Dbuild-tests=false \
        -Dvideo-codecs= -Dperfetto=false
    printf '%s' "$config" > "$BUILD/.windfall-config"
fi
LIBS=(
    src/intel/compiler/jay/libintel_compiler_jay.a
    src/intel/compiler/brw/libintel_compiler.a
    src/intel/compiler/libintel_compiler_nir.a
    src/intel/compiler/gen/libintel_compiler_gen.a
    src/intel/common/libintel_common.a
    src/intel/dev/libintel_dev.a
    src/intel/mda/libmda.a
    src/intel/isl/libisl.a
    src/intel/isl/libisl_per_hw_ver{40,50,60,70,75,80,90,110,120,125,200,300,350}.a
    src/intel/isl/libisl_tiled_memcpy.a
    src/amd/compiler/libaco.a
    src/amd/common/libamd_common.a
    src/amd/addrlib/libaddrlib.a
    src/compiler/nir/libnir.a
    src/compiler/libcompiler.a
    src/util/libxmlconfig.a
    src/util/libmesa_util.a
    src/util/blake3/libblake3.a
    src/c11/impl/libmesa_util_c11.a
)
[ "$(uname -m)" != x86_64 ] || LIBS+=(src/intel/isl/libisl_tiled_memcpy_sse41.a)
if [ "$NAK" = 1 ]; then LIBS=(src/nouveau/compiler/{libnak,libnak_rs}.a src/nouveau/nil/{libnil,liblibnil_format_table}.a src/nouveau/headers/libnvidia_headers_c.a src/compiler/rust/libcompiler_{c_helpers,bindings}.a "${LIBS[@]}"); fi
GENERATED=()
[ "$NAK" = 0 ] || GENERATED=(src/nouveau/nil/nil.h)
ninja -C "$BUILD" "${LIBS[@]}" ${GENERATED[@]+"${GENERATED[@]}"}

# Mesa's own configuration macros, as meson passed them to amd/common.
DEFS=()
while IFS= read -r d; do DEFS+=("$d"); done < <(python3 - "$BUILD/compile_commands.json" <<'PY'
import json, shlex, sys
for e in json.load(open(sys.argv[1])):
    if "src/amd/common/ac_" in e["file"] and e["file"].endswith(".c"):
        args = e.get("arguments") or shlex.split(e["command"])
        print("\n".join(a for a in args if a.startswith("-D")))
        break
PY
)
INC=(
    "${COMPAT[@]}" -I"$PROJECT/compiler" -I"$PROJECT/amdgpu" -I"$HERE"
    -I"$MESA/include" -I"$MESA/src" -I"$MESA/src/compiler" -I"$MESA/src/compiler/nir" -I"$MESA/src/gallium/include"
    -I"$MESA/src/mesa" -I"$MESA/src/amd" -I"$MESA/src/amd/common" -I"$MESA/src/amd/common/nir"
    -I"$MESA/src/amd/compiler" -I"$BUILD/src" -I"$BUILD/src/compiler" -I"$BUILD/src/compiler/nir"
    -I"$BUILD/src/amd/common" -I"$BUILD/src/amd/compiler"
    -I"$MESA/src/intel" -I"$MESA/src/intel/genxml" -I"$MESA/src/intel/compiler" -I"$BUILD/src/intel" -I"$MESA/src/intel/compiler/gen" -I"$BUILD/src/intel/compiler/gen"
)
if [ "$NAK" = 1 ]; then
    INC+=(-I"$MESA/src/nouveau/compiler" -I"$MESA/src/nouveau/headers" -I"$BUILD/src/nouveau/nil" -I"$PROJECT/include")
else
    DEFS+=(-DPACO_NO_NAK)
fi
LLVM_INC="$("$LLVM_CONFIG" --includedir)"
LLVM_LIB="$("$LLVM_CONFIG" --libdir)"
CFLAGS=("${ARCH[@]}" -O2 -g -std=gnu11 -Wall -Wno-unused-function -Wno-missing-field-initializers "${DEFS[@]}" "${INC[@]}")
"$CC" "${CFLAGS[@]}" -I"$LLVM_INC" -c "$PROJECT/compiler/air2nir.c" -o "$OBJ/air2nir.o"
"$CXX" "${ARCH[@]}" -O2 -g -std=c++17 -fno-rtti -fno-exceptions -DNDEBUG -I"$LLVM_INC" \
    -c "$PROJECT/compiler/air2nir_passes.cpp" -o "$OBJ/air2nir_passes.o"
"$CXX" "${ARCH[@]}" -O2 -g -std=c++17 -fno-rtti -fno-exceptions -DNDEBUG -I"$LLVM_INC" -I"$PROJECT/include" \
    -c "$PROJECT/compiler/air_rays_nv.cpp" -o "$OBJ/air_rays_nv.o"
"$CC" "${CFLAGS[@]}" -c "$MESA/src/amd/common/amdgpu_devices.c" -o "$OBJ/amdgpu_devices.o"
"$CC" "${CFLAGS[@]}" -c "$HERE/paco_compile.c" -o "$OBJ/paco_compile.o"
"$CC" "${CFLAGS[@]}" -c "$HERE/paco_nak.c" -o "$OBJ/paco_nak.o"
"$CC" "${CFLAGS[@]}" -c "$HERE/paco_intel.c" -o "$OBJ/paco_intel.o"
"$CC" "${CFLAGS[@]}" -c "$HERE/paco_texture.c" -o "$OBJ/paco_texture.o"
"$CC" "${CFLAGS[@]}" -c "$HERE/paco_cache.c" -o "$OBJ/paco_cache.o"
"$CC" "${CFLAGS[@]}" -c "$HERE/paco_nv_texture.c" -o "$OBJ/paco_nv_texture.o"
"$CC" "${CFLAGS[@]}" -c "$HERE/paco_xe_texture.c" -o "$OBJ/paco_xe_texture.o"
"$CC" "${CFLAGS[@]}" -I"$LLVM_INC" -c "$HERE/windfall_aco.c" -o "$OBJ/windfall_aco.o"
# libpaco.a: the compiler without its command line, for the WindfallMetal
# Metal plug-in (metal/build.sh), with the Mesa archives it needs
# listed in mesa.libs.
rm -f "$ROOT/libpaco.a"
"$(command -v xcrun >/dev/null && xcrun -f ar || echo ar)" rcs "$ROOT/libpaco.a" "$OBJ/paco_compile.o" "$OBJ/paco_nak.o" "$OBJ/paco_intel.o" "$OBJ/paco_texture.o" "$OBJ/paco_cache.o" "$OBJ/paco_nv_texture.o" "$OBJ/paco_xe_texture.o" \
    "$OBJ/air2nir.o" \
    "$OBJ/air2nir_passes.o" "$OBJ/air_rays_nv.o" "$OBJ/amdgpu_devices.o"
DRM=() # Mesa's list of Intel cards can ask the kernel's driver too
[ "$(uname)" = Darwin ] || DRM=(-ldrm)
printf '%s\n' "${LIBS[@]/#/$BUILD/}" ${DRM[@]+"${DRM[@]}"} > "$ROOT/mesa.libs"
# NAK and NIR call each other, which only GNU ld needs to be told.
GROUP=("${LIBS[@]/#/$BUILD/}")
[ "$(uname)" = Darwin ] || GROUP=(-Wl,--start-group "${GROUP[@]}" -Wl,--end-group "${DRM[@]}")
"$CXX" ${ARCH[@]+"${ARCH[@]}"} -o "$ROOT/windfall-aco" "$OBJ/windfall_aco.o" "$OBJ/paco_compile.o" "$OBJ/paco_nak.o" "$OBJ/paco_intel.o" "$OBJ/paco_texture.o" "$OBJ/paco_cache.o" "$OBJ/paco_nv_texture.o" "$OBJ/paco_xe_texture.o" \
    "$OBJ/air2nir.o" \
    "$OBJ/air2nir_passes.o" "$OBJ/air_rays_nv.o" "$OBJ/amdgpu_devices.o" "${GROUP[@]}" \
    -L"$LLVM_LIB" $("$LLVM_CONFIG" --link-shared --libs) -Wl,-rpath,"$LLVM_LIB" -lexpat -lz -lpthread -lm
echo "built $ROOT/windfall-aco"

#!/bin/bash
# SPDX-License-Identifier: MIT
# Build Mesa's radeonsi for macOS over Windfall's kernel interface (ac_windfall_drm.c), and si_probe, its check.
#
# Mesa is the 26.3.3 archive aco/build.sh uses (shared download), unpacked on its own with radeonsi/mesa-26.patch
# only, and built with ACO and no LLVM. libdrm and libelf are headers only: ac_windfall_drm.c stands in for libdrm,
# mac_stubs.c for libelf.
#
# Usage: radeonsi/build.sh [mac|zig|linux] [--no-llvm: the renderer without AIR stitching]
#   mac  on a Mac, with the Command Line Tools (meson, ninja, python3 with mako)
#   zig  on Linux, without Apple's SDK (ZIG=path/to/zig; libelf headers from libelf-dev), as CI and the Altra do
#   linux  for Linux itself, with test/fake_card.c in place of the kernel module and the card, and runs si_probe on it
# Output: build/radeonsi/si_probe (WINDFALL_RADEONSI_BUILD to move it)
# WINDFALL_AIR=1 (renderer/build.sh sets it): also the AIR front end (DarwinTV's, with radeonsi/air.patch) and the
# desktop renderer, build/renderer/malum_gpud
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
PROJECT="$(cd "$HERE/.." && pwd)"
ROOT="${WINDFALL_RADEONSI_BUILD:-$PROJECT/build/radeonsi}"
INPUTS="${WINDFALL_INPUTS:-$PROJECT/build/windfall-aco/inputs}"
ARCHIVE="${WINDFALL_MESA_ARCHIVE:-$INPUTS/mesa-26.3.3.tar.xz}"
mode="${1:-$( [ "$(uname)" = Darwin ] && echo mac || echo zig )}"
sha256() { if command -v sha256sum >/dev/null; then sha256sum "$@"; else shasum -a 256 "$@"; fi; }
mkdir -p "$ROOT"
ROOT="$(cd "$ROOT" && pwd)"
export PYTHONPATH="$INPUTS/pydeps${PYTHONPATH:+:$PYTHONPATH}"

if [ ! -f "$ARCHIVE" ]; then
    mkdir -p "$(dirname "$ARCHIVE")"
    curl -fsSL --retry 3 -o "$ARCHIVE.tmp" https://archive.mesa3d.org/mesa-26.3.3.tar.xz
    mv "$ARCHIVE.tmp" "$ARCHIVE"
fi
test "$(sha256 "$ARCHIVE" | cut -d' ' -f1)" = 36d5dd6f96244ceb3ab27e93cd20da63c8c57800151d032955d4d7adc81df025 ||
    { echo "Unexpected Mesa 26.3.3 archive" >&2; exit 1; }
MESA="$ROOT/mesa"
AIR_COMMIT=14c2b4894156ecd74c9a6cb4854db53e2a293688
AIR_FILES="air2nir.c air_bitcode.c air_bitcode.h air_intrinsics.c air_layout.c air_metal.c air_metal.h air_metallib.c
air_module.c air_module.h air_print.c air_private.h air_to_nir.c meson.build nir_air.h"
revision=$( (cat "$HERE/mesa-26.patch" "$HERE/mesa-fbfetch.patch" "$HERE/mesa-ib.patch" "$HERE/mesa-raster-order.patch" "$HERE/mesa-samples.patch" "$HERE/mesa-handles.patch" "$HERE/mesa-depth.patch" "$HERE/mesa-scratch.patch"; echo clear-state-3 barrier-1 loop-entries-1 blit-depth-1
             [ -z "${WINDFALL_AIR:-}" ] || { echo "air $AIR_COMMIT 2"; cat "$HERE/air.patch" "$HERE/air-gfx8.patch" "$HERE/air-textures.patch" "$HERE/air-submit.patch" "$HERE/air-index.patch" "$HERE/air-outputs.patch" "$HERE/air-linked-args.patch" "$HERE/air-samples.patch" "$HERE/air-compare.patch" "$HERE/air-levels.patch" "$HERE/air-depth.patch" "$HERE/air-swizzle.patch" "$HERE/air-copies.patch" "$HERE/air-results.patch" "$HERE/air-aspects.patch" "$HERE/air-provoking.patch" "$HERE/air-clip.patch" "$HERE/air-functions.patch" "$HERE/air-constants.patch" "$HERE/air-raster-order.patch" "$HERE/air-bicubic.patch" "$HERE/air-texture-buffers.patch" "$HERE/air-tiles.patch" "$HERE/air-thread-order.patch" "$HERE/air-tensors.patch" "$HERE/air-streams.patch" "$HERE/air-rays.patch" "$HERE/air-reflection.patch" "$HERE/air-features.patch" "$HERE/air-antialiasing.patch" "$HERE/air-imageblocks.patch" "$HERE/air-tessellation.patch" "$HERE/air-commands.patch" "$HERE/air-mesh.patch" "$HERE/air-layers.patch" "$HERE/air-handles.patch" "$HERE/air-numbers.patch" "$HERE/air-tables.patch" "$HERE/air-corners.patch" "$HERE/air-slots.patch" "$HERE/air-conformance.patch"; }) | sha256 | cut -d' ' -f1)
if [[ ! -f "$MESA/.revision" || "$(cat "$MESA/.revision")" != "$revision" ]]; then
    tmp=$(mktemp -d "$ROOT/.mesa.XXXXXX")
    tar -xf "$ARCHIVE" -C "$tmp" --strip-components 1
    (cd "$tmp" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/mesa-26.patch")
    # A second render target for shaders that read the framebuffer (RenderBox collects text there)
    (cd "$tmp" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/mesa-fbfetch.patch")
    # No crash when there is no memory for the next command buffer: Maps on the Pi 5 ran into it
    (cd "$tmp" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/mesa-ib.patch")
    # Overlapping fragments that wait for each other (Metal's raster order groups), on GFX10 and later
    (cd "$tmp" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/mesa-raster-order.patch")
    # Antialiasing as Metal has it: the order of the samples, and a sample mask of the whole pixel's coverage
    (cd "$tmp" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/mesa-samples.patch")
    # Images by handle: their descriptors given back, and a bounds check for them
    (cd "$tmp" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/mesa-handles.patch")
    # Depths outside the viewport's range, which Metal clamps to it only when depth clamping is on
    (cd "$tmp" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/mesa-depth.patch")
    # A thread's memory that fills the card, or wraps around at 4 GB, hung it
    (cd "$tmp" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/mesa-scratch.patch")
    # radeonsi writes the context defaults itself instead of trusting CLEAR_STATE, whose table gfx-init doesn't load:
    # the Pi's draws hung on power-on leftovers until this (RSI-7). AC_WINDFALL_CLEAR_STATE=1 trusts CLEAR_STATE again.
    # GFX10 keeps it: gfx-init loads its table, and radeonsi has no other source for some registers there.
    perl -0pi -e 's/^(\s*)(info->has_clear_state\s*=[^;]*;)/$1$2\n$1if (info->gfx_level < GFX10 && (!getenv("AC_WINDFALL_CLEAR_STATE") || getenv("AC_WINDFALL_CLEAR_STATE")[0] != \x271\x27))\n$1   info->has_clear_state = false;/m or die "has_clear_state not found\n"' \
        "$tmp/src/amd/common/ac_gpu_info.c"
    grep -q '^#include <stdlib.h>' "$tmp/src/amd/common/ac_gpu_info.c" ||
        perl -0pi -e 's/^(#include )/#include <stdlib.h>\n$1/m' "$tmp/src/amd/common/ac_gpu_info.c"
    # macOS has no pthread barrier, and Mesa's fallback util_barrier_wait() returned true in every thread, so
    # util_queue_finish_execute() could destroy the barrier while another thread still woke from it: si_probe froze
    # on exit with an empty shader cache (RSI-9, 4 of 12; 0 of 24 with this). Only the last thread out gets true.
    perl -0pi -e '$n = s/^(\s*)unsigned waiters;/$1unsigned waiters;\n$1unsigned leaving;/m; $n or die "u_thread.h: waiters not found\n"' \
        "$tmp/src/util/u_thread.h"
    perl -0pi -e '$i = 0; s/barrier->waiters = 0;/++$i == 1 ? "barrier->waiters = 0;\n   barrier->leaving = 0;" : "barrier->waiters = 0;\n      barrier->leaving = barrier->count;"/ge; $i == 2 or die "u_thread.c: $i waiters resets\n"; s/mtx_unlock\(&barrier->mutex\);(\s*)return true;/const bool last = --barrier->leaving == 0;\n   mtx_unlock(&barrier->mutex);$1return last;/ or die "u_thread.c: return true not found\n"' \
        "$tmp/src/util/u_thread.c"
    # radeonsi fills a depth texture by drawing into it, and that draw kept depths within 0 to 1: a 32-bit float texel
    # of 1000 read back as 1. Only its own copies and clears draw in window space.
    perl -0pi -e 's/(if \(window_space_position\) \{\s*\*zmin = )0(;\s*\*zmax = )1;/$1-INFINITY$2INFINITY;/ or die "si_state_viewport.c: window space not found\n"' \
        "$tmp/src/gallium/drivers/radeonsi/si_state_viewport.c"
    if [ -n "${WINDFALL_AIR:-}" ]; then
        # HakiOS's AIR front end as DarwinTV ships it (MIT), with Malum's changes (air.patch), built as src/compiler/air
        mkdir -p "$tmp/src/compiler/air"
        for f in $AIR_FILES; do
            curl -fsSL --retry 6 --retry-delay 10 -o "$tmp/src/compiler/air/$f" \
                "https://raw.githubusercontent.com/elkir0/darwintv/$AIR_COMMIT/tools/gpu/air/$f"
        done
        (cd "$tmp/src/compiler/air" && patch -s -p1 < "$HERE/air.patch")
        # Windfall's own fixes for Mesa 26.3 on GFX8 (MIT, like the file it changes)
        (cd "$tmp/src/compiler/air" && patch -s -p1 < "$HERE/air-gfx8.patch")
        # A pipeline's textures read from its own translation, not from a second one
        (cd "$tmp/src/compiler/air" && patch -s -p1 < "$HERE/air-textures.patch")
        # Submitting a frame without waiting for it
        (cd "$tmp/src/compiler/air" && patch -s -p1 < "$HERE/air-submit.patch")
        # A draw's index range read from the caller's copy, not back from the card
        (cd "$tmp/src/compiler/air" && patch -s -p1 < "$HERE/air-index.patch")
        # Fragment outputs stored once at the end, new textures zero (letters in widgets)
        (cd "$tmp/src/compiler/air" && patch -s -p1 < "$HERE/air-outputs.patch")
        # Linked functions called with more arguments than they take (Contacts' background)
        (cd "$tmp/src/compiler/air" && patch -s -p1 < "$HERE/air-linked-args.patch")
        # Multisampled textures that store every sample (Maps on RDNA3)
        (cd "$tmp/src/compiler/air" && patch -s -p1 < "$HERE/air-samples.patch")
        # Integers that the data layout leaves to LLVM's defaults, and comparisons with NaN
        (cd "$tmp/src/compiler/air" && patch -s -p1 < "$HERE/air-compare.patch")
        # The number of mip levels of a texture that the shader writes
        (cd "$tmp/src/compiler/air" && patch -s -p1 < "$HERE/air-levels.patch")
        # Texels of depth and stencil textures between the app and the card
        (cd "$tmp/src/compiler/air" && patch -s -p1 < "$HERE/air-depth.patch")
        # Texture swizzles, views of the stencil half, and buffers without an address space in their metadata, as in the OpenGL layer's shaders
        (cd "$tmp/src/compiler/air" && patch -s -p1 < "$HERE/air-swizzle.patch")
        # One wait for all the buffers that come back from the card, and a compiled kernel for each threadgroup size
        (cd "$tmp/src/compiler/air" && patch -s -p1 < "$HERE/air-copies.patch")
        # Results that differed from Apple's: rounding, atomics, stage-in, 16-bit colors, border colors, sample masks
        (cd "$tmp/src/compiler/air" && patch -s -p1 < "$HERE/air-results.patch")
        # Copies of only the depth or only the stencil
        (cd "$tmp/src/compiler/air" && patch -s -p1 < "$HERE/air-aspects.patch")
        # Flat inputs come from a primitive's first vertex
        (cd "$tmp/src/compiler/air" && patch -s -p1 < "$HERE/air-provoking.patch")
        # Clip distances clip in every draw, not only in those with culling or another raster setting
        (cd "$tmp/src/compiler/air" && patch -s -p1 < "$HERE/air-clip.patch")
        # Quad group functions, votes and the integer and math functions that the front end refused
        # git apply, because the Mac's patch puts hunks with an offset in the wrong place here
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-functions.patch")
        # Constant tables on llvmpipe, the renderer without a card
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-constants.patch")
        # Raster order groups
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-raster-order.patch")
        # Bicubic filtering in a shader's own sampler
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-bicubic.patch")
        # Texture buffers
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-texture-buffers.patch")
        # Tile functions: kernels over the color attachments of a render pass
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-tiles.patch")
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-thread-order.patch")
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-tensors.patch")
        # A draw's references to its vertex buffers given back
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-streams.patch")
        # Ray tracing in software: intersectors and ray queries over the renderer's own acceleration structures
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-rays.patch")
        # What a function's arguments are, for Metal's reflection
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-reflection.patch")
        # Block reads, SIMD group copies, level of detail queries in kernels, integer framebuffer fetch, 32 textures
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-features.patch")
        # Shaders that run per sample, interpolation functions, passes without attachments, slices of depth attachments
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-antialiasing.patch")
        # Imageblocks of a render pass that fragment functions and tile functions share
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-imageblocks.patch")
        # tessellation: a post-tessellation vertex function reads its points from a buffer
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-tessellation.patch")
        # indirect command buffers: shaders write commands that the renderer runs later
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-commands.patch")
        # Mesh shaders: object and mesh functions run as kernels, then a vertex shader draws what they wrote
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-mesh.patch")
        # Layered passes, several viewports, vertex buffers at any of Metal's 31 indexes, copies of a texture's depth or stencil
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-layers.patch")
        # Textures by the IDs an app writes into a buffer, structs that hold pointers, buffers bound at program scope
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-handles.patch")
        # Metal's math where only one answer is right: bfloat, pow, poles, signs of zero, NaN, packing
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-numbers.patch")
        # Tables of visible functions, their length and empty entries; tables of functions that judge what a ray hits
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-tables.patch")
        # Writes with 16-bit coordinates, pointers out of an argument buffer that isn't there, rasterization rate maps
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-corners.patch")
        # A loop entered at several places picks its next block again in each round, so the choice is a variable
        perl -0pi -e 's/bool need_var = !\(is_domminated/bool need_var = level->irreducible || !(is_domminated/ or die "nir_lower_goto_ifs.c: need_var not found\n"' "$tmp/src/compiler/nir/nir_lower_goto_ifs.c"
        # Metal's 128 textures a function: together in the card's slots, or by handle
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-slots.patch")
        # What metal2vulkan's conformance suite found: resources by the addresses that the app wrote, and more
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-conformance.patch")
        # Mesa 26.3.3 marks a function's output parameter with is_return, not main's nir_parameter_out
        perl -pi -e 's/\.mode = nir_parameter_out,/.is_return = true,/' "$tmp/src/compiler/air/air_to_nir.c"
        perl -0pi -e "s/^(subdir\('spirv'\)\n)/\$1subdir('air')\n/m or die \"src/compiler/meson.build: no spirv\\n\"" \
            "$tmp/src/compiler/meson.build"
    fi
    echo "$revision" > "$tmp/.revision"
    rm -rf "$MESA" "$ROOT/mesa-build"
    mv "$tmp" "$MESA"
fi

# libdrm 2.4.133 (MIT): headers only
# (an archive, not a clone: Remote Control's sandbox can't write git's hook templates)
DRM="$ROOT/libdrm"
DRM_COMMIT=cb4669afe87470752643f46c81bddb45b0db48e4
if [ "$(cat "$DRM/.revision" 2>/dev/null)" != "$DRM_COMMIT" ]; then
    DRM_ARCHIVE="$INPUTS/libdrm-$DRM_COMMIT.tar.gz" # kept: GitLab refuses CI's machines now and then (429)
    if [ ! -f "$DRM_ARCHIVE" ]; then
        mkdir -p "$INPUTS"
        curl -fsSL --retry 2 --retry-delay 5 -o "$DRM_ARCHIVE.tmp" \
            "https://gitlab.freedesktop.org/mesa/libdrm/-/archive/$DRM_COMMIT/libdrm-$DRM_COMMIT.tar.gz" || {
            rm -rf "$ROOT/libdrm.git" # the same archive, made here: the limit is on GitLab's archives, not on git
            git init -q --bare "$ROOT/libdrm.git"
            git -C "$ROOT/libdrm.git" fetch -q --depth 1 https://gitlab.freedesktop.org/mesa/libdrm.git "$DRM_COMMIT"
            git -C "$ROOT/libdrm.git" archive --format=tar.gz --prefix=libdrm/ "$DRM_COMMIT" > "$DRM_ARCHIVE.tmp"
        }
        mv "$DRM_ARCHIVE.tmp" "$DRM_ARCHIVE"
    fi
    gzip -dc "$DRM_ARCHIVE" > "$ROOT/libdrm.tar"
    test "$(git get-tar-commit-id < "$ROOT/libdrm.tar")" = "$DRM_COMMIT" || { echo "Unexpected libdrm archive" >&2; exit 1; }
    rm -rf "$DRM"
    mkdir "$DRM"
    tar -xf "$ROOT/libdrm.tar" -C "$DRM" --strip-components 1
    echo "$DRM_COMMIT" > "$DRM/.revision"
    rm -f "$ROOT/libdrm.tar"
fi
PC="$ROOT/pc"
ELF="$ROOT/elf"
mkdir -p "$PC" "$ELF" "$ROOT/obj"
for n in libdrm libdrm_amdgpu; do
    printf 'Name: %s\nDescription: headers only\nVersion: 2.4.133\nCflags: -I%s -I%s -I%s\nLibs:\n' "$n" \
        "$DRM" "$DRM/include/drm" "$DRM/amdgpu" > "$PC/$n.pc"
done
printf 'Name: libelf\nDescription: headers only\nVersion: 0.192\nCflags: -I%s\nLibs:\n' "$ELF" > "$PC/libelf.pc"
printf 'Name: zlib\nDescription: the system zlib\nVersion: 1.2.12\nCflags:\nLibs: -lz\n' > "$PC/zlib.pc"

# Mesa's util headers (libsync.h) the way Linux builds find them through libdrm's include path
ARGS="'-DHAVE_TSERVER', '-I$MESA/src/util', '-I$DRM', '-I$DRM/include/drm', '-I$DRM/amdgpu'"
case "$mode" in
mac)
    SDK="$(xcrun --sdk macosx --show-sdk-path)"
    CC="$(xcrun -f clang)" CXX="$(xcrun -f clang++)" AR="$(xcrun -f ar)"
    FLAGS=(-arch arm64 -mmacosx-version-min=15.0 -isysroot "$SDK")
    TBDS=(-framework IOKit -framework CoreFoundation -lz)
    # no libelf on macOS: radeonsi needs its declarations only (mac_stubs.c)
    cp "$HERE/compat/"{libelf.h,gelf.h,elf.h} "$ELF/"
    MACHINE=""
    ;;
zig)
    : "${ZIG:?set ZIG to zig}"
    mkdir -p "$ROOT/bin"
    for t in cc c++; do printf '#!/bin/sh\nexec %s %s -target aarch64-macos.15.0 "$@"\n' "$ZIG" "$t" > "$ROOT/bin/$t"; done
    for t in ar ranlib; do printf '#!/bin/sh\nexec %s %s "$@"\n' "$ZIG" "$t" > "$ROOT/bin/$t"; done
    chmod +x "$ROOT/bin/"*
    CC="$ROOT/bin/cc" CXX="$ROOT/bin/c++" AR="$ROOT/bin/ar"
    FLAGS=()
    TBDS=("$PROJECT/amdgpu/IOKit.tbd" "$HERE/CoreFoundation.tbd" "$HERE/libz.tbd")
    cp /usr/include/{zlib,zconf}.h "$ELF/"
    cp "$HERE/compat/"{libelf.h,gelf.h,elf.h} "$ELF/"
    ARGS+=", '-I$ELF'"
    MACHINE="[host_machine]
system = 'darwin'
subsystem = 'macos'
kernel = 'xnu'
cpu_family = 'aarch64'
cpu = 'arm64'
endian = 'little'"
    ;;
linux)
    CC="${CC:-clang}" CXX="${CXX:-clang++}" AR="${AR:-ar}"
    FLAGS=()
    TBDS=(-lz -lm -lpthread -ldl)
    cp /usr/include/{zlib,zconf}.h "$ELF/"
    cp "$HERE/compat/"{libelf.h,gelf.h} "$ELF/"
    ARGS+=", '-I$ELF'"
    MACHINE=""
    ;;
*) echo "usage: $0 [mac|zig|linux]" >&2; exit 2 ;;
esac
flags=""
for f in ${FLAGS[@]+"${FLAGS[@]}"}; do flags+="'$f', "; done
cat > "$ROOT/cross.ini" <<EOF
[binaries]
c = '$CC'
cpp = '$CXX'
objc = '$CC'
ar = '$AR'
pkg-config = 'pkg-config'
[properties]
pkg_config_libdir = '$PC'
needs_exe_wrapper = true
[built-in options]
c_args = [$flags$ARGS]
cpp_args = [$flags$ARGS]
c_link_args = [${flags%, }]
cpp_link_args = [${flags%, }]
$MACHINE
EOF

BUILD="$ROOT/mesa-build"
config="$(cat "$ROOT/cross.ini"; echo "$revision")"
if [ ! -f "$BUILD/build.ninja" ] || [ "$(cat "$BUILD/.windfall-config" 2>/dev/null)" != "$config" ]; then
    rm -rf "$BUILD"
    PKG_CONFIG_LIBDIR="$PC" meson setup "$BUILD" "$MESA" --cross-file "$ROOT/cross.ini" --wrap-mode=nodownload \
        -Dbuildtype=release -Dgallium-drivers=radeonsi -Dvulkan-drivers= -Dllvm=disabled -Damd-use-llvm=false \
        -Dplatforms= -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled \
        -Dvideo-codecs= -Dzstd=disabled -Dexpat=disabled -Dxmlconfig=disabled -Dshader-cache=enabled \
        -Dvalgrind=disabled -Dlibunwind=disabled -Dlmsensors=disabled -Dbuild-tests=false -Dtools= -Dperfetto=false > "$ROOT/meson-setup.log" || { tail -30 "$ROOT/meson-setup.log"; exit 1; }
    printf '%s' "$config" > "$BUILD/.windfall-config"
fi
# Every archive the radeonsi target pulls in, from the build graph rather than a list that drifts with Mesa.
ninja -k 0 -C "$BUILD" src/gallium/drivers/radeonsi/libradeonsi.a > "$ROOT/ninja.log" ||
    { grep -E "error:" "$ROOT/ninja.log" | sort | uniq -c | sort -rn | head -40; grep -m8 -A3 "error:" "$ROOT/ninja.log"; exit 1; }
LIBS=()
while IFS= read -r l; do LIBS+=("$BUILD/$l"); done < <(ninja -C "$BUILD" -t targets all | sed -n 's/^\(src\/[^:]*\.a\): .*/\1/p' |
    grep -E '^src/(gallium/(drivers/radeonsi/|winsys/(amdgpu|radeon)/|auxiliary/libgallium(vl)?\.a$)|amd/(common|compiler|addrlib|vpelib|gmlib|lanczoslib)/|compiler/(nir/|spirv/|air/|libcompiler\.a$)|util/|c11/)' |
    grep -v test | sort -u)
ninja -k 0 -C "$BUILD" "${LIBS[@]#"$BUILD/"}" >> "$ROOT/ninja.log" ||
    { grep -E "error:" "$ROOT/ninja.log" | sort | uniq -c | sort -rn | head -40; grep -m8 -A3 "error:" "$ROOT/ninja.log"; exit 1; }

# radeonsi's own defines, as meson passed them to si_pipe.c
DEFS=()
while IFS= read -r d; do DEFS+=("$d"); done < <(python3 - "$BUILD/compile_commands.json" <<'PY'
import json, shlex, sys
for e in json.load(open(sys.argv[1])):
    if e["file"].endswith("radeonsi/si_pipe.c"):
        args = e.get("arguments") or shlex.split(e["command"])
        print("\n".join(a for a in args if a.startswith("-D") and "PACKAGE_VERSION" not in a))
        break
PY
)
INC=(-I"$PROJECT/include" -I"$MESA/include" -I"$MESA/src" -I"$MESA/src/gallium/include" -I"$MESA/src/gallium/auxiliary"
     -I"$MESA/src/gallium/drivers" -I"$MESA/src/amd/common" -I"$MESA/src/amd" -I"$MESA/src/util"
     -I"$MESA/include/drm-uapi" -I"$BUILD/src" -I"$BUILD/src/util" -I"$BUILD/src/amd/common" -I"$MESA/src/compiler" -I"$MESA/src/compiler/nir" -I"$BUILD/src/compiler" -I"$BUILD/src/compiler/nir"
     -I"$BUILD/src/gallium/drivers/radeonsi" -I"$DRM" -I"$DRM/include/drm" -I"$DRM/amdgpu" -I"$ELF")
FIXUP=vram_fixup
if [ "$mode" = linux ]; then
    FIXUP=test/fake_card
    LIBS=(-Wl,--start-group "${LIBS[@]}" -Wl,--end-group) # GNU ld reads each archive once
fi
for f in ac_windfall_drm "$FIXUP" mac_stubs test/si_probe; do
    "$CC" ${FLAGS[@]+"${FLAGS[@]}"} -DHAVE_TSERVER "${DEFS[@]}" "${INC[@]}" -O2 -g -std=gnu11 -Wall -Wno-unused-parameter \
        -c "$HERE/$f.c" -o "$ROOT/obj/$(basename "$f").o"
done
"$CXX" ${FLAGS[@]+"${FLAGS[@]}"} "$ROOT/obj/"{si_probe,ac_windfall_drm,"$(basename "$FIXUP")",mac_stubs}.o "${LIBS[@]}" \
    "${TBDS[@]}" -o "$ROOT/si_probe"
ls -l "$ROOT/si_probe"
if [ "$mode" = linux ]; then
    "$HERE/test/fake_card.sh" "$ROOT/si_probe"
    exit 0
fi
[ -n "${WINDFALL_AIR:-}" ] || exit 0

# The desktop renderer: Malum's malum_gpud (renderer/metal/rwa) on radeonsi. TARGET_ALTRA selects its Gallium
# renderer (not Malum's V3D one); it runs on any host Windfall's kernel module serves.
R="$PROJECT/renderer/metal"
RINC=("${INC[@]}" -I"$R/rwa" -I"$R" -I"$PROJECT/compiler" -I"$MESA/src/compiler/air" -I"$MESA/src/compiler"
      -I"$MESA/src/gallium/winsys/sw" -I"$MESA/src/gallium/winsys"
      -I"$MESA/src/compiler/nir" -I"$BUILD/src/compiler" -I"$BUILD/src/compiler/nir" -I"$BUILD/src/gallium/auxiliary")
# AIR stitching (app Metal) needs LLVM's bitcode reader: Homebrew's, linked statically, on a Mac that has it, or with zig
# one built for macOS: its archives in MAC_LLVM_LIB, its headers in the folders MAC_LLVM_INCLUDE names
LLVM_CONFIG="${LLVM_CONFIG:-/opt/homebrew/opt/llvm/bin/llvm-config}"
STITCH="$PROJECT/renderer/stitch_stubs.c" LLVM_LINK=()
if [ "$mode" = mac ] && [ -x "$LLVM_CONFIG" ] && [ "${2:-}" != --no-llvm ]; then
    STITCH="$PROJECT/compiler/air_stitch.c"
    RINC+=(-I"$("$LLVM_CONFIG" --includedir)")
    read -r -a LLVM_LINK <<< "$("$LLVM_CONFIG" --link-static --ldflags --libs bitreader bitwriter core --system-libs | tr '\n' ' ')"
    # LLVM's -lzstd: Homebrew's static archive, so the Pi needs no Homebrew libraries
    ZSTD_A="${ZSTD_A:-$(dirname "$(dirname "$LLVM_CONFIG")")/../zstd/lib/libzstd.a}"
    [ -f "$ZSTD_A" ] || ZSTD_A=/opt/homebrew/opt/zstd/lib/libzstd.a
    # Z3 is only LLVM's constraint-solver wrapper, which the bitcode reader and writer never call
    L=(); for a in "${LLVM_LINK[@]}"; do [[ "$a" == *z3* ]] || L+=("$a"); done; LLVM_LINK=(${L[@]+"${L[@]}"})
    if [[ " ${LLVM_LINK[*]} " == *" -lzstd "* ]]; then
        if [ -f "$ZSTD_A" ]; then LLVM_LINK=("${LLVM_LINK[@]/#-lzstd/$ZSTD_A}")
        else echo "no static zstd for LLVM: AIR stitching left out (set ZSTD_A)"; STITCH="$PROJECT/renderer/stitch_stubs.c" LLVM_LINK=(); fi
    fi
fi
if [ "$mode" = zig ] && [ -n "${MAC_LLVM_LIB:-}" ]; then
    STITCH="$PROJECT/compiler/air_stitch.c"
    for d in ${MAC_LLVM_INCLUDE:?the folders with its headers}; do RINC+=(-I"$d"); done
    LLVM_LINK=("$MAC_LLVM_LIB"/libLLVM*.a)
fi
for f in "$MESA/src/compiler/air/air_metal.c" "$R/rwa/malum_gpud.c" "$R/rwa/malum_appd.c" "$STITCH" \
         "$PROJECT/renderer/sw_stubs.c" "$PROJECT/renderer/etc2.c"; do
    "$CC" ${FLAGS[@]+"${FLAGS[@]}"} -DHAVE_TSERVER "${DEFS[@]}" -DTARGET_ALTRA=1 -DGALLIUM_RADEONSI -DWINDFALL_MIRROR=1 "${RINC[@]}" -I"$MESA/src/mesa" -O2 -g \
        -std=gnu11 -w -fno-math-errno -fno-trapping-math -c "$f" -o "$ROOT/obj/$(basename "$f" .c).o"
done
# Mesa's tessellator, which libgallium has only with LLVM
for f in tessellator p_tessellator; do
    "$CXX" ${FLAGS[@]+"${FLAGS[@]}"} "${DEFS[@]}" "${RINC[@]}" -O2 -g -std=gnu++17 -w -fno-exceptions -fno-rtti \
        -c "$MESA/src/gallium/auxiliary/tessellator/$f.cpp" -o "$ROOT/obj/$f.o"
done
case "$mode" in mac) TBDS+=(-framework IOSurface) ;; zig) TBDS+=("$HERE/IOSurface.tbd") ;; esac
"$CXX" ${FLAGS[@]+"${FLAGS[@]}"} "$ROOT/obj/"{malum_gpud,malum_appd,air_metal,sw_stubs,etc2,ac_windfall_drm,vram_fixup,mac_stubs,tessellator,p_tessellator}.o \
    "$ROOT/obj/$(basename "$STITCH" .c).o" "${LIBS[@]}" ${LLVM_LINK[@]+"${LLVM_LINK[@]}"} "${TBDS[@]}" -o "$ROOT/malum_gpud"
# rec_replay: plays a MALUM_GPU_RECORD recording into a renderer (MALUM_GPU_FIFO), to test it without WindowServer
"$CC" ${FLAGS[@]+"${FLAGS[@]}"} -O2 -std=gnu11 -Wall -c "$HERE/test/rec_replay.c" -o "$ROOT/obj/rec_replay.o"
"$CC" ${FLAGS[@]+"${FLAGS[@]}"} "$ROOT/obj/rec_replay.o" -o "$ROOT/rec_replay"
ls -l "$ROOT/malum_gpud" "$ROOT/rec_replay"
if [ "$mode" = mac ] && otool -L "$ROOT/malum_gpud" | grep -E '/opt/homebrew|/usr/local/(opt|Cellar)'; then
    echo "malum_gpud links Homebrew libraries the Pi doesn't have" >&2; rm -f "$ROOT/malum_gpud"; exit 1
fi

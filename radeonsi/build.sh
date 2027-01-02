#!/bin/bash
# SPDX-License-Identifier: MIT
# Build Mesa's radeonsi for macOS over Windfall's kernel interface (ac_windfall_drm.c), and si_probe, its check.
#
# Mesa is the 26.3.3 archive aco/build.sh uses (shared download), unpacked on its own with radeonsi/mesa-26.patch
# only, and built with ACO and no LLVM. libdrm and libelf are headers only: ac_windfall_drm.c stands in for libdrm,
# mac_stubs.c for libelf.
#
# Usage: radeonsi/build.sh [mac|zig|linux|source] [--no-llvm: the renderer without AIR stitching]
#   mac  on a Mac, with the Command Line Tools (meson, ninja, python3 with mako)
#   zig  on Linux, without Apple's SDK (ZIG=path/to/zig; libelf headers from libelf-dev), as CI and the Altra do
#   linux  for Linux itself, with test/fake_card.c in place of the kernel module and the card, and runs si_probe on it
#   source only unpacks and patches Mesa
# Output: build/radeonsi/si_probe (WINDFALL_RADEONSI_BUILD to move it)
# WINDFALL_AIR=1 (renderer/build.sh sets it): also the AIR front end (DarwinTV's, with radeonsi/air.patch) and the
# desktop renderer, build/renderer/malum_gpud
# WINDFALL_INTEL=1 with mac or zig: the same for Intel's Arc cards, on Zink and anv. It needs mesa_clc and vtn_bindgen2 as below
# WINDFALL_NVIDIA=1 with mac or zig: that renderer for Nvidia cards instead, on Mesa's Zink and NVK. It needs rustc with the
# aarch64-apple-darwin target, bindgen and cbindgen, and in the PATH Mesa's own mesa_clc and vtn_bindgen2 for the machine
# that builds (renderer/test/test_nvidia.sh leaves them in WORKDIR/mesa-build/src/compiler/{clc,spirv}). A Mac builds those
# two itself, with Homebrew's llvm, libclc, spirv-llvm-translator and spirv-tools.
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
revision=$( (cat "$HERE/mesa-26.patch" "$HERE/mesa-fbfetch.patch" "$HERE/mesa-ib.patch" "$HERE/mesa-raster-order.patch" "$HERE/mesa-samples.patch" "$HERE/mesa-handles.patch" "$HERE/mesa-depth.patch" "$HERE/mesa-scratch.patch" "$HERE/mesa-memory.patch" "$HERE/mesa-quads.patch" "$HERE/mesa-image-count.patch" "$HERE/../mesa/patches/loop-entries.patch" "$HERE/mesa-zink.patch" "$HERE/mesa-nvkmd.patch" "$HERE/mesa-units.patch" "$HERE/mesa-placement.patch" "$HERE/mesa-snoop.patch" "$HERE/mesa-indirect.patch" "$HERE/mesa-picture-copies.patch" "$HERE/mesa-barycentric.patch" "$HERE/mesa-samplers.patch" "$HERE/mesa-descriptors.patch" "$HERE/mesa-anv.patch" "$HERE/xe_windfall.h" "$PROJECT/mesa/patches/nak-unordered.patch" "$HERE"/nvkmd_windfall.[ch] "$PROJECT"/include/windfall_{abi,connect,nvidia}.h; echo clear-state-3 barrier-1 blit-depth-1
             [ -z "${WINDFALL_AIR:-}" ] || { echo "air $AIR_COMMIT 2"; cat "$HERE/air.patch" "$HERE/air-gfx8.patch" "$HERE/air-textures.patch" "$HERE/air-submit.patch" "$HERE/air-index.patch" "$HERE/air-outputs.patch" "$HERE/air-linked-args.patch" "$HERE/air-samples.patch" "$HERE/air-compare.patch" "$HERE/air-levels.patch" "$HERE/air-depth.patch" "$HERE/air-swizzle.patch" "$HERE/air-copies.patch" "$HERE/air-results.patch" "$HERE/air-aspects.patch" "$HERE/air-provoking.patch" "$HERE/air-clip.patch" "$HERE/air-functions.patch" "$HERE/air-constants.patch" "$HERE/air-raster-order.patch" "$HERE/air-bicubic.patch" "$HERE/air-texture-buffers.patch" "$HERE/air-tiles.patch" "$HERE/air-thread-order.patch" "$HERE/air-tensors.patch" "$HERE/air-streams.patch" "$HERE/air-rays.patch" "$HERE/air-reflection.patch" "$HERE/air-features.patch" "$HERE/air-antialiasing.patch" "$HERE/air-imageblocks.patch" "$HERE/air-tessellation.patch" "$HERE/air-commands.patch" "$HERE/air-mesh.patch" "$HERE/air-layers.patch" "$HERE/air-handles.patch" "$HERE/air-numbers.patch" "$HERE/air-tables.patch" "$HERE/air-corners.patch" "$HERE/air-slots.patch" "$HERE/air-games.patch" "$HERE/air-grids.patch" "$HERE/air-conformance.patch" "$HERE/air-apps.patch" "$HERE/air-nvidia.patch" "$HERE/air-views.patch" "$HERE/air-passes.patch" "$HERE/air-lookups.patch" "$HERE/air-threads.patch" "$HERE/air-reach.patch" "$HERE/air-uploads.patch" "$HERE/air-memory.patch" "$HERE/air-image-count.patch" "$HERE/air-draws.patch" "$HERE/air-frames.patch" "$HERE/air-names.patch" "$HERE/air-image-arrays.patch" "$HERE/air-left-out.patch" "$HERE/air-units.patch" "$HERE/air-clock.patch" "$HERE/air-staging.patch" "$HERE/air-same.patch" "$HERE/air-zink-threads.patch" "$HERE/air-set-arrays.patch" "$HERE/air-far-constants.patch" "$HERE/air-lasting-maps.patch" "$HERE/air-indirect.patch" "$HERE/air-video.patch" "$HERE/air-matrices.patch" "$HERE/air-srgb.patch" "$HERE/air-extent.patch" "$HERE/air-getbytes.patch" "$HERE/air-exact.patch" "$HERE/air-picture-copies.patch" "$HERE/air-barycentric.patch" "$HERE/air-indexes.patch" "$HERE/air-local-buffers.patch" "$HERE/air-edges.patch" "$HERE/air-stencil.patch" "$HERE/air-pixels.patch" "$HERE/air-bound.patch" "$HERE/air-powr.patch" "$HERE/air-sampler-arrays.patch" "$HERE/air-scope-textures.patch" "$HERE/air-bounds.patch" "$HERE/air-attachments.patch" "$HERE/air-sizes.patch" "$HERE/air-rows.patch" "$HERE/air-blocks.patch" "$HERE/air-early.patch"; }) | sha256 | cut -d' ' -f1)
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
    # Images by handle: their descriptors given back, and a bounds check for them. New handles: the array of all of them isn't
    # uploaded again for each
    (cd "$tmp" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/mesa-handles.patch")
    # Depths outside the viewport's range, which Metal clamps to it only when depth clamping is on
    (cd "$tmp" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/mesa-depth.patch")
    # A thread's memory that fills the card, or wraps around at 4 GB, hung it
    (cd "$tmp" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/mesa-scratch.patch")
    # A shader that found no room on the card: tried again, or its work left out, not run without its code
    (cd "$tmp" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/mesa-memory.patch")
    # Loops entered at several places
    (cd "$tmp" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/../mesa/patches/loop-entries.patch")
    # A texture for each pixel: the coordinates stay until the whole quad has its results
    (cd "$tmp" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/mesa-quads.patch")
    # The last image of a shader that declares images it never reaches had no descriptor
    (cd "$tmp" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/mesa-image-count.patch")
    # Zink (renderer/test/test_nvidia.sh): it listed a texture twice that a shader both reads and asks for its size, copied the
    # stencil of any layer from the first, gave up on sRGB images that shaders write, kept depths within 0 to 1, and let a
    # shader read one color target. On macOS, Mesa's threads had too little stack for its compilers
    (cd "$tmp" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/mesa-zink.patch")
    # NVK, Mesa's Vulkan driver for Nvidia cards, on Windfall's kernel part, and on macOS linked to Zink
    (cd "$tmp" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/mesa-nvkmd.patch")
    # Zink with as many textures per shader as PIPE_MAX_SAMPLERS says, up to 128
    (cd "$tmp" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/mesa-units.patch")
    # Zink: what a draw reads stays in VRAM, also when the CPU reaches only a little of it (a USB4 dock)
    (cd "$tmp" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/mesa-placement.patch")
    # NVK and Zink where PCIe doesn't snoop the CPU's caches (the Pi 5): host memory that isn't coherent
    (cd "$tmp" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/mesa-snoop.patch")
    # Zink: an indirect draw whose indices start further on in their buffer, as in radeonsi
    (cd "$tmp" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/mesa-indirect.patch")
    # a picture goes back to host memory on a copy engine of its own, while the card draws the next one
    (cd "$tmp" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/mesa-picture-copies.patch")
    (cd "$tmp" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/mesa-barycentric.patch")
    # a sampler made where a deleted one was in memory is another one
    (cd "$tmp" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/mesa-samplers.patch")
    # Zink and NVK: a draw's descriptor sets go to the card's memory in few pieces and are bound in one call
    (cd "$tmp" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/mesa-descriptors.patch")
    (cd "$tmp" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$PROJECT/mesa/patches/nak-unordered.patch")
    # anv, Mesa's Vulkan driver for Intel cards, on xe_windfall_drm.c
    (cd "$tmp" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/mesa-anv.patch")
    mkdir "$tmp/src/intel/common/windfall" && cp "$HERE/xe_windfall.h" "$tmp/src/intel/common/windfall/"
    cp "$HERE"/nvkmd_windfall.[ch] "$PROJECT"/include/windfall_{abi,connect,nvidia}.h "$tmp/src/nouveau/vulkan/nvkmd/"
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
            [ -f "$INPUTS/air-$AIR_COMMIT/$f" ] || { # kept: the server answers bursts from CI with 503
                mkdir -p "$INPUTS/air-$AIR_COMMIT"
                curl -fsSL --retry 6 --retry-delay 10 -o "$INPUTS/air.tmp" \
                    "https://raw.githubusercontent.com/elkir0/darwintv/$AIR_COMMIT/tools/gpu/air/$f"
                mv "$INPUTS/air.tmp" "$INPUTS/air-$AIR_COMMIT/$f"
            }
            cp "$INPUTS/air-$AIR_COMMIT/$f" "$tmp/src/compiler/air/$f"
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
        # Metal's 128 textures a function: together in the card's slots, or by handle
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-slots.patch")
        # What vkQuake needed: argument buffers beside vertex streams, a wait when copies hold all the staging memory, private
        # buffers that stay on the card
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-games.patch")
        # Dispatches of more threadgroups down or deep than the 16 bits that GFX12 has for each
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-grids.patch")
        # What metal2vulkan's conformance suite found: resources by the addresses that the app wrote, and more
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-conformance.patch")
        # What apps and games ran into: switches without a default, screens read back in parts, equal depths from different shaders
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-apps.patch")
        # Mesa's drivers for Nvidia cards, Zink on NVK and nvc0 (Linux only so far: renderer/test/test_nvidia.sh)
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-nvidia.patch")
        # What Godot ran into: a view took its parent's name, and an argument buffer with thousands of encodings
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-views.patch")
        # Targets that stay bound for a whole pass: each draw waited for the one before it
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-passes.patch")
        # An argument buffer's records found once for a draw, and not searched for a resource that none of them named
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-lookups.patch")
        # An app's draws prepared on two cores
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-threads.patch")
        # Which shaders can read buffers that only useResource: tells of
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-reach.patch")
        # Uploads wait only for the older ones, and MoltenVK's loop over bytes is known
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-uploads.patch")
        # Work that was left out for want of memory is an error for who waits for it
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-memory.patch")
        # Mesa counts the images exactly now (mesa-image-count.patch)
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-image-count.patch")
        # A draw with the last one's material leaves the fragment stage bound
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-draws.patch")
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-frames.patch")
        # The table of an app's names, written without a word when there was no memory for the copy: shaders followed old bytes
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-names.patch")
        # An image that the shader picks while it runs, for Zink, which stopped the renderer there
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-image-arrays.patch")
        # Work left out for want of memory is its own command buffer's error, not an earlier one's that is still waited for
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-left-out.patch")
        # On Zink, 128 pairs of a texture and a sampler for a shader: Godot's have more than 64
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-units.patch")
        # Where the card's time goes (WINDFALL_APP_TIMES)
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-clock.patch")
        # data for the card's buffers waits like texels do, so that it can't take all of the host memory
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-staging.patch")
        # what a game copies to the card again unchanged isn't sent
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-same.patch")
        # the driver's half of a draw in a thread of its own, on Nvidia cards too
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-zink-threads.patch")
        # A texture picked at run time out of an array in an argument buffer is one of that array's: Godot's global illumination
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-set-arrays.patch")
        # Constant buffers of more than 64 KiB, the most that Nvidia's reach, are storage buffers there: UZDoom drew one wall
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-far-constants.patch")
        # Zink's caches are cleaned when a map ends: the desktop's vertices never got to the card in the Pi 5
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-lasting-maps.patch")
        # draws whose counts the card has
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-indirect.patch")
        # a video picture as 4:2:0, which the card makes RGB of
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-video.patch")
        # Arrays of simdgroup matrices took 32 times the memory that a thread uses of them: MetalFX wanted 8 GB on a large card
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-matrices.patch")
        # Kernels that read and write sRGB textures on Nvidia's cards, which have no sRGB images: Chess's reflections
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-srgb.patch")
        # How much of a constant buffer a shader reads: only that is compared with the card's copy
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-extent.patch")
        # Every sample of a texel for -getBytes:, as Apple gives them
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-getbytes.patch")
        # sinpi, tanpi and unpacked colors to the last bit, a sampler's levels in steps of 1/64, and SIMD sums after a discard
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-exact.patch")
        # The pictures that the front end waits for are copied on their own engine
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-picture-copies.patch")
        # Where in its triangle a pixel is, on Nvidia's cards too: Blender's window
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-barycentric.patch")
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-indexes.patch")
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-local-buffers.patch")
        # From air-edges.patch: a fragment's quads whole, and 0 bytes per row for one row of texels
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-edges.patch")
        # Stencil values from a fragment function on cards that can't write them, bit by bit: Blender's EEVEE on Nvidia
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-stencil.patch")
        # Samplers in pixel coordinates on textures with several levels, on Nvidia: Blender's EEVEE reads its depth so
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-pixels.patch")
        # A draw's textures and samplers aren't bound again where the last draw had the same ones
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-bound.patch")
        # A fast powr of 0 and 0, or of 1 and an infinity, is NaN
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-powr.patch")
        # Arrays of samplers: each element bound
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-sampler-arrays.patch")
        # Arrays of textures at program scope: each element bound
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-scope-textures.patch")
        # Copies whose origin, slice or rows are not in the texture or the buffer
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-bounds.patch")
        # Passes into levels and slices that their attachments don't have
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-attachments.patch")
        # Textures larger than Metal has: Gallium counts slices in 16 bits
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-sizes.patch")
        # The bytes of a texture's row, for textures over a buffer
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-rows.patch")
        # Pieces of compressed blocks, and blocks taken for texels
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-blocks.patch")
        # Other threads look for what the app changed in its buffers before the draws need it
        (cd "$tmp/src/compiler/air" && GIT_CEILING_DIRECTORIES="$ROOT" git apply --whitespace=nowarn -p1 < "$HERE/air-early.patch")
        # Mesa 26.3.3 marks a function's output parameter with is_return, not main's nir_parameter_out
        perl -pi -e 's/\.mode = nir_parameter_out,/.is_return = true,/' "$tmp/src/compiler/air/air_to_nir.c"
        perl -0pi -e "s/^(subdir\('spirv'\)\n)/\$1subdir('air')\n/m or die \"src/compiler/meson.build: no spirv\\n\"" \
            "$tmp/src/compiler/meson.build"
    fi
    echo "$revision" > "$tmp/.revision"
    rm -rf "$MESA" "$ROOT/mesa-build"
    mv "$tmp" "$MESA"
fi
[ "$mode" != source ] || exit 0
NVIDIA="${WINDFALL_NVIDIA:-}" INTEL="${WINDFALL_INTEL:-}"
ZINK="$NVIDIA$INTEL" # on a Vulkan driver of Mesa's in the same program
if [ -n "$ZINK" ]; then
    [ "$mode" != linux ] && [ -n "${WINDFALL_AIR:-}" ] && [ "$ZINK" = 1 ] ||
        { echo "WINDFALL_NVIDIA=1 or WINDFALL_INTEL=1 is for renderer/build.sh, mac or zig" >&2; exit 2; }
    TOOLS="$ROOT/mesa-tools"
    if [ "$mode" = mac ] && ! command -v mesa_clc > /dev/null; then
        brew="$(brew --prefix)"
        printf "[binaries]\nllvm-config = '%s'\n" "${LLVM_CONFIG:-$brew/opt/llvm/bin/llvm-config}" > "$ROOT/tools.ini"
        [ -f "$TOOLS/build.ninja" ] ||
            PKG_CONFIG_PATH="$brew/opt/libclc/share/pkgconfig:$brew/opt/spirv-llvm-translator/lib/pkgconfig:$brew/opt/spirv-tools/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}" \
            meson setup "$TOOLS" "$MESA" --native-file "$ROOT/tools.ini" -Dbuildtype=release -Dgallium-drivers= -Dvulkan-drivers= \
                -Dmesa-clc=enabled -Dinstall-mesa-clc=true -Dllvm=enabled -Dshared-llvm=enabled -Dplatforms= -Dglx=disabled \
                -Degl=disabled -Dgbm=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Dvideo-codecs= -Dzstd=disabled \
                -Dexpat=disabled -Dxmlconfig=disabled -Dvalgrind=disabled -Dlibunwind=disabled -Dbuild-tests=false -Dtools= \
                > "$ROOT/tools-setup.log" || { tail -30 "$ROOT/tools-setup.log"; rm -rf "$TOOLS"; exit 1; }
        ninja -C "$TOOLS" src/compiler/clc/mesa_clc src/compiler/spirv/vtn_bindgen2 > "$ROOT/tools.log" ||
            { grep -m20 -A3 -E "error:|FAILED" "$ROOT/tools.log"; exit 1; }
        export PATH="$TOOLS/src/compiler/clc:$TOOLS/src/compiler/spirv:$PATH"
    fi
    for tool in ${NVIDIA:+rustc bindgen cbindgen} mesa_clc vtn_bindgen2; do
        command -v "$tool" > /dev/null || { echo "this renderer needs $tool" >&2; exit 1; }
    done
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
RUST=""
ARGS="${INTEL:+'-DWINDFALL_XE', }'-DHAVE_TSERVER', '-I$MESA/src/util', '-I$DRM', '-I$DRM/include/drm', '-I$DRM/amdgpu'"
case "$mode" in
mac)
    SDK="$(xcrun --sdk macosx --show-sdk-path)"
    CC="$(xcrun -f clang)" CXX="$(xcrun -f clang++)" AR="$(xcrun -f ar)"
    FLAGS=(-arch arm64 -mmacosx-version-min=15.0 -isysroot "$SDK")
    TBDS=(-framework IOKit -framework CoreFoundation -lz)
    # no libelf on macOS: radeonsi needs its declarations only (mac_stubs.c)
    cp "$HERE/compat/"{libelf.h,gelf.h,elf.h} "$ELF/"
    MACHINE=""
    if [ -n "$NVIDIA" ]; then
        RUST="rust = ['rustc', '--target', 'aarch64-apple-darwin']"
        export BINDGEN_EXTRA_CLANG_ARGS="--target=arm64-apple-macos15 -isysroot $SDK"
    fi
    ;;
zig)
    : "${ZIG:?set ZIG to zig}"
    mkdir -p "$ROOT/bin"
    # Zig's own choice of instructions for macOS has some that the Altra lacks (stlur, ldapur, eor3)
    for t in cc c++; do printf '#!/bin/sh\nexec %s %s -target aarch64-macos.15.0%s "$@"\n' "$ZIG" "$t" "${ZINK:+ -mcpu=apple_m1-rcpc_immo-sha3}" > "$ROOT/bin/$t"; done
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
    if [ -n "$NVIDIA" ]; then
        RUST="rust = ['rustc', '--target', 'aarch64-apple-darwin']"
        # bindgen reads the headers with libclang, which doesn't know Zig's macOS headers
        ZIG_LIB="$("$ZIG" env | sed -n 's/.*lib_dir"* *[=:] *"\([^"]*\)".*/\1/p')"
        ZIG_LIB="$(cd "$ZIG_LIB" && pwd)" # zig prints it relative to the current folder, bindgen runs in another
        export BINDGEN_EXTRA_CLANG_ARGS="--target=arm64-apple-macos15 -nostdlibinc -isystem $ZIG_LIB/libc/include/any-darwin-any"
    fi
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
[ -z "$ZINK" ] || ARGS+=", '-DPIPE_MAX_SAMPLERS=128'" # textures of a shader with Zink
CACHE="" # Meson finds ccache by itself only without a cross file
if [ "$mode" = zig ]; then # ccache can't tell what the scripts in bin are, and they are new each time
    export CCACHE_COMPILERTYPE=clang CCACHE_COMPILERCHECK="string:zig $("$ZIG" version) $(cat "$CC")"
fi
if command -v ccache > /dev/null; then CACHE="'ccache', "; fi
cat > "$ROOT/cross.ini" <<EOF
[binaries]
c = [$CACHE'$CC']
cpp = [$CACHE'$CXX']
objc = '$CC'
ar = '$AR'
$RUST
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
DRIVERS=(--wrap-mode=nodownload -Dgallium-drivers=radeonsi -Dvulkan-drivers=)
MAIN=src/gallium/drivers/radeonsi/libradeonsi.a SCREEN=radeonsi/si_pipe.c
NEEDED='^src/(gallium/(drivers/radeonsi/|winsys/(amdgpu|radeon)/|auxiliary/libgallium(vl)?\.a$)|amd/(common|compiler|addrlib|vpelib|gmlib|lanczoslib)/|compiler/(nir/|spirv/|air/|libcompiler\.a$)|util/|c11/)'
if [ -n "$NVIDIA" ]; then # Meson fetches NAK's Rust crates
    DRIVERS=(-Dgallium-drivers=zink -Dvulkan-drivers=nouveau -Dmesa-clc=system)
    MAIN=src/gallium/drivers/zink/libzink.a SCREEN=zink/zink_screen.c
    NEEDED='^src/(gallium/(drivers/zink/|winsys/zink/|auxiliary/libgallium(vl)?\.a$)|nouveau/|vulkan/|compiler/(nir/|spirv/|air/|rust/|libcompiler\.a$)|util/|c11/)'
fi
if [ -n "$INTEL" ]; then
    DRIVERS=(--wrap-mode=nodownload -Dgallium-drivers=zink -Dvulkan-drivers=intel -Dmesa-clc=system -Dintel-rt=disabled)
    MAIN=src/gallium/drivers/zink/libzink.a SCREEN=zink/zink_screen.c
    NEEDED='^src/(gallium/(drivers/zink/|winsys/zink/|auxiliary/libgallium(vl)?\.a$)|intel/|vulkan/|compiler/(nir/|spirv/|air/|libcompiler\.a$)|util/|c11/)'
fi
config="$(cat "$ROOT/cross.ini"; echo "$revision")"
if [ ! -f "$BUILD/build.ninja" ] || [ "$(cat "$BUILD/.windfall-config" 2>/dev/null)" != "$config" ]; then
    rm -rf "$BUILD"
    PKG_CONFIG_LIBDIR="$PC" meson setup "$BUILD" "$MESA" --cross-file "$ROOT/cross.ini" "${DRIVERS[@]}" \
        -Dbuildtype=release -Dllvm=disabled -Damd-use-llvm=false \
        -Dplatforms= -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled \
        -Dvideo-codecs= -Dzstd=disabled -Dexpat=disabled -Dxmlconfig=disabled -Dshader-cache=enabled \
        -Dvalgrind=disabled -Dlibunwind=disabled -Dlmsensors=disabled -Dbuild-tests=false -Dtools= -Dperfetto=false > "$ROOT/meson-setup.log" || { tail -30 "$ROOT/meson-setup.log"; exit 1; }
    printf '%s' "$config" > "$BUILD/.windfall-config"
fi
# Every archive the driver pulls in, from the build graph rather than a list that drifts with Mesa.
ninja -k 0 -C "$BUILD" "$MAIN" > "$ROOT/ninja.log" ||
    { grep -E "error:" "$ROOT/ninja.log" | sort | uniq -c | sort -rn | head -40; grep -m8 -A3 "error:" "$ROOT/ninja.log"; exit 1; }
LIBS=()
while IFS= read -r l; do LIBS+=("$BUILD/$l"); done < <(ninja -C "$BUILD" -t targets all | sed -n 's/^\(src\/[^:]*\.a\): .*/\1/p' |
    grep -E "$NEEDED" |
    grep -v test | sort -u)
ninja -k 0 -C "$BUILD" "${LIBS[@]#"$BUILD/"}" >> "$ROOT/ninja.log" ||
    { grep -E "error:" "$ROOT/ninja.log" | sort | uniq -c | sort -rn | head -40; grep -m8 -A3 "error:" "$ROOT/ninja.log"; exit 1; }

# the driver's own defines, as meson passed them to one of its files
DEFS=()
while IFS= read -r d; do DEFS+=("$d"); done < <(python3 - "$BUILD/compile_commands.json" "$SCREEN" <<'PY'
import json, shlex, sys
for e in json.load(open(sys.argv[1])):
    if e["file"].endswith(sys.argv[2]):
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
CARD=(ac_windfall_drm "$FIXUP" mac_stubs)
RENDERER=(-DGALLIUM_RADEONSI -DWINDFALL_MIRROR=1)
if [ -n "$ZINK" ]; then # NVK reaches the kernel module itself (nvkmd_windfall.c)
    CARD=("$FIXUP" mac_stubs ${INTEL:+xe_windfall_drm})
    RENDERER=(-DWINDFALL_ZINK -DWINDFALL_NVK -DPIPE_MAX_SAMPLERS=128)
    # the driver's tables name every Vulkan function there is, as weak symbols: those that nobody has must become null
    TBDS+=("-Wl,-undefined,dynamic_lookup")
fi
for f in "${CARD[@]}"; do
    "$CC" ${FLAGS[@]+"${FLAGS[@]}"} -DHAVE_TSERVER "${DEFS[@]}" "${INC[@]}" -O2 -g -std=gnu11 -Wall -Wno-unused-parameter \
        -c "$HERE/$f.c" -o "$ROOT/obj/$(basename "$f").o"
done
CARD=("${CARD[@]##*/}")
CARD=("${CARD[@]/%/.o}")
CARD=("${CARD[@]/#/$ROOT/obj/}")
if [ -z "$ZINK" ]; then
    "$CC" ${FLAGS[@]+"${FLAGS[@]}"} -DHAVE_TSERVER "${DEFS[@]}" "${INC[@]}" -O2 -g -std=gnu11 -Wall -Wno-unused-parameter \
        -c "$HERE/test/si_probe.c" -o "$ROOT/obj/si_probe.o"
    "$CXX" ${FLAGS[@]+"${FLAGS[@]}"} "$ROOT/obj/si_probe.o" "${CARD[@]}" "${LIBS[@]}" "${TBDS[@]}" -o "$ROOT/si_probe"
    ls -l "$ROOT/si_probe"
fi
if [ "$mode" = linux ]; then
    "$HERE/test/fake_card.sh" "$ROOT/si_probe"
    exit 0
fi
[ -n "${WINDFALL_AIR:-}" ] || exit 0

# The desktop renderer: Malum's malum_gpud (renderer/metal/rwa) on radeonsi. TARGET_ALTRA selects its Gallium
# renderer (not Malum's V3D one), also with NVIDIA; it runs on any host Windfall's kernel module serves.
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
    "$CC" ${FLAGS[@]+"${FLAGS[@]}"} -DHAVE_TSERVER "${DEFS[@]}" -DTARGET_ALTRA=1 "${RENDERER[@]}" "${RINC[@]}" -I"$MESA/src/mesa" -O2 -g \
        -std=gnu11 -w -fno-math-errno -fno-trapping-math -c "$f" -o "$ROOT/obj/$(basename "$f" .c).o"
done
# Mesa's tessellator, which libgallium has only with LLVM
for f in tessellator p_tessellator; do
    "$CXX" ${FLAGS[@]+"${FLAGS[@]}"} "${DEFS[@]}" "${RINC[@]}" -O2 -g -std=gnu++17 -w -fno-exceptions -fno-rtti \
        -c "$MESA/src/gallium/auxiliary/tessellator/$f.cpp" -o "$ROOT/obj/$f.o"
done
case "$mode" in mac) TBDS+=(-framework IOSurface) ;; zig) TBDS+=("$HERE/IOSurface.tbd") ;; esac
"$CXX" ${FLAGS[@]+"${FLAGS[@]}"} "$ROOT/obj/"{malum_gpud,malum_appd,air_metal,sw_stubs,etc2,tessellator,p_tessellator}.o "${CARD[@]}" \
    "$ROOT/obj/$(basename "$STITCH" .c).o" "${LIBS[@]}" ${LLVM_LINK[@]+"${LLVM_LINK[@]}"} "${TBDS[@]}" -o "$ROOT/malum_gpud"
if [ -n "$ZINK" ]; then # whatever else is missing would end the program where it is first called
    missing="$(python3 "$HERE/undefined.py" "$ROOT/malum_gpud")"
    [ -z "$missing" ] || { echo "malum_gpud lacks $missing" >&2; exit 1; }
fi
if [ -n "${WINDFALL_TESTS:-}" ]; then # renderer/test/test_app_pictures.sh runs it, and it can run on a card
    "$CC" ${FLAGS[@]+"${FLAGS[@]}"} -O2 -std=gnu11 -Wall -I"$MESA/src/compiler/air" -c "$PROJECT/renderer/test/test_pictures.c" -o "$ROOT/obj/test_pictures.o"
    "$CXX" ${FLAGS[@]+"${FLAGS[@]}"} "$ROOT/obj/"{test_pictures,air_metal,sw_stubs,etc2,tessellator,p_tessellator}.o "${CARD[@]}" \
        "$ROOT/obj/$(basename "$STITCH" .c).o" "${LIBS[@]}" ${LLVM_LINK[@]+"${LLVM_LINK[@]}"} "${TBDS[@]}" -o "$ROOT/test_pictures"
fi
# rec_replay: plays a MALUM_GPU_RECORD recording into a renderer (MALUM_GPU_FIFO), to test it without WindowServer
"$CC" ${FLAGS[@]+"${FLAGS[@]}"} -O2 -std=gnu11 -Wall -c "$HERE/test/rec_replay.c" -o "$ROOT/obj/rec_replay.o"
"$CC" ${FLAGS[@]+"${FLAGS[@]}"} "$ROOT/obj/rec_replay.o" -o "$ROOT/rec_replay"
ls -l "$ROOT/malum_gpud" "$ROOT/rec_replay"
if [ "$mode" = mac ] && otool -L "$ROOT/malum_gpud" | grep -E '/opt/homebrew|/usr/local/(opt|Cellar)'; then
    echo "malum_gpud links Homebrew libraries the Pi doesn't have" >&2; rm -f "$ROOT/malum_gpud"; exit 1
fi

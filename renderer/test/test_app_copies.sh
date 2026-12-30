#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# An app's renderer that keeps copies of the app's memory, as on the graphics card, against one that uses it in place:
# builds both on llvmpipe for Linux in WORKDIR (Malum's Mesa and patches; a few minutes the first time) and runs
# test_app_copies with a few seeds, after test_app_streams, which counts the buffers that draws leave behind, and
# test_app_reflection, and before test_app_rays: rays against a search of every triangle, both ways too.
# Needs clang, meson, ninja, bison, flex, mako and LLVM 21 (LLVM_CONFIG).
# Usage: LLVM_CONFIG=llvm-config-21 renderer/test/test_app_copies.sh WORKDIR [SEED...]
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
wf="$(cd "$here/../.." && pwd)"
LLVM_CONFIG="$(command -v "${LLVM_CONFIG:-llvm-config}")"
mkdir -p "${1:?usage: $0 WORKDIR [SEED...]}"
cd "$1"
shift
mesa=a2ca0acb9f3a830e9fb5d7063d753c3e8b71a8d1 air=14c2b4894156ecd74c9a6cb4854db53e2a293688 # as in altra-gpu/build.sh
patches=("$wf"/radeonsi/{mesa,air,air-textures,air-index,air-linked-args,air-compare,air-levels,air-depth,air-swizzle,air-copies,air-results,air-aspects,air-provoking,air-clip,air-functions,air-constants,air-raster-order,air-bicubic,air-texture-buffers,air-tiles,air-thread-order,air-tensors,air-streams,air-rays,air-reflection,air-features,air-antialiasing,air-imageblocks,air-tessellation,air-commands,air-mesh,air-layers,air-handles,air-numbers,air-tables,air-corners,air-slots,air-games,air-grids,air-conformance,air-apps,air-set-arrays,air-matrices,air-srgb,air-extent,air-getbytes,air-exact,air-indexes,air-local-buffers,air-edges}.patch)
sum="$({ echo "$mesa $air"; cat "$wf/mesa/patches/loop-entries.patch" "${patches[@]}"; } | sha256sum)"
if [ "$(cat mesa/.sum 2>/dev/null)" != "$sum" ]; then
    rm -rf mesa build
    mkdir -p mesa
    [ -f "mesa-$mesa.tar.gz" ] || { # GitLab limits how often: kept, and fetched with git when it refuses
        curl -fsSL --retry 2 --retry-delay 10 -o mesa.tmp "https://gitlab.freedesktop.org/mesa/mesa/-/archive/$mesa/mesa-$mesa.tar.gz" || {
            rm -rf mesa.git
            git init -q --bare mesa.git
            git -C mesa.git fetch -q --depth 1 https://gitlab.freedesktop.org/mesa/mesa.git "$mesa"
            git -C mesa.git archive --format=tar.gz --prefix="mesa-$mesa/" -o "$PWD/mesa.tmp" "$mesa"
            rm -rf mesa.git
        }
        mv mesa.tmp "mesa-$mesa.tar.gz"
    }
    tar xzf "mesa-$mesa.tar.gz" -C mesa --strip-components 1
    (cd mesa && GIT_CEILING_DIRECTORIES="$(dirname "$PWD")" git apply "${patches[0]}")
    mkdir -p mesa/src/compiler/air
    for f in air2nir.c air_bitcode.c air_bitcode.h air_intrinsics.c air_layout.c air_metal.c air_metal.h air_metallib.c \
             air_module.c air_module.h air_print.c air_private.h air_to_nir.c meson.build nir_air.h; do
        [ -f "air-$air/$f" ] || { # kept too: the server answers bursts from CI with 503
            mkdir -p "air-$air"
            curl -fsSL --retry 6 --retry-delay 10 -o air.tmp "https://raw.githubusercontent.com/elkir0/darwintv/$air/tools/gpu/air/$f"
            mv air.tmp "air-$air/$f"
        }
        cp "air-$air/$f" "mesa/src/compiler/air/$f"
    done
    patch -s -d mesa -p1 < "$wf/mesa/patches/loop-entries.patch"
    for p in "${patches[@]:1}"; do patch -s -d mesa/src/compiler/air -p1 < "$p"; done
    echo "$sum" > mesa/.sum
fi
# From air-draws.patch, which needs those for the cards: a field that is only a hint, and that this front end leaves alone
grep -q fragment_same mesa/src/compiler/air/air_metal.h ||
    perl -0pi -e 's/^\tunsigned primitive;/\tint fragment_same;\n$&/m or die "air_metal.h: no primitive\n"' mesa/src/compiler/air/air_metal.h
printf "[binaries]\nllvm-config = '%s'\nc = 'clang'\ncpp = 'clang++'\n" "$LLVM_CONFIG" > native.ini
[ -f build/build.ninja ] || meson setup build mesa --native-file native.ini -Dbuildtype=release \
    -Dgallium-drivers=llvmpipe,softpipe -Dvulkan-drivers= -Dplatforms= -Dglx=disabled -Degl=disabled -Dgbm=disabled \
    -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Dllvm=enabled -Dshared-llvm=enabled -Dvideo-codecs= -Dzstd=disabled \
    -Dvalgrind=disabled -Dlibunwind=disabled > setup.log
libs=(src/compiler/air/libair.a src/gallium/drivers/{llvmpipe/libllvmpipe,softpipe/libsoftpipe}.a
      src/gallium/auxiliary/libgallium.a src/gallium/winsys/sw/null/libws_null.a src/compiler/{nir/libnir,libcompiler}.a
      src/util/{libmesa_util,libmesa_util_simd,blake3/libblake3,libxmlconfig}.a src/c11/impl/libmesa_util_c11.a)
ninja -C build "${libs[@]}" src/compiler/air/air2nir > build.log || { grep -m20 -E 'error|FAILED' build.log; exit 1; }
defs="$(ninja -C build -t commands src/gallium/drivers/llvmpipe/libllvmpipe.a | awk '/lp_screen.c.o/ && !n++' |
        grep -oE "'-D[^']*'|-D[^ ']+" | grep -v PACKAGE_VERSION | sort -u | tr '\n' ' ')"
inc="-I$wf/renderer/metal/rwa -I$wf/renderer/metal -I$wf/compiler -Imesa/src/compiler/air -I$("$LLVM_CONFIG" --includedir)"
for d in include src src/gallium/{include,auxiliary,winsys/sw,winsys,drivers} src/compiler src/compiler/nir; do inc+=" -Imesa/$d"; done
for d in src src/util src/compiler src/compiler/nir src/gallium/auxiliary; do inc+=" -Ibuild/$d"; done
# LLVM 21's own register allocator breaks the ray query's code for some processors (AMD Zen 3 to 5): it never ends
cat > main.c <<'C'
int malum_appd(int, char **);
void LLVMParseCommandLineOptions(int, const char *const *, const char *);
int main(int c, char **v) {
    LLVMParseCommandLineOptions(2, (const char *[]){v[0], "-regalloc=basic"}, 0);
    return malum_appd(c, v);
}
C
# From patches after the one for Nvidia's drivers. On the CPU rwa_dispatch_from would say 0 too, a shader may reach any buffer, and the others do nothing
for f in main.c mesa/src/compiler/air/air_metal.c "$wf/renderer/metal/rwa/malum_appd.c" "$wf/compiler/air_stitch.c" "$here/test_app_streams.c" "$here/test_app_reflection.c"; do
    eval "clang $defs -DWINDFALL_DIRECT_H='\"$here/app_direct.h\"' -DWINDFALL_FRAMES_H='<stdint.h>' -DTARGET_ALTRA=1 '-Drwa_dispatch_from(kernel, buffer, at)=0' '-Drwa_same_pass(device)=(void)0' '-Drwa_targets_done(device)=(void)0' '-Drwa_threaded(on)=(void)0' '-Drwa_clock_mark(device, i)=(void)0' '-Drwa_clock_read(device, i)=(uint64_t)0' '-Drwa_sent_bytes()=(uint64_t)0' -Drwa_buffer_in_changed=rwa_buffer_in_part '-Drwa_draw_from(render, buffer, at)=0' '-Drwa_compute_reaches(kernel)=1' '-Drwa_render_reaches(render, fragment)=1' '-Drwa_compute_copies_bytes(kernel)=0' '-Drwa_picture_create(device)=NULL' '-Drwa_picture_begin(picture, texture)=-1' '-Drwa_picture_wait(picture, bytes, stride, why, size)=-1' '-Drwa_picture_end(picture)=(void)0' -DGALLIUM_LLVMPIPE -DGALLIUM_SOFTPIPE $inc -O2 -g -std=gnu11 -w -c '$f' -o '$(basename "$f" .c).o'"
done
llvm="$("$LLVM_CONFIG" --libdir)"
# Mesa uses libdrm where it is installed
link() {
    # shellcheck disable=SC2046
    clang++ "$@" -Wl,--start-group "${libs[@]/#/build/}" -Wl,--end-group -L"$llvm" \
        $("$LLVM_CONFIG" --libs) -Wl,-rpath,"$llvm" $(pkg-config --libs libdrm 2>/dev/null) -lz -lexpat -ldl -lm -lpthread
}
link main.o air_metal.o malum_appd.o air_stitch.o -o gpud
link test_app_streams.o -o test_app_streams
link test_app_reflection.o air_metal.o -o test_app_reflection
# the shaders: a module each, from the parts of app_copies.ll
for n in add corner plain member answers detail texel stencil staged shade tint ordered cubic row tile alias product fetch gaps samples cells patch band encode herd leaf spread handles numbers chosen twice less turns slots far chain kept laps moved high copy calls halves narrow narrower fade fades trade deep punned faces unordered pick place again pairs arrays wide matrices walk exact left fetched marked pixels; do
    { sed '/^;;;/,$d' "$here/app_copies.ll"; sed -n "/^;;; $n\$/,/^;;; /p" "$here/app_copies.ll" | grep -v '^;;;'; } |
        if [ "$n" = answers ]; then sed 's/-i32:32:32//'; else cat; fi | # as LLVM's own tools write the layout
        "$("$LLVM_CONFIG" --bindir)/llvm-as" -o "$n.air"
done
# as the OpenGL layer's shaders are: the metadata names no address space
{ sed '/^;;;/,$d' "$here/app_copies.ll"; sed -n '/^;;; corner$/,/^;;; /p' "$here/app_copies.ll" | grep -v '^;;;'; } |
    sed 's/!"air.address_space", i32 [0-9], //' | "$("$LLVM_CONFIG" --bindir)/llvm-as" -o bare.air
for n in vertex fragment kernel; do
    sed -n "/^;;; $n\$/,/^;;; /p" "$here/app_reflection.ll" | grep -v '^;;;' | "$("$LLVM_CONFIG" --bindir)/llvm-as" -o "refl_$n.air"
done
clang -Wall -Wextra -O1 -I"$wf/renderer/metal" "$here/test_app_copies.c" -o test_app_copies -lm
# the ray shaders are one module from Apple's compiler: a copy for each function, in which only that one is an entry point
for n in closest settings query scene sky ground; do
    awk -v "fn=@$n," 'NR == FNR { if ($0 ~ "= !\\{ptr " fn) node = $1; next }
        /^!air\.(kernel|vertex|fragment) = / { if (index($0, node ",") || index($0, node "}")) print $1 " = !{" node "}"; next } { print }' \
        "$here/app_rays.ll" "$here/app_rays.ll" | "$("$LLVM_CONFIG" --bindir)/llvm-as" -o "$n.air"
done
for n in even ball judged; do
    { sed '/^;;;/,$d' "$here/app_tables.ll"; sed -n "/^;;; $n\$/,/^;;; /p" "$here/app_tables.ll" | grep -v '^;;;'; } |
        "$("$LLVM_CONFIG" --bindir)/llvm-as" -o "$n.air"
done
clang -Wall -Wextra -O2 -I"$wf/renderer/metal" "$here/test_app_rays.c" -lm -o test_app_rays
[ $# -gt 0 ] || set -- 1 2 3 4 5 6 7 8
rc=0
RWA_SOFTWARE=1 ./test_app_streams . || rc=1
# as Apple's Metal describes them, but for the vertex buffers, which the plug-in adds ("argument 0")
if diff <(sed -n '/^== extra 1/,$p' "$here/app_reflection.txt" | grep -v '^==\|^options\|^encoder\|^described\|argument 0 ') \
        <(./test_app_reflection vertex=refl_vertex.air fragment=refl_fragment.air kernel=refl_kernel.air); then
    echo "the arguments of functions, as Apple's Metal says them: PASS"
else rc=1; fi
# the same place by two functions, one with another use for a product in it. Read, not drawn: LLVM rounds both alike anyway
depth() { build/src/compiler/air/air2nir "$1.air" 2>&1 | grep -c 'ffma .*exact'; }
if [ "$(depth place)" = 1 ] && [ "$(depth again)" = 1 ]; then echo "a vertex's place is rounded alike in two functions: PASS"
else echo "a vertex's place is rounded differently in two functions: FAIL"; rc=1; fi
# two elements of each matrix (128 + 128 + 16 bytes, then 240 to align), and all 64 only where a pointer walks along them (1024)
bytes="$(build/src/compiler/air/air2nir matrices.air 2>&1 | sed -n 's/^scratch: //p')"
if [ "${bytes:-0}" -gt 0 ] && [ "$bytes" -le 1536 ]; then echo "a thread's matrices take $bytes bytes: PASS"
else echo "a thread's matrices take ${bytes:-unknown} bytes: FAIL"; rc=1; fi
for seed in "$@"; do ./test_app_copies ./gpud . "$seed" 150 > run.log 2>&1 && grep '^seed' run.log || { rc=1; cat run.log; }; done
for seed in "$@"; do ./test_app_rays ./gpud . "$seed" 4 > run.log 2>&1 && grep '^seed' run.log || { rc=1; cat run.log; }; done
exit $rc

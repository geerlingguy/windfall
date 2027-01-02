#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# The renderer on Mesa's drivers for Nvidia and Intel cards, on Linux: Zink on NVK or anv, and nvc0. Builds malum_appd with both in WORKDIR
# (Mesa 26.3.3 with radeonsi's patches; about ten minutes the first time) and runs each kind of command of test_app_copies.
# Needs clang, meson, ninja, bison, flex, mako, glslang, libdrm, LLVM 19 or later (LLVM_CONFIG), and for NVK Rust, bindgen,
# cbindgen, libclc and SPIRV-LLVM-Translator.
# Usage: LLVM_CONFIG=llvm-config-19 renderer/test/test_nvidia.sh WORKDIR [cpu|zink|nvc0|windfall|anv|intel] [/dev/dri/renderD128]
#   cpu   Zink on lavapipe, Mesa's Vulkan driver for the CPU: no card needed (the default)
#   zink  Zink on NVK, on the card that nouveau has
#   nvc0  Mesa's older driver, on the same card
#   windfall  Zink on NVK on Windfall instead of nouveau (nvidia_kernel.c): on the card if WINDFALL_NVIDIA_CARD is set, see
#         nvidia/test-linux.sh. Otherwise nothing is drawn, and this only checks the addresses that the driver uses
#   anv   Zink on anv, on the Intel card that xe has. Its own WORKDIR
#   intel  the same on Windfall instead of xe (intel_kernel.c): on the card if WINDFALL_INTEL_CARD is set, see lend in
#         intel/test-linux.sh. Otherwise as with windfall
# Shaders with more than 128 textures or 32 images ("slots") are refused so far.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
wf="$(cd "$here/../.." && pwd)"
LLVM_CONFIG="$(command -v "${LLVM_CONFIG:-llvm-config}")"
CC=${CC:-clang} CXX=${CXX:-clang++}
mkdir -p "${1:?usage: $0 WORKDIR [cpu|zink|nvc0|windfall|anv|intel] [NODE]}"
cd "$1"
work="$PWD" gpud=./gpud on="${2:-cpu}" node="${3:-/dev/dri/renderD128}"
# Mesa's parts for the card, and what tells the sources about it
gallium=,nouveau driver=nouveau option=-DWINDFALL_NVC0 flags="'-DPIPE_MAX_SAMPLERS=128'"
case "$on" in anv | intel) gallium='' driver=intel option='' flags+=",'-DWINDFALL_XE'" ;; esac
WINDFALL_AIR=1 WINDFALL_RADEONSI_BUILD="$work" "$wf/radeonsi/build.sh" source
printf "[binaries]\nllvm-config = '%s'\nc = '$CC'\ncpp = '$CXX'\n[built-in options]\nc_args = [%s]\ncpp_args = [%s]\n" "$LLVM_CONFIG" "$flags" "$flags" > native.ini
[ -f mesa-build/build.ninja ] || meson setup mesa-build mesa --native-file native.ini -Dbuildtype=release \
    -Dgallium-drivers="zink,llvmpipe,softpipe$gallium" -Dvulkan-drivers="swrast,$driver" -Dplatforms= -Dglx=disabled \
    -Degl=disabled -Dgbm=disabled -Dopengl=true -Dgles1=disabled -Dgles2=disabled -Dllvm=enabled -Dshared-llvm=enabled \
    -Dvideo-codecs= -Dzstd=disabled -Dvalgrind=disabled -Dlibunwind=disabled > setup.log || { tail -20 setup.log; exit 1; }
libs=(src/compiler/air/libair.a src/gallium/drivers/{llvmpipe/libllvmpipe,softpipe/libsoftpipe,zink/libzink}.a
      src/gallium/winsys/sw/null/libws_null.a src/gallium/auxiliary/libgalliumvl.a)
vulkan=(src/gallium/targets/lavapipe/libvulkan_lvp.so)
if [ "$driver" = intel ]; then
    vulkan+=(src/intel/vulkan/libvulkan_intel.so)
else
    vulkan+=(src/nouveau/vulkan/libvulkan_nouveau.so)
    libs+=(src/gallium/drivers/nouveau/{libnouveau,codegen/libnouveau_codegen}.a src/gallium/winsys/nouveau/drm/libnouveauwinsys.a)
fi
ninja -C mesa-build "${libs[@]}" "${vulkan[@]}" > build.log || { grep -m20 -E 'error|FAILED' build.log; exit 1; }
defs="$(ninja -C mesa-build -t commands src/gallium/drivers/llvmpipe/libllvmpipe.a | awk '/lp_screen.c.o/ && !n++' |
        grep -oE "'-D[^']*'|-D[^ ']+" | grep -v PACKAGE_VERSION | sort -u | tr '\n' ' ')"
inc="-I$wf/renderer/metal/rwa -I$wf/renderer/metal -I$wf/compiler -Imesa/src/compiler/air -I$("$LLVM_CONFIG" --includedir)"
for d in include src src/gallium/{include,auxiliary,winsys/sw,winsys,drivers} src/compiler src/compiler/nir; do inc+=" -Imesa/$d"; done
for d in src src/util src/compiler src/compiler/nir src/gallium/auxiliary; do inc+=" -Imesa-build/$d"; done
cat > main.c <<'C'
int malum_appd(int, char **);
int main(int c, char **v) { return malum_appd(c, v); }
C
for f in main.c mesa/src/compiler/air/air_metal.c "$wf/renderer/metal/rwa/malum_appd.c" "$wf/compiler/air_stitch.c" "$wf/renderer/etc2.c"; do
    eval "$CC $defs -DWINDFALL_DIRECT_H='\"$here/app_direct.h\"' -DWINDFALL_FRAMES_H='<stdint.h>' -DTARGET_ALTRA=1 -DGALLIUM_LLVMPIPE -DGALLIUM_SOFTPIPE \
        -DWINDFALL_ZINK $option $inc -Imesa/src/mesa -O2 -g -std=gnu11 -w -c '$f' -o '$(basename "$f" .c).o'"
done
# what those libraries need of Mesa's own
mapfile -t rest < <(cd mesa-build && find src/gallium/auxiliary src/compiler src/util src/c11 src/vulkan/util src/loader "src/$driver" -name '*.a' |
                    grep -v 'test\|glsl\|libvtn\|nouveau/vulkan\|nouveau/compiler\|intel/')
# shellcheck disable=SC2046
"$CXX" main.o air_metal.o malum_appd.o air_stitch.o etc2.o -Wl,--start-group "${libs[@]/#/mesa-build/}" "${rest[@]/#/mesa-build/}" \
    -Wl,--end-group $("$LLVM_CONFIG" --ldflags --libs) -Wl,-rpath,"$("$LLVM_CONFIG" --libdir)" -ldrm -lz -lexpat -ldl -lm -lpthread -o gpud
# the shaders, a module each, as test_app_copies.sh makes them
part() { sed '/^;;;/,$d' "$here/app_copies.ll"; sed -n "/^;;; $1\$/,/^;;; /p" "$here/app_copies.ll" | grep -v '^;;;'; }
as="$("$LLVM_CONFIG" --bindir)/llvm-as"
sed -n 's/^;;; //p' "$here/app_copies.ll" | while read -r n; do
    part "$n" | if [ "$n" = answers ]; then sed 's/-i32:32:32//'; else cat; fi | "$as" -o "$n.air"
done
part corner | sed 's/!"air.address_space", i32 [0-9], //' | "$as" -o bare.air
"$CC" -Wall -Wextra -O1 -I"$wf/renderer/metal" "$here/test_app_copies.c" -o test_app_copies -lm
icd() { printf '{"file_format_version": "1.0.0", "ICD": {"library_path": "%s", "api_version": "1.4.0"}}\n' "$work/mesa-build/$1" > icd.json; }
export VK_ICD_FILENAMES="$work/icd.json" VK_DRIVER_FILES="$work/icd.json"
case "$on" in
cpu) icd "${vulkan[0]}"; export RWA_ZINK=any LIBGL_ALWAYS_SOFTWARE=1 ;;
zink) icd "${vulkan[1]}"; export RWA_ZINK="$node" ;;
nvc0) export RWA_NVC0="$node" ;;
windfall)
    icd "${vulkan[1]}"; export RWA_ZINK=any
    "$CC" -shared -fPIC -O2 -Wall -Wextra -I"$wf/include" "$here/nvidia_kernel.c" -o nvidia_kernel.so
    printf '#!/bin/sh\nLD_PRELOAD="%s" exec "%s" "$@"\n' "$work/nvidia_kernel.so" "$work/gpud" > gpud-windfall
    chmod +x gpud-windfall; gpud=./gpud-windfall ;;
anv) icd "${vulkan[1]}"; export RWA_ZINK="$node" ;;
intel)
    icd "${vulkan[1]}"; export RWA_ZINK=any
    "$CC" -shared -fPIC -O1 -g -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -D_GNU_SOURCE -DHAVE_PTHREAD -DHAVE_STRUCT_TIMESPEC \
        -DHAVE_ENDIAN_H -I"$wf/include" -Imesa/include -Imesa/src -Imesa-build/src -I/usr/include/libdrm "$here/intel_kernel.c" "$wf/radeonsi/xe_windfall_drm.c" \
        mesa-build/src/util/libmesa_util.a mesa-build/src/c11/impl/libmesa_util_c11.a -lz -lexpat -lm -lpthread -ldl -o intel_kernel.so
    printf '#!/bin/sh\nLD_PRELOAD="%s" exec "%s" "$@"\n' "$work/intel_kernel.so" "$work/gpud" > gpud-windfall
    chmod +x gpud-windfall; gpud=./gpud-windfall ;;
*) echo "cpu, zink, nvc0, windfall, anv or intel, not $on" >&2; exit 2 ;;
esac
./test_app_copies "$gpud" . 1 parts > parts.log 2>&1 || true
if [ "$on" = cpu ]; then # and stencil values bit by bit, as for the cards that can't write them
    WINDFALL_STENCIL_BITS=1 ./test_app_copies "$gpud" . 1 parts > bits.log 2>&1 || true
    grep -q '^marks: ok$' bits.log || { grep -B5 '^marks: ' bits.log; exit 1; }
fi
if [ "$on" = windfall ] && [ -z "${WINDFALL_NVIDIA_CARD:-}" ]; then
    if ! grep -q 'ready on zink.*NVK' parts.log || ! grep -q '^high: ' parts.log; then tail -5 parts.log; exit 1; fi
    if grep -m10 'NVIDIA KERNEL: [^n]' parts.log; then exit 1; fi # "no card" is all it should say
    # the same for a card in a dock, of whose memory the CPU reaches 256 MiB
    WINDFALL_NVIDIA_REACH=256 ./test_app_copies "$gpud" . 1 parts > dock.log 2>&1 || true
    if grep -m10 'NVIDIA KERNEL: [^n]' dock.log || ! grep -q '^high: ' dock.log || ! grep -q 'no CPU reaches' dock.log; then tail -5 dock.log; exit 1; fi
    # and for a Raspberry Pi 5, whose PCIe doesn't snoop the CPU's caches
    WINDFALL_NVIDIA_NO_SNOOP=1 ./test_app_copies "$gpud" . 1 parts > snoop.log 2>&1 || true
    if grep -m10 -e 'NVIDIA KERNEL: [^n]' -e 'a lasting map' snoop.log || ! grep -q '^high: ' snoop.log; then tail -5 snoop.log; exit 1; fi
    echo "NVK's commands and addresses are right as far as a card without shaders can tell"
    exit
fi
if [ "$on" = intel ] && [ -z "${WINDFALL_INTEL_CARD:-}" ]; then
    if ! grep -q 'ready on zink.*Intel' parts.log || ! grep -q '^high: ' parts.log || ! grep -q 'commands that draw' parts.log || ! grep -q 'commands that start' parts.log ||
        grep -m10 'INTEL KERNEL: [^n]' parts.log; then
        tail -5 parts.log; exit 1
    fi
    echo "anv's commands and page tables are right as far as a card without shaders can tell"
    exit
fi
grep -E ': (ok|WRONG)$' parts.log
bad="$(grep ': WRONG$' parts.log | grep -vc '^slots:' || true)"
echo "$(grep -c ': ok$' parts.log) kinds of command right, $bad wrong (parts.log)"
[ "$bad" = 0 ] && grep -q '^high: ' parts.log

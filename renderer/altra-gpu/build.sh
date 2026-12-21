#!/bin/bash
# SPDX-License-Identifier: MIT
# Build malum_gpud, the software GPU daemon, for macOS. Runs on arm64 Linux, without Apple's SDK.
# usage: build.sh WORKDIR [host|si|macsi]   host: build it for this Linux machine, to test with test/replay.py;
#   si: the same with Mesa's radeonsi as well, for an AMD GPU under Linux's amdgpu (RWA_RADEONSI=/dev/dri/renderD128)
#   macsi: for macOS with radeonsi over PectinPolarisAccelerator (ac_pectin_drm.c): malum_gpud.macsi, si_probe.mac, host_dma.mac, vram_peek.mac and rec_replay.mac
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
wf="$(cd "$here/../windfall" && pwd)" # radeonsi winsys, patches and tests, air_stitch and IOKit.tbd
metal=$here/../malum-metal
mkdir -p "$1"
W=$(cd "$1" && pwd)
mode=${2:-macos}

mesa_commit=a2ca0acb9f3a830e9fb5d7063d753c3e8b71a8d1
air_commit=14c2b4894156ecd74c9a6cb4854db53e2a293688
llvm=21.1.8
llvm_sha=4633a23617fa31a3ea51242586ea7fb1da7140e426bd62fc164261fe036aa142
libdrm_tag="libdrm-2.4.133"
libdrm_commit=cb4669afe87470752643f46c81bddb45b0db48e4
zig=ziglang-0.17.1-py3-none-manylinux_2_17_aarch64.manylinux2014_aarch64.musllinux_1_1_aarch64.whl
zig_sha=b7c5f02fccd40f89b999ee16a1f5ddced56e6182370f8affe494bcf8a28cf07e

libs="src/compiler/air/libair.a src/gallium/drivers/llvmpipe/libllvmpipe.a src/gallium/drivers/softpipe/libsoftpipe.a
src/gallium/auxiliary/libgallium.a src/gallium/winsys/sw/null/libws_null.a src/compiler/nir/libnir.a
src/compiler/libcompiler.a src/util/libmesa_util.a src/util/libmesa_util_simd.a src/util/blake3/libblake3.a
src/c11/impl/libmesa_util_c11.a src/util/libxmlconfig.a"
options="-Dbuildtype=release -Dgallium-drivers=llvmpipe,softpipe -Dvulkan-drivers= -Dplatforms= -Dglx=disabled
-Degl=disabled -Dgbm=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Dllvm=enabled -Ddraw-use-llvm=true
-Dvideo-codecs= -Dzstd=disabled -Dzlib=enabled -Dshader-cache=enabled -Dvalgrind=disabled -Dlibunwind=disabled"

cd "$W"
# fetch_air DIR: DarwinTV's AIR front end into DIR, with air.patch, air-textures.patch and air-submit.patch applied
fetch_air() {
  mkdir -p "$1"
  for f in air2nir.c air_bitcode.c air_bitcode.h air_intrinsics.c air_layout.c air_metal.c air_metal.h air_metallib.c \
           air_module.c air_module.h air_print.c air_private.h air_to_nir.c meson.build nir_air.h; do
    curl -fsS -o "$1/$f" "https://raw.githubusercontent.com/elkir0/darwintv/$air_commit/tools/gpu/air/$f"
  done
  (cd "$1" && patch -s -p1 < "$wf/radeonsi/air.patch" && patch -s -p1 < "$wf/radeonsi/air-textures.patch" &&
    patch -s -p1 < "$wf/radeonsi/air-submit.patch")
  cat "$wf"/radeonsi/air{,-textures}.patch | sha256sum > "$1/.air.patch.sha"
}
if [ ! -d mesa ]; then
  git clone -q --filter=blob:none --no-checkout https://gitlab.freedesktop.org/mesa/mesa.git mesa.new
  git -C mesa.new checkout -q $mesa_commit
  git -C mesa.new apply "$wf/radeonsi/mesa.patch"
  fetch_air mesa.new/src/compiler/air
  mv mesa.new mesa
elif ! cat "$wf"/radeonsi/air{,-textures}.patch | sha256sum | cmp -s - mesa/src/compiler/air/.air.patch.sha; then
  # A patch changed (or this tree predates the check): the front end again, from its pristine files
  rm -rf mesa/src/compiler/air.new && fetch_air mesa/src/compiler/air.new
  rm -rf mesa/src/compiler/air && mv mesa/src/compiler/air.new mesa/src/compiler/air
fi

includes="-I$metal/rwa -I$metal -I$wf/compiler -Imesa/src/compiler/air"
for d in include src src/gallium/include src/gallium/auxiliary src/gallium/winsys/sw src/gallium/winsys \
         src/gallium/drivers src/compiler src/compiler/nir; do includes+=" -Imesa/$d"; done

# compile BUILD CC OUT SOURCE...: the daemon's own files, with the defines Mesa was built with
compile() {
  local b=$1 cc=$2 out=$3 defs f; shift 3
  defs=$(ninja -C "$b" -t commands src/gallium/drivers/llvmpipe/libllvmpipe.a | awk '/lp_screen.c.o/ && !n++' |
         grep -oE "'-D[^']*'|-D[^ ']+" | grep -v PACKAGE_VERSION | sort -u | tr '\n' ' ')
  for f in "$@"; do
    eval "$cc $defs -DTARGET_ALTRA=1 -DGALLIUM_LLVMPIPE -DGALLIUM_SOFTPIPE $extra_defs $includes -I$b/src -I$b/src/util \
      -I$b/src/compiler -I$b/src/compiler/nir -I$b/src/gallium/auxiliary -O2 -g -std=gnu11 -w -fno-math-errno \
      -fno-trapping-math -fno-sanitize=all $llvm_headers -c '$f' -o '$out/$(basename "$f" .c).o'"
  done
}

extra_defs=
si_libs=" src/gallium/drivers/radeonsi/libradeonsi.a src/gallium/winsys/amdgpu/drm/libamdgpuwinsys.a
src/gallium/winsys/radeon/drm/libradeonwinsys.a src/amd/compiler/libaco.a src/amd/common/libamd_common.a
src/amd/addrlib/libaddrlib.a src/gallium/auxiliary/libgalliumvl.a src/amd/vpelib/liblibvpe.a.a src/amd/gmlib/liblibgm.a.a
src/amd/lanczoslib/libliblanczos.a.a src/util/libparson.a"
for g in 6 7 8 9 10 103 11 115 117 12 13; do si_libs+=" src/gallium/drivers/radeonsi/libradeonsi_gfx$g.a"; done
if [ "$mode" = si ] || [ "$mode" = macsi ]; then
  # Mesa needs a newer libdrm than Ubuntu's; built here, linked by rpath (macsi uses only its headers)
  if [ ! -f drm/lib/libdrm_amdgpu.so ]; then
    rm -rf libdrm; git clone -q --depth 1 -b "$libdrm_tag" https://gitlab.freedesktop.org/mesa/libdrm.git
    [ "$(git -C libdrm rev-parse HEAD)" = $libdrm_commit ]
    meson setup libdrm/b libdrm -Dprefix="$W/drm" -Dlibdir=lib -Damdgpu=enabled -Dradeon=disabled -Dintel=disabled \
      -Dnouveau=disabled -Dvmwgfx=disabled -Dfreedreno=disabled -Dvc4=disabled -Detnaviv=disabled -Dexynos=disabled \
      -Domap=disabled -Dtegra=disabled -Dcairo-tests=disabled -Dman-pages=disabled -Dvalgrind=disabled -Dtests=false \
      > drm-setup.log
    ninja -C libdrm/b install > drm-build.log
  fi
fi
if [ "$mode" = host ] || [ "$mode" = si ]; then
  b=host out=malum_gpud.linux link=
  if [ "$mode" = si ]; then
    b=hostsi out=malum_gpud.si extra_defs=-DGALLIUM_RADEONSI
    options=${options/-Dgallium-drivers=llvmpipe,softpipe/-Dgallium-drivers=llvmpipe,softpipe,radeonsi -Damd-options=}
    libs+=$si_libs
    link="-L$W/drm/lib -Wl,-rpath,$W/drm/lib -ldrm_amdgpu -ldrm -lelf"
    includes+=" -I$W/drm/include -I$W/drm/include/libdrm"
  fi
  # shellcheck disable=SC2086
  [ -f $b/build.ninja ] || PKG_CONFIG_PATH=$W/drm/lib/pkgconfig meson setup $b mesa $options > $b-setup.log
  # shellcheck disable=SC2086
  ninja -C $b $libs > $b-build.log || { grep -m20 -E "error|FAILED" $b-build.log; exit 1; }
  mkdir -p ${b}obj
  python3 "$here/test/linux_source.py" "$metal" ${b}obj
  includes="-I${b}obj $includes"
  llvm_headers=-I$(llvm-config-21 --includedir)
  compile $b clang ${b}obj mesa/src/compiler/air/air_metal.c ${b}obj/malum_gpud.c "$metal/rwa/malum_appd.c" \
    "$wf/compiler/air_stitch.c"
  # shellcheck disable=SC2046,SC2086
  clang++ -rdynamic ${b}obj/{malum_gpud,malum_appd,air_stitch,air_metal}.o -Wl,--start-group $(printf "$b/%s " $libs) \
    -Wl,--end-group $(llvm-config-21 --libs) $link -lz -lexpat -ldl -lm -lpthread -o $out
  ls -l $out
  [ "$mode" = si ] || exit 0
  # si_probe.linux: tests radeonsi, and with AC_DRM_RECORD=FILE records amdgpu's replies for ac_pectin_drm.c
  si_defs=$(ninja -C $b -t commands src/gallium/drivers/radeonsi/libradeonsi.a | awk '/si_pipe.c.o/ && !n++' |
            grep -oE "'-D[^']*'|-D[^ ']+" | grep -v PACKAGE_VERSION | sort -u | tr '\n' ' ')
  eval "clang $si_defs -DSI_RECORD -Imesa/include -Imesa/src -Imesa/src/gallium/include -Imesa/src/gallium/auxiliary \
    -Imesa/src/gallium/drivers -Imesa/src/amd/common -Imesa/src/amd -Imesa/src/util -Imesa/include/drm-uapi -I$b/src \
    -I$b/src/util -I$b/src/amd/common -I$b/src/gallium/drivers/radeonsi -I$W/drm/include -I$W/drm/include/libdrm \
    -O1 -g -std=gnu11 -w -c '$wf/radeonsi/test/si_probe.c' -o ${b}obj/si_probe.o"
  wraps="-Wl,--wrap=ac_query_gpu_info"
  for f in query_info read_mm_registers query_hw_ip_count query_hw_ip_info query_firmware_version query_uq_fw_area_info \
    query_gpu_info query_heap_info query_sensor_info query_video_caps_info get_marketing_name query_sw_info \
    query_pci_bus_info query_has_vm_always_valid; do wraps+=" -Wl,--wrap=ac_drm_$f"; done
  # shellcheck disable=SC2046,SC2086
  clang++ ${b}obj/si_probe.o $wraps -Wl,--start-group $(printf "$b/%s " $libs) -Wl,--end-group \
    $(llvm-config-21 --libs) $link -lz -lexpat -ldl -lm -lpthread -o si_probe.linux
  ls -l si_probe.linux
  exit
fi

if [ ! -x zig/ziglang/zig ]; then
  curl -fL -sS -O "https://files.pythonhosted.org/packages/py3/z/ziglang/$zig"
  echo "$zig_sha  $zig" | sha256sum -c --quiet
  python3 -m zipfile -e "$zig" zig
  chmod +x zig/ziglang/zig
fi
mkdir -p bin pc zlib
for t in cc c++; do printf '#!/bin/sh\nexec %s/zig/ziglang/zig %s -target aarch64-macos.15.0 "$@"\n' "$W" $t > bin/mac-$t; done
for t in ar ranlib; do printf '#!/bin/sh\nexec %s/zig/ziglang/zig %s "$@"\n' "$W" $t > bin/mac-$t; done
# Mesa's shader cache needs zlib: macOS's own, with the host's headers
cp "$wf/radeonsi/libz.tbd" /usr/include/{zlib,zconf}.h zlib/
printf 'Name: zlib\nDescription: zlib\nVersion: 1.2.12\nCflags: -I%s/zlib\nLibs: -L%s/zlib -lz\n' "$W" "$W" > pc/zlib.pc
# stands in for the cross-built llvm-config, which can't run here
cat > bin/mac-llvm-config <<L
#!/bin/bash
for a in "\$@"; do case "\$a" in
  --version) echo $llvm;;
  --includedir) echo $W/llvm-project-$llvm.src/llvm/include;;
  --cppflags|--cflags|--cxxflags) echo "-I$W/llvm-project-$llvm.src/llvm/include -I$W/llvm/include -D__STDC_CONSTANT_MACROS -D__STDC_FORMAT_MACROS -D__STDC_LIMIT_MACROS";;
  --libdir) echo $W/llvm/lib;;
  --bindir) echo $W/bin;;
  --ldflags) echo "-L$W/llvm/lib";;
  --libs|--libnames|--libfiles) llvm-config-21 --link-static --libs aarch64 bitwriter bitreader engine mcjit mcdisassembler core executionengine scalaropts transformutils instcombine native passes asmparser ipo orcjit coroutines | tr '\n' ' ';;
  --system-libs) echo "-lm";;
  --has-rtti) echo YES;;
  --shared-mode) echo static;;
  --components) llvm-config-21 --components;;
  --targets-built) echo AArch64;;
  --build-mode) echo Release;;
  --assertion-mode) echo OFF;;
esac; done
L
chmod +x bin/*

if [ ! -f llvm/lib/libLLVMCore.a ]; then
  curl -fL -sS -o llvm.tar.xz "https://github.com/llvm/llvm-project/releases/download/llvmorg-$llvm/llvm-project-$llvm.src.tar.xz"
  echo "$llvm_sha  llvm.tar.xz" | sha256sum -c --quiet
  tar xf llvm.tar.xz "llvm-project-$llvm.src"/{llvm,cmake,third-party}
  cmake -G Ninja -S "llvm-project-$llvm.src/llvm" -B llvm -DCMAKE_BUILD_TYPE=Release -DCMAKE_SYSTEM_NAME=Darwin \
    -DCMAKE_SYSTEM_PROCESSOR=arm64 -DCMAKE_C_COMPILER="$W/bin/mac-cc" -DCMAKE_CXX_COMPILER="$W/bin/mac-c++" \
    -DCMAKE_ASM_COMPILER="$W/bin/mac-cc" -DCMAKE_AR="$W/bin/mac-ar" -DCMAKE_RANLIB="$W/bin/mac-ranlib" \
    -DCMAKE_OSX_SYSROOT= -DCMAKE_OSX_ARCHITECTURES= -DLLVM_TARGETS_TO_BUILD=AArch64 -DLLVM_TARGET_ARCH=AArch64 \
    -DLLVM_HOST_TRIPLE=arm64-apple-darwin24 -DLLVM_DEFAULT_TARGET_TRIPLE=arm64-apple-darwin24 \
    -DLLVM_TABLEGEN="$(command -v llvm-tblgen-21)" -DLLVM_ENABLE_ZLIB=OFF -DLLVM_ENABLE_ZSTD=OFF \
    -DLLVM_ENABLE_LIBXML2=OFF -DLLVM_ENABLE_LIBEDIT=OFF -DLLVM_ENABLE_LIBPFM=OFF -DLLVM_BUILD_TOOLS=OFF \
    -DLLVM_INCLUDE_TOOLS=OFF -DLLVM_INCLUDE_TESTS=OFF -DLLVM_INCLUDE_BENCHMARKS=OFF -DLLVM_INCLUDE_EXAMPLES=OFF \
    -DLLVM_INCLUDE_UTILS=OFF -DLLVM_INCLUDE_DOCS=OFF -DLLVM_ENABLE_RTTI=ON -DLLVM_ENABLE_BINDINGS=OFF > llvm-setup.log
  ninja -C llvm > llvm-build.log || { grep -m20 -E "error|FAILED" llvm-build.log; exit 1; }
fi

cat > cross.ini <<I
[binaries]
c = '$W/bin/mac-cc'
cpp = '$W/bin/mac-c++'
objc = '$W/bin/mac-cc'
objcpp = '$W/bin/mac-c++'
ar = '$W/bin/mac-ar'
ranlib = '$W/bin/mac-ranlib'
strip = 'llvm-strip-21'
llvm-config = '$W/bin/mac-llvm-config'
pkg-config = 'pkg-config'
[properties]
pkg_config_libdir = '$W/pc'
needs_exe_wrapper = true
[host_machine]
system = 'darwin'
subsystem = 'macos'
kernel = 'xnu'
cpu_family = 'aarch64'
cpu = 'arm64'
endian = 'little'
I
# shellcheck disable=SC2086
[ -f mac/build.ninja ] || PKG_CONFIG_LIBDIR=$W/pc meson setup mac mesa --cross-file cross.ini $options \
  -Dshared-llvm=disabled -Dexpat=disabled -Dxmlconfig=disabled > mac-setup.log
# shellcheck disable=SC2086
ninja -C mac $libs > mac-build.log || { grep -m20 -E "error|FAILED" mac-build.log; exit 1; }
mkdir -p macobj
llvm_headers="-I$W/llvm-project-$llvm.src/llvm/include -I$W/llvm/include"
compile mac bin/mac-cc macobj mesa/src/compiler/air/air_metal.c "$metal"/rwa/malum_{gpud,appd}.c "$wf/compiler/air_stitch.c"
# shellcheck disable=SC2046,SC2086
bin/mac-c++ macobj/{malum_gpud,malum_appd,air_stitch,air_metal}.o $(printf 'mac/%s ' $libs) llvm/lib/*.a -Lzlib -lz \
  "$wf/radeonsi/IOSurface.tbd" "$wf/radeonsi/CoreFoundation.tbd" -o malum_gpud
# llvmpipe names its shader cache after the binary's time: make that a function of what compiles shaders (Mesa,
# its patch, LLVM), so a rebuild of our own code keeps the cache; the shaders' own keys cover the IR we feed it.
touch -d "@$((0x$(cat "$wf/radeonsi/mesa.patch" <(echo "$mesa_commit $llvm") | sha256sum | cut -c1-7)))" malum_gpud
ls -l malum_gpud
[ "$mode" = macsi ] || exit 0

# radeonsi for macOS: its kernel interface is ac_pectin_drm.c, so libdrm and libelf are headers only (pc-macsi);
# HAVE_TSERVER makes addrlib's Apple build use its portable types instead of AMD's internal header.
mkdir -p pc-macsi elfinc macsiobj
cp /usr/include/libelf.h /usr/include/gelf.h /usr/include/elf.h elfinc/
cp pc/zlib.pc pc-macsi/
for n in libdrm libdrm_amdgpu; do
  printf 'Name: %s\nDescription: headers only\nVersion: 2.4.133\nCflags: -I%s -I%s\nLibs:\n' $n "$W/drm/include" \
    "$W/drm/include/libdrm" > pc-macsi/$n.pc
done
printf 'Name: libelf\nDescription: headers only\nVersion: 0.192\nCflags: -I%s\nLibs:\n' "$W/elfinc" > pc-macsi/libelf.pc
args="'-DHAVE_TSERVER', '-I$W/drm/include', '-I$W/drm/include/libdrm', '-I$W/mesa/src/util'"
printf "[built-in options]\nc_args = [%s]\ncpp_args = [%s]\n" "$args" "$args" > macsi.ini
sed "s|^pkg_config_libdir = .*|pkg_config_libdir = '$W/pc-macsi'|" cross.ini > cross-macsi.ini
libs+=$si_libs
options=${options/-Dgallium-drivers=llvmpipe,softpipe/-Dgallium-drivers=llvmpipe,softpipe,radeonsi -Damd-options=}
# shellcheck disable=SC2086
[ -f macsi/build.ninja ] || PKG_CONFIG_LIBDIR=$W/pc-macsi meson setup macsi mesa --cross-file cross-macsi.ini \
  --cross-file macsi.ini $options -Dshared-llvm=disabled -Dexpat=disabled -Dxmlconfig=disabled > macsi-setup.log
# shellcheck disable=SC2086
ninja -C macsi $libs > macsi-build.log || { grep -m20 -E "error|FAILED" macsi-build.log; exit 1; }
extra_defs=-DGALLIUM_RADEONSI
includes+=" -I$W/drm/include -I$W/drm/include/libdrm"
compile macsi bin/mac-cc macsiobj mesa/src/compiler/air/air_metal.c "$metal"/rwa/malum_{gpud,appd}.c \
  "$wf/compiler/air_stitch.c"
defs=$(ninja -C macsi -t commands src/gallium/drivers/radeonsi/libradeonsi.a | awk '/si_pipe.c.o/ && !n++' |
       grep -oE "'-D[^']*'|-D[^ ']+" | grep -v PACKAGE_VERSION | sort -u | tr '\n' ' ')
for f in "$wf/radeonsi/ac_pectin_drm.c" "$wf/radeonsi/vram_fixup.c" "$wf/radeonsi/mac_stubs.c" "$wf/radeonsi/test/si_probe.c"; do
  eval "bin/mac-cc $defs -Imesa/include -Imesa/src -Imesa/src/gallium/include -Imesa/src/gallium/auxiliary \
    -Imesa/src/gallium/drivers -Imesa/src/amd/common -Imesa/src/amd -Imesa/src/util -Imesa/include/drm-uapi \
    -Imacsi/src -Imacsi/src/util -Imacsi/src/amd/common -Imacsi/src/gallium/drivers/radeonsi -I$W/drm/include \
    -I$W/drm/include/libdrm -O2 -g -std=gnu11 -Wall -Wno-unused-parameter -c '$f' -o macsiobj/$(basename "$f" .c).o"
done
tbds=("$wf/radeonsi/libz.tbd" "$wf/radeonsi/IOSurface.tbd" "$wf/radeonsi/CoreFoundation.tbd" "$wf/amdgpu/IOKit.tbd")
# shellcheck disable=SC2046,SC2086
bin/mac-c++ macsiobj/{malum_gpud,malum_appd,air_stitch,air_metal,ac_pectin_drm,vram_fixup,mac_stubs}.o $(printf 'macsi/%s ' $libs) \
  llvm/lib/*.a "${tbds[@]}" -o malum_gpud.macsi
touch -r malum_gpud malum_gpud.macsi
# shellcheck disable=SC2046,SC2086
bin/mac-c++ macsiobj/{si_probe,ac_pectin_drm,vram_fixup,mac_stubs}.o $(printf 'macsi/%s ' $libs) llvm/lib/*.a "${tbds[@]}" \
  -o si_probe.mac
bin/mac-cc -O2 -std=gnu11 -Wall -c "$wf/radeonsi/test/host_dma.c" -o macsiobj/host_dma.o
bin/mac-c++ macsiobj/host_dma.o "$wf/amdgpu/IOKit.tbd" -o host_dma.mac
bin/mac-cc -O2 -std=gnu11 -Wall -c "$wf/radeonsi/test/vram_peek.c" -o macsiobj/vram_peek.o
bin/mac-c++ macsiobj/vram_peek.o "$wf/amdgpu/IOKit.tbd" -o vram_peek.mac
bin/mac-cc -O2 -std=gnu11 -Wall -c "$wf/radeonsi/test/rec_replay.c" -o macsiobj/rec_replay.o
bin/mac-c++ macsiobj/rec_replay.o -o rec_replay.mac
ls -l malum_gpud.macsi si_probe.mac host_dma.mac vram_peek.mac rec_replay.mac

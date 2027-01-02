#!/bin/bash
# SPDX-License-Identifier: MIT
# Builds the WindfallMetal Metal bundle for macOS on the Astra's Linux, without Apple's SDK.
# - Windfall's Mesa (ACO, NIR) and air2nir are cross-compiled with astra-gpu's zig and LLVM 21 (W).
# - The Metal device is device.m against the declarations in sdk/.
# - The fill and copy kernels come from windfall-aco.
# Usage: build-zig.sh W ACO_BUILD OUT  (W: astra-gpu's work directory; ACO_BUILD: windfall-aco's, already built)
# MALUM_METAL: Malum's malum-metal directory (its arm64e converter: build_altra_metal.py in macos-on-ampere, which
# keeps the plug-in Malum replaced; build_malum_metal.py in Malum before d8c6711).
# For Nvidia cards it also needs rustc with the aarch64-apple-darwin target, bindgen and cbindgen, and a windfall-aco built
# with them; without, the bundle leaves those cards alone. LD64: ld64.lld (default LLVM 21's in /usr/lib/llvm-21).
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
WINDFALL="$(cd "$HERE/.." && pwd)" # the Windfall checkout
W="$(cd "$1" && pwd)"
ACO="$(cd "$2" && pwd)"
mkdir -p "$3"
OUT="$(cd "$3" && pwd)"
MESA="$ACO/mesa" # windfall-aco's tree, with Windfall's patches applied
BUILD="$OUT/mesa-macos"

NAK=0
if command -v bindgen >/dev/null && command -v cbindgen >/dev/null && command -v rustc >/dev/null &&
   [ -d "$(rustc --print sysroot)/lib/rustlib/aarch64-apple-darwin" ] && grep -q /libnak.a "$ACO/mesa.libs"; then NAK=1; fi

# Windfall's macOS settings: its compat headers, and addrlib's portable build (HAVE_TSERVER).
cat > "$OUT/windfall.ini" <<I
[built-in options]
c_args = ['-I$WINDFALL/mesa/compat/include', '-DHAVE_TSERVER']
cpp_args = ['-I$WINDFALL/mesa/compat/include', '-DHAVE_TSERVER']
objc_args = ['-I$WINDFALL/mesa/compat/include']
I
[ "$NAK" = 0 ] || printf '%s\n' '[binaries]' "rust = ['rustc', '--target', 'aarch64-apple-darwin']" >> "$OUT/windfall.ini"
# No downloads: aco/build.sh has already put NAK's Rust crates into the tree.
if [ ! -f "$BUILD/build.ninja" ] || ! grep -qx "$NAK intel" "$BUILD/.windfall-nak" 2>/dev/null; then
  rm -rf "$BUILD"
  meson setup "$BUILD" "$MESA" --cross-file "$W/cross.ini" --cross-file "$OUT/windfall.ini" --wrap-mode=nodownload \
    -Dnak-compiler="$([ "$NAK" = 1 ] && echo true || echo false)" \
    -Dbuildtype=release -Db_ndebug=true -Damd-compiler=true -Damd-use-llvm=false -Dbrw-compiler=true -Dintel-elk=false \
    -Dvulkan-drivers=broadcom -Dgallium-drivers= -Dllvm=disabled -Dplatforms= \
    -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled \
    -Dvulkan-layers= -Dtools= -Dzstd=disabled -Dexpat=disabled -Dxmlconfig=disabled \
    -Dlibunwind=disabled -Dlmsensors=disabled -Dvalgrind=disabled -Dbuild-tests=false \
    -Dvideo-codecs= -Dperfetto=false > "$OUT/mesa-setup.log"
  echo "$NAK intel" > "$BUILD/.windfall-nak"
fi
LIBS=(src/intel/compiler/jay/libintel_compiler_jay.a src/intel/compiler/brw/libintel_compiler.a src/intel/compiler/libintel_compiler_nir.a
      src/intel/compiler/gen/libintel_compiler_gen.a src/intel/common/libintel_common.a src/intel/dev/libintel_dev.a src/intel/mda/libmda.a
      src/intel/isl/libisl.a src/intel/isl/libisl_per_hw_ver{40,50,60,70,75,80,90,110,120,125,200,300,350}.a src/intel/isl/libisl_tiled_memcpy.a
      src/amd/compiler/libaco.a src/amd/common/libamd_common.a src/amd/addrlib/libaddrlib.a src/compiler/nir/libnir.a
      src/compiler/libcompiler.a src/util/libxmlconfig.a src/util/libmesa_util.a src/util/blake3/libblake3.a src/c11/impl/libmesa_util_c11.a)
[ "$NAK" = 0 ] || LIBS+=(src/nouveau/compiler/{libnak,libnak_rs}.a src/nouveau/nil/{libnil,liblibnil_format_table}.a
                         src/nouveau/headers/libnvidia_headers_c.a
                         src/compiler/rust/libcompiler_{c_helpers,bindings}.a)
# bindgen reads the headers with libclang, which doesn't know Zig's macOS headers
export BINDGEN_EXTRA_CLANG_ARGS="--target=arm64-apple-macos15 -nostdlibinc -isystem $W/zig/ziglang/lib/libc/include/any-darwin-any"
GENERATED=()
[ "$NAK" = 0 ] || GENERATED=(src/nouveau/nil/nil.h)
ninja -C "$BUILD" "${LIBS[@]}" ${GENERATED[@]+"${GENERATED[@]}"} > "$OUT/mesa-build.log"
echo "built Mesa for macOS in $BUILD"

# libpaco: air2nir and windfall-aco's compile step, for macOS, with Mesa's own -D flags.
CC="$W/bin/mac-cc"
CXX="$W/bin/mac-c++"
mapfile -t DEFS < <(python3 - "$BUILD/compile_commands.json" <<'PY'
import json, shlex, sys
for e in json.load(open(sys.argv[1])):
    if "src/amd/common/ac_" in e["file"] and e["file"].endswith(".c"):
        args = e.get("arguments") or shlex.split(e["command"])
        print("\n".join(a for a in args if a.startswith("-D")))
        break
PY
)
INC=(-I"$WINDFALL/mesa/compat/include" -I"$WINDFALL/compiler" -I"$WINDFALL/amdgpu" -I"$WINDFALL/aco"
     -I"$MESA/include" -I"$MESA/src" -I"$MESA/src/compiler" -I"$MESA/src/compiler/nir" -I"$MESA/src/gallium/include"
     -I"$MESA/src/mesa" -I"$MESA/src/amd" -I"$MESA/src/amd/common" -I"$MESA/src/amd/common/nir"
     -I"$MESA/src/amd/compiler" -I"$BUILD/src" -I"$BUILD/src/compiler" -I"$BUILD/src/compiler/nir"
     -I"$BUILD/src/amd/common" -I"$BUILD/src/amd/compiler"
     -I"$MESA/src/intel" -I"$MESA/src/intel/genxml" -I"$MESA/src/intel/compiler" -I"$BUILD/src/intel"
     -I"$MESA/src/intel/compiler/gen" -I"$BUILD/src/intel/compiler/gen")
if [ "$NAK" = 1 ]; then INC+=(-I"$MESA/src/nouveau/compiler" -I"$MESA/src/nouveau/headers" -I"$BUILD/src/nouveau/nil" -I"$WINDFALL/include"); else DEFS+=(-DPACO_NO_NAK); fi
LLVM_INC=($("$W/bin/mac-llvm-config" --cppflags))
CFLAGS=(-O2 -g -std=gnu11 -Wall -Wno-unused-function -Wno-missing-field-initializers "${DEFS[@]}" "${INC[@]}")
OBJ="$OUT/obj"
mkdir -p "$OBJ"
"$CC" "${CFLAGS[@]}" "${LLVM_INC[@]}" -c "$WINDFALL/compiler/air2nir.c" -o "$OBJ/air2nir.o"
"$CXX" -O2 -g -std=c++17 -fno-rtti -fno-exceptions -DNDEBUG "${LLVM_INC[@]}" \
    -c "$WINDFALL/compiler/air2nir_passes.cpp" -o "$OBJ/air2nir_passes.o"
"$CXX" -O2 -g -std=c++17 -fno-rtti -fno-exceptions -DNDEBUG "${LLVM_INC[@]}" -I"$WINDFALL/include" \
    -c "$WINDFALL/compiler/air_rays_nv.cpp" -o "$OBJ/air_rays_nv.o"
"$CC" "${CFLAGS[@]}" -c "$MESA/src/amd/common/amdgpu_devices.c" -o "$OBJ/amdgpu_devices.o"
"$CC" "${CFLAGS[@]}" -c "$WINDFALL/aco/paco_compile.c" -o "$OBJ/paco_compile.o"
"$CC" "${CFLAGS[@]}" -c "$WINDFALL/aco/paco_nak.c" -o "$OBJ/paco_nak.o"
"$CC" "${CFLAGS[@]}" -c "$WINDFALL/aco/paco_intel.c" -o "$OBJ/paco_intel.o"
"$CC" "${CFLAGS[@]}" -c "$WINDFALL/aco/paco_texture.c" -o "$OBJ/paco_texture.o"
"$CC" "${CFLAGS[@]}" -c "$WINDFALL/aco/paco_cache.c" -o "$OBJ/paco_cache.o"
"$CC" "${CFLAGS[@]}" -c "$WINDFALL/aco/paco_nv_texture.c" -o "$OBJ/paco_nv_texture.o"
"$CC" "${CFLAGS[@]}" -c "$WINDFALL/aco/paco_xe_texture.c" -o "$OBJ/paco_xe_texture.o"
rm -f "$OUT/libpaco.a"
"$W/bin/mac-ar" rcs "$OUT/libpaco.a" "$OBJ"/{paco_compile,paco_nak,paco_intel,paco_texture,paco_cache,paco_nv_texture,paco_xe_texture,air2nir,air2nir_passes,air_rays_nv,amdgpu_devices}.o
printf '%s\n' "${LIBS[@]/#/$BUILD/}" > "$OUT/mesa.libs"
echo "built $OUT/libpaco.a"

# The bundle: device.m against sdk/, linked by ld64.lld with zig's own libc++ (as astra-gpu's builds use),
# exporting only the device class so its static LLVM and libc++ stay out of other images' way.
Z="$W/zig/ziglang"
LD64="${LD64:-/usr/lib/llvm-21/bin/ld64.lld}"
python3 - "$ACO" "$OUT" "$NAK" <<'PY'
import subprocess, sys
from pathlib import Path
aco, out = Path(sys.argv[1]), Path(sys.argv[2])
lines = ["/* Generated by metal/build-zig.sh from windfall-aco's built-in kernels; do not edit. */"]
for name, kernel, gfx in [("kPolarisFillPaco", "fill_buffer", "8"), ("kPolarisCopyPaco", "copy_bytes", "8"),
                          ("kNaviFillPaco", "fill_buffer", "10"), ("kNaviCopyPaco", "copy_bytes", "10"),
                          ("kNavi1FillPaco", "fill_buffer", "10.1"), ("kNavi1CopyPaco", "copy_bytes", "10.1"),
                          ("kNavi3FillPaco", "fill_buffer", "11"), ("kNavi3CopyPaco", "copy_bytes", "11"),
                          ("kNavi33FillPaco", "fill_buffer", "1102"), ("kNavi33CopyPaco", "copy_bytes", "1102"),
                          ("kNavi4FillPaco", "fill_buffer", "12"), ("kNavi4CopyPaco", "copy_bytes", "12"),
                          ("kIntelFillPaco", "fill_buffer", "xe2"), ("kIntelCopyPaco", "copy_bytes", "xe2"),
                          ("kNvidiaFillPaco", "fill_buffer", "sm86"), ("kNvidiaCopyPaco", "copy_bytes", "sm86"),
                          ("kNvidiaPlanePaco", "copy_plane", "sm86"),
                          ("kBlackwellFillPaco", "fill_buffer", "sm120"), ("kBlackwellCopyPaco", "copy_bytes", "sm120"),
                          ("kBlackwellPlanePaco", "copy_plane", "sm120")]:
    if gfx.startswith("sm") and sys.argv[3] == "0":
        lines.append(f"static const uint32_t {name}[] = {{0}};")
        continue
    f = out / f"{kernel}{gfx}.paco"
    subprocess.run([str(aco / "windfall-aco"), "--builtin", kernel, "--gfx", gfx, "-o", str(f)], check=True, stdout=subprocess.DEVNULL)
    data = f.read_bytes()
    assert len(data) % 4 == 0
    words = [int.from_bytes(data[i:i + 4], "little") for i in range(0, len(data), 4)]
    lines.append(f"static const uint32_t {name}[] = {{")
    for i in range(0, len(words), 8):
        lines.append("    " + ", ".join(f"0x{w:08x}" for w in words[i:i + 8]) + ",")
    lines.append("};")
(out / "kernels.h").write_text("\n".join(lines) + "\n")
PY
OBJC=(-fobjc-runtime=macosx-15.0 -fblocks -O2 -g -std=gnu11 -I"$HERE/sdk" -I"$OUT" -I"$WINDFALL/amdgpu" -I"$WINDFALL/aco" -I"$WINDFALL/include" -I"$WINDFALL/compiler")
"$CC" "${OBJC[@]}" -fno-objc-arc -c "$HERE/device.m" -o "$OBJ/device.o"
"$CC" "${OBJC[@]}" -fobjc-arc -c "$HERE/windfall_metal_test.m" -o "$OBJ/windfall_metal_test.o"
# zig names the libc++ it builds for macOS only in its own link line.
echo 'int windfall_libcxx;' > "$OBJ/libcxx.cpp"
mapfile -t CXXLIBS < <("$Z/zig" build-lib -dynamic -O ReleaseFast -target aarch64-macos.15.0 -lc++ \
    "$OBJ/libcxx.cpp" -femit-bin="$OBJ/libcxx.dylib" --verbose-link 2>&1 | tr ' ' '\n' | grep -E 'libc\+\+(abi)?\.a$')
# zig's libSystem stub names arm64 "arm64e.x1", which lld 21 doesn't know.
sed 's/arm64e\.x1-/arm64-/g' "$Z/lib/libc/darwin/libSystem.tbd" > "$OBJ/libSystem.tbd"
STUBS=("$OBJ/libSystem.tbd" "$HERE"/sdk/{Foundation,Metal,IOKit,CoreFoundation,libobjc}.tbd)
BUNDLE="$OUT/WindfallMetal.bundle"
rm -rf "$BUNDLE"
mkdir -p "$BUNDLE/Contents/MacOS"
mapfile -t MESA_LIBS < "$OUT/mesa.libs"
"$LD64" -arch arm64 -platform_version macos 15.0 15.0 -fixup_chains -bundle -adhoc_codesign \
    "$OBJ/device.o" "$OUT/libpaco.a" "${MESA_LIBS[@]}" "$W"/llvm/lib/*.a "${CXXLIBS[@]}" "$W/zlib/libz.tbd" "${STUBS[@]}" \
    -exported_symbol '_OBJC_CLASS_$_WindfallDevice' -exported_symbol '_OBJC_METACLASS_$_WindfallDevice' \
    -o "$OBJ/WindfallMetal.arm64"
# Universal, with an arm64e slice made the way Malum makes RavynV3DMetal's, so platform processes can load it.
python3 - "${MALUM_METAL:?set MALUM_METAL to the malum-metal directory of Malum}" "$OBJ" "$BUNDLE/Contents/MacOS/WindfallMetal" <<'PY2'
import sys
from pathlib import Path
sys.path.insert(0, sys.argv[1])
try:
    import build_altra_metal as m
except ImportError:
    import build_malum_metal as m
obj, out = Path(sys.argv[2]), Path(sys.argv[3])
m.convert_arm64_to_arm64e_chained(obj / "WindfallMetal.arm64", obj / "WindfallMetal.arm64e")
m.make_universal(obj / "WindfallMetal.arm64", obj / "WindfallMetal.arm64e", out)
for arch in ("arm64", "arm64e"):
    print(f"CDHASH_{arch.upper()}={m.compute_cdhash((obj / f'WindfallMetal.{arch}').read_bytes()).hex()}")
PY2
cat > "$BUNDLE/Contents/Info.plist" <<I
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleExecutable</key>
    <string>WindfallMetal</string>
    <key>CFBundleIdentifier</key>
    <string>org.windfall.metal</string>
    <key>CFBundleInfoDictionaryVersion</key>
    <string>6.0</string>
    <key>CFBundleName</key>
    <string>WindfallMetal</string>
    <key>CFBundlePackageType</key>
    <string>BNDL</string>
    <key>CFBundleShortVersionString</key>
    <string>0.1</string>
    <key>NSPrincipalClass</key>
    <string>WindfallDevice</string>
</dict>
</plist>
I
"$LD64" -arch arm64 -platform_version macos 15.0 15.0 -fixup_chains -execute -adhoc_codesign \
    "$OBJ/windfall_metal_test.o" "${STUBS[@]}" -o "$OUT/windfall-metal-test"
echo "built $BUNDLE and $OUT/windfall-metal-test"

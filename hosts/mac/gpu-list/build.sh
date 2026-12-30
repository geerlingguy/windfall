#!/bin/bash
# SPDX-License-Identifier: MIT
# Builds the probe on a Mac with Xcode: build/gpu-list.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"; MAC="$HERE/.."
OUT="$MAC/../../build/gpu-list"; rm -rf "$OUT"; mkdir -p "$OUT/obj"; OUT="$(cd "$OUT" && pwd)"; O="$OUT/obj"
ID=org.windfall.gpulist.driver; APP="$OUT/GpuList.app"; DEXT="$APP/Contents/Library/SystemExtensions/$ID.dext"
mkdir -p "$DEXT" "$APP/Contents/MacOS"
SDK="$(xcrun --sdk driverkit --show-sdk-path)"
FLAGS=(-isysroot "$SDK" -std=gnu++20 -fno-exceptions -fno-rtti -isystem "$SDK/System/DriverKit/usr/include/c++/v1" -isystem "$SDK/System/DriverKit/Runtime/usr/include"
       -isystem "$SDK/System/DriverKit/usr/include" -F"$SDK/System/DriverKit/System/Library/Frameworks" -I"$O")
for c in GpuListDriver GpuListAccelerator; do
    xcrun --sdk driverkit iig --def "$HERE/$c.iig" --header "$O/$c.h" --impl "$O/$c.iig.cpp" --deployment-target 24.0 -- "${FLAGS[@]}" -x c++ -D__IIG=1
done
xcrun --sdk driverkit clang++ -target arm64-apple-driverkit24.0 "${FLAGS[@]}" -O2 "$O"/*.iig.cpp "$HERE/driver.cpp" -framework DriverKit -o "$DEXT/$ID"
cp "$HERE/Info.plist" "$DEXT/Info.plist"
sed "s/org.windfall.mac.driver/$ID/" "$MAC/app/main.m" >"$O/main.m"
xcrun clang -fobjc-arc "$O/main.m" -framework Foundation -framework SystemExtensions -o "$APP/Contents/MacOS/Windfall"
sed "s/@BUILD@/1/; s/org.windfall.mac/org.windfall.gpulist/" "$MAC/app/Info.plist" >"$APP/Contents/Info.plist"
sed 's/0x00001002/0x00001af4/' "$MAC/dext/driver.entitlements" >"$O/driver.entitlements"
codesign -fs - --entitlements "$O/driver.entitlements" "$DEXT"
codesign -fs - --entitlements "$MAC/app/app.entitlements" "$APP"

# a second version, which macOS takes in place of the first without asking again
cp -R "$APP" "$OUT/GpuList2.app"; D2="$OUT/GpuList2.app/Contents/Library/SystemExtensions/$ID.dext"
plutil -replace CFBundleVersion -string 2 "$D2/Info.plist"; plutil -replace CFBundleVersion -string 2 "$OUT/GpuList2.app/Contents/Info.plist"
codesign -fs - --entitlements "$O/driver.entitlements" "$D2"
codesign -fs - --entitlements "$MAC/app/app.entitlements" "$OUT/GpuList2.app"

B="$OUT/GpuListMetal.bundle"; mkdir -p "$B/Contents/MacOS"
xcrun clang -arch arm64 -arch arm64e -mmacosx-version-min=26.0 -fno-objc-arc -bundle -Wl,-undefined,dynamic_lookup "$HERE/plugin.m" \
    -framework Foundation -framework IOKit -framework Metal -o "$B/Contents/MacOS/GpuListMetal"
plutil -create xml1 "$B/Contents/Info.plist"
for kv in CFBundleExecutable=GpuListMetal CFBundleIdentifier=org.windfall.gpulist.metal CFBundlePackageType=BNDL CFBundleName=GpuListMetal \
    CFBundleInfoDictionaryVersion=6.0 CFBundleVersion=1 NSPrincipalClass=GpuListDevice; do
    plutil -insert "${kv%%=*}" -string "${kv#*=}" "$B/Contents/Info.plist"
done
codesign -fs - "$B"

xcrun clang -fobjc-arc "$HERE/list.m" -framework Metal -framework Foundation -o "$OUT/list"
xcrun clang "$HERE/trust.c" -o "$OUT/trust"
cp "$OUT/list" "$OUT/list-hardened"; codesign -fs - -o runtime "$OUT/list-hardened"
cp "$OUT/list" "$OUT/list-lv"; codesign -fs - -o runtime,library "$OUT/list-lv"
A="$OUT/ListApp.app"; mkdir -p "$A/Contents/MacOS"; cp "$OUT/list" "$A/Contents/MacOS/ListApp"
plutil -create xml1 "$A/Contents/Info.plist"
for kv in CFBundleExecutable=ListApp CFBundleIdentifier=org.windfall.gpulist.app CFBundlePackageType=APPL; do
    plutil -insert "${kv%%=*}" -string "${kv#*=}" "$A/Contents/Info.plist"; done
cp -R "$A" "$OUT/Sandboxed.app"; plutil -replace CFBundleIdentifier -string org.windfall.gpulist.sandboxed "$OUT/Sandboxed.app/Contents/Info.plist"
echo '{"com.apple.security.app-sandbox":true}' | plutil -convert xml1 -o "$O/sandbox.plist" -
codesign -fs - "$A"; codesign -fs - -o runtime --entitlements "$O/sandbox.plist" "$OUT/Sandboxed.app"

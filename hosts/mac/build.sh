#!/bin/bash
# SPDX-License-Identifier: MIT
# Builds Windfall.app with the driver extension for a stock Apple silicon Mac: build/mac/Windfall.app. Needs Xcode (the
# Command Line Tools have no DriverKit SDK). Signed ad hoc, so macOS loads it only with SIP off.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
PROJECT="$(cd "$HERE/../.." && pwd)"
OUT="$PROJECT/build/mac"
APP="$OUT/Windfall.app"
ID=org.windfall.mac.driver
DEXT="$APP/Contents/Library/SystemExtensions/$ID.dext"
OBJ="$OUT/obj"
SDK="$(xcrun --sdk driverkit --show-sdk-path)" || { echo "No DriverKit SDK: install Xcode" >&2; exit 1; }
# macOS replaces an installed extension only with one of another version, and takes only a kext's (9999.99.99 at most)
BUILD="$(($(date +%s) / 86400 - 20000)).$(date -u +%-H.%-M)"
rm -rf "$APP" "$OBJ"
mkdir -p "$OBJ" "$DEXT" "$APP/Contents/MacOS"

FLAGS=(-isysroot "$SDK" -std=gnu++20 -fno-exceptions -fno-rtti
       -isystem "$SDK/System/DriverKit/Runtime/usr/include" -isystem "$SDK/System/DriverKit/usr/include"
       -F"$SDK/System/DriverKit/System/Library/Frameworks" -I"$OBJ" -I"$HERE" -I"$PROJECT/include")
TARGET=(-target arm64-apple-driverkit24.0) # iig refuses it, and takes --deployment-target
for class in WindfallDriver WindfallUserClient; do
    xcrun --sdk driverkit iig --def "$HERE/dext/$class.iig" --header "$OBJ/$class.h" --impl "$OBJ/$class.iig.cpp" \
        --deployment-target 24.0 -- "${FLAGS[@]}" -x c++ -D__IIG=1
done
OBJECTS=()
for src in "$OBJ"/*.iig.cpp "$HERE"/dext/*.cpp; do
    object="$OBJ/$(basename "$src" .cpp).o"
    xcrun --sdk driverkit clang++ "${TARGET[@]}" "${FLAGS[@]}" -O2 -g -Wall -Wextra -Wno-unused-parameter -c "$src" -o "$object"
    OBJECTS+=("$object")
done
xcrun --sdk driverkit clang++ "${TARGET[@]}" "${FLAGS[@]}" "${OBJECTS[@]}" -framework DriverKit -framework PCIDriverKit -o "$DEXT/$ID"
sed "s/@BUILD@/$BUILD/" "$HERE/dext/Info.plist" >"$DEXT/Info.plist"

xcrun --sdk macosx clang -arch arm64 -mmacosx-version-min=26.0 -fobjc-arc -O2 -Wall -Wextra -Wno-unused-parameter \
    "$HERE/app/main.m" -framework Foundation -framework SystemExtensions -o "$APP/Contents/MacOS/Windfall"
sed "s/@BUILD@/$BUILD/" "$HERE/app/Info.plist" >"$APP/Contents/Info.plist"
plutil -lint "$DEXT/Info.plist" "$APP/Contents/Info.plist"
codesign --force --sign - --timestamp=none --entitlements "$HERE/dext/driver.entitlements" "$DEXT"
codesign --force --sign - --timestamp=none --entitlements "$HERE/app/app.entitlements" "$APP"
codesign --verify --deep --strict --verbose=2 "$APP"
echo "built $APP ($BUILD)"

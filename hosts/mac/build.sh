#!/bin/bash
# SPDX-License-Identifier: MIT
# Builds Windfall.app with the driver extension for a stock Apple silicon Mac: build/mac/Windfall.app. Needs Xcode (the
# Command Line Tools have no DriverKit SDK). Signed ad hoc, so macOS loads it only with SIP off. WINDFALL_STAND_IN=1: the one for a Mac
# without a card, stand_in/driver.cpp on a virtual Mac's 0x1af4 0x1059.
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
VERSION="${WINDFALL_VERSION:-0.1}" # a release has its own (mac-dext.yml)
rm -rf "$APP" "$OBJ"
mkdir -p "$OBJ" "$DEXT" "$APP/Contents/MacOS"

FLAGS=(-isysroot "$SDK" -std=gnu++20 -fno-exceptions -fno-rtti
       -isystem "$SDK/System/DriverKit/usr/include/c++/v1" # Xcode 27 doesn't find it by itself
       -isystem "$SDK/System/DriverKit/Runtime/usr/include" -isystem "$SDK/System/DriverKit/usr/include"
       -F"$SDK/System/DriverKit/System/Library/Frameworks" -I"$OBJ" -I"$HERE" -I"$HERE/dext" -I"$PROJECT/include" -I"$PROJECT/kernel")
TARGET=(-target arm64-apple-driverkit24.0) # iig refuses it, and takes --deployment-target
for class in WindfallDriver WindfallMetalEntry WindfallUserClient; do
    xcrun --sdk driverkit iig --def "$HERE/dext/$class.iig" --header "$OBJ/$class.h" --impl "$OBJ/$class.iig.cpp" \
        --deployment-target 24.0 -- "${FLAGS[@]}" -x c++ -D__IIG=1
done
SOURCES=("$OBJ"/*.iig.cpp "$HERE"/dext/*.cpp)
cp "$HERE/dext/Info.plist" "$HERE/dext/driver.entitlements" "$OBJ/"
if [ -n "${WINDFALL_STAND_IN:-}" ]; then
    SOURCES=("$OBJ"/*.iig.cpp "$HERE"/dext/WindfallMetalEntry.cpp "$HERE"/dext/WindfallUserClient.cpp "$HERE"/stand_in/driver.cpp)
    plutil -replace IOKitPersonalities.Windfall.IOPCIMatch -string 0x10591af4 "$OBJ/Info.plist"
    sed -i '' 's/0x00001002/0x00001af4/' "$OBJ/driver.entitlements"
    ! grep -q SetPowerState "$HERE/dext/WindfallDriver.iig" || FLAGS+=(-DWF_POWER_STATE)
fi
OBJECTS=()
for src in "${SOURCES[@]}"; do
    object="$OBJ/$(basename "$src" .cpp).o"
    xcrun --sdk driverkit clang++ "${TARGET[@]}" "${FLAGS[@]}" -O2 -g -Wall -Wextra -Wno-unused-parameter -c "$src" -o "$object"
    OBJECTS+=("$object")
done
xcrun --sdk driverkit clang++ "${TARGET[@]}" "${FLAGS[@]}" "${OBJECTS[@]}" -framework DriverKit -framework PCIDriverKit -o "$DEXT/$ID"
sed "s/@BUILD@/$BUILD/; s/@VERSION@/$VERSION/" "$OBJ/Info.plist" >"$DEXT/Info.plist"

xcrun --sdk macosx clang -arch arm64 -mmacosx-version-min=26.0 -fobjc-arc -O2 -Wall -Wextra -Wno-unused-parameter \
    "$HERE/app/main.m" -framework Foundation -framework SystemExtensions -o "$APP/Contents/MacOS/Windfall"
sed "s/@BUILD@/$BUILD/; s/@VERSION@/$VERSION/" "$HERE/app/Info.plist" >"$APP/Contents/Info.plist"
plutil -lint "$DEXT/Info.plist" "$APP/Contents/Info.plist"
codesign --force --sign - --timestamp=none --entitlements "$OBJ/driver.entitlements" "$DEXT"
codesign --force --sign - --timestamp=none --entitlements "$HERE/app/app.entitlements" "$APP"
codesign --verify --deep --strict --verbose=2 "$APP"
echo "built $APP ($BUILD)"

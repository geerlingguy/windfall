#!/bin/sh
# SPDX-License-Identifier: MIT
# Builds the Core Audio plug-in on a Mac with the Command Line Tools. Usage: sound/build.sh [OUT.driver]
set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/.." && pwd)
out=${1:-"$root/build/WindfallSound.driver"}
rm -rf "${out:?}"
mkdir -p "$out/Contents/MacOS"
cp "$here/Info.plist" "$out/Contents/Info.plist"
xcrun clang -arch arm64 -mmacosx-version-min=14.0 -std=gnu11 -O2 -Wall -Wextra -Werror -fvisibility=hidden -bundle \
    -I"$root/amdgpu" "$here/plugin.c" -framework CoreAudio -framework CoreFoundation -o "$out/Contents/MacOS/WindfallSound"
codesign --force --sign - --timestamp=none "$out"
echo "built $out"

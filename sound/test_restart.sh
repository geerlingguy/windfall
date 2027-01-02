#!/bin/sh
# SPDX-License-Identifier: MIT
# Runs sound/test_restart.c on a Mac: no card, no password, and nothing of an installed Windfall is touched.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
dir=$(mktemp -d)
name=org.windfall.audio-test.$$
trap 'launchctl bootout "user/$(id -u)/$name" 2>/dev/null || true; rm -rf "$dir"' EXIT
xcrun clang -arch arm64 -mmacosx-version-min=14.0 -std=gnu11 -O1 -g -Wall -Wextra -Werror -I"$here/../amdgpu" \
    "-DWF_SOUND_SERVICE=\"$name\"" -DWF_SOUND_RETRY=1 -DWF_SOUND_DOMAIN=0 "$here/test_restart.c" \
    -framework CoreAudio -framework CoreFoundation -o "$dir/test"
cat >"$dir/job.plist" <<END
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>Label</key><string>$name</string>
<key>ProgramArguments</key><array><string>$dir/test</string><string>serve</string></array>
<key>LimitLoadToSessionType</key><string>Background</string>
<key>MachServices</key><dict><key>$name</key><true/></dict>
</dict></plist>
END
"$dir/test" "$dir/job.plist"

#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Blender 4.2's window on the desktop with a Cycles render of our own scene (scene.py) and its statistics. Blender's Python sets
# everything up, so nobody has to click, and Blender itself takes the screenshots: running.png, window.png, preferences.png and
# the picture alone, render.png, next to log.txt.
#   sudo renderer/test/blender/window.sh BLENDER.app OUT "CARD" [CPU|GPU] [WIDTH HEIGHT SAMPLES] [stay]
# CARD is a part of the card's name, such as "RTX A4000". OUT must not exist. The window closes at the end, unless "stay" says
# otherwise. Runs for the user who is logged in at the screen. Settings of this one program, in the environment:
#   BUNDLE   the WindfallMetal.bundle for Cycles, if not the installed one
#   NAME     the card's name for Cycles, which only takes cards with "AMD" or "Apple" in it: "AMD (NVIDIA RTX A4000)"
#   KERNELS  a copy of Blender's cycles/source folder with changes for this card (CYCLES_KERNEL_PATH)
#   WINDOW   where the window goes and its size: "10 40 1900 960"
#   MORE     more settings: "WINDFALL_APP_FAMILIES=2001,2002 WINDOW_BARYCENTRIC=1" for a plug-in that doesn't list Mac2 yet
# Blender is stopped above LIMIT_GB (150) of memory.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
app="$1" out="$2" card="$3" device="${4:-GPU}" width="${5:-1920}" height="${6:-1080}" samples="${7:-128}" stay="${8:-}"
[ "$(id -u)" = 0 ] || { echo "needs root, to start Blender in the session at the screen" >&2; exit 1; }
[ ! -e "$out" ] || { echo "$out exists" >&2; exit 1; }
user="$(stat -f %Su /dev/console)"
mkdir -p "$out" && out="$(cd "$out" && pwd)"
clang -fobjc-arc -dynamiclib -O1 "$here/win.m" -framework Metal -framework Foundation -framework IOKit -o "$out/win.dylib"
cp "$here"/{window,scene}.py "$out"
chown -R "$user" "$out"
settings=("DYLD_INSERT_LIBRARIES=$out/win.dylib" "WINDOW_NAME=$card" "WINDFALL_SIDE=${BUNDLE:-/Library/GPUBundles/WindfallMetal.bundle}"
          CYCLES_METALRT=0 CYCLES_METAL_ADAPTIVE_COMPILE=1)
[ -z "${NAME:-}" ] || settings+=("WINDFALL_NAME=$NAME")
[ -z "${KERNELS:-}" ] || settings+=("CYCLES_KERNEL_PATH=$KERNELS")
read -ra more <<< "${MORE:-}"
read -ra window <<< "${WINDOW:-10 40 1900 960}"
cd /
launchctl asuser "$(id -u "$user")" sudo -H -u "$user" env "${settings[@]}" ${more[@]+"${more[@]}"} \
    "$app/Contents/MacOS/Blender" --factory-startup --window-geometry "${window[@]}" \
    --python "$out/window.py" -- "$out" "$device" "$width" "$height" "$samples" "$card" "$stay" > "$out/log.txt" 2>&1 < /dev/null &
run=$!
while kill -0 $run 2> /dev/null; do
    sleep 5
    # only the Blender that this script started: its arguments have OUT
    pid="$(pgrep -f "MacOS/Blender .*$out/window.py" | tail -1 || true)"
    if [ -n "$pid" ] && [ "$(ps -o rss= -p "$pid" | tr -d ' ')" -gt $((${LIMIT_GB:-150} * 1000000)) ]; then
        echo "stopped at ${LIMIT_GB:-150} GB" | tee -a "$out/log.txt"
        kill -9 "$pid"
    fi
done
wait $run || echo "Blender ended with $?"
rm -rf "$out/__pycache__"
grep -a -e '^\[gui\]' -e '^side:' -e '^window:' "$out/log.txt"

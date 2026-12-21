#!/bin/bash
# SPDX-License-Identifier: MIT
# Build the desktop renderer (renderer/metal/rwa/malum_gpud.c) on radeonsi for macOS: radeonsi/build.sh with the AIR
# front end. Usage: renderer/build.sh [mac|zig] (as radeonsi/build.sh). Output: build/renderer/malum_gpud
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
export WINDFALL_AIR=1
export WINDFALL_RADEONSI_BUILD="${WINDFALL_RENDERER_BUILD:-$HERE/../build/renderer}"
exec "$HERE/../radeonsi/build.sh" "$@"

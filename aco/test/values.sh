#!/bin/bash
# SPDX-License-Identifier: MIT
# Host test of Metal's conversions and math functions (values.py), after aco/build.sh: with constant arguments the
# compiler must fold each to what an M3 Max returns. No GPU needed.
# Usage: LLVM_CONFIG=llvm-config-21 aco/test/values.sh
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="${WINDFALL_ACO_BUILD:-$HERE/../../build/windfall-aco}"
BIN="$("${LLVM_CONFIG:-llvm-config}" --bindir)"
OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT

python3 "$HERE/values.py" write "$OUT/values.ll"
"$BIN/llvm-as" "$OUT/values.ll" -o "$OUT/values.air"
python3 "$HERE/values.py" check "$ROOT/windfall-aco" "$OUT/values.air"

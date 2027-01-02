#!/bin/sh
# Fetch the Linux v6.18 headers and powerplay sources windfall-amdgpu builds for GFX10 to GFX12 and SMU7 and SMU9
# power management (MIT licensed; see the headers of the fetched files). Files are
# checked against linux-v6.18.sha256 and cached in the output directory.
# Usage: amdgpu/pm/fetch.sh OUTPUT_DIR
set -eu
sum() { if command -v sha256sum >/dev/null; then sha256sum "$1"; else shasum -a 256 "$1"; fi | cut -d" " -f1; }
here=$(cd "$(dirname "$0")" && pwd)
out=$1
base=https://raw.githubusercontent.com/torvalds/linux/v6.18
mkdir -p "$out"
while read -r sum path; do
    dest="$out/$path"
    if [ -f "$dest" ] && [ "$(sum "$dest")" = "$sum" ]; then continue; fi
    mkdir -p "$(dirname "$dest")"
    # raw.githubusercontent.com rate-limits bursts from CI runners: retry every error, with a pause
    curl -sSfL --retry 6 --retry-all-errors --retry-delay 5 -o "$dest.tmp" "$base/$path" ||
        { echo "could not fetch $base/$path" >&2; exit 1; }
    got=$(sum "$dest.tmp")
    if [ "$got" != "$sum" ]; then
        echo "checksum mismatch for $path" >&2
        rm -f "$dest.tmp"
        exit 1
    fi
    mv "$dest.tmp" "$dest"
done < "$here/linux-v6.18.sha256"

#!/bin/sh
# SPDX-License-Identifier: MIT
# Downloads Nvidia's GSP firmware for GA10x (570.144, about 61 MiB) from linux-firmware and checks it.
# The files are Nvidia's (LICENCE.nvidia in linux-firmware): they stay out of git and out of Windfall's packages.
# Usage: nvidia/fetch_firmware.sh DIR
set -eu
dir=${1:?usage: fetch_firmware.sh DIR}
base=https://gitlab.com/kernel-firmware/linux-firmware/-/raw/main/nvidia/ga102/gsp
mkdir -p "$dir"
while read -r sum name; do
    file="$dir/$name"
    if echo "$sum  $file" | sha256sum -c --status 2>/dev/null; then continue; fi
    # GitLab turns quick requests away with 429 for a while
    curl -fsSL --retry 6 --retry-delay 15 -o "$file.part" "$base/$name"
    echo "$sum  $file.part" | sha256sum -c --status || { echo "$name: wrong checksum" >&2; exit 1; }
    mv "$file.part" "$file"
done <<EOF
4497e3eff7e95c774b8a569d17b27c08c9650158d10b229d2be81cdcad9a085b booter_load-570.144.bin
8e63db5b78d7d3e349f20a2d11099c3d7109081393cb09ffc0a28133324ae009 booter_unload-570.144.bin
82428f532240727e95bb3083fbaaba9b2cc7b937314323f2d546ce7245f27fad bootloader-570.144.bin
a8c3ebeed280323aedb51c061f321e73379cce7a9ae643a33dd03915df027f7f gsp-570.144.bin
EOF
echo "firmware in $dir"

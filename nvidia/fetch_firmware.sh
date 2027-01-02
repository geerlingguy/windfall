#!/bin/sh
# SPDX-License-Identifier: MIT
# Downloads Nvidia's GSP firmware for GA10x, with "ad102" also AD10x's, with "gb202" also Blackwell's (570.144, about 61 MiB), from linux-firmware and checks it.
# The files are Nvidia's (LICENCE.nvidia in linux-firmware): they stay out of git and out of Windfall's packages.
# Usage: nvidia/fetch_firmware.sh DIR [ad102|gb202]
set -eu
dir=${1:?usage: fetch_firmware.sh DIR [ad102|gb202]}
base=https://gitlab.com/kernel-firmware/linux-firmware/-/raw/main/nvidia
fetch() { # CHIP INTO, with the list on stdin
    mkdir -p "$2"
    while read -r sum name; do
        file="$2/$name"
        if echo "$sum  $file" | sha256sum -c --status 2>/dev/null; then continue; fi
        # GitLab turns quick requests away with 429 for a while
        curl -fsSL --retry 6 --retry-delay 15 -o "$file.part" "$base/$1/gsp/$name"
        echo "$sum  $file.part" | sha256sum -c --status || { echo "$name: wrong checksum" >&2; exit 1; }
        mv "$file.part" "$file"
    done
}
fetch ga102 "$dir" <<EOF
4497e3eff7e95c774b8a569d17b27c08c9650158d10b229d2be81cdcad9a085b booter_load-570.144.bin
8e63db5b78d7d3e349f20a2d11099c3d7109081393cb09ffc0a28133324ae009 booter_unload-570.144.bin
82428f532240727e95bb3083fbaaba9b2cc7b937314323f2d546ce7245f27fad bootloader-570.144.bin
a8c3ebeed280323aedb51c061f321e73379cce7a9ae643a33dd03915df027f7f gsp-570.144.bin
EOF
if [ "${2:-}" = ad102 ]; then
    fetch ad102 "$dir/ad102" <<EOF
8b293e19b637c5e22c87a2428d1c71bb13e0904e8a88ac6b3c6c1f2679c6e37a booter_load-570.144.bin
975b85a14ded8e430d30f000c3c1afdd55c15dee04f35ff9dfd876acd7e67186 booter_unload-570.144.bin
65ab2e6b6e0fca95365c4deac79a34582abcfeb15b6ae234138f22e7183118a8 bootloader-570.144.bin
EOF
fi
if [ "${2:-}" = gb202 ]; then
    fetch gb202 "$dir/gb202" <<EOF
d40b48e431d1707dc77af3605db358ed7a32ebfc2830eb74de2eddb4d3025071 bootloader-570.144.bin
cb59a35c1d4bd1274d7267fd10243c29f843ff41c851b9cbd59f5af2ddd7fece fmc-570.144.bin
EOF
fi
echo "firmware in $dir"

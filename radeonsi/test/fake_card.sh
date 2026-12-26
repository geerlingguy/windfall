#!/bin/bash
# SPDX-License-Identifier: MIT
# Runs a radeonsi program linked with fake_card.c against a made-up RX 6700 XT, on both hosts, a W7700 and an RX 9070 XT. Its own
# pixel checks fail, as no shader runs; what counts is that the fake card accepts every command buffer.
# Usage: fake_card.sh PROGRAM
set -euo pipefail
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
# What windfall-amdgpu --card writes, with the numbers of the Astra's card where they are known
cat > "$tmp/card" <<'CARD'
gc_version 10 3 2
device 0x73df 0xc1 0
vram_mib 12272
low_vram_mib 2048
gb_addr_config 0x344
num_se 2
num_wgp0_per_sa 5
num_wgp1_per_sa 0
num_rb_per_se 4
num_gl2c 12
num_gprs 1024
num_max_gs_thds 32
gs_table_depth 32
gsprim_buff_depth 1792
double_offchip_lds_buffer 1
wave_size 32
num_sa_per_se 2
wgps 0 0 0x1f
wgps 0 1 0x1f
wgps 1 0 0x1f
wgps 1 1 0x1f
rb_mask 0xff
tcc_disabled 0x0
clocks_10khz 10000 50000 100000
fw_pfp 109 44
fw_me 64 44
fw_mec 132 44
CARD
# The same for a Radeon PRO W7700
cat > "$tmp/card11" <<'CARD'
gc_version 11 0 3
device 0x7470 0x0 0
vram_mib 16368
low_vram_mib 2048
gb_addr_config 0x545
num_se 3
num_wgp0_per_sa 5
num_wgp1_per_sa 0
num_rb_per_se 4
num_gl2c 16
num_gprs 1536
num_max_gs_thds 32
gs_table_depth 32
gsprim_buff_depth 1792
double_offchip_lds_buffer 1
wave_size 32
num_sa_per_se 2
tcp_l1_kib 32
num_sqc_per_wgp 1
sqc_inst_kib 32
sqc_data_kib 16
gl1c_per_sa 1
gl1c_kib 256
gl2c_kib 4096
l3_mib 64
wgps 0 0 0xf
wgps 0 1 0xf
wgps 1 0 0xf
wgps 1 1 0xf
wgps 2 0 0xf
wgps 2 1 0xf
rb_mask 0xfff
tcc_disabled 0x0
clocks_10khz 10000 190000 112500
fw_pfp 2700 29
fw_me 2800 29
fw_mec 600 29
CARD
# The same for a Radeon RX 9070 XT, as Mesa's amdgpu_devices.c lists one
cat > "$tmp/card12" <<'CARD'
gc_version 12 0 1
device 0x7550 0xc0 1
vram_mib 16304
low_vram_mib 2048
gb_addr_config 0x8200545
num_se 4
num_wgp0_per_sa 4
num_wgp1_per_sa 0
num_rb_per_se 4
num_gl2c 32
num_gprs 1536
num_max_gs_thds 32
gs_table_depth 32
gsprim_buff_depth 1792
double_offchip_lds_buffer 1
wave_size 32
num_sa_per_se 2
tcp_l1_kib 32
num_sqc_per_wgp 1
sqc_inst_kib 32
sqc_data_kib 16
gl1c_per_sa 1
gl1c_kib 256
gl2c_kib 8192
l3_mib 64
wgps 0 0 0xf
wgps 0 1 0xf
wgps 1 0 0xf
wgps 1 1 0xf
wgps 2 0 0xf
wgps 2 1 0xf
wgps 3 0 0xf
wgps 3 1 0xf
rb_mask 0xffff
tcc_disabled 0x0
clocks_10khz 10000 246000 125800
fw_pfp 2630 29
fw_me 2590 29
fw_mec 2800 29
CARD
run() {
    AC_WINDFALL_CARD="$tmp/$card" MESA_SHADER_CACHE_DISABLE=true env "$@" /dev/null > "$tmp/out" 2>&1 || true
    grep -vE 'no recorded reply|pixels wrong|^  ' "$tmp/out"
    grep -q '^FAKE CARD: PASS' "$tmp/out"
    ! grep -E 'no 32-bit address|no room for a 32-bit|failed to (allocate|upload)|room: FAIL' "$tmp/out"
}
card=card
run "$1"
card=card11
run "$1"
card=card12
run "$1"
card=card
# An app's renderer (macos-on-ampere's settings) beside others' memory: with the card empty it takes little of the VRAM
# that has 32-bit addresses; it starts and draws when Metal has all it can get; and when nothing is left there, with its
# buffers in host memory.
app="AC_WINDFALL_STEP_MB=32 AC_WINDFALL_GTT_STEP_MB=4 AC_WINDFALL_GTT_MB=128"
for card in card card11 card12; do
    # shellcheck disable=SC2086
    run $app "$1"
    low=$(sed -n 's/^FAKE CARD: at most \([0-9]*\) MiB in the part.*/\1/p' "$tmp/out")
    # GFX12's vertex shaders also write positions and primitives to a ring there
    [ "$low" -le "$([ $card = card12 ] && echo 28 || echo 24)" ] || { echo "an app takes $low MiB of the VRAM with 32-bit addresses"; exit 1; }
    # shellcheck disable=SC2086
    run $app FAKE_CARD_TAKEN=0,-1 "$1"
    # shellcheck disable=SC2086
    run $app FAKE_CARD_TAKEN=1824,0 "$1"
done
# The Pi 5, with windfall-desktop's settings: a small heap, and host memory above 4 GiB
for card in card card11; do
    run FAKE_CARD_HOST=pi5 AC_WINDFALL_LOW32=0 AC_WINDFALL_HEAP_MB=160 AC_WINDFALL_GTT_MB=16 "$1"
    # ... when the Pi's RAM has no 16 MiB in one piece
    run FAKE_CARD_HOST=pi5 FAKE_CARD_HOST_MB=4 AC_WINDFALL_LOW32=0 AC_WINDFALL_HEAP_MB=160 AC_WINDFALL_GTT_MB=16 "$1"
    [ "$(grep -c 'GTT: 4 MiB of host RAM' "$tmp/out")" = 4 ] || { echo "not four blocks of the Pi's RAM"; exit 1; }
    # an app's renderer there (package/windfall)
    run FAKE_CARD_HOST=pi5 AC_WINDFALL_LOW32=0 AC_WINDFALL_HEAP_MB=64 AC_WINDFALL_HIGH_MB=512 AC_WINDFALL_GTT_MB=16 "$1"
    run FAKE_CARD_HOST=pi5 AC_WINDFALL_LOW32=0 AC_WINDFALL_HEAP_MB=256 AC_WINDFALL_HIGH_MB=2048 AC_WINDFALL_GTT_MB=16 "$1"
done

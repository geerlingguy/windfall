#!/usr/bin/env bash
# On the Astra, as a user with sudo, amdgpu bound: dumps the display registers in three modes. Reads only; the console gets its mode back.
set -euo pipefail
cd "$(dirname "$0")"
gpu=0004:03:00.0
dev=/sys/bus/pci/devices/$gpu
[[ $(basename "$(readlink "$dev/driver")") = amdgpu ]] || { echo "amdgpu is not bound"; exit 1; }
[[ -f dcn_4_1_0_offset.h ]] || curl -fsSLO https://raw.githubusercontent.com/torvalds/linux/v6.18/drivers/gpu/drm/amd/include/asic_reg/dcn/dcn_4_1_0_offset.h
cat "$dev/ip_discovery/die/0/DMU/0/base_addr" >base.txt
card=/dev/dri/$(basename "$dev"/drm/card*)
d=$(sudo -n sh -c "grep -l 'dev=$gpu' /sys/kernel/debug/dri/*/name | head -1 | xargs -r dirname")
gcc -Wall -I/usr/include/libdrm -o kms kms.c
regs() { sudo -n python3 -I dcn.py regs dcn_4_1_0_offset.h "$d" base.txt >"$1.json"; }
regs console
for m in 3840x2160 2560x1440 1920x1080; do
  sudo -n ./kms "$card" "$m" 8 >"$m.txt" 2>&1 & p=$!
  sleep 4
  regs "$m"
  wait $p || echo "$m failed"
  cat "$m.txt"
done
[[ $# = 0 ]] || python3 -I dcn.py trace dcn_4_1_0_offset.h "$1" base.txt >trace.txt
sudo -n dmesg | tail -5 | grep -i "amdgpu.*error" || true
wc -l ./*.txt ./*.json

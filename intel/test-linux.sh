#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Looks at an Intel Arc B-series card on the machine's Linux. As root. No macOS.
# Usage: intel/test-linux.sh record|details|outputs|picture|sound|start|jobs|video|shaders|lend|restore OUTDIR
#   record   changes nothing: PCI state, BARs, IOMMU, what Linux's own xe driver says, and `windfall-intel identify`
#   details  takes the card off its driver and runs `windfall-intel details`. The card has no driver afterwards
#   outputs  the same, but the monitors that the display engine finds
#   picture  a test picture on all of them for PICTURE="20" seconds (or "20 1920x1080@60")
#   sound    the same, and a quiet tone for the first of them that plays sound. Takes the card's HD Audio function off its driver too
#   start    the same, then starts the card's GuC firmware twice, with the file from Linux's own firmware folder (or GUC=FILE)
#   jobs     the same start, and small jobs on every engine
#   video    the same jobs on the video engines
#   shaders  the same jobs, and small compute shaders
#   lend     lends the card to programs that draw, for LEND=600 seconds or until Ctrl-C: renderer/test/test_intel.sh with
#            WINDFALL_INTEL_CARD=OUTDIR/card
#   restore  gives it back to Linux's driver
# It never resets the card or a bus: on the Altra a bus reset can lose other devices until the power is cut.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
command=${1:-} out=${2:-}
[[ "$command" =~ ^(record|details|outputs|picture|sound|start|jobs|video|shaders|lend|restore)$ && -n "$out" ]] || { sed -n 4,18p "$0" >&2; exit 2; }
[[ $EUID = 0 ]] || { echo "run it as root" >&2; exit 1; }
mkdir -p "$out"
exec > >(tee -a "$out/$command.log") 2>&1
say() { echo "== $* ($(date +%T))"; }

cards=()
for d in /sys/bus/pci/devices/*; do
  [[ "$(cat "$d/vendor")" = 0x8086 && "$(cat "$d/class")" = 0x03* && "$(cat "$d/device")" = 0xe2* ]] && cards+=("$(basename "$d")")
done
[[ ${#cards[@]} = 1 ]] || { echo "found ${#cards[@]} Arc B-series cards, want 1"; exit 1; }
gpu=${cards[0]}
dev=/sys/bus/pci/devices/$gpu
driver() { basename "$(readlink "$1/driver" 2>/dev/null || echo none)"; }
export WINDFALL_PCI=$gpu
say "card $gpu, ID $(cat "$dev/device"), driver $(driver "$dev"), Linux $(uname -rm)"

case $command in
  record)
    lspci -Dvvv -s "$gpu"
    say "the path to it"
    path=$(readlink -f "$dev")
    while [[ "$(basename "$path")" =~ ^[0-9a-f]{4}:[0-9a-f]{2}:[0-9a-f]{2}\.[0-7]$ ]]; do
      echo "$(basename "$path") $(cat "$path/vendor"):$(cat "$path/device") driver $(driver "$path")," \
        "link $(cat "$path/current_link_speed" 2>/dev/null || echo ?) x$(cat "$path/current_link_width" 2>/dev/null || echo ?)"
      path=$(dirname "$path")
    done
    say "BARs"
    head -7 "$dev/resource"
    say "IOMMU: $(cat "$dev/iommu_group/type" 2>/dev/null || echo none), page size $(getconf PAGESIZE)"
    say "reset methods: $(cat "$dev/reset_method" 2>/dev/null || echo none)"
    say "kernel: $(grep -E '^CONFIG_DRM_XE(=|_FORCE)' "/boot/config-$(uname -r)" 2>/dev/null | tr '\n' ' ' || true)"
    say "kernel log"
    dmesg | grep -iE "\bxe\b|i915|${gpu%.*}" || true
    for h in "$dev"/hwmon/hwmon*/*_{input,label,max,cap}; do [[ -r "$h" ]] && echo "$(basename "$h") $(cat "$h" 2>/dev/null || echo ?)"; done
    "$here/build.sh" "$out/windfall-intel"
    if [[ "$(cat "$dev/enable")" = 0 ]]; then say "the card isn't enabled and stays so: no identify"
    else "$out/windfall-intel" identify || say "identify ended with $?"; fi
    ;;
  details | outputs | picture | sound | start | jobs | video | shaders | lend)
    arguments=("$command")
    if [[ $command =~ ^(picture|sound)$ ]]; then read -ra arguments <<<"$command ${PICTURE:-20}"; fi
    firmware=$([[ $command =~ ^(start|jobs|video|shaders|lend)$ ]] && echo 1 || true)
    if [[ -n $firmware ]]; then
      file=${GUC:-}
      for f in /lib/firmware/updates/xe/bmg_guc_70.bin{,.zst,.xz} /lib/firmware/xe/bmg_guc_70.bin{,.zst,.xz}; do
        if [[ -z "$file" && -e "$f" ]]; then file=$f; fi
      done
      [[ -n "$file" ]] || { echo "no xe/bmg_guc_70.bin in /lib/firmware: set GUC=FILE"; exit 1; }
      case $file in
        *.zst) zstd -dcq "$file" >"$out/guc.bin" ;;
        *.xz) xz -dc "$file" >"$out/guc.bin" ;;
        *) cp "$file" "$out/guc.bin" ;;
      esac
      say "firmware $file"
      arguments+=("$out/guc.bin")
      if [[ $command = lend ]]; then arguments+=("$out/card"); fi
    fi
    "$here/build.sh" "$out/windfall-intel"
    if [[ -n $firmware ]]; then "$out/windfall-intel" check "$out/guc.bin"; fi
    if [[ -e "$dev/driver" ]]; then
      say "unbinding the card from $(driver "$dev")"
      echo "$gpu" >"$dev/driver/unbind"
      sleep 1
    fi
    echo on >"$dev/power/control" # without a driver Linux may put it to sleep
    was=$(cat "$dev/enable")
    if [[ "$was" = 0 ]]; then echo 1 >"$dev/enable"; fi
    if [[ $command = sound ]]; then
      # The card's switch has the graphics part behind one port and the sound behind another
      switch=$(dirname "$(dirname "$(readlink -f "$dev")")") sound=
      for d in "$switch"/*/*; do
        if [[ -e "$d/class" && "$(cat "$d/class")" = 0x0403* ]]; then sound=$d; fi
      done
      [[ -n "$sound" ]] || { echo "the card has no HD Audio function"; exit 1; }
      say "sound $(basename "$sound"), driver $(driver "$sound"), IOMMU $(cat "$sound/iommu_group/type" 2>/dev/null || echo none)"
      if [[ -e "$sound/driver" ]]; then basename "$sound" >"$sound/driver/unbind"; fi
      echo on >"$sound/power/control"
      if [[ "$(cat "$sound/enable")" = 0 ]]; then echo 1 >"$sound/enable"; fi
      path=$sound
      while [[ "$(basename "$path")" =~ ^[0-9a-f]{4}:[0-9a-f]{2}:[0-9a-f]{2}\.[0-7]$ ]]; do
        setpci -s "$(basename "$path")" COMMAND=6:6 # memory and bus mastering, also in the bridges
        path=$(dirname "$path")
      done
      if [[ "$(cat /sys/kernel/mm/hugepages/hugepages-2048kB/free_hugepages)" = 0 ]]; then echo 4 >/sys/kernel/mm/hugepages/hugepages-2048kB/nr_hugepages; fi
      WINDFALL_SOUND_PCI=$(basename "$sound")
      export WINDFALL_SOUND_PCI
    fi
    rc=0
    seconds=120
    if [[ $command = lend ]]; then seconds=${LEND:-600}; fi
    timeout --foreground "$seconds" "$out/windfall-intel" "${arguments[@]}" || rc=$?
    if [[ "$was" = 0 ]]; then echo 0 >"$dev/enable"; fi
    say "$command ended with $rc"
    exit "$rc"
    ;;
  restore)
    echo "$gpu" >/sys/bus/pci/drivers_probe
    sleep 3
    say "driver now $(driver "$dev")"
    ;;
esac

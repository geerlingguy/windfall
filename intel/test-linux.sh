#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Looks at an Intel Arc B-series card on the machine's Linux. As root. No macOS.
# Usage: intel/test-linux.sh record|details|outputs|picture|sound|start|jobs|video|decode|encode|shaders|lend|restore OUTDIR
#   record   changes nothing: PCI state, BARs, IOMMU, what Linux's own xe driver says, and `windfall-intel identify`
#   details  takes the card off its driver and runs `windfall-intel details`. The card has no driver afterwards
#   outputs  the same, but the monitors that the display engine finds
#   picture  a test picture on all of them for PICTURE="20" seconds (or "20 1920x1080@60")
#   sound    the same, and a quiet tone for the first of them that plays sound. Takes the card's HD Audio function off its driver too
#   start    the same, then starts the card's GuC firmware twice, with the file from Linux's own firmware folder (or GUC=FILE)
#   jobs     the same start, and small jobs on every engine
#   video    the same jobs on the video engines
#   decode   small test films, or VIDEO="FILE.h264 FILE.hevc ...", compared with what ffmpeg makes of them
#   encode   a moving test picture as H.264 and HEVC, decoded again by the card and by ffmpeg
#   shaders  the same jobs, and small compute shaders
#   lend     lends the card to programs that draw, for LEND=600 seconds or until Ctrl-C: renderer/test/test_intel.sh with
#            WINDFALL_INTEL_CARD=OUTDIR/card
#   restore  gives it back to Linux's driver
# It never resets the card or a bus: on the Altra a bus reset can lose other devices until the power is cut.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
command=${1:-} out=${2:-}
[[ "$command" =~ ^(record|details|outputs|picture|sound|start|jobs|video|decode|encode|shaders|lend|restore)$ && -n "$out" ]] || { sed -n 4,20p "$0" >&2; exit 2; }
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
  details | outputs | picture | sound | start | jobs | video | decode | encode | shaders | lend)
    arguments=("$command")
    if [[ $command =~ ^(picture|sound)$ ]]; then read -ra arguments <<<"$command ${PICTURE:-20}"; fi
    firmware=$([[ $command =~ ^(start|jobs|video|decode|encode|shaders|lend)$ ]] && echo 1 || true)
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
      if [[ $command = encode ]]; then
        rm -f "$out"/*.{h264,hevc}
        arguments+=("$out")
      fi
      if [[ $command = decode ]]; then
        command -v ffmpeg >/dev/null || { echo "install ffmpeg first"; exit 1; }
        read -ra films <<<"${VIDEO:-}"
        if [[ ${#films[@]} = 0 ]]; then
          film() { # NAME SIZE PIXELS ENCODER OPTIONS...
            ffmpeg -v error -y -f lavfi -i "testsrc2=s=$2:r=30" -frames:v 12 -pix_fmt "$3" -c:v "$4" "${@:5}" "$out/$1"
            films+=("$out/$1")
          }
          film intra.h264 320x192 yuv420p libx264 -g 1
          film small.h264 320x192 yuv420p libx264 -bf 0
          film large.h264 1280x720 yuv420p libx264 -x264-params slices=3:weightp=2
          film intra.hevc 320x192 yuv420p libx265 -x265-params log-level=error:keyint=2:min-keyint=1:bframes=0:wpp=0
          film small.hevc 320x192 yuv420p libx265 -x265-params log-level=error:bframes=0:wpp=0
          film large.hevc 1280x720 yuv420p libx265 -x265-params log-level=error:slices=3:weightp=1
          film ten.hevc 1280x720 yuv420p10le libx265 -x265-params log-level=error
        fi
        for f in "${films[@]}"; do rm -f "$f.yuv"; done
        arguments+=("${films[@]}")
      fi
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
    if [[ $command = encode ]]; then seconds=600; fi # most of it makes and compares pictures
    if [[ $command = lend ]]; then seconds=${LEND:-600}; fi
    timeout --foreground "$seconds" "$out/windfall-intel" "${arguments[@]}" || rc=$?
    if [[ "$was" = 0 ]]; then echo 0 >"$dev/enable"; fi
    if [[ $command = decode ]]; then
      for f in "${films[@]}"; do
        pixels=nv12
        if [[ "$(ffprobe -v error -show_entries stream=pix_fmt -of csv=p=0 "$f")" = *10le* ]]; then pixels=p010le; fi
        ffmpeg -v error -y -i "$f" -fps_mode passthrough -f rawvideo -pix_fmt "$pixels" "$f.want"
        if at=$(cmp "$f.yuv" "$f.want" 2>&1); then echo "$(basename "$f"): every pixel right"
        else echo "$(basename "$f"): WRONG: $at, $(cmp -l "$f.yuv" "$f.want" 2>/dev/null | wc -l) of $(stat -c %s "$f.want") bytes"; rc=1; fi
        rm -f "$f.want"
      done
    fi
    if [[ $command = encode ]] && command -v ffmpeg >/dev/null; then
      for f in "$out"/*.{h264,hevc}; do
        if [[ -e "$f" ]]; then ffmpeg -v error -xerror -i "$f" -f null - && echo "$(basename "$f"): ffmpeg reads it" || rc=1; fi
      done
    fi
    say "$command ended with $rc"
    exit "$rc"
    ;;
  restore)
    echo "$gpu" >/sys/bus/pci/drivers_probe
    sleep 3
    say "driver now $(driver "$dev")"
    ;;
esac

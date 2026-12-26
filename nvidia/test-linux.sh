#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Tries windfall-nvidia on a real card, on the machine's Linux. As root. No macOS.
# Usage: nvidia/test-linux.sh record|start|compute|restore OUTDIR [FWDIR]
#   record   changes nothing: PCI state, IOMMU, kernel log. Best with nouveau still bound.
#   start    takes the card off its driver, saves its VBIOS, starts the GSP firmware for 5 s and stops it.
#            Needs FWDIR (fetch_firmware.sh) and a compiler. The card has no driver afterwards.
#   compute  the same, and runs a compute shader in between.
#   restore  resets the card and gives it back to its driver.
# OUTDIR gets the log and the VBIOS, which is the card maker's: keep it out of git.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
command=${1:-} out=${2:-} fw=${3:-}
[[ "$command" =~ ^(record|start|compute|restore)$ && -n "$out" ]] || { sed -n 4,10p "$0" >&2; exit 2; }
[[ ! $command =~ ^(start|compute)$ || -f "$fw/gsp-570.144.bin" ]] || { echo "$command needs FWDIR, from fetch_firmware.sh" >&2; exit 2; }
[[ $EUID = 0 ]] || { echo "run it as root" >&2; exit 1; }
mkdir -p "$out"
exec > >(tee -a "$out/$command.log") 2>&1
say() { echo "== $* ($(date +%T))"; }

cards=()
for d in /sys/bus/pci/devices/*; do
  [[ "$(cat "$d/vendor")" = 0x10de && "$(cat "$d/class")" = 0x03* ]] && cards+=("$(basename "$d")")
done
[[ ${#cards[@]} = 1 ]] || { echo "found ${#cards[@]} Nvidia graphics cards, want 1"; exit 1; }
gpu=${cards[0]}
dev=/sys/bus/pci/devices/$gpu
driver() { basename "$(readlink "$1/driver" 2>/dev/null || echo none)"; }
say "card $gpu, ID $(cat "$dev/device"), driver $(driver "$dev"), Linux $(uname -rm)"
huge=/run/windfall-nvidia
export WINDFALL_PCI=$gpu WINDFALL_HUGE=$huge

reset_card() {
  say "resetting the card ($(cat "$dev/reset_method" 2>/dev/null || echo unknown))"
  setpci -s "$gpu" COMMAND=0000:0004 # no DMA any more
  echo 1 >"$dev/reset"
  sleep 1
  # Files left by a killed run: the card can't write to them now
  if mountpoint -q "$huge"; then rm -f "$huge"/windfall-nvidia.*; fi
}
unbind() {
  local f
  for f in "/sys/bus/pci/devices/${gpu%.*}".*; do
    if [[ -e "$f/driver" ]]; then
      say "unbinding $(basename "$f") from $(driver "$f")"
      basename "$f" >"$f/driver/unbind"
    fi
  done
}

case $command in
  record)
    lspci -Dvvv -s "${gpu%.*}"
    say "BARs"
    head -6 "$dev/resource"
    say "IOMMU: $(cat "$dev/iommu_group/type" 2>/dev/null || echo none), page size $(getconf PAGESIZE)"
    say "reset methods: $(cat "$dev/reset_method" 2>/dev/null || echo none)"
    say "kernel log"
    dmesg | grep -iE "nouveau|nvidia|${gpu%.*}" || true
    ;;
  start|compute)
    CXX=${CXX:-$(command -v clang++ || command -v g++)} "$here/build.sh" "$out/windfall-nvidia"
    tool=$out/windfall-nvidia
    unbind
    # Everything changed here goes back at the end.
    undo=()
    # shellcheck disable=SC2317,SC2329  # called by the trap
    cleanup() {
      local i
      for ((i = ${#undo[@]} - 1; i >= 0; i--)); do eval "${undo[i]}" || true; done
    }
    trap cleanup EXIT
    change() { # FILE VALUE
      local old
      old=$(cat "$1")
      [[ "$old" = "$2" ]] && return
      echo "$2" >"$1"
      undo+=("echo '$old' >'$1'")
    }
    # Without a driver Linux may put the card and the bridge above it to sleep.
    change "$(dirname "$(readlink -f "$dev")")/power/control" on
    change "$dev/power/control" on
    if [[ -e "$dev/iommu_group/type" ]]; then change "$dev/iommu_group/type" identity; fi
    pages=/sys/kernel/mm/hugepages/hugepages-2048kB
    change $pages/nr_hugepages $(($(cat $pages/nr_hugepages) + 56))
    [[ $(cat $pages/free_hugepages) -ge 48 ]] || { echo "Linux has only $(cat $pages/free_hugepages) free pages of 2 MiB"; exit 1; }
    mkdir -p "$huge"
    mountpoint -q "$huge" || mount -t hugetlbfs -o pagesize=2M,mode=0700 none "$huge"
    echo 1 >"$dev/enable"
    undo+=("echo 0 >'$dev/enable'")
    say "identify"
    "$tool" identify | tee "$out/identify.txt"
    if grep -q "^GSP firmware is loaded" "$out/identify.txt" || compgen -G "$huge/windfall-nvidia.*" >/dev/null; then
      reset_card
      "$tool" identify
    fi
    say "VBIOS"
    "$tool" save-rom "$out/vbios.rom"
    "$tool" check "$out/vbios.rom" "$fw"
    say "$command"
    mkdir -p "$out/gsp-logs"
    rc=0
    timeout --kill-after=30 120 "$tool" "$command" "$fw" --hold 5 --logs "$out/gsp-logs" || rc=$?
    say "$command ended with $rc"
    "$tool" identify || true
    dmesg | tail -20
    exit "$rc"
    ;;
  restore)
    unbind
    reset_card
    for f in "/sys/bus/pci/devices/${gpu%.*}".*; do basename "$f" >/sys/bus/pci/drivers_probe; done
    sleep 3
    if mountpoint -q "$huge"; then umount "$huge"; fi
    say "driver now $(driver "$dev")"
    ;;
esac

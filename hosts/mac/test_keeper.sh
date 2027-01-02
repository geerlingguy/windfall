#!/bin/bash
# SPDX-License-Identifier: MIT
# windfall-mac start and stop with the real keeper and launchd job, on a Mac without a card: a made-up windfall-amdgpu stands
# in. It doesn't put the Mac to sleep. Don't run it on a Mac whose card runs. Usage: hosts/mac/test_keeper.sh
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
job=user/$(id -u)/org.windfall.mac.keeper
! pgrep -qf 'windfall-keeper ' || { echo "a keeper runs here" >&2; exit 1; }
dir=$(cd "$(mktemp -d)" && pwd -P)
[ ! -e /tmp/windfall-nvidia.lock ] || { echo "/tmp/windfall-nvidia.lock is there: windfall-nvidia ran on this Mac" >&2; exit 1; }
trap 'cat /tmp/windfall-keeper.log; pkill -KILL -f "^$dir/windfall-keeper " || true; launchctl bootout "$job" 2>/dev/null || true; rm -rf "$dir" /tmp/windfall-nvidia.lock' EXIT
"$here/build_keeper.sh" "$dir/windfall-keeper"
cp "$here/windfall-mac" "$here/card.sh" "$dir/"
: >"$dir/firmware.sha256"
echo rom >"$dir/vbios"
cat >"$dir/windfall-amdgpu" <<'END'
#!/bin/bash
here=$(dirname "$0")
case $1 in
gfx-ready) exit 1 ;;
gfx-init) if [ -e "$here/silent" ]; then rm "$here/silent"; echo silent >>"$here/calls"; exit 75; fi
    echo "init ${WINDFALL_ROM:-} ${*:2}" >>"$here/calls" ;;
gfx-stop) sleep 5; echo stop >>"$here/calls" ;; # longer than the 3 s which macOS gives its programs at the end
esac
END
chmod +x "$dir/windfall-amdgpu"
calls() { [ "$(cat "$dir/calls")" = "$1" ] || { echo "FAILED: called"; cat "$dir/calls"; echo "want"; echo "$1"; exit 1; }; rm "$dir/calls"; }
init="init $dir/vbios --fw $dir/firmware --card $dir/gpu.card --pm-limit 100"

cd "$dir"
./windfall-mac start vbios --pm-limit 100
launchctl print "$job" | grep -E 'state|exit timeout'
! ./windfall-mac start vbios 2>/dev/null || { echo "FAILED: started twice"; exit 1; }
./windfall-mac stop
calls "$init
stop"
echo "PASS: start and stop"

mkdir "$dir/bin"
printf '#!/bin/sh\necho "\t\t-\torg.windfall.mac.driver (0.1/816.23.47)\tWindfall\t[terminating for upgrade via delegate]"\n' >"$dir/bin/systemextensionsctl"
chmod +x "$dir/bin/systemextensionsctl"
! PATH="$dir/bin:$PATH" ./windfall-mac start vbios >"$dir/said" 2>&1 || { echo "FAILED: started with the old driver"; exit 1; }
grep "the driver from before the update" "$dir/said"
echo "PASS: an update that isn't finished"

cat >"$dir/bin/ioreg" <<'END'
#!/bin/sh
echo WindfallAccelerator
END
rm "$dir/bin/systemextensionsctl"
chmod +x "$dir/bin/ioreg"
touch "$dir/silent"
PATH="$dir/bin:$PATH" ./windfall-mac start vbios --pm-limit 100 >/dev/null
./windfall-mac stop >/dev/null
calls "silent
$init
stop"
echo "PASS: a card that macOS had to look for anew"

# Its window into its memory is too large for macOS, until the driver has made it smaller. windfall-nvidia does that, and the card is found anew
cat >"$dir/bin/ioreg" <<'END'
#!/bin/sh
here=$(dirname "$0")/..
if [ -e "$here/large" ]; then name=WindfallLargeWindow; else name=WindfallAccelerator; fi
[ "$2" != "$name" ] || echo "+-o $name"
END
printf '#!/bin/sh\nhere=$(dirname "$0")\necho "$*" >>"$here/calls"\n[ -e "$here/stays" ] || rm "$here/large"\n' >"$dir/windfall-nvidia"
chmod +x "$dir/windfall-nvidia"
touch "$dir/large"
PATH="$dir/bin:$PATH" ./windfall-mac start vbios --pm-limit 100 >/dev/null
./windfall-mac stop >/dev/null
calls "shrink-window
$init
stop"
touch "$dir/large" "$dir/stays"
! PATH="$dir/bin:$PATH" ./windfall-mac start vbios >"$dir/said" 2>&1 || { echo "FAILED: started with a window that is too large"; exit 1; }
grep "It didn't work" "$dir/said"
calls shrink-window
rm "$dir/large" "$dir/stays" "$dir/windfall-nvidia"
echo "PASS: a window that is too large for macOS, asked for once each start"

for _ in 1 2 3; do
    ./windfall-mac start vbios --pm-limit 100 >/dev/null
    SECONDS=0
    launchctl bootout "$job" || true # as launchd ends it when the Mac shuts down
    for _ in $(seq 60); do launchctl print "$job" >/dev/null 2>&1 || break; sleep 0.2; done
    echo "the job lasted $SECONDS s"
    calls "$init
stop"
    ! pgrep -qf "^$dir/windfall-keeper " || { echo "FAILED: the job ended before the keeper"; exit 1; }
done
echo "PASS: launchd waited until the card was stopped"

# An Nvidia card, on a Mac that shuts down: macOS has told the server itself to end, and pgrep doesn't work any more
: >"$dir/firmware-nvidia.sha256"
# A card that macOS sees and the driver isn't for. The audio function beside it is no graphics card (ioreg's lines from an M4 mini)
cat >"$dir/bin/ioreg" <<'END'
#!/bin/sh
[ "$2" = IOPCIDevice ] || exit 0
cat <<LIST
+-o display@0  <class IOPCIDevice, id 0x100000aed, registered, matched, active, busy 0 (643 ms), retain 16>
      "vendor-id" = <de100000>
      "class-code" = <00000300>
      "device-id" = <${CARD}0000>
+-o pci10de,22bb@0,1  <class IOPCIDevice, id 0x100000aee, registered, matched, active, busy 0 (156 ms), retain 16>
      "device-id" = <bb220000>
      "class-code" = <00030400>
      "vendor-id" = <de100000>
LIST
END
extension="$dir/Windfall.app/Contents/Library/SystemExtensions/org.windfall.mac.driver.dext"
mkdir -p "$extension"
echo "<string>0x74701002 0x270210de</string>" >"$extension/Info.plist"
! CARD=042d PATH="$dir/bin:$PATH" ./windfall-mac start vbios >"$dir/said" 2>&1 || { echo "FAILED: started a card that isn't supported"; exit 1; }
grep "PCI ID 10de:2d04)" "$dir/said"
[ ! -e "$dir/calls" ] || { echo "FAILED: called"; cat "$dir/calls"; exit 1; }
CARD=0227 PATH="$dir/bin:$PATH" ./windfall-mac start vbios --pm-limit 100 >/dev/null # the driver is for this one
./windfall-mac stop >/dev/null
calls "$init
stop"
CARD=0227 PATH="$dir/bin:$PATH" ./windfall-mac status >"$dir/said" 2>&1 || true # its driver refused it
grep "PCI ID 10de:2702), but Windfall's driver hasn't taken it" "$dir/said"
echo "PASS: a card that isn't supported"

cat >"$dir/windfall-nvidia" <<'END'
#!/bin/bash
echo $$ >/tmp/windfall-nvidia.lock
trap 'sleep 4; echo "stopped, the card is as it was"; echo stopped >>"$(dirname "$0")/calls"; exit' TERM
echo "the card is the kernel's"
while :; do sleep 0.1; done
END
printf '#!/bin/sh\necho "\\"model\\" = \\"NVIDIA made-up card\\""\n' >"$dir/bin/ioreg"
printf '#!/bin/sh\necho "sysmond service not found" >&2\nexit 3\n' >"$dir/bin/pgrep"
cp "$dir/bin/pgrep" "$dir/bin/pkill"
chmod +x "$dir/windfall-nvidia" "$dir/bin/"*
PATH="$dir/bin:$PATH" ./windfall-mac start >/dev/null
kill -TERM "$(cat /tmp/windfall-nvidia.lock)"
launchctl bootout "$job" || true
for _ in $(seq 60); do launchctl print "$job" >/dev/null 2>&1 || break; sleep 0.2; done
calls stopped
tail -n 1 /tmp/windfall-keeper.log | grep 'the card is stopped$'
echo "PASS: an Nvidia card at a shutdown"

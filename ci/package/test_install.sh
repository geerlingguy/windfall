#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# The windfall command from start to end in a scratch folder, on a stand-in kernel image. macOS's own tools are stood
# in for. Usage: test_install.sh WINDFALL_IMAGE MODULE
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
t=$(mktemp -d)
trap 'rm -rf "${t:?}"' EXIT
types=$t/dest/System/Library/CoreServices/CoreTypes.bundle/Contents/Library
mkdir -p "$t/bin" "$t/boot" "$types" "$t/dest/var/run" "$t/pkg/WindfallMetal.bundle/Contents/MacOS" "$t/pkg/AddonDesktop.bundle/Contents/MacOS" \
    "$t/pkg/WindfallSound.driver/Contents/MacOS" "$t/pkg/Windfall.app/Contents/MacOS"
fail() { echo "FAIL $*" >&2; exit 1; }
# id: root; the rest: only note that they ran
printf '#!/bin/sh\n[ "$1" = -u ] && echo 0\n' >"$t/bin/id"
printf '#!/bin/sh\nexit 0\n' | tee "$t/bin/chown" "$t/bin/visudo" "$t/bin/launchctl" >/dev/null
# sudo -H -u tester sh .../desk-agent.sh COMMAND: a mirror from before 2027 is there once $t/old-mirror is
printf '#!/bin/sh\necho "sudo $*" >>"%s/calls"\ncase "$*" in *hand-over) cat "%s/old-mirror" 2>/dev/null ;; esac\n' "$t" "$t" >"$t/bin/sudo"
printf '#!/bin/sh\nshift 2\nexec sha256sum "$@"\n' >"$t/bin/shasum"
# curl -fsSL --retry 3 -o FILE URL: a stand-in firmware file
printf '#!/bin/sh\necho "fetched ${6##*/}" >"$5"\necho fetch >>"%s/fetches"\n' "$t" >"$t/bin/curl"
chmod +x "$t"/bin/*
python3 - "$here" "$t" <<'EOF'
import sys
from pathlib import Path
sys.path.insert(0, sys.argv[1])
import fake_image as fi
t = Path(sys.argv[2])
(t / "boot/kernel_2712.img").write_bytes(fi.build()[0])
for n, kind in (("WindfallMetal", "bundle"), ("AddonDesktop", "bundle"), ("WindfallSound", "driver")):
    (t / f"pkg/{n}.{kind}/Contents/MacOS/{n}").write_bytes(fi.macho(n.encode(), fat=True)[0])
EOF
cp "$t/boot/kernel_2712.img" "$t/host.img"
cp "$1" "$t/pkg/windfall-image"
cp "$2" "$t/pkg/windfall-kernel.so"
cp "$root/package/windfall" "$root"/package/org.windfall.*.plist "$root/renderer/desktop/windfall-desktop" "$root"/amdgpu/desk-a*.sh "$t/pkg/"
for n in a b; do printf '%s  %s\n' "$(echo "fetched $n.bin" | sha256sum | cut -d' ' -f1)" "$n.bin"; done >"$t/pkg/firmware.sha256"
printf '%s  gsp.bin\n' "$(echo "fetched gsp.bin" | sha256sum | cut -d' ' -f1)" >"$t/pkg/nvidia.sha256"
echo 2 >"$t/nvidia" # what `ready` says: no such card
printf '#!/bin/sh\n[ "$1" != ready ] || exit "$(cat "%s/nvidia")"\necho "nvidia $*" >>"%s/calls"\n' "$t" "$t" >"$t/pkg/windfall-nvidia"
printf '#!/bin/sh\n[ "$1" != gfx-ready ] || exit 1\necho "tool $*" >>"%s/calls"\n' "$t" >"$t/pkg/windfall-amdgpu"
cp "$t/pkg/windfall-amdgpu" "$t/pkg/windfall-metal-test"
echo encoder >"$t/pkg/WindfallVideo.dylib"
echo icon >"$t/pkg/Windfall.app/Contents/MacOS/Windfall"
chmod +x "$t/pkg/windfall-amdgpu" "$t/pkg/windfall-nvidia" "$t/pkg/windfall"
echo 1.0 >"$t/pkg/VERSION"
export PATH="$t/bin:$PATH" WINDFALL_DESTDIR="$t/dest" WINDFALL_BOOT="$t/boot" SUDO_USER=tester
inst=$t/dest/usr/local/windfall
says() { grep -q "$1" <<<"$("$inst/windfall" status)"; }

"$t/pkg/windfall" install --gfx-init "--power-limit 110" >/dev/null || fail install
cmp -s "$t/boot/kernel_2712.img" "$t/host.img" && fail "the kernel did not change"
code=AddonDesktop.bundle/Contents/MacOS/AddonDesktop
cmp -s "$types/$code" "$t/pkg/$code" || fail "no plug-in where Safari may load it"
[ "$t/dest$(readlink "$t/dest/Library/GPUBundles/$code")" = "$types/$code" ] || fail "the bundle's link"
[ -f "$t/dest/Library/Audio/Plug-Ins/HAL/WindfallSound.driver/Contents/MacOS/WindfallSound" ] || fail "no sound plug-in"
[ -f "$t/dest/Applications/Windfall.app/Contents/MacOS/Windfall" ] || fail "no icon for the menu bar"
for n in Daemons/org.windfall.{card,audio,video,nvidia,load} Agents/org.windfall.menu; do
    python3 -c 'import plistlib, sys; plistlib.load(open(sys.argv[1], "rb"))' "$t/dest/Library/Launch$n.plist" || fail "$n.plist"
done
says "Windfall 1.0 is installed" || fail status
# shellcheck disable=SC2016
[ "$("$inst/windfall" video sh -c 'echo "$DYLD_INSERT_LIBRARIES"')" = "$inst/WindfallVideo.dylib" ] || fail video
"$inst/windfall" start >/dev/null
grep -q -- "tool gfx-init --fw firmware --card card.txt --power-limit 110" "$t/calls" || fail "start: $(cat "$t/calls")"
[ ! -e "$t/dest/var/run/windfall-start.lock" ] || fail "lock left behind"

# an Nvidia card: a job of its own fetches its firmware and starts it, and AMD's tool stays away from it
"$inst/windfall" serve-nvidia >/dev/null || fail "serve-nvidia without such a card"
! grep -q "^nvidia" "$t/calls" || fail "windfall-nvidia ran without a card"
! "$inst/windfall" nvidia identify >/dev/null 2>&1 || fail "nvidia without a card"
# one that the kernel module could not take: the reason is shown, and AMD's jobs leave it alone
printf '#!/bin/sh\necho %s\n' "'      \"WindfallState\" = \"less than 128 MiB\"'" >"$t/bin/ioreg"
chmod +x "$t/bin/ioreg"
[[ "$("$inst/windfall" serve-nvidia)" == *": less than 128 MiB" ]] || fail "serve-nvidia doesn't say why"
[[ "$("$inst/windfall" nvidia identify 2>&1)" == *"less than 128 MiB"* ]] || fail "nvidia doesn't say why"
lines=$(wc -l <"$t/calls")
! "$inst/windfall" start >/dev/null 2>&1 || fail "start on an Nvidia card without a service"
[ "$(wc -l <"$t/calls")" = "$lines" ] || fail "windfall-amdgpu ran on an Nvidia card without a service"
rm "$t/bin/ioreg"
echo 1 >"$t/nvidia"
lines=$(wc -l <"$t/calls")
! "$inst/windfall" start >/dev/null 2>&1 || fail "start on an Nvidia card"
[ "$(wc -l <"$t/calls")" = "$lines" ] || fail "windfall-amdgpu ran on an Nvidia card"
"$inst/windfall" serve-nvidia >/dev/null || fail serve-nvidia
[ "$(tail -1 "$t/calls")" = "nvidia serve $inst/nvidia-firmware" ] || fail "serve-nvidia: $(tail -1 "$t/calls")"
[ "$(cat "$inst/nvidia-firmware/gsp.bin")" = "fetched gsp.bin" ] || fail "no Nvidia firmware"
says "the card is not running" || fail "status of an Nvidia card that doesn't run"
echo 0 >"$t/nvidia"
says "the card is running" || fail "status of an Nvidia card"
"$inst/windfall" nvidia start --clocks max >/dev/null || fail "nvidia start"
"$inst/windfall" serve-nvidia >/dev/null || fail "serve-nvidia with options"
! SUDO_USER=root "$inst/windfall" mirror on >/dev/null 2>&1 || fail "AMD's mirror with an Nvidia card"
[ "$(tail -1 "$t/calls")" = "nvidia serve $inst/nvidia-firmware --clocks max" ] || fail "options: $(tail -1 "$t/calls")"
echo 2 >"$t/nvidia"
[ "$(wc -l <"$t/fetches")" = 3 ] || fail "fetched again: $(wc -l <"$t/fetches")"

echo 1.1 >"$t/pkg/VERSION"
# as an install from before 2026-12 leaves it
mv "$inst/firmware" "$inst/polaris-fw"
mkdir "$inst/PectinPolaris.bundle" "$t/dest/Library/GPUBundles/PectinPolaris.bundle"
touch "$inst/polaris-metal-test"
"$t/pkg/windfall" install >/dev/null || fail update
says "Windfall 1.1 is installed" || fail "status after the update"
[ -f "$inst/gfx-init.args" ] || fail "the update lost the settings"
[ "$(wc -l <"$t/fetches")" = 3 ] || fail "the update fetched the firmware again"
left=$(find "$t/dest" -name 'PectinPolaris*' -o -name 'polaris-*')
[ -z "$left" ] || fail "old names after the update: $left"

cp "$t/host.img" "$t/boot/kernel_2712.img" # as a host update leaves it
says "run sudo windfall install" || fail "no hint after a host update"
"$inst/windfall" install >/dev/null || fail "install again from the installed copy"
says "Windfall 1.1 is installed" || fail "status after a host update"

# BOOT not mounted, and held for the first tries to unmount it
printf '#!/bin/sh\n' >"$t/bin/sleep"
cat >"$t/bin/diskutil" <<EOF
#!/bin/sh
case \$1 in
list) echo "1: EFI BOOT 1.0 GB disk0s2" ;;
mount) touch "$t/mounted" ;;
unmount)
    echo try >>"$t/unmounts"
    [ "\$(wc -l <"$t/unmounts")" -ge "\$(cat "$t/free-at")" ] || { echo "in use by mdsync"; exit 1; }
    rm "$t/mounted" ;;
esac
EOF
cat >"$t/bin/plutil" <<EOF
#!/bin/sh
case \$2 in
APFS*) echo disk0s3 ;;
MountPoint) [ ! -e "$t/mounted" ] || echo "$t/boot" ;;
esac
EOF
chmod +x "$t"/bin/*
echo 3 >"$t/free-at"
WINDFALL_BOOT='' "$inst/windfall" status >"$t/out" 2>&1 || fail "status with BOOT held: $(cat "$t/out")"
grep -q "Windfall 1.1 is installed" "$t/out" || fail "status after mounting BOOT"
[ ! -e "$t/mounted" ] || fail "BOOT is still mounted"
! grep -q "still mounted" "$t/out" || fail "a warning although BOOT was unmounted"
echo 99 >"$t/free-at"
WINDFALL_BOOT='' "$inst/windfall" status >"$t/out" 2>&1 || fail "status with BOOT held for good"
grep -q "disk0s2 is still mounted: in use by mdsync" "$t/out" || fail "no warning that BOOT is still mounted"
rm "$t/bin/sleep" "$t/bin/diskutil" "$t/bin/plutil"

printf '#!/bin/sh\necho "renderer $* $AC_WINDFALL_HEAP_MB" >>"%s/calls"\n' "$t" >"$inst/malum_gpud"
chmod +x "$inst/malum_gpud"
list="$t/dest/Library/GPUBundles/addon-apps"
! "$inst/windfall" apps Maps >/dev/null 2>&1 || fail "apps without a card's description"
[ ! -e "$list" ] || fail "a list of apps after a failure"
echo card >"$inst/card.txt"
"$inst/windfall" apps Maps "Photo Booth" >/dev/null || fail apps
[ "$(cat "$list")" = "Maps
Photo Booth" ] || fail "the list of apps"
says "apps drawn by the card: Maps,Photo Booth" || fail "status of apps"
python3 -c 'import plistlib, sys; plistlib.load(open(sys.argv[1], "rb"))' \
    "$t/dest/Library/LaunchDaemons/org.windfall.apps.plist" || fail apps.plist
"$inst/windfall" serve-apps >/dev/null || fail serve-apps
[ "$(tail -1 "$t/calls")" = "renderer --apps 256" ] || fail "the apps' renderer: $(tail -1 "$t/calls")"
"$inst/windfall" apps Maps Safari >/dev/null || fail "apps with Safari"
[ "$(tail -1 "$list")" = com.apple.WebKit.GPU ] || fail "Safari's own process isn't on the list"
"$inst/windfall" apps all >/dev/null || fail "apps all"
[ "$(cat "$list")" = "*" ] || fail "the list of all apps"
"$inst/windfall" apps off >/dev/null || fail "apps off"
[ ! -e "$list" ] && [ ! -e "$t/dest/Library/LaunchDaemons/org.windfall.apps.plist" ] || fail "apps off left something"
"$inst/windfall" serve-apps >/dev/null || fail "serve-apps when off"
# an Nvidia card: its own renderer, and no description of the card
rm "$inst/card.txt"
echo 0 >"$t/nvidia"
! "$inst/windfall" apps Maps >/dev/null 2>&1 || fail "apps without the renderer for Nvidia cards"
printf '#!/bin/sh\necho "nvidia renderer $* $RWA_ZINK $MALUM_APP_SPARES" >>"%s/calls"\n' "$t" >"$inst/malum_gpud-nvidia"
chmod +x "$inst/malum_gpud-nvidia"
"$inst/windfall" apps Maps >/dev/null || fail "apps on an Nvidia card"
"$inst/windfall" serve-apps >/dev/null || fail "serve-apps on an Nvidia card"
[ "$(tail -1 "$t/calls")" = "nvidia renderer --apps any 2" ] || fail "the Nvidia renderer: $(tail -1 "$t/calls")"
# the desktop on it: windfall-desktop's own job, with sudo and the paths replaced
sed -e "s|^ROOT=.*|ROOT=$inst|; s|^FLAG=.*|FLAG=$t/dest/Library/GPUBundles/windfall-desktop.on|; s|sudo -n -u _windowserver ||; s|^FRAMES=[^ ]*|FRAMES=$t/frames|; s|sleep 0.5|:|" \
    "$inst/windfall-desktop" >"$t/desktop-job"
touch "$t/dest/Library/GPUBundles/windfall-desktop.on"
[[ "$(bash "$t/desktop-job" run)" == *"no monitor on the Nvidia card"* ]] || fail "the desktop without a monitor on the Nvidia card"
touch "$t/frames"
bash "$t/desktop-job" run >/dev/null || fail "the desktop on an Nvidia card"
[[ "$(tail -1 "$t/calls")" == "nvidia renderer "*"QuartzCore"*" $inst/pipelines.bin "*" any "* ]] || fail "the desktop's renderer: $(tail -1 "$t/calls")"
[[ "$("$inst/windfall" nvidia stop 2>&1)" == *"draws the desktop"* ]] || fail "nvidia stop under the desktop"
rm "$t/dest/Library/GPUBundles/windfall-desktop.on"
echo 2 >"$t/nvidia"
echo card >"$inst/card.txt"
"$inst/windfall" apps Maps >/dev/null || fail "apps again" # for uninstall

"$inst/windfall" mirror on >/dev/null || fail "mirror on"
job=$t/dest/Library/LaunchDaemons/org.windfall.mirror.plist
python3 -c 'import plistlib, sys; plistlib.load(open(sys.argv[1], "rb"))' "$job" || fail "the mirror's job"
[ ! -e "$inst/mirror/connector" ] || fail "mirror on: a connector"
"$inst/windfall" mirror on 2 1920x1080@60 >/dev/null || fail "mirror on one connector"
[ "$(cat "$inst/mirror/connector")" = "2 1920x1080@60" ] || fail "mirror on 2"
! "$inst/windfall" mirror on two >/dev/null 2>&1 || fail "mirror on a connector that is no number"
"$t/pkg/windfall" install >/dev/null || fail "update with the mirror on"
[ "$("$inst/pectin-amdgpu" x; tail -1 "$t/calls")" = "tool x" ] || fail "the old name does not run the tool"
[ "$(cat "$inst/mirror/connector")" = "2 1920x1080@60" ] && [ -f "$job" ] || fail "the update lost the mirror's connector"
"$inst/windfall" mirror off >/dev/null || fail "mirror off"
[ ! -e "$job" ] && [ ! -e "$inst/mirror" ] || fail "mirror off left the job"
"$t/pkg/windfall" install >/dev/null || fail "update with the mirror off"
[ ! -e "$job" ] || fail "an update turned the mirror on"
# a login item and its right to run the tool, from before 2027
mkdir -p "$t/dest/etc/sudoers.d"
touch "$t/dest/etc/sudoers.d/windfall"
echo "1 edid" >"$t/old-mirror"
"$t/pkg/windfall" install >/dev/null || fail "update with the old mirror"
[ "$(cat "$inst/mirror/connector")" = "1 edid" ] && [ -f "$job" ] || fail "the old mirror was not taken over"
rm "$t/old-mirror"
agents="$t/home/Library/LaunchAgents"
# a login item from before 2026-12, with the old names
mkdir -p "$t/home/Library/Application Support/pectin" "$agents"
echo old >"$t/home/Library/Application Support/pectin/desk-auto.sh"
echo "org.pectin.desk-mirror $t/home/Library/Application Support/pectin/desk-auto.sh /usr/local/windfall/pectin-amdgpu pectin-desk.log" \
    >"$agents/org.pectin.desk-mirror.plist"
echo 2 >"$t/home/Library/Application Support/pectin/connector"
[ "$(HOME="$t/home" sh "$inst/desk-agent.sh" hand-over)" = 2 ] || fail "desk-agent hand-over"
[ -z "$(ls "$agents")" ] || fail "the old login item is still there"
! HOME="$t/home" sh "$inst/desk-agent.sh" hand-over || fail "desk-agent hand-over without an item"

# the mirror's connector: what desk-auto.sh runs until the mirror ends, with two monitors connected
mkdir "$t/desk"
printf '#!/bin/sh\nexec "$@"\n' >"$t/desk/sudo"
cat >"$t/desk/windfall-amdgpu" <<EOF
#!/bin/sh
echo "\$*" >>"$t/desk/ran"
case "\$*" in
*info) printf 'Connector 1: DisplayPort, link 4, monitor present\nConnector 2: DisplayPort, link 1, monitor present\n' ;;
*displays*) [ -e "$t/many" ] || exit 3 # no: this card or kernel has no display for each monitor
    kill \$(cat "$t/desk/pid") ;;
*desktop*) kill \$(cat "$t/desk/pid") ;;
esac
EOF
chmod +x "$t/desk"/*
mirrors() { # what it ran
    : >"$t/desk/ran"
    HOME="$t/home" PATH="$t/desk:$PATH" timeout 60 sh -c 'echo $$ >"$1/pid"; exec sh "$2" --scanout-only "$1/windfall-amdgpu"' - \
        "$t/desk" "$inst/desk-auto.sh" >/dev/null 2>&1 || true
    grep -v gfx-ready "$t/desk/ran" | paste -sd'|'
}
PATH="$t/desk:$PATH" HOME="$t/home" sh "$inst/desk-agent.sh" install --connector "2 1920x1080@60" /x/windfall-amdgpu >/dev/null
want="displays --fw firmware --connector 2 --mode 1920x1080@60|--connector 2 info|modeset --fw firmware --connector 2 --crtc 0 --mode 1920x1080@60|--connector 2 desktop --fps 60 --scanout"
got=$(mirrors)
[ "$got" = "$want" ] || fail "mirror on connector 2: $got"
PATH="$t/desk:$PATH" HOME="$t/home" sh "$inst/desk-agent.sh" install /x/windfall-amdgpu >/dev/null
want="displays --fw firmware|info|modeset --fw firmware --connector 1 --crtc 0 --mode edid|modeset --fw firmware --connector 2 --crtc 1 --mode edid|desktop --fps 60 --scanout"
got=$(mirrors)
[ "$got" = "$want" ] || fail "mirror on every connector: $got"
mkdir -p "$t/settings"
echo 1 >"$t/settings/connector"
got=$(WINDFALL_MIRROR="$t/settings" mirrors)
[[ "$got" == "displays --fw firmware --connector 1|"* ]] || fail "the settings of windfall mirror: $got"
touch "$t/many"
got=$(mirrors)
[ "$got" = "displays --fw firmware" ] || fail "a display for each monitor: $got"

head -c 2000000 /dev/zero >"$t/pkg/windfall-kernel.so" # a bad package changes nothing
cp "$t/boot/kernel_2712.img" "$t/before.img"
! "$t/pkg/windfall" install >/dev/null 2>&1 || fail "installed a broken module"
cmp -s "$t/boot/kernel_2712.img" "$t/before.img" || fail "a failed install changed the kernel"

mkdir "$t/full"
printf '#!/bin/sh\necho header\necho "disk 1 1 10 99%% /"\n' >"$t/full/df"
chmod +x "$t/full/df"
! PATH="$t/full:$PATH" "$inst/windfall" install >"$t/out" 2>&1 || fail "installed on a full BOOT"
grep -q "free space" "$t/out" || fail "full BOOT: $(cat "$t/out")"
cmp -s "$t/boot/kernel_2712.img" "$t/before.img" || fail "a full BOOT changed the kernel"
[ ! -e "$t/boot/kernel_2712.img.new" ] || fail "a new kernel was left on BOOT"

"$inst/windfall" uninstall >/dev/null || fail uninstall
cmp "$t/boot/kernel_2712.img" "$t/host.img" || fail "uninstall must give back the host's kernel"
left=$(find "$t/dest" "$t/boot" \( -type f -o -type l \) | grep -v kernel_2712.img || true)
[ -z "$left" ] || fail "left behind: $left"
echo "PASS: install, settings, start, update, host update, apps, mirror, failed install, full BOOT, uninstall"

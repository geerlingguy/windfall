#!/bin/bash
# SPDX-License-Identifier: MIT
# On GitHub's throwaway Mac only: approves our own extension by editing macOS's list (SIP is off there), then asks who sees the GPU.
set -u
[ "${GITHUB_ACTIONS:-}" = true ] || { echo "only for GitHub's Mac"; exit 1; }
cd "$(dirname "$0")/../../../build/gpu-list" || exit 1
all() {
    ./trust AppleParavirtGPUMetalIOGPUFamily GpuListMetal
    echo "-- own program:"; ./list; echo "-- hardened runtime:"; ./list-hardened; echo "-- hardened, library validation:"; ./list-lv
    for a in ListApp Sandboxed; do open -W ./$a.app; done
    echo "-- Apple's program:"; system_profiler SPDisplaysDataType | grep -E '^    [^ ]|Metal'
}
cp ../../hosts/mac/gpu-list/crash.py .
ws=$(pgrep -x WindowServer); echo "WindowServer $ws"
echo "== before"; all
# PLUGIN: none, all (the plug-in gives every program a device) or apps (every program but WindowServer)
if [ "$PLUGIN" != none ]; then
    sudo cp -R GpuListMetal.bundle /Library/GPUBundles/; sudo chown -R root:wheel /Library/GPUBundles/GpuListMetal.bundle
fi
if [ "$PLUGIN" = all ]; then sudo touch /Library/GPUBundles/gpulist-all; fi
log stream --style compact --predicate 'eventMessage BEGINSWITH "gpulist" OR (process == "kernel" AND (eventMessage CONTAINS "GpuList" OR eventMessage BEGINSWITH "DK" OR eventMessage CONTAINS "gpulist.driver")) OR (process == "WindowServer" AND messageType >= 16) OR process IN {"ReportCrash", "loginwindow"} AND messageType >= 16' | cut -c1-300 | grep --line-buffered -v "System Policy" & disown -a
sudo cp -R GpuList.app /Applications/
/Applications/GpuList.app/Contents/MacOS/Windfall install >install.log 2>&1 &
for _ in $(seq 20); do sleep 1; [ -s install.log ] && break; done; cat install.log; systemextensionsctl list
DB=/Library/SystemExtensions/db.plist
pkill -f MacOS/Windfall
edit() { # changes macOS's list while its daemon is down: STATE NEWSTATE. The other boot ID makes the daemon do what it does after a restart
    sudo plutil -convert xml1 -o /tmp/db.plist $DB; sudo sed -i '' "s/>$1</>$2</" /tmp/db.plist
    sudo plutil -replace bootUUID -string "$(uuidgen)" /tmp/db.plist; sudo plutil -convert binary1 /tmp/db.plist
    sudo killall -9 sysextd; sudo cp /tmp/db.plist $DB; sleep 1; systemextensionsctl list
}
found() { ioreg -r -n GpuListDriver -w0 -d1 | grep -c GpuListDriver; }
wait_for() { for _ in $(seq 8); do sleep 1; [ "$(found)" != 0 ] && break; done; echo "running after $1: $(found)"; }
pause() { sudo kill "-$1" "$(pgrep -x WindowServer)"; echo "$(date +%T) WindowServer: $1"; }
direct() {
    for p in ./list ./list-hardened ./list-lv ./ListApp.app/Contents/MacOS/ListApp ./Sandboxed.app/Contents/MacOS/ListApp; do echo "-- $p"; $p; done
}
echo "== the first look"
for f in /Library/Logs/DiagnosticReports/*.ips ~/Library/Logs/DiagnosticReports/*.ips; do touch "/tmp/seen-${f##*/}"; done
(for _ in $(seq 100); do sleep .3; for f in /Library/Logs/DiagnosticReports/*.ips ~/Library/Logs/DiagnosticReports/*.ips; do
    if [ -f "$f" ] && [[ $f != *Jetsam* ]] && [ ! -e "/tmp/seen-${f##*/}" ]; then touch "/tmp/seen-${f##*/}"; echo "CRASH $f"; sudo tail -n +2 "$f" | python3 crash.py; fi; done; done) & disown -a
[ "$PLUGIN" = all ] && pause STOP
edit activated_waiting_for_user activated_enabling
wait_for enabling; direct; sleep 3; echo "WindowServer $(pgrep -x WindowServer)"
[ "$PLUGIN" = all ] && { pause CONT; sleep 10; }
ioreg -r -n GpuListDriver -l -w0 | head -90; ioclasscount IOAccelerator; ls -t ~/Library/Logs/DiagnosticReports /Library/Logs/DiagnosticReports | head -20
echo "== after"; all
echo "IOAccelerator matching:"; ioreg -r -c IOAccelerator -w0 -d1 | grep class
echo "WindowServer before $ws, now $(pgrep -x WindowServer)"
log show --last 3m --info --style compact --predicate 'eventMessage BEGINSWITH "gpulist" OR (process IN {"kernel", "amfid", "syspolicyd", "kernelmanagerd"} AND eventMessage CONTAINS[c] "gpulist")' | grep -v "System Policy" | cut -c1-330 | tail -50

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
ws=$(pgrep -x WindowServer); echo "WindowServer $ws"
echo "== before"; all
sudo cp -R GpuListMetal.bundle /Library/GPUBundles/; sudo chown -R root:wheel /Library/GPUBundles/GpuListMetal.bundle
sudo cp -R GpuList.app /Applications/
/Applications/GpuList.app/Contents/MacOS/Windfall install >install.log 2>&1 &
for _ in $(seq 20); do sleep 1; [ -s install.log ] && break; done; cat install.log; systemextensionsctl list
DB=/Library/SystemExtensions/db.plist
kill %1 2>/dev/null; pkill -f MacOS/Windfall
sudo plutil -convert xml1 -o /tmp/db.plist $DB; sudo sed -i '' 's/activated_waiting_for_user/activated_enabled/' /tmp/db.plist
sudo plutil -convert binary1 /tmp/db.plist; sudo killall -9 sysextd; sudo cp /tmp/db.plist $DB; sudo plutil -p $DB | grep state; sleep 1
systemextensionsctl list
/Applications/GpuList.app/Contents/MacOS/Windfall install >install2.log 2>&1 &
sleep 8; cat install2.log; systemextensionsctl list; sudo plutil -p $DB | grep state
kmutil showloaded --list-only 2>/dev/null | grep -c . ; kmutil inspect -h >/dev/null 2>&1
found() { ioreg -r -n GpuListDriver -w0 -d1 | grep -c GpuListDriver; }
echo "running: $(found)"
sudo killall -9 kernelmanagerd; sleep 1; sudo kmutil load -b org.windfall.gpulist.driver; echo "load by name: $?"; sleep 4; echo "running: $(found)"
D=$(ls -d /Library/SystemExtensions/*/org.windfall.gpulist.driver.dext); echo "$D"
sudo kmutil load -p "$D"; echo "load by path: $?"; sleep 4; echo "running: $(found)"
log show --last 1m --info --style compact --predicate 'process == "kernelmanagerd" OR (process == "kernel" AND (eventMessage CONTAINS "gpulist" OR eventMessage CONTAINS "GpuList" OR eventMessage BEGINSWITH "DK"))' | grep -v "System Policy" | cut -c1-260 | tail -60
ioreg -r -n GpuListDriver -l -w0 | head -60
echo "== after"; all
echo "IOAccelerator matching:"; ioreg -r -c IOAccelerator -w0 -d1 | grep class
echo "WindowServer before $ws, now $(pgrep -x WindowServer)"
log show --last 3m --info --style compact --predicate 'eventMessage BEGINSWITH "gpulist" OR (process IN {"kernel", "amfid", "syspolicyd", "kernelmanagerd"} AND eventMessage CONTAINS[c] "gpulist")' | grep -v "System Policy" | cut -c1-330 | tail -50

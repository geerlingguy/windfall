#!/bin/bash
# SPDX-License-Identifier: MIT
# Is the card in every program's list of GPUs, from its start to its stop? Only for GitHub's Mac, a virtual machine that is thrown away:
# this allows the driver extension by editing macOS's own list. Usage: try.sh PACKAGE, the unpacked windfall-mac.tar.gz
set -euo pipefail
[ "${GITHUB_ACTIONS:-}" = true ] || { echo "only for GitHub's Mac" >&2; exit 1; }
HERE="$(cd "$(dirname "$0")" && pwd)"
PROJECT="$(cd "$HERE/../../.." && pwd)"
PACKAGE="$(cd "$1" && pwd)"
OUT="$PROJECT/build/stand-in"
failures=0
mkdir -p "$OUT"
WINDFALL_STAND_IN=1 "$HERE/../build.sh" >"$OUT/build.log" 2>&1 || { cat "$OUT/build.log"; exit 1; }

cd "$OUT"
xcrun clang -fobjc-arc -Wall -Wextra -Werror -Wno-deprecated-declarations -I"$PROJECT/include" "$HERE/program.m" -framework Foundation -framework IOKit -framework Metal -o plain
cp plain hardened; codesign -fs - -o runtime hardened
A=Sandboxed.app/Contents; mkdir -p $A/MacOS; cp plain $A/MacOS/Sandboxed; plutil -create xml1 $A/Info.plist
plutil -insert CFBundleExecutable -string Sandboxed $A/Info.plist
plutil -insert CFBundleIdentifier -string org.windfall.stand-in $A/Info.plist
plutil -insert CFBundlePackageType -string APPL $A/Info.plist
echo '{"com.apple.security.app-sandbox":true}' | plutil -convert xml1 -o sandbox.plist -
codesign -fs - -o runtime --entitlements sandbox.plist Sandboxed.app

expect() { # CARDS WHAT COMMAND...
    local cards=$1 what=$2 out; shift 2
    out=$("$@" 2>&1) || out="$out (exit $?)"
    echo "$what: $out"
    grep -q "cards: $cards\$" <<<"$out" || { echo "FAILED: $what should list $cards"; failures=$((failures + 1)); }
}
everyone() { expect "$1" plain ./plain; expect "$1" hardened ./hardened; expect "$1" sandboxed ./$A/MacOS/Sandboxed; }

reports() { find ~/Library/Logs/DiagnosticReports /Library/Logs/DiagnosticReports -name '*.ips' ! -name '*Jetsam*' 2>/dev/null | sort; }
reports >before.txt

sudo cp -R "$PROJECT/build/mac/Windfall.app" /Applications/
"$PACKAGE/windfall-mac" list on
desktop=$(pgrep -x WindowServer)
/Applications/Windfall.app/Contents/MacOS/Windfall install >install.log 2>&1 & asks=$!
for _ in $(seq 30); do sleep 1; ! grep -q Allow install.log || break; done
cat install.log
kill $asks
DB=/Library/SystemExtensions/db.plist # its daemon starts the extension when it finds this after a "restart"
sudo plutil -convert xml1 -o db.plist $DB
sudo sed -i '' 's/>activated_waiting_for_user</>activated_enabling</' db.plist
sudo plutil -replace bootUUID -string "$(uuidgen)" db.plist
sudo plutil -convert binary1 db.plist
sudo killall -9 sysextd; sudo cp db.plist $DB
for _ in $(seq 20); do sleep 1; systemextensionsctl list >/dev/null; [ -z "$(ioreg -rn WindfallAccelerator)" ] || break; done
systemextensionsctl list

echo "== the driver has the card, not started"; everyone 0
rm -f enough; ./plain watch enough >watch.log 2>&1 & watcher=$!
sleep 2
./plain start; sleep 2
ioreg -rn WindfallMetalEntry -w0
echo "== started"; everyone 1
# macOS's own programs run as arm64e, and died in a plug-in with an arm64e part of relabelled arm64 code. This one asks as any other:
APPLE='ObjC.import("Metal"); ObjC.bindFunction("MTLCopyAllDevices", ["id", []]); "cards: " + ($.MTLCopyAllDevices().count - 1)'
expect 0 "macOS's osascript" osascript -l JavaScript -e "$APPLE"
echo "== several at once"
for i in 1 2 3 4; do ./plain >"many.$i" 2>&1 & done; wait %3 %4 %5 %6 2>/dev/null || true; sleep 1
for i in 1 2 3 4; do expect 1 "number $i" cat "many.$i"; done
echo "== windfall-mac run"; expect 1 run "$PACKAGE/windfall-mac" run ./plain
WINDFALL_DEFAULT_DEVICE=1 expect 1 "run, as the default" "$PACKAGE/windfall-mac" run ./plain
echo "== stopped"; ./plain stop; sleep 2; everyone 0
touch enough; wait $watcher || true
echo "== a program that was open all the time"; cat watch.log
for what in Added Removed; do grep -q "told: Windfall stand-in MTLDeviceWas$what" watch.log || { echo "FAILED: it wasn't told ($what)"; failures=$((failures + 1)); }; done
echo "== started again"; ./plain start; sleep 2; everyone 1
echo "== list off"; "$PACKAGE/windfall-mac" list off; everyone 0
# macOS's own programs are told of the card too
sleep 10 # a report comes a little after its crash
reports | comm -13 before.txt - >crashed.txt
if [ -s crashed.txt ]; then
    echo "FAILED: $(wc -l <crashed.txt) programs crashed:"; sed 's|.*/||; s/-20[0-9-]*\.ips$//' crashed.txt | sort | uniq -c
    failures=$((failures + 1))
fi
[ "$(pgrep -x WindowServer)" = "$desktop" ] || { echo "FAILED: the desktop restarted"; failures=$((failures + 1)); }
log show --last 3m --style compact --predicate 'eventMessage BEGINSWITH "windfall: "' | tail -20
[ $failures = 0 ] || { echo "$failures failed"; exit 1; }

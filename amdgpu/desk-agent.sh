#!/bin/sh
# Runs desk-auto.sh as a background login item (a LaunchAgent), so the card mirrors the
# Pi's desktop with no Terminal window open:
#   sh desk-agent.sh install [--connector "N [MODE]"] [--gfx-init "ARGS"] [path to windfall-amdgpu, default ~/windfall-amdgpu]
#   sh desk-agent.sh update      new desk-auto.sh for an installed item, used from its next start
#   sh desk-agent.sh uninstall | restart | status
# The agent uses `desktop --scanout`, which needs no Screen Recording permission, so it
# works outside Terminal. With --gfx-init, the agent runs `sudo windfall-amdgpu gfx-init ARGS`
# (from the tool's folder) once the card is up after each boot; without it, run gfx-init by hand
# and the agent waits. --connector shows the desktop on that connector only, for example "2 1920x1080@60"; without it,
# on every one with a display (on a Navi card the first). Log: ~/Library/Logs/windfall-desk.log
set -eu
label=org.windfall.desk-mirror
plist=$HOME/Library/LaunchAgents/$label.plist
domain=gui/$(id -u)
here=$(cd "$(dirname "$0")" && pwd)
support="$HOME/Library/Application Support/windfall"
script=$support/desk-auto.sh

# An item from before 2026-12 has the old names: it gets the new ones, and the loaded one runs on until the next login.
old=org.pectin.desk-mirror
oldplist=$HOME/Library/LaunchAgents/$old.plist
rename_old() {
    [ -f "$oldplist" ] || return 0
    [ -e "$support" ] || [ ! -d "$HOME/Library/Application Support/pectin" ] ||
        mv "$HOME/Library/Application Support/pectin" "$support"
    sed -e "s|$old|$label|" -e 's|Application Support/pectin/|Application Support/windfall/|' \
        -e 's|pectin-desk\.log|windfall-desk.log|' "$oldplist" >"$plist"
    rm -f "$oldplist"
}

case ${1:-status} in
install)
    shift
    launchctl bootout "$domain/$old" 2>/dev/null || true
    rename_old
    mkdir -p "$support"
    if [ "${1:-}" = --connector ]; then
        printf '%s\n' "${2:?--connector needs its number, and a mode if you like, in one string}" >"$support/connector"
        shift 2
    else
        rm -f "$support/connector"
    fi
    if [ "${1:-}" = --gfx-init ]; then
        printf '%s\n' "${2:?--gfx-init needs its arguments in one string}" >"$support/gfx-init.args"
        shift 2
    else
        rm -f "$support/gfx-init.args"
    fi
    tool=${1:-$HOME/windfall-amdgpu}
    case $tool in /*) ;; *) tool=$(pwd)/$tool ;; esac
    mkdir -p "$HOME/Library/LaunchAgents" "$HOME/Library/Logs"
    cp "$here/desk-auto.sh" "$script"
    cat >"$plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>Label</key><string>$label</string>
    <key>ProgramArguments</key>
    <array>
        <string>/bin/sh</string>
        <string>$script</string>
        <string>--scanout-only</string>
        <string>$tool</string>
    </array>
    <key>RunAtLoad</key><true/>
    <key>KeepAlive</key><true/>
    <key>ThrottleInterval</key><integer>10</integer>
    <key>ProcessType</key><string>Interactive</string>
    <key>StandardOutPath</key><string>$HOME/Library/Logs/windfall-desk.log</string>
    <key>StandardErrorPath</key><string>$HOME/Library/Logs/windfall-desk.log</string>
</dict>
</plist>
EOF
    launchctl bootout "$domain/$label" 2>/dev/null || true
    launchctl bootstrap "$domain" "$plist"
    echo "installed $label ($plist)"
    ;;
update)
    rename_old
    [ -f "$script" ] || exit 0
    cp "$here/desk-auto.sh" "$script.new"
    mv "$script.new" "$script" # a running sh goes on reading the old file
    ;;
uninstall)
    launchctl bootout "$domain/$old" 2>/dev/null || true
    rename_old
    launchctl bootout "$domain/$label" 2>/dev/null || true
    rm -f "$plist"
    echo "removed $label"
    ;;
restart)
    launchctl kickstart -k "$domain/$label"
    ;;
status)
    launchctl print "$domain/$label" 2>/dev/null | grep -E '^\s*(state|pid|last exit code) =' || echo "$label is not loaded"
    tail -n 5 "$HOME/Library/Logs/windfall-desk.log" 2>/dev/null || true
    ;;
*)
    echo "usage: $0 install [--connector \"N [MODE]\"] [windfall-amdgpu path] | update | uninstall | restart | status" >&2
    exit 2
    ;;
esac

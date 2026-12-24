#!/bin/sh
# Mirror the Pi's main display to every card output with a display plugged in.
#   sh desk-auto.sh [--scanout-only] [path to windfall-amdgpu, default ~/windfall-amdgpu]
# Without --scanout-only it falls back to screen capture, which needs Terminal in the GUI
# session (Screen Recording). desk-agent.sh runs it as a login item with --scanout-only.
# DVI/HDMI ports whose hot-plug pin reads HIGH (or that answer EDID) get their preferred mode and
# the mirror; plugging or pulling a cable restarts it with the new set. With --scanout-only the
# mirror watches the pins itself, so a monitor that answers EDID but never raises its pin is found
# only when the mirror starts.
set -u
scanout_only=0
if [ "${1:-}" = --scanout-only ]; then scanout_only=1; shift; fi
tool=${1:-$HOME/windfall-amdgpu}
dir=$(dirname "$tool")
name=./$(basename "$tool")
cd "$dir" || exit 1
fw=firmware # an RX 6700 XT sets modes through its own firmware
[ ! -d polaris-fw ] || fw=polaris-fw # the package's folder

pick() {
    # Prints the indexes of the HDMI/DVI connectors with a sink, space separated.
    sudo "$name" info 2>/dev/null | awk '
        /^Connector [0-9]+:/ { idx = $2; sub(":", "", idx); tmds = ($0 ~ /HDMI|DVI/); mon = ($0 ~ /monitor present/) }
        /HPD pin/ { if (tmds && ($0 ~ /HPD pin HIGH/ || mon)) out = out (out ? " " : "") idx }
        END { print out }'
}

# Sets each display's mode: the first on CRTC 0, the rest as clones on CRTCs 1, 2, ...
# (the mirror shows the same picture on every CRTC at CRTC 0's size). Turns off ports unplugged since.
# $mode: edid, or desktop for the size macOS has picked.
mode=edid
modeset_all() {
    crtc=0
    for c in $2; do
        case " $1 " in *" $c "*) ;; *) sudo "$name" off --connector "$c" --crtc "$crtc" >/dev/null 2>&1 ;; esac
        crtc=$((crtc + 1))
    done
    crtc=0
    for c in $1; do
        echo "$(date '+%H:%M:%S') display on connector $c: CRTC $crtc, $([ $mode = edid ] && echo "its preferred mode" || echo "the size picked in macOS")"
        sudo "$name" modeset --fw "$fw" --connector "$c" --crtc "$crtc" --mode "$mode" || return 1
        crtc=$((crtc + 1))
    done
}

# gfx-init arguments written by `desk-agent.sh install --gfx-init`: start the GPU after boot.
gfxargs="$HOME/Library/Application Support/pectin/gfx-init.args"
gfx_init() {
    [ -f "$gfxargs" ] || return 0
    "$name" gfx-ready && return 0
    echo "$(date '+%H:%M:%S') starting the GPU: gfx-init $(cat "$gfxargs")"
    # shellcheck disable=SC2046,SC2024 # the file holds several arguments; the log is the user's
    sudo "$name" gfx-init $(cat "$gfxargs") >>"$HOME/Library/Logs/pectin-gfx-init.log" 2>&1 ||
        echo "$(date '+%H:%M:%S') gfx-init failed (see ~/Library/Logs/pectin-gfx-init.log)"
}

last=""
moded="" # connectors whose modes are set; a retry after a quick failure keeps them
while :; do
    # Something else starts the GPU (windfall start): its card is not to be read before that is done.
    if [ $scanout_only = 1 ] && [ ! -f "$gfxargs" ] && ! "$name" gfx-ready; then
        [ "$last" = starting ] || echo "$(date '+%H:%M:%S') waiting for the GPU to start"
        last=starting
        moded=""
        sleep 3
        continue
    fi
    cons=$(pick)
    if [ -z "$cons" ]; then
        [ "$last" = waiting ] || echo "$(date '+%H:%M:%S') waiting for a display on an HDMI/DVI port"
        last=waiting
        moded=""
        sleep 3
        continue
    fi
    gfx_init # first: an RX 6700 XT sets no mode before it
    if [ "$cons" != "$moded" ]; then
        modeset_all "$cons" "$moded" || { sleep 5; continue; }
        moded=$cons
        mode=edid
    fi
    echo "$(date '+%H:%M:%S') mirroring the main display"
    started=$(date +%s)
    # --scanout costs WindowServer nothing; older kernels lack it, so fall back to screen capture.
    if [ $scanout_only = 1 ]; then
        sudo "$name" desktop --fps 60 --scanout &
    else
        { sudo "$name" desktop --fps 60 --scanout || sudo "$name" desktop --fps 60 --capture-main; } &
    fi
    mirror=$!
    # A cable moved, added or pulled ends the --scanout mirror by itself, with no EDID reads (pick)
    # while it runs. Screen capture does not watch the pins, so ask here.
    while [ $scanout_only = 0 ] && kill -0 "$mirror" 2>/dev/null; do
        sleep 5
        now=$(pick)
        if [ "$now" != "$moded" ]; then
            echo "$(date '+%H:%M:%S') displays changed ($moded -> ${now:-none}): restarting the mirror"
            pkill -TERM -P "$mirror" 2>/dev/null
            kill -TERM "$mirror" 2>/dev/null
            break
        fi
    done
    wait "$mirror"
    status=$?
    echo "$(date '+%H:%M:%S') mirror stopped (status $status)"
    last=""
    if [ $status = 3 ]; then # macOS picked another size
        mode=desktop
        moded=""
        continue
    fi
    # A mirror that fails at once usually means gfx-init has not run since boot: wait longer.
    if [ $(( $(date +%s) - started )) -lt 5 ]; then sleep 20; else sleep 3; fi
done

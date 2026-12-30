# SPDX-License-Identifier: MIT
# shellcheck shell=bash
# Which renderer draws on the card in the dock, for windfall-mac and ../mac-desktop/desktop.sh.
nvidia_card() { ioreg -rn WindfallAccelerator | grep '"model" = "NVIDIA' >/dev/null; } # not -q: with pipefail, ioreg's SIGPIPE would say no

the_renderer() { # CARD, what `start` wrote about an AMD card: sets renderer_name and settings, for `env`
    if nvidia_card; then
        renderer_name=malum_gpud-nvidia
        settings=(RWA_ZINK=any)
    else
        renderer_name=malum_gpud
        settings=(AC_WINDFALL_CARD="$1" AC_WINDFALL_HEAP_MB=8 AC_WINDFALL_HIGH_MB="${AC_WINDFALL_HIGH_MB:-65536}" AC_WINDFALL_HIGH_STEP_MB=256
            AC_WINDFALL_GTT_MB="${AC_WINDFALL_GTT_MB:-160}" AC_WINDFALL_GTT_STEP_MB=16 RWA_RADEONSI=/dev/null)
    fi
}

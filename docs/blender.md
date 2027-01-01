<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Blender on Windfall's cards

Blender 4.2 LTS draws its window and renders with Cycles on an RTX A4000 in an Ampere Altra Max (macOS 27.2.1, Dec 30 2026).
On an Apple silicon Mac it does the same with an RX 9070 XT in a dock.

![Blender's window with a finished Cycles render on the RTX A4000](images/blender-rtx-a4000-window.png)

The scene is our own, made by a script from Blender's primitives. [The picture alone](images/blender-rtx-a4000-render.png). The
window is set up by a script too: it opens the device list at the top right, and shows the card's name there without the `AMD ( )`
that Cycles needs around it (see below).

| On the RTX A4000 | |
|---|---|
| Cycles, in the 3D view and as a final render | right: the same picture as the CPU's, apart from noise |
| [EEVEE](images/blender-rtx-a4000-eevee.png) and [material preview](images/blender-rtx-a4000-material-preview.png) | right |
| Solid and wireframe view, text, icons | right |

Turning the view takes 32 ms a frame in material preview, 38 in EEVEE, 23 in solid and 24 in wireframe view (window of 3800x1862).

## Times

All cards and CPUs are compared in the [benchmark charts](https://windfall.jeffgeerling.com/), measured with [`blender-bench.sh`](charts/blender-bench.sh). The
RTX A4000 takes 27.4 s for one frame, 1920x1080 with 128 samples. Before #426 it took about twice as long, before #420 about four times.

The first render compiles the kernels and takes longer: 83.5 s on the RTX A4000, 16.8 s on the RX 9070 XT. Later starts find them on
disk.

## What it needs

- **A name that Cycles accepts.** Cycles takes no card without AMD, Intel or Apple in its name, and without one it renders on the CPU
  without a word. For an Nvidia card start Blender with `WINDFALL_NAME="AMD (NVIDIA RTX A4000)"` (#397).
- **On an Arm Mac, a changed copy of Cycles' kernel source** (`CYCLES_KERNEL_PATH`), with two lines changed. Blender's CPU side packs
  the state of a path there, but its kernels do so only for a card called Apple; and with `CYCLES_METAL_ADAPTIVE_COMPILE=1` one
  material node reads a parameter less than was written. Blender's program itself is unchanged.
- **Only the card's own device in Cycles' settings.** In Preferences, System, tick `AMD (...)` and nothing else. Cycles ticks every
  Metal device by default, and with three of them Blender 4.2.0 stopped with "pointer being freed was not allocated", in Cycles' own
  code. We haven't tried that without Windfall.
- **With the card in a Mac's dock:** `windfall-mac draw` with `WINDFALL_BOTH=1` (#416) and `WINDFALL_DEFAULT_DEVICE=1`. A frame of the
  window takes 30 ms at 3840x1888, mostly to copy the picture back over the cable.

## A workaround for one bug in Blender

Blender 4.2 draws EEVEE and the material preview black on a Mac without an Apple GPU ([issue 122729](https://projects.blender.org/blender/blender/issues/122729)):
between writing its G-buffer and reading it, it ends the pass, starts another one with the same targets and clears them again.
Windfall (#423) leaves out that second clear, in Blender alone (`org.blenderfoundation.blender`) and only for a pass that directly follows one
with the same three or more color targets. It does so on every card. `WINDFALL_BLENDER_KEEPS=0` in Blender's environment turns it off.

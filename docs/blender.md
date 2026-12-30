<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Blender on an Nvidia card (macOS on Arm)

Blender 4.2.0 LTS draws its window and renders with Cycles on an RTX A4000 in an Ampere Altra Max (macOS 27.2.1, Dec 30 2026).
This is a test setup, not something to install yet.

![Blender's window with a finished Cycles render](images/blender-rtx-a4000-window.png)

The scene is our own, made by a script from Blender's primitives (Suzanne, spheres, a torus). [The picture alone](images/blender-rtx-a4000-render.png).

| | |
|---|---|
| Window, text, icons, solid and wireframe view | right, 30 to 33 ms a frame at 3400x1800 |
| Cycles in the 3D view and as a final render | right: the same picture as the CPU's, apart from noise |
| Material preview, EEVEE | black: the shader writes the stencil value, which Nvidia's cards can't do. A fix is being made |

**It is slow so far.** The picture above (1920x1080, 128 samples, no denoiser) takes 109.6 s on the RTX A4000 and 7.4 s on the
Altra's 128 cores. Nearly all of the card's time is one kernel, `shade_surface`, and most of that is Blender's standard material.

## What it needs

- `WINDFALL_NAME="AMD (NVIDIA RTX A4000)"`: Cycles takes no card without AMD, Intel or Apple in its name. The Preferences show the
  card's own name in our test because the script that opens the window labels it so.
- A copy of Cycles' kernel source with two changed lines (`CYCLES_KERNEL_PATH`): on an Arm Mac Blender's CPU side packs the state of
  a path, but its kernels do so only for a card called Apple; and with `CYCLES_METAL_ADAPTIVE_COMPILE=1` one material node reads a
  parameter less than was written. Blender's program itself is unchanged.
- A helper library for the test that gives Cycles the compute device, and answers yes for the window's device to the GPU family
  (Mac2) and barycentric coordinates that Blender asks for at its start.
- Compiling the kernels takes about 3 minutes the first time. With kernels kept on disk, a render starts within 2 seconds.

## A workaround for one bug in Blender

Blender 4.2 draws EEVEE and the material preview black on a Mac without an Apple GPU ([issue 122729](https://projects.blender.org/blender/blender/issues/122729)):
between writing its G-buffer and reading it, it ends the pass, starts another one with the same targets and clears them again.
Windfall leaves out that second clear, in Blender alone (`org.blenderfoundation.blender`) and only for a pass that directly follows one
with the same three or more color targets. It does so on every card. `WINDFALL_BLENDER_KEEPS=0` in Blender's environment turns it off.

<!-- SPDX-License-Identifier: MIT -->
# Software GPU

Runs the Metal shaders of macOS's WindowServer on the CPU, for machines without a supported GPU.

```text
WindowServer → Metal plug-in (malum-metal/MalumV3DMetal.m) → FIFO → malum_gpud → AIR to NIR → Mesa llvmpipe → LLVM
```

Malum's daemon does the same on the Pi 5's GPU. With `TARGET_ALTRA=1` it uses llvmpipe instead, and three things are new: it learns pipelines from the plug-in while running, runs compute kernels, and has mip levels.

## Build

`harness/astra-gpu` runs `build.sh` on the Astra. It needs no Apple SDK: Zig supplies the C library, and macOS's own zlib is linked by name (`libz.tbd`). The script checks out pinned sources, checks the downloads' SHA-256 and applies two patches:

| Source | License | Patch |
|---|---|---|
| [Mesa](https://gitlab.freedesktop.org/mesa/mesa) `a2ca0acb` | MIT | `mesa.patch`: builds without a GL or Vulkan driver, tunes for Neoverse N1, compiles very large shaders without optimization, converts half floats with the CPU's instructions, compiles from a copy of each shader so that the disk cache finds every variant again, and only queues, not finishes, a pass that a fragment shader reads |
| HakiOS's AIR front end, as ported in [DarwinTV](https://github.com/elkir0/darwintv) `14c2b489`, `tools/gpu/air` only | MIT | `air.patch`: llvmpipe support, constant names, views of one mip level, 16-bit images, image blocks of any size, one llvmpipe scene per pass instead of per draw, and radeonsi support (below) |
| LLVM 21.1.8 | Apache-2.0 WITH LLVM-exception | none |
| Zig 0.17.1 (compiler only) | MIT | none |

## Test on Linux

`MALUM_GPU_RECORD=FILE` in the daemon's environment makes it record everything the plug-in sends (up to 8 GB). Replay that on Linux, with the shader libraries copied from your macOS:

```bash
malum/altra-gpu/build.sh WORKDIR host
mkdir -p /tmp/gpu
RWA_SOFTWARE=1 WORKDIR/malum_gpud.linux quartzcore.metallib pipelines.bin SkyLightShaders.air64.metallib mpsimage.metallib &
INJECT=0 WARM=45 python3 malum/altra-gpu/test/replay_rec.py FILE out 100
```

With `0` in place of `100` it keeps no frames and prints how long the daemon took, to time a change to it.

Recordings show the screen's contents, and the libraries are Apple's: never commit either.

`MALUM_GPU_DUMP=N:DIR` writes every texture to DIR at the Nth present. `test/cmptex.py DIR_A DIR_B` lists the textures where two renderers differ, to find the pass that goes wrong.

`MALUM_GPU_TRACE=ID` (a texture's ID in hex, as a dump file is named) logs every pass, upload, draw, dispatch and copy that touches that texture. After each draw into it, it also reads the texture back and logs how many channels are non-zero, so a replay on each renderer shows which draw writes nothing. Draws are tagged with the number of presents so far, so a dump at present N shows the draws tagged N-1.

On macOS, where there is no Python with NumPy, `rec_replay.mac FILE /private/tmp/rr 45` replays a recording into a second daemon started with `MALUM_GPU_FIFO=/private/tmp/rr`, so it runs beside WindowServer's own. It keeps no frames: give that daemon `MALUM_GPU_DUMP` and compare its textures with a Linux run's.

## AMD GPUs on Linux (experiment)

`build.sh WORKDIR si` builds `malum_gpud.si`, which can also run on Mesa's radeonsi. It builds [libdrm](https://gitlab.freedesktop.org/mesa/libdrm) 2.4.133 (MIT) into WORKDIR, since Mesa needs a newer one than Ubuntu's. It runs under Linux's amdgpu driver, to test the shaders on real hardware before there is a macOS driver:

```bash
RWA_RADEONSI=/dev/dri/renderD128 WORKDIR/malum_gpud.si quartzcore.metallib pipelines.bin SkyLightShaders.air64.metallib mpsimage.metallib &
```

The render node needs the `render` group or root. Metal names textures, samplers and images by index and radeonsi by variable, as GL does, so `air.patch` adds one variable per index. Metal's buffer n goes to constant slot n + 1, because radeonsi keeps slot 0 for GL's uniforms. Empty image slots get placeholder variables, and each sampler's index counts as a used texture, so that radeonsi uploads their descriptors.

## radeonsi on macOS (RX 460)

`build.sh WORKDIR macsi` builds Mesa's radeonsi for macOS, with `ac_pectin_drm.c` in place of libdrm and Linux's amdgpu. That file implements Mesa's `ac_linux_drm.h` over pectin's `PectinPolarisAccelerator` (`malum-kext/polaris_accel.hpp`):

- The GPU runs without page tables (VMID 0), so a buffer's GPU address is its VRAM's MC address. Each process takes one block of VRAM (1 GiB, `AC_PECTIN_HEAP_MB`) and places buffers in it. A freed buffer's memory waits for the GPU to pass the last submission, as Linux's does.
- Command buffers go to the kernel's one GFX ring in order; fences and syncobjs are its sequence numbers. There are no SDMA, compute or video rings.
- radeonsi's start-up queries replay amdgpu's own answers, which `test/si_probe.c` records on the Astra's Linux (`AC_DRM_RECORD`, via `astra-polaris record`). A few answers that describe Linux's memory or rings are replaced.
- XNU maps the VRAM aperture as Device memory even when asked to write-combine. Aligned access works (1.3 GB/s for 64-byte stores; reads at most 78 MB/s), but an unaligned access or `DC ZVA` raises SIGBUS. `vram_fixup.c` catches those inside the aperture and performs them one byte at a time. `mesa.patch` keeps SIGBUS unblocked in Mesa's threads, since a blocked synchronous SIGBUS re-faults forever on XNU.
- GTT is a block of the kext's host window: RAM below 4 GiB that the GPU reaches through its MC's AGP aperture (GPU address = physical address), mapped cached since the GPU's DMA snoops the CPU's caches. The kext clears the GPU's PCIe Enable No Snoop: with VMID 0 nothing marks a page snooped, and No-Snoop reads miss the CPU's writes. Buffers that need a 32-bit address could stay in VRAM; by default they live in the window instead (`address32_hi` 0), since in VRAM the desktop hangs (boots 30-34, 38); `AC_PECTIN_LOW32=0` puts them back. `test/host_dma.c` checks the window without Mesa.
- The shim writes the whole tile-mode table at start-up (as root), even entries that already read right: until they are written again, the CB writes 1D-tiled render targets linearly (boot 38).
- CPU stores to the VRAM aperture are posted; the shim reads the aperture back before each submission so the GPU sees them.
- `test/move.js` (osascript -l JavaScript, as the logged-in user): the scripted window-move rate in docs/METRICS.md.
- `test/scroll.html` (open in Safari): a page that scrolls itself and shows its own fps, worst frame and frames over 25 ms in its title. Compare with the renderer's `present times` line, which also counts gaps over 25/50/100 ms and the longest; the next line, `requests a frame`, gives the draws, textures, passes and copies per present and their bytes.
- How requests travel (`malum_gpu_proto.h`), each part negotiated at `MG_HELLO`, so a renderer and plug-in of different builds still talk:
  - `MG_CAP_RING`: after the hello, requests go through `/private/tmp/malum-gpu.ring`, a 32 MB shared ring; the FIFO only tells the renderer that the client has gone. XNU's FIFO holds 8 KB, so a frame of 1.3 MB cost ~160 sleeps and wakes (Safari: 13 ms a frame).
  - `/private/tmp/malum-gpu.sizes`: the renderer writes each pipeline's constant buffer sizes, and the plug-in sends only that much of each buffer instead of a 4 KB guess.
  - `MG_CAP_SAME`: a constant buffer equal to the last one sent in its slot goes as a flag (`MG_SAME`). With sizes, Safari's draw data fell from ~9 MB to ~0.8 MB a frame.
- Without `MALUM_GPU_SYNC`, the renderer doesn't wait for the GPU until present: compute dispatches use barriers instead of a wait, and each render pass goes to the GPU when the next starts (`rwa_flush`). `MALUM_GPU_SYNC=1` waits after every draw and dispatch, for debugging.
- HDMI straight from the GPU: `pectin-amdgpu modeset --hdmi`, `pectin-amdgpu mirror-off`, then `astra-polaris desktop MALUM_GPU_SCANOUT=16`. The shim imports VRAM from 16 MiB (only below the processes' area at 64 MiB, only as root) as a linear texture, and the renderer blits each screen present into it. With the copy off, the kext shows WindowServer's cursor with the card's hardware cursor (VRAM +60 MiB, 128 x 128).
  `MALUM_GPU_SCANOUT_ONLY=1` also skips the copy back to the CPU: HDMI only, VGA stops changing. Every 300 presents the renderer logs their mean times (`present times` in `/var/log/malum_gpud.log`).
- With the mirror (`MALUM_GPU_MIRROR=1`), the renderer doesn't wait at present either: the frame is published with its GPU fence, which the mirror checks before showing it, and at most two frames are in flight. `MALUM_GPU_WAIT=1` waits as before, to compare.
- On a host whose GPU doesn't snoop the CPU's caches (Pi 5), each submission flushes only the host-memory buffers on its list. `AC_PECTIN_SYNC_ALL=1` flushes the whole GTT block each time, to compare.
  Three scanout buffers (VRAM +16, +24 and +32 MiB): each new frame of WindowServer's two framebuffers goes into the one that neither holds, so never into the buffer on screen or waiting for vblank. The plug-in tags the framebuffer surface `MalumScanoutSlot` with it, and while the copy is off the kext points CRTC0 there when it swaps that framebuffer in.
  Memory must run at its top clock (`astra-polaris start` runs `pectin-amdgpu clocks --mclk-level max`): DPM keeps it at 300 MHz under this load, and the blit into a scanout buffer, VRAM to VRAM, then starves the display. Its FIFO underflows and HDMI repeats one line to the bottom of the frame (boots 49-56). `mirror` after GPU direct copies into the first buffer, the one it shows.
- `mac_stubs.c` fails the libelf, legacy radeon and dma-buf calls radeonsi links against but never makes here.

`test/si_probe.c` is the check (`si_probe.mac` and, with `si`, `si_probe.linux`). DCC and 2D tiling are off by default because they still fail on macOS but not on Linux; see the bring-up log, boots 17-21.

## On the Pi 5 (Pectin)

`radeonsi/build.sh mac` (on a Mac with the Command Line Tools) or `radeonsi/build.sh zig` (Linux, as CI does) builds `build/radeonsi/si_probe` for Pectin. Then on the Pi, with the card started by `sudo pectin-amdgpu gfx-init --fw polaris-fw --tiling windfall-rx460.rec` (the tiling tables come from the recording and are lost when the dock loses power):

```bash
AC_PECTIN_GTT_MB=16 AC_DRM_REPLAY=$HOME/windfall-rx460.rec ./si_probe /dev/null
```

- GTT is the kernel's HOSTALLOC memory (WF_CAP_HOSTALLOC). The Pi's PCIe doesn't snoop, so the connector cleans and invalidates it around every submit and wait (`dc civac`). The desktop mirror shares the same 16 MiB, so pause it for a 16 MiB GTT; the default 8 MiB is too small for radeonsi's first draw.
- radeonsi writes every context default itself (`has_clear_state` off, edited in by `build.sh`): gfx-init's clear state holds only the raster config, and with radeonsi trusting it every draw hung on power-on leftovers (RSI-6/7). `AC_PECTIN_CLEAR_STATE=1` trusts CLEAR_STATE again.
- `pectin-amdgpu gfx-status` shows the draw state and live waves during a hang; register reads show context 0, not necessarily the one a draw used.

## Known limits

- Apps get no Metal device. macOS 27's CoreImage has no other way to draw, so Finder's folder and document icons are blank.
- A texture view with another pixel format keeps the original's.
- Kernels that write buffers don't return them to the CPU.

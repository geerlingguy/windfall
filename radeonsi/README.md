<!-- SPDX-License-Identifier: MIT -->
# radeonsi on macOS

Mesa's radeonsi for macOS over Windfall's kernel module, and the desktop renderer that draws with it:

```text
WindowServer → Metal plug-in (renderer/metal/MalumAltraMetal.m) → shared ring → malum_gpud → AIR to NIR → radeonsi → card
```

`build.sh mac` (a Mac with the Command Line Tools) or `build.sh zig` (Linux, no Apple SDK) builds `si_probe`, the check. `../renderer/build.sh` with the same modes also builds the renderer and `rec_replay`. [Changes to Mesa we carry](#changes-to-mesa-we-carry) lists the patches. `mesa.patch` is not among them: it is for Malum's llvmpipe renderer (Mesa `a2ca0acb`), which macos-on-ampere builds, and which also uses `air.patch` and `air-textures.patch`.

## Testing the renderer

The daemon also logs each new draw state it sees (pipeline, formats, samplers; no contents) in `draws.bin` beside its `pipelines.bin`. On the CPU (llvmpipe) a shader is compiled again for each state, up to 6 s for the largest. `malum_gpud --warm PART OF` and the usual arguments compiles every OF-th logged state into the shader cache and exits, so an installer can do that before a new build draws the screen.

`MALUM_GPU_RECORD=FILE` in the daemon's environment makes it record everything the plug-in sends (up to 8 GB). `rec_replay FILE /private/tmp/rr 45` replays that into a second daemon started with `MALUM_GPU_FIFO=/private/tmp/rr`, so it runs beside WindowServer's own.

Recordings show the screen's contents, and the shader libraries are Apple's: never commit either.

`MALUM_GPU_DUMP=N:DIR` writes every texture to DIR at the Nth present. `test/cmptex.py DIR_A DIR_B` lists the textures where two renderers differ, to find the pass that goes wrong.

`MALUM_GPU_TRACE=ID` (a texture's ID in hex, as a dump file is named) logs every pass, upload, draw, dispatch and copy that touches that texture. After each draw into it, it also reads the texture back and logs how many channels are non-zero, so a replay on each renderer shows which draw writes nothing. Draws are tagged with the number of presents so far, so a dump at present N shows the draws tagged N-1.

## How it works

Metal names textures, samplers and images by index and radeonsi by variable, as GL does, so `air.patch` adds one variable per index. Metal's buffer n goes to constant slot n + 1, because radeonsi keeps slot 0 for GL's uniforms. Empty image slots get placeholder variables, and each sampler's index counts as a used texture, so that radeonsi uploads their descriptors.

`ac_windfall_drm.c` takes the place of libdrm and Linux's amdgpu: it implements Mesa's `ac_linux_drm.h` over the kernel module's user client (`include/windfall_abi.h`):

- The GPU runs without page tables (VMID 0), so a buffer's GPU address is its VRAM's MC address. Each process takes one block of VRAM (1 GiB, `AC_WINDFALL_HEAP_MB`) and places buffers in it. When other processes left less of the window than that, it takes a smaller one, down to 96 MiB. A freed buffer's memory waits for the GPU to pass the last submission, as Linux's does. With `AC_WINDFALL_STEP_MB` (VRAM) and `AC_WINDFALL_GTT_STEP_MB` (host memory), a process on a coherent host starts with that much and grows by it up to its limit, so that many can share the card.
- On Navi cards only the start of VRAM (up to 4 GiB, or the host window below that) also has the 32-bit addresses that shaders and descriptors need. A process takes 8 MiB at a time there for those, and everything else from the other end of VRAM (`WF_ALLOC_TOP`), as Metal's buffers do. Metal leaves the first 512 MiB of the processes' area alone (`wf_reserve`), so an app can start drawing on a card that a large model fills. When its VRAM is full, a renderer puts buffers in host memory instead of failing.
- Apps' renderers use the card with `MALUM_APP_CARD=PATH` in the app daemon's environment (`renderer/metal/rwa/malum_app_start.h`). They keep copies of the app's buffers on the card, since it can't reach the app's memory. Two renderers wait with the card open, so an app needn't (`MALUM_APP_SPARES=N` keeps another number). Without a usable card an app gets the CPU's renderer. If its renderer ends before it was ready, the app gets another, for the 10 seconds that it waits. All processes share the card's one graphics ring, so a shader that hangs in one app stops the desktop too. One that is only slow doesn't hold it up for long: [apps take turns](../docs/gpu-queues.md), and the desktop's renderer goes first (`AC_WINDFALL_URGENT`, which `malum_gpud` sets when it draws the screen).
- Each process's command buffers go to the kernel's one GFX ring in order, with other processes' between them; fences and syncobjs are the kernel's sequence numbers. There are no SDMA, compute or video rings.
- radeonsi's start-up queries replay amdgpu's own answers, which `test/si_probe.c` records on the Astra's Linux (`AC_DRM_RECORD`, via `astra-polaris record`). A few answers that describe Linux's memory or rings are replaced.
- On the Altra the CPU's mapping of VRAM is plain, not write-combined: a write-combined one corrupts gathered writes that have a gap (0x01010101 in the gap, the word after it lost), such as a shader with two words patched after the copy. `test/vram_store.c` shows it on an RX 6700 XT. A plain mapping copies 456 MB/s instead of 6.7 GB/s, so the shim reports less than all of VRAM as CPU-visible, and radeonsi then writes large buffers and shaders to GTT and has the card copy them. `AC_WINDFALL_MAP=0x400` gives the old mapping. Polaris cards ran with it until December 2026 and are not retested with the plain one. The Pi 5 keeps write-combining. A Mac has the plain mapping too. On an M4 mini with a PRO W7700 in a USB4 dock (2027-01-01) the write-combined one loses nothing and copies 659 instead of 230 MB/s, but `vram_store`'s single 16-byte stores took about 1,000 instead of 70 ns, and Godot and vkQuake ran at the same speed.
- XNU maps the VRAM aperture as Device memory either way. Aligned access works, but an unaligned access or `DC ZVA` raises SIGBUS. `vram_fixup.c` catches those inside the aperture and performs them one byte at a time. `mesa.patch` keeps SIGBUS unblocked in Mesa's threads, since a blocked synchronous SIGBUS re-faults forever on XNU.
- GTT is a block of the kext's host window: RAM below 4 GiB that the GPU reaches through its MC's AGP aperture (GPU address = physical address), mapped cached since the GPU's DMA snoops the CPU's caches. The kext clears the GPU's PCIe Enable No Snoop: with VMID 0 nothing marks a page snooped, and No-Snoop reads miss the CPU's writes. Buffers that need a 32-bit address could stay in VRAM; by default they live in the window instead (`address32_hi` 0), since in VRAM the desktop hangs (boots 30-34, 38); `AC_WINDFALL_LOW32=0` puts them back. `test/host_dma.c` checks the window without Mesa.
- The shim writes the whole tile-mode table at start-up (as root), even entries that already read right: until they are written again, the CB writes 1D-tiled render targets linearly (boot 38).
- CPU stores to the VRAM aperture are posted; the shim reads the aperture back before each submission so the GPU sees them.
- `test/move.js` (osascript -l JavaScript, as the logged-in user): the scripted window-move rate in macos-on-ampere's metrics.
- `test/scroll.html` (open in Safari): a page that scrolls itself and shows its own fps, worst frame and frames over 25 ms in its title. Compare with the renderer's `present times` line, which also counts gaps over 25/50/100 ms and the longest; the next line, `requests a frame`, gives the draws, textures, passes and copies per present and their bytes.
- How requests travel (`malum_gpu_proto.h`), each part negotiated at `MG_HELLO`, so a renderer and plug-in of different builds still talk:
  - `MG_CAP_RING`: after the hello, requests go through `/private/tmp/malum-gpu.ring`, a 32 MB shared ring; the FIFO only tells the renderer that the client has gone. XNU's FIFO holds 8 KB, so a frame of 1.3 MB cost ~160 sleeps and wakes (Safari: 13 ms a frame).
  - `/private/tmp/malum-gpu.sizes`: the renderer writes each pipeline's constant buffer sizes, and the plug-in sends only that much of each buffer instead of a 4 KB guess.
  - `MG_CAP_SAME`: a constant buffer equal to the last one sent in its slot goes as a flag (`MG_SAME`). With sizes, Safari's draw data fell from ~9 MB to ~0.8 MB a frame.
  - `MG_CAP_FRAMES`: an app's finished frame stays on the card (`malum_frame.h`). The app's renderer copies it into a buffer in VRAM and the app's plug-in notes the place on the drawable's IOSurface, whose own texels are then old; the desktop's renderer copies it from there (`MG_FRAME`). Before, each frame crossed PCIe twice. The app's memory gets a frame again when the program reads the surface or lets go of its texture, when the desktop's renderer ends, or while a file `/private/tmp/windfall-no-frames` exists, to compare (an app looks every 0.5 s). 8-bit and 10-bit RGBA and half floats go this way; extended-range formats don't. Another program that reads a drawable's IOSurface itself sees an old frame. In full screen WindowServer would give that surface to the host's display, which the mirror doesn't follow, so the app's plug-in turns `allowsDisplayCompositing` off on its layer.
- Without `MALUM_GPU_SYNC`, the renderer doesn't wait for the GPU until present: compute dispatches use barriers instead of a wait, and each render pass goes to the GPU when the next starts (`rwa_flush`). `MALUM_GPU_SYNC=1` waits after every draw and dispatch, for debugging.
- HDMI straight from the GPU: `windfall-amdgpu modeset --hdmi`, `windfall-amdgpu mirror-off`, then `astra-polaris desktop MALUM_GPU_SCANOUT=16`. The shim imports VRAM from 16 MiB (only below the processes' area at 64 MiB, only as root) as a linear texture, and the renderer blits each screen present into it. With the copy off, the kext shows WindowServer's cursor with the card's hardware cursor (VRAM +60 MiB, 128 x 128).
  `MALUM_GPU_SCANOUT_ONLY=1` also skips the copy back to the CPU: HDMI only, VGA stops changing. Every 300 presents the renderer logs their mean times (`present times` in `/var/log/malum_gpud.log`).
  Three scanout buffers (VRAM +16, +24 and +32 MiB): each new frame of WindowServer's two framebuffers goes into the one that neither holds, so never into the buffer on screen or waiting for vblank. The plug-in tags the framebuffer surface `MalumScanoutSlot` with it, and while the copy is off the kext points CRTC0 there when it swaps that framebuffer in.
  `windfall-amdgpu gfx-init` tells the power management which displays are on and programs their watermarks, so the memory clock can follow the load; before that, at 300 MHz, the blit starved the display (boots 49-56). `mirror` after GPU direct copies into the first buffer, the one it shows.
- With the mirror (`MALUM_GPU_MIRROR=1`), the renderer doesn't wait at present either: the frame is published with its GPU fence, which the mirror checks before showing it, and at most two frames are in flight. `MALUM_GPU_WAIT=1` waits as before, to compare. Once a frame has gone that way, the thread that reads requests answers the next present as soon as it arrives, so WindowServer goes on while the frame is drawn, one frame ahead at most. The mirror learns of that frame at once (`promised` in `include/rx_scanout.h`) and shows it when it is ready. A file `/private/tmp/windfall_rx_scanout_late` turns that off while it exists.
- On a host whose GPU doesn't snoop the CPU's caches (Pi 5), each submission flushes only the host-memory buffers on its list. `AC_WINDFALL_SYNC_ALL=1` flushes the whole GTT block each time, to compare.
- `mac_stubs.c` fails the libelf, legacy radeon and dma-buf calls radeonsi links against but never makes here.

`test/si_probe.c` is the check. Built for Linux (macos-on-ampere does), it also records a card. DCC and 2D tiling are off by default because they still fail on macOS but not on Linux.

## Navi 22 (RX 6700 XT)

The desktop runs on it on the Altra under macOS, copied to VGA or straight to its HDMI port as on Polaris (`modeset`, `mirror-off`, `MALUM_GPU_SCANOUT=16`). Straight to HDMI, window moves run at 57 to 59 fps and Safari's `test/scroll.html` at 60 (December 2026). What differs from Polaris:

- No recording: `windfall-amdgpu gfx-init --card FILE` writes what radeonsi has to know about the card, and `AC_WINDFALL_CARD` or `gpu.card` names that file.
- Everything runs in VMID 1. VRAM is at its MC address and the host window at its bus address, both as on Polaris. VRAM's first 2 GiB also answer at their offset, for buffers that need a 32-bit address.
- The kernel flips the surface of the display pipe that is on, and uses that pipe's cursor (DCN 3.0), where Polaris has CRTC0's. After a flip the new buffer shows from the next vertical blank.
- The kernel invalidates the card's L2 before each command buffer, as Linux does; without that the card runs old commands from a reused address.
- ACO assumes that GPU addresses are in the upper half of the address space, as on Linux. Ours are in the lower half, so `mesa-26.patch` changes the constant it adds to scratch addresses.

`radeonsi/build.sh linux` builds radeonsi for Linux and runs it against a made-up card that checks every command buffer (CI does). No shader runs there, so its pixel checks fail and don't count.

## On the Pi 5 (Pectin)

`radeonsi/build.sh mac` (on a Mac with the Command Line Tools) or `radeonsi/build.sh zig` (Linux, as CI does) builds `build/radeonsi/si_probe` for Pectin. Then on the Pi, with the card started by `sudo windfall-amdgpu gfx-init --fw firmware --tiling windfall-rx460.rec` (the tiling tables come from the recording and are lost when the dock loses power):

```bash
AC_WINDFALL_GTT_MB=16 AC_DRM_REPLAY=$HOME/windfall-rx460.rec ./si_probe /dev/null
```

- GTT is the kernel's HOSTALLOC memory (WF_CAP_HOSTALLOC). The Pi's PCIe doesn't snoop, so the connector cleans and invalidates it around every submit and wait (`dc civac`). The desktop mirror shares the same 16 MiB, so pause it for a 16 MiB GTT; the default 8 MiB is too small for radeonsi's first draw.
- radeonsi writes every context default itself (`has_clear_state` off, edited in by `build.sh`): gfx-init's clear state holds only the raster config, and with radeonsi trusting it every draw hung on power-on leftovers (RSI-6/7). `AC_WINDFALL_CLEAR_STATE=1` trusts CLEAR_STATE again.
- `windfall-amdgpu gfx-status` shows the draw state and live waves during a hang; register reads show context 0, not necessarily the one a draw used.

## Known limits

- A texture view with another pixel format keeps the original's.
- Kernels that write buffers don't return them to the CPU.

## Changes to Mesa we carry

`radeonsi/build.sh` downloads the Mesa 26.3.3 release (checksum checked) and changes it in two places:
`radeonsi/mesa-26.patch` (a diff) and a few pattern-matched edits in `build.sh` itself, which survive line
shifts between Mesa versions. Drop each one once a Mesa release we use has it.

| Change | Where | Upstream |
|---|---|---|
| Barrier fallback (no pthread barriers, e.g. macOS): `util_barrier_wait()` returned true in every thread, so a thread could destroy the barrier while another was still waking; processes froze on exit with an empty shader cache | `build.sh` edit of `src/util/u_thread.[ch]` | Fixed on main (99c1fd045, MR !45829), not in 26.3 |
| radeonsi writes its own context defaults (`has_clear_state` off; `AC_WINDFALL_CLEAR_STATE=1` undoes it) | `build.sh` edit of `src/amd/common/ac_gpu_info.c` | No: our `gfx-init` doesn't load a clear-state table yet |
| Intel's cards (`WINDFALL_INTEL=1`): anv works on `xe_windfall_drm.c`, which answers what Linux's `xe` would, and on the lent card what a monitor shows doesn't stay in the card's caches | `mesa-anv.patch` | No: specific to our setup |
| Graphics/compute code built without OpenGL or Vulkan (`with_gfx_compute`) | `mesa-26.patch`, `meson.build` | No: build-config only |
| GFX8 16-bit texels: Polaris returns them a dword per channel, and 26.3's ACO reads them packed, so half-float textures came out red-only. The renderer samples at 32 bits instead | `radeonsi/air-gfx8.patch` (renderer builds only) | Fixed on main by MR !45522 (Oct 2026), not in 26.3 |
| Threads keep SIGBUS unblocked (device memory faults on unaligned access) | `mesa-26.patch`, `u_thread.c` | No: specific to our setup |
| AIR front end (DarwinTV's, MIT) as `src/compiler/air`, for the desktop renderer | `build.sh` with `WINDFALL_AIR=1`, `radeonsi/air.patch`, `radeonsi/air-textures.patch`, `radeonsi/air-submit.patch`, `radeonsi/air-index.patch` | No: not part of Mesa |
| 32 constant buffers per shader instead of 16: Metal has 31, and Maps uses number 20, which crashed radeonsi | `mesa-26.patch`, `si_state.h` | Maybe |
| ACO's scratch addresses in the lower half of the address space, where our buffers are (GFX10) | `mesa-26.patch`, `aco_lower_to_hw_instr.cpp` | No: Linux's are in the upper half |
| Fragments that wait for each other, for Metal's raster order groups (GFX10 and newer): radeonsi sets the registers and passes the wave id, and ACO waits for the stores where a shader's epilog is separate. GFX8 has no such mode, so Polaris still ignores raster order groups | `mesa-raster-order.patch`, and `air-raster-order.patch` in the renderer | Maybe: radeonsi has no `fragment_shader_interlock` |
| Antialiasing as Metal has it: 2 and 4 samples in Direct3D's order (radeonsi's own differs), and the sample mask that a shader gets is the whole pixel's coverage, also when it runs per sample | `mesa-samples.patch`, and `air-antialiasing.patch` in the renderer | No: GL wants only the sample's own bit |
| Depths that a depth bias or a shader puts outside the viewport's range stay as they are without depth clamping; radeonsi always clamps them | `mesa-depth.patch` | No: GL wants the clamp |
| Shaders with a lot of memory for each thread: past 1 GB for all waves together, fewer waves run at once, and past 4 GB, or what the size register holds, that one draw or dispatch is left out. radeonsi keeps the size in 32 bits, so 16 GB became 0 and the card hung | `mesa-scratch.patch`, [why](../docs/mesa-fixes.md#shaders-with-a-lot-of-memory-for-each-thread) | A fault in Mesa, not sent |
| Arrays of simdgroup matrices in a thread's own memory: AIR counts all 64 elements of a matrix, of which a thread has two, so MetalFX's convolutions took 68 KB for each thread, and more than 8 GB for all of an RTX 3080 Ti's. Now such an array has room for those two only, unless a pointer walks along it | `air-matrices.patch` in the renderer | No: Metal's front end only |
| Kernels that write sRGB textures, or read them as images, on Nvidia's cards: those have no sRGB images, so the pass was refused, and Chess's reflections weren't blurred. Such a texture is bound as its linear format and the shader has the curve | `air-srgb.patch` in the renderer | No: Metal's front end only |
| How much of a constant buffer a shader reads: the type of its argument, unless the shader walks on from it. Where the card has a copy of the app's memory, only that is compared with it for a draw, not all that follows in the buffer: UZDoom keeps its constants in buffers of 19 and 12 MB, and comparing them took longer than drawing | `air-extent.patch` in the renderer | No: Metal's front end only |
| `getBytes` of a multisample texture gives all samples of a texel side by side, as Apple does. Chess finds what was clicked this way | `air-getbytes.patch` in the renderer | No: Metal's front end only |
| `sinpi`, `cospi` and `tanpi` don't use the card's sine, unpacked colors are the nearest floats, a sampler's level bounds are in steps of 1/64, and a sum over the SIMD group before a discard counts the pixels that are left, as Apple does | `air-exact.patch` in the renderer | No: Metal's front end only |
| Quad operations read the pixels of a quad that a shape or the target's edge cuts off, and one row of texels is copied with 0 bytes per row, as Apple does | `air-edges.patch` in the renderer | No: Metal's front end only |
| A fast `powr` whose exponent isn't a constant: `powr(0, 0)`, `powr(1, INFINITY)` and `powr(1, NAN)` are NaN, as Apple's | `air-powr.patch` in the renderer | No: Metal's front end only |
| Each sampler of an `array<sampler, N>` is bound, not only the first | `air-sampler-arrays.patch` in the renderer | No: Metal's front end only |
| Each texture of an `array<texture2d<...>, N>` at program scope is bound, not only the first | `air-scope-textures.patch` in the renderer | No: Metal's front end only |
| Copies between buffers and textures whose region, slice or rows lie outside, some of them because a sum passed 32 bits, are refused. They ended the app's renderer | `air-bounds.patch` in the renderer | No: Metal's front end only |
| Passes into a level or slice that an attachment doesn't have, and clears of a texture that can't be an attachment, are refused | `air-attachments.patch` in the renderer | No: Metal's front end only |
| Textures larger than Metal has are refused: Gallium counts slices in 16 bits, so one of 65,537 had memory for one | `air-sizes.patch` in the renderer | No: Metal's front end only |
| A texture over a buffer whose rows are shorter than its texels is refused | `air-rows.patch` in the renderer | No: Metal's front end only |
| Regions that cut through a compressed block, and views of blocks as texels, are refused | `air-blocks.patch` in the renderer | No: Metal's front end only |
| Loops that are entered in more than one place, such as a `switch` into a loop, lost their end or never finished | `../mesa/patches/loop-entries.patch`, [why](../docs/mesa-fixes.md#loops-that-are-entered-in-more-than-one-place) | A fault in Mesa, not sent |
| A shader that finds no memory for its code: radeonsi took the failed upload for a success and crashed at the next dispatch. Now it is uploaded again after a wait, or that dispatch is left out and the app gets an error. The threaded context wrote into the transfer of a map that had failed | `mesa-memory.patch`, and `air-memory.patch` in the renderer | Yes: both are faults in Mesa |
| Images by handle, for Metal's 128 textures a function (radeonsi has 32 texture and 16 image slots): a deleted handle gives its descriptor back, and the bounds check covers them (it had no case for them and ran into undefined behavior) | `mesa-handles.patch`, and `air-slots.patch` in the renderer | Yes: both are faults in Mesa |
| Argument buffers as Metal 3 apps use them: shaders follow the addresses in memory from buffer to buffer, and find textures and samplers there by their IDs. A buffer's address is its ID and an offset; a table turns that into the address on the card, with a bounds check | `air-conformance.patch` in the renderer | No: Metal's front end only |
| ETC2 and EAC blocks unpacked by Mesa's own decoder, which up to 26.3 is part of the OpenGL state tracker | `renderer/etc2.c` | No |
| A texture that differs from pixel to pixel: such textures are sampled in a loop that each pixel leaves with its result, and ACO could put that result in the register of the pixel's coordinate, which the rest of its quad still needs for the level of detail. The coordinates now have registers of their own. Not for textures picked inside an `if` or a loop, or after a `discard` that ends the pixel | `mesa-quads.patch` | Yes: RADV avoids it in control flow |
| Images that a shader declares and never reaches: radeonsi uploads images 0 to `num_images` - 1 and finds each by its binding, but Mesa adds up the image variables, so gaps between bindings left the last images out. The shader then took whatever lay in front of the table, and an RX 9070 XT hung in Godot's FSR 2. Now the count is the highest binding + 1 | `radeonsi/mesa-image-count.patch` | Maybe: GL numbers them without gaps |
| Zink with up to 128 textures and samplers per shader instead of 32, for pairs of a texture and a sampler | `mesa-units.patch` | Maybe |
| Zink on a card whose memory the CPU reaches only a part of: buffers that only copies reach stay out of that part, constants are in VRAM, and host-visible memory is the host's. A pipeline without memory for its shaders skips the draw instead of crashing | `mesa-placement.patch` | Maybe |
| Host memory that isn't coherent, for Nvidia cards in the Pi 5, whose PCIe doesn't snoop the CPU's caches: NVK no longer calls it coherent, and Zink then flushes and invalidates it. Zink had two faults there: the range of a buffer inside a larger one was cut to the wrong size, and images read back weren't invalidated. The flushes also asked the processor for the size of its cache lines, which macOS doesn't let programs do. All coherent memory is then in the 256 MiB of VRAM that the CPU reaches, so Zink keeps ordinary buffers out of it, and tells the front end how little of it uploads can take. NVK's table of images takes 4 MiB of it for each program instead of 32 (131,072 images), or the fourth program finds no room | `mesa-snoop.patch` | The faults maybe: Linux's cards are on hosts that snoop |
| Zink: indirect draws whose indices start further on in the index buffer, given as the draw's `start`, as radeonsi takes it | `mesa-indirect.patch` | Maybe |
| radeonsi, RDNA2 and newer: a pixel's place in its triangle. The card starts at another corner in some triangles and tells at which only if a shader asks | `mesa-barycentric.patch` | Yes |
| Zink: a pixel's place in its triangle (`gl_BaryCoordEXT`) through `VK_KHR_fragment_shader_barycentric`. Without the extension, equal weights | `mesa-barycentric.patch` | Yes |
| A buffer's, sampler's or table's index may be an expression of function constants, as Blender's are | `air-indexes.patch` | Yes |
| A buffer out of a local array is one of the buffers, not the texture or sampler kept beside it, as in Blender's shaders that fetch their own vertices | `air-local-buffers.patch` | Yes |
| radeonsi keeps the last sampler of a slot when NULL is bound there, also after the sampler is deleted. A new sampler at the same address in memory then counted as bound, and shaders went on with the old one: a repeating texture sometimes ended at its edge | `mesa-samplers.patch` | Maybe |
| Zink: a draw's descriptor set is put together in ordinary memory and copied to the card's in pieces of 16 bytes, without those of stages that the draw doesn't have, and all sets that change are bound in one call. Each store to the card's memory holds the processor up, for 68 ns on an M4 mini with a USB4 dock. NVK keeps which constant buffers follow from which set instead of looking through all 16 of each stage | `mesa-descriptors.patch` | Zink's part maybe. Mesa takes no AI changes to its Nvidia code |

Malum's own Mesa build (`radeonsi/mesa.patch`, Mesa `a2ca0acb`) has its own list. It also lets shaders write RGBA8 and BGRA8 sRGB textures on llvmpipe, which Maps asks for.

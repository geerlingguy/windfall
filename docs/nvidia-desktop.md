<!-- SPDX-License-Identifier: MIT -->
# The macOS desktop on an Nvidia card

How Windfall draws the desktop and apps' windows on an Nvidia card, what the runs on cards found, and what is open. The design comes from reading Mesa 26.3.3 and Windfall's own code on 2026-12-27.

**State:** it works from boot on the RTX 3060, RTX A2000, RTX A4000 and RTX PRO 6000 Blackwell in the Ampere Altra, and on [the Raspberry Pi 5](../package/README.md#nvidia-cards). On a stock Mac it is [a trial](../hosts/mac-desktop/README.md). On the RTX PRO 6000 at 3840x2160 and 60 Hz, a dragged window moves at 57 to 58 frames a second.

`renderer/test/test_nvidia.sh` checks the renderer's kinds of commands in Linux:

| Kinds of command | Right | Wrong |
|---|---|---|
| Zink on lavapipe, Mesa's Vulkan driver for the CPU | 52 of 53 | `slots` |
| RTX 3060, NVK over nouveau | 29 | `slots`, `orders`, `imageblock`, `blocks`, `commands` |
| RTX 3060, NVK over Windfall | 30 | `slots`, `orders`, `imageblock`, `commands` |
| RTX PRO 6000 Blackwell, NVK over Windfall (2026-12-29, with the fixes since) | 49 | `slots`, `orders`, `imageblock` |

- `slots`, a shader with 64 textures and 64 images, is refused so far. Shaders with up to 128 pairs of a texture and a sampler work (`pairs`).
- `legacies`, the alpha test of Apple's OpenGL layer: Vulkan has none, so the shader drops the pixel itself, with the draw's reference value from a constant buffer.
- `chain`, shaders that follow buffer addresses in memory, works on Zink since the merge, not run on a card.
- `orders` and `imageblock`, Metal's raster order groups and imageblocks in fragment functions, need fragment shader interlock, which NVK doesn't have.
- `blocks` is wrong only over nouveau, probably because the Altra damages writes to write-combined VRAM. Windfall's mapping isn't write-combined.
- `commands`, indirect command buffers that a kernel writes, had wrong buffers: Zink forgot the first buffer's number in shaders with 64-bit accesses whose first buffers are unused. That is fixed in `radeonsi/mesa-zink.patch`. It is right on the RTX PRO 6000 Blackwell since.
- Mesa's older driver, nvc0, stopped the card's channel in the first check, a copy into a texture, so Zink stays the plan.

## What the runs in macOS found

- Shaders that return halves, as nearly all of Core Animation's do, drew the bits of the half: black. Vulkan takes 16-bit values out of a fragment shader only with `storageInputOutput16`, which NVK and lavapipe lack. The renderer now widens them (`radeonsi/air-nvidia.patch`), with a check of its own (`halves`). The second boot confirmed it.
- Zink refused A8Unorm textures that shaders write or draw into, though NVK has the format (`radeonsi/mesa-zink.patch`).
- Without a Vulkan loader there is no `vkEnumerateInstanceLayerProperties`, and a macOS program's ID is shorter than NVK wants. Both stopped the renderer at its start and are fixed.
- Shaders that read what their target holds (`[[color(0)]]`), as Core Animation's do for rounded corners, could read nothing: Zink binds that texture only for programs that also have uniforms. Fixed in `radeonsi/mesa-zink.patch`, with a check of its own (`faded`), which also reads the second of two targets. NVK also needs a barrier before each such draw, as radeonsi does. The corners are right on the card since.
- The time per frame is one wait, for the copy of the finished picture (1920x1080, 16.6 MB) back into host memory: about 150 MB/s. The clocks aren't the cause, as `--clocks max` changes nothing. NVK copies with a compute shader there; Windfall now has it use the card's copy engine (`WINDFALL_NVIDIA_COPY=shader` goes back). On the card that takes 8 ms instead of 110. `windfall-nvidia serve` also prints the PCIe link now: gen 4 x16 at work, gen 1 when idle.
- NAK, NVK's shader compiler, panicked on a shader of Notification Center's that compares a constant for being a number. Fixed for the renderer and for Metal compute (`mesa/patches/nak-unordered.patch`), with a check of its own (`unordered`).
- Dragging a window takes 28 to 34 ms a frame, no better than on the CPU, but the renderer uses 8 to 14% of a core for it instead of 375%. About 23 ms of that is the renderer waiting for WindowServer, 7 ms the copy for VGA.
- 4,094 of the 4,096 draw states that Core Animation has used on that machine compile on the card. The other two read a BGR10A2Unorm texture. The renderer asks for every texture to be writable by kernels, which NVK doesn't have for that format. It now asks again without that. Not run on the card.
- Apps' windows are drawn on the card too since the runs `nvidia-apps-1` and `-2` of 2026-12-27, a renderer and a channel for each app. Twelve apps were right on HDMI, macOS's icons included, and no draw was refused. Dragging a window with them open takes 17.2 ms a frame, and WebGL in Safari runs at 58 to 60 fps in 1280x720. An app's renderer takes 28 to 124 MB, once 382.
- What the first of those runs had wrong: icons without their picture, two programs that lost the card, and two crashes. The points on several color targets, deep threadgroups and small stacks below are about them. Of 13 Metal tests that had gone wrong only on this card, 9 are exact now.
- While a WebGL page animated, the desktop took 33 ms a frame. About half of its renderer's work was uploading textures: the CPU wrote them into VRAM at 0.6 GB/s, which macOS maps as Device memory. They now go through host memory and the card's copy engine, and the desktop takes 16.7 to 17.7 ms a frame beside the page (`nvidia-apps-3`, 2026-12-27).
- Constants that the card itself has just written, texels of a cube view, and stores to a thread's memory in another size were wrong. All three are fixed, with checks of their own (`late`, `faced`, `punned`), and the three Metal tests that showed them are exact on the card.
- **Open:** of those 13 Metal tests, 127 for 128 in a blend, and writes to an RGB9E5 texture, which are refused. `sinpi` and `tanpi` are computed without the card's own sine since, and are closer than Apple's on an RTX A2000 (`renderer/test/app_exact_mac.m`, 2026-12-30; the two Metal tests themselves weren't run again).
- BC5 texels are the card's own, and stay different: between a block's two ends it is up to 0.026 from the exact value (0.056 for signed ones), and Apple's GPU, which has weights in steps of 1/64, up to 0.007 (0.018).
- **Open:** swapping the renderer under a running WindowServer froze the screen for up to 5 minutes (3 to 7 seconds with [PR 236](https://github.com/geerlingguy/windfall/pull/236)) and loses pictures that WindowServer keeps, such as the desktop's drive icons, until they are drawn again. A desktop that starts on the card has them from the start (3 of 3 boots on 2026-12-27).

## The path

```text
WindowServer → Metal plug-in → malum_gpud → AIR to NIR → Zink → NVK → WindfallAccelerator → card
```

The renderer (`malum_gpud`) draws through Mesa's Gallium interface, and only the driver below it is AMD's. For GA10x cards Mesa offers Zink, which turns Gallium into Vulkan, on NVK, its Vulkan driver. NVK uses NAK and NIL, which Windfall's Metal compute already builds for macOS.

## The other candidate: nvc0

Mesa's older Gallium driver for Nvidia, nvc0, also lists these cards: their 3D class (0xc797) in `nvc0_screen.c`, and their instructions in its own shader compiler. It would skip Vulkan altogether, and what it needs from Linux is one library of about 1,800 lines (`winsys/nouveau/drm`) that Windfall could replace, as `ac_windfall_drm.c` does for AMD.

| | Zink on NVK | nvc0 |
|---|---|---|
| Between the renderer and the card | two drivers | one |
| Shader compiler | NAK, already used by Windfall's Metal compute | its own, new to Windfall |
| Constant buffers per shader (Metal has 31) | 32 | 15 |
| Images per shader without handles | 32 | 8 |
| Mesa's own choice for these cards | yes, since Turing (`loader.c`) | no, only on request |

Zink on NVK is the plan, for the limits and because Mesa's developers use it on these cards. nvc0 is the way out if Zink fails, so step 1 runs both.

## What each part needs

1. **NVK on our kernel module.** NVK keeps all that depends on the kernel driver behind one interface, `nvkmd` (about 1,500 lines for Linux's nouveau). A second backend, `nvkmd/windfall`, answers it with `ALLOC`, `SUBMIT` and `WAIT`:
   - Memory: VRAM from `ALLOC`, host memory from the host window, both at the fixed addresses they have now.
   - Images: NVK wants to choose the kind of each page. Our page tables are made once, by `serve`. So an image gets its memory's address in the second mapping (`WF_NV_TILED`), which is right for color and for 32-bit float depth. 16-bit depth, 24-bit depth and stencil have kinds of their own: more fixed mappings, or `serve` changes pages on request. No compression at first, which costs speed.
   - Sparse resources: left out.
   - Fences: the kernel's sequence numbers, as `radeonsi/ac_windfall_drm.c` does for AMD's.
   Written: `radeonsi/nvkmd_windfall.c`. The kinds of pages are six more fixed mappings (`wf_nv_kind()`), and commands go through `PUSH` instead of `SUBMIT`. NVK starts on it and sends its commands, checked by a stand-in for the kernel in Linux (`renderer/test/test_nvidia.sh WORKDIR windfall`), and it draws on the RTX 3060 in Linux.
2. **A channel for each client.** At first all clients share one. That works for Metal compute, whose every submission sets all it needs. NVK sets up a channel's 3D state and its macros once and relies on them, so another client's commands in between would break it. `serve` should therefore make several channels, and the kernel should give each client its own, with its own ring. The firmware then switches between them. A fault then also stops only one client: `serve` marks its channel (`WF_NV_LOST`), so nobody waits for it any more, and the client's next `PUSH` fails. 
   Written: `serve` makes 32 channels (seven before the end of December 2026). The first is still everyone's, for `SUBMIT`, and `PUSH` gives a client one of the others (`kernel/windfall_channels.hpp`, `ci/kernel/turns_test.sh`). Three channels run on the real firmware, two of them at once. **Open:** more programs that draw at once than there are channels: the rest get an error and draw on the CPU.
   Up to eight clients get a second channel, on a copy engine that works beside the drawing (`Compute::open_copies()`, on an RTX A2000 and an RTX PRO 6000 Blackwell so far). `PUSH` takes the number of the client's other channel to wait for, the kernel module checks it and writes the wait into the ring itself. NVK shows it as a transfer queue, and Zink sends pictures for host memory there (`radeonsi/mesa-picture-copies.patch`): the copy waits for the drawing, and later drawing into the same texture waits for the copy. `renderer/test/test_app_pictures.sh` checks that on a Mac without a card. Blackwell's published header lacks the bits for the wait, but Nvidia's own kernel module (`uvm_hal.c`) uses Hopper's there, which are the same. On every card `serve` first checks that a copy really waits, and leaves these channels out if it doesn't. The copy engine must have a runlist of its own: a GB202 lists three more graphics engines, for cards split in parts, and channels on the copy engines beside those end with fault type 4 and take every other channel with them. An RTX 5090 lists such copy engines without their graphics engines (issue 526), and an RTX 5090 Laptop fails the same way, so on Blackwell Windfall passes over the first four, which belong to graphics on all GB20x chips (Nvidia's `kernel_ce_gb202.c`); not run on those two cards yet. `serve` logs the engines, and `WINDFALL_COPIES=0` leaves these channels out.
3. **Zink without a Vulkan loader.** It opens `libvulkan` and asks it for functions. NVK is linked into the renderer instead, so Zink gets NVK's own entry point.
4. **The renderer.** `air.patch` and the patches after it have a path for radeonsi and one for llvmpipe. Zink has a third. What it had to change:
   - Zink has one unit for a texture and its sampler, where Metal chooses the two apart: each pair in use gets a unit.
   - Constant buffer 0 belongs to OpenGL, so Metal's move up by one and a shader's constant tables go into 0.
   - Threadgroup memory whose size only the dispatch knows becomes part of the shader, as Vulkan has no such size.
   - The last reference to a buffer goes back through the context. Zink otherwise frees what its commands still use.
   - Zink itself listed a texture twice that a shader both reads and asks for its size, which overwrote memory in lavapipe (`radeonsi/mesa-zink.patch`).
   - Division: the card multiplies with a reciprocal, which is zero for the largest divisors, so the renderer corrects it as it does for AMD's cards.
   - Zink let a shader read one color target. The shaders that macOS draws its icons with read two, so now it can be all eight.
   - The card takes threadgroups of 1024x1024x64 threads at most and stops the program at a deeper one (`SKEDCHECK16_CTA_THREAD_DIMENSION_ZERO`), where Metal takes 1,024 threads in any shape. The renderer makes a deep group a flat one.
   - A thread of macOS has 512 KB of stack by default, too little for NVK's shader compiler, so Mesa's threads now get 8 MB.
   - Not done: raster order without fragment shader interlock, and textures by handle, for more than 32 in a shader.
5. **macOS.** Mesa's NVK and Zink have to build with Zig for macOS, as radeonsi does. Large uploads are slow today (0.6 GB/s by the CPU), so the card's copy engine is worth using.

   Written: `WINDFALL_NVIDIA=1 renderer/build.sh zig` builds `malum_gpud` with both linked in, and it runs.
6. **Showing it.** The first version copies each frame to the VGA screen's memory, as the desktop does with AMD cards that have no monitor. Until that is written for NVK, WindowServer gets each frame through the CPU. HDMI and DisplayPort on the card come after that, through the firmware's display calls.

## WindowServer goes on while the card draws

On the Ampere Altra, with the RTX A4000. Other cards need `WINDFALL_AHEAD=1` in `serve`'s environment; without it nothing changes for them.

1. **Unchanged pictures cross once.** Core Animation makes a new Metal texture over the same memory for each frame and drops it afterwards. For a scrolling window that was about 30 pictures, 11 to 14 MB a frame. WindowServer's plug-in now hashes such memory once per command buffer, and the renderer keeps up to 512 of these textures (192 MiB), named by their content (`renderer/metal/malum_kept.h`).
2. **The answer to a present comes before the card has drawn it** (`renderer/metal/rwa/malum_ahead.h`). WindowServer is at most one frame ahead. A frame may come in several presents: Core Animation ends its command buffer in the middle of one when a window's round corners need what is below them. Frames that read an app's own card memory still wait, as the app may draw into it after the answer.
3. **The monitor shows only finished frames.** The renderer and `serve` share a small file (`include/windfall_ahead.h`): which buffers are unfinished, and which one the monitor reads. The renderer writes first and then looks, and `serve` does the same, so one of the two always sees the other.
4. **Errors arrive one frame later.** The counts of a frame that was answered early go into the next answer. A frame that fails late is never shown, and the next one waits for its own result.

To compare on a running desktop: `touch /private/var/run/windfall-nvidia.wait` makes WindowServer wait for each frame again, within a second, and deleting it ends that. The pictures of point 1 stay on either way.

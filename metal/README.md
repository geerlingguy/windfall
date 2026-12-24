# PectinPolaris

A compute-only Metal device for Polaris GPUs (tested on an RX 460, Polaris 11)
on the Raspberry Pi 5's PCIe1 lane. Work in progress: stage 4c of the RX 460
Metal plan.

| Piece | Where it runs | Privileges |
| --- | --- | --- |
| `PectinPolarisAccelerator` (kernel/windfall_accel.cpp) | kernel | owns the GFX ring and register BAR |
| `windfall-amdgpu gfx-init` (amdgpu) | Pi, once per boot | root: loads firmware through the SMU, starts the ring, hands it to the kernel |
| `PectinPolaris.bundle` (device.m) | in the app's process | any user: maps VRAM, submits indirect buffers |
| `polaris-metal-test` | Pi | any user: loads the bundle and checks it through the Metal API |

## What works

Buffers (shared and private), command queues, command buffers with completed
and scheduled handlers, and the blit encoder's `fillBuffer:range:value:` and
`copyFromBuffer:sourceOffset:toBuffer:destinationOffset:size:`, and compute:
libraries from Metal source (Apple's front end, through `_MTLDevice`),
compute pipeline states, and the compute encoder's buffers, `setBytes:`,
`dispatchThreadgroups:` and `dispatchThreads:` (partial threadgroups).

Also, tested on an RX 460 (`polaris-metal-test`, "Textures"): textures
(1D, 2D, 3D, cube and arrays, with mipmaps; views; on a buffer; from a heap)
and samplers in kernels, `replaceRegion:` and `getBytes:`, and blits between
buffers and textures. Placement heaps of private storage are one block of
VRAM, so resources in them can share memory.

Tested on an RX 580 (`polaris-metal-test`, "Linked visible
functions"): the visible functions a pipeline descriptor links
(`linkedFunctions`), inlined into the kernel. Function pointers and visible
function tables aren't supported.

Not yet: compressed and multisample textures, texture buffers, IOSurface
textures, `generateMipmapsForTexture:`, reading a cube texture without a
sampler or writing one, rendering, threadgroup buffer arguments
(`setThreadgroupMemoryLength:atIndex:`; static `threadgroup` arrays work),
scratch memory (kernels that spill registers or index private arrays),
indirect dispatch, and argument buffers. A kernel that needs one of these
fails at pipeline creation with an error.

## Design notes

- **Host copies of shared buffers.** The VRAM aperture is device memory to the
  CPU: unaligned accesses and the `DC ZVA` that `memset` and `memcpy` use fault
  on it. Apps get a host copy from `-contents` instead. Before a command buffer
  uses a buffer, the copy goes to VRAM with aligned stores if its hash changed
  since the two last matched. After the GPU writes a range, that range is read
  back. Stage 5 (GART, system-memory buffers) removes the copies.
- **Shared buffers stay on the card until the app looks.** Until something calls
  a shared buffer's `-contents`, the CPU can't see its memory, so what the GPU
  writes isn't read back. The first call copies it, and from then on the buffer
  is kept in step as above. `PECTIN_POLARIS_UNREAD=0` turns this off.
  `PECTIN_POLARIS_STATS=1` lists what still crosses PCIe, by kind and size.
- **Managed buffers copy only what the app asks for.** With
  `MTLStorageModeManaged`, `didModifyRange:` says what goes to VRAM and
  `synchronizeResource:` what comes back, so nothing is hashed or read back
  in between. A new one that nobody has written gets its zeros from a GPU fill.
  `PECTIN_POLARIS_MANAGED=0` treats them as shared, for
  comparisons, and `PECTIN_POLARIS_STATS=1` prints how much was read back for
  each kind when the app exits.
- **All of VRAM, not just the aperture.** The CPU sees only the first
  256 MiB of VRAM through the BAR. Private buffers, host-backed buffers over
  32 MiB and read-only client memory (a mmap'd model file) live in the VRAM
  above it (the kernel's ALLOC with flag 1, up to 16 MiB below the top). Host
  copies of those move through an 8 MiB staging area in the aperture, one GPU
  copy per chunk. `recommendedMaxWorkingSetSize` counts both.
  `PECTIN_POLARIS_HIGH=0` keeps everything in the aperture, for comparisons.
- **Pipelines compile per threadgroup size.** `paco_compile`
  (aco, linked in as `libpaco.a` with Mesa and a static
  LLVM) turns the function's AIR into gfx803 code through air2nir, NIR and
  ACO for a fixed threadgroup size. A pipeline compiles 64x1x1 when created,
  to report errors and size `maxTotalThreadsPerThreadgroup`, and any other
  size the first time it's dispatched with it.
- **Textures are linear.** `aco/paco_texture.c` lays a texture out as rows of
  texels, so the copy kernel can fill and read it, and makes the descriptor the
  GPU's image instructions use. The pixel format is in the descriptor, so a
  kernel compiles once for all of them. Descriptors follow the buffers' entries
  in the binding table (`amdgpu/paco.h`). They name GB_TILE_MODE8, which must
  be amdgpu's (linear aligned): start the card with
  `gfx-init --tiling card.rec`. Linear is slower to sample than tiled.
  `aco/test/test.sh` checks layouts, descriptors and kernels without a GPU.
- **Blits are Metal kernels.** The fill and copy kernels are Pectin's own
  (`compiler/mfcs_fill_buffer.metal`, `mfcs_copy_bytes.metal`),
  compiled for gfx803 by `pectin-aco` when the bundle is built.
- **One submission per operation.** Every blit is submitted and waited for, so
  `commit` returns with the command buffer complete. That's correct but slow.
  Batching comes once compute works.
- **One process at a time.** VRAM is allocated inside the process. Two
  processes using the device would overlap. Kernel-side allocation is part of
  stage 4d.
- **Found by Metal.** The accelerator names `PectinPolaris` in
  `MetalPluginName`, so `MTLCopyAllDevices` loads
  `/Library/GPUBundles/PectinPolaris.bundle` and lists the device once
  `gfx-init` has run. It is headless and removable, so it's never the system
  default, and WindowServer gets no device. The bundle is universal (arm64,
  and an arm64e slice made as PectinMetal's), and `kernel/build.py` puts its
  CDHashes in the trust cache when `build/polaris-metal` has it, so platform
  processes may load it. Rebuild the kernel after rebuilding the bundle.
- **Model name from the PCI IDs.** The kernel sets `model` (from libdrm's
  `amdgpu.ids` for Polaris 11) and `VRAM,totalMB` on the GPU's PCI nub and the
  accelerator. System Information and the Metal device's `name` show it.

## Build and run

On the Mac, after `aco/build.sh`:

```
metal/build.sh
```

On the Pi, after `sudo ./windfall-amdgpu gfx-init --fw polaris-fw`:

```
./polaris-metal-test PectinPolaris.bundle
```

or, with the bundle installed in `/Library/GPUBundles` and a kernel built
after it, through Metal's own device list:

```
./polaris-metal-test --system
```

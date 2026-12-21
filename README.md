# Windfall

A Metal driver for old AMD Polaris GPUs (GCN 4, gfx8: RX 400 and RX 500 series) under macOS on
hardware Apple never shipped them with. It is one tree for every host: Pectin on the Raspberry Pi 5 and
Malum on the Ampere Altra today, and any other macOS environment that can publish a PCI device.

**Supported:** Polaris (GCN 4th gen, "Arctic Islands"). **Not yet supported:** Vega (GCN 5th gen),
Navi 1x (RDNA), Navi 2x (RDNA 2), Navi 3x (RDNA 3), Navi 4x (RDNA 4), and the older GCN 1st to 3rd gen
parts (Southern, Sea and Volcanic Islands: HD 7000, R7/R9 200 and 300, Fury).

## Compatibility

The PCI ID decides, not the name on the box: some RX 550s and RX 560s use a different chip than the
usual one. Firmware comes from linux-firmware's `amdgpu/` folder.

| Card | Chip | PCI IDs | Firmware | Pi 5 (Pectin) | Ampere Altra (Malum) |
|---|---|---|---|---|---|
| RX 580 | Polaris 20 | 1002:67df | `polaris10_*` | Tested (8 GB, Dec 2026) | Tested (8 GB, Dec 2026) |
| RX 570 | Polaris 20 | 1002:67df | `polaris10_*` | Should work, untested | Untested |
| RX 470, RX 480 | Polaris 10 | 1002:67df, 67c0-67cf | `polaris10_*` | Should work, untested | Untested |
| RX 590 | Polaris 30 | 1002:67df (rev e1, f7) | `polaris10_*` | Should work, untested | Untested |
| RX 460 | Polaris 11 | 1002:67ef | `polaris11_*` | Tested (4 GB, Dec 2026) | Tested (4 GB, Dec 2026) |
| RX 560 | Polaris 21 | 1002:67ef, 67ff | `polaris11_*` | Should work, untested | Untested |
| RX 540, RX 550 | Polaris 12 | 1002:6980-699f | `polaris12_*` | Untested (new, from amdgpu's tables) | Untested |
| Radeon Pro WX 2100-7100 | Polaris 10/11/12 | as their chip | as their chip | Untested | Untested |

"Should work" means the chip family has been tested and only the card is new. On both hosts, the desktop
renderer (radeonsi) also needs a recording of the card's Linux amdgpu answers ([below](#card-recording));
Metal compute does not. The desktop renderer has run on the RX 460 on both hosts, and on the RX 580 on the Altra.

Windfall grew out of two projects that wrote the same driver twice: the RX 460 and RX 580 work in
[geerlingguy/pectin](https://github.com/geerlingguy/pectin) and the RX 460 work in
[geerlingguy/macos-on-ampere](https://github.com/geerlingguy/macos-on-ampere). Neither host loads kexts
at run time, so the kernel half is compiled into each host's kernel image from this tree.

## Install

Windfall is not standalone yet ([#13](https://github.com/geerlingguy/windfall/issues/13)). macOS on these machines
loads no kexts at run time and runs system plug-ins only when the kernel's trust cache lists them, so two parts are
built into the host:

| Part | Needs the host's build? |
|---|---|
| Kernel module (`kernel/`) | Yes: compiled into the host's kernel |
| Metal bundle and WindowServer plug-in | Built here, but the kernel must be rebuilt after every change so that it trusts them |
| `pectin-amdgpu`, `malum_gpud`, firmware | No: copy them to the machine and run them |

The host has Windfall as a submodule; there is nothing else to patch. You need the card's firmware on the machine:
the nine `polaris10_*` or `polaris11_*` files `rlc`, `pfp`, `ce`, `me`, `mec`, `smc`, `smc_sk`, `k_smc` and `k2_smc`
(`.bin`) from [linux-firmware](https://gitlab.com/kernel-firmware/linux-firmware/-/tree/main/amdgpu), in one folder.
The table above says which family a card uses.

### Raspberry Pi 5 (Pectin)

Start from a Pi that already boots Pectin. Upstream Pectin doesn't have the Windfall hooks yet: use the
[geerlingguy/pectin](https://github.com/geerlingguy/pectin) branch that carries this submodule, with the build
prerequisites and inputs of its `docs/runtime.md` in place. On an Apple silicon Mac, in that checkout:

```sh
git submodule update --init windfall
tools/graphics/amdgpu/build.sh        # build/pectin-amdgpu
tools/graphics/amdgpu/aco/build.sh    # the shader compiler (a few minutes the first time)
graphics/polaris/build.sh             # build/polaris-metal/PectinPolaris.bundle
make                                  # build/output: the kernel, which trusts both bundles, and PectinMetal.bundle
scp -r build/pectin-amdgpu build/polaris-metal/PectinPolaris.bundle build/polaris-metal/polaris-metal-test \
    build/output/Library/GPUBundles/PectinMetal.bundle build/output/BOOT/kernel_2712.img polaris-fw PI:
```

On the Pi, keep the old kernel and bundles, install the new ones together and reboot (`pectin-boot` comes from
Pectin's `tools/storage/boot/setup.sh`; the kernel refuses a bundle from another build):

```sh
sudo pectin-boot mount
cp /Volumes/BOOT/kernel_2712.img ~/kernel_2712.img.old
cp -R /Library/GPUBundles ~/GPUBundles.old
sudo ditto ~/PectinMetal.bundle /Library/GPUBundles/PectinMetal.bundle
sudo ditto ~/PectinPolaris.bundle /Library/GPUBundles/PectinPolaris.bundle
sudo cp ~/kernel_2712.img /Volumes/BOOT/kernel_2712.img
sudo pectin-boot unmount && sudo reboot
```

After each boot, start the card and check Metal on it:

```sh
sudo ./pectin-amdgpu gfx-init --fw polaris-fw   # RX 580: add --power-limit 110 --sclk-max 1100
./polaris-metal-test --system
```

Metal compute apps can use the card from here on. To see the Pi's desktop on the card's own HDMI port as well, see
[amdgpu/README.md](amdgpu/README.md#extending-the-desktop).

**The desktop drawn by the card** (radeonsi; tested on the RX 460) is off until you switch it on. Build the renderer
on the Mac (needs Homebrew's LLVM, meson, ninja and mako), and put its five files in one folder on the Pi, with
`windfall/renderer/desktop/windfall-desktop` next to it:

| File | From |
|---|---|
| `malum_gpud` | `windfall/renderer/build.sh mac`, then `windfall/build/renderer/malum_gpud` |
| `pectin-amdgpu`, `polaris-fw/` | as above |
| `card.rec` | a [recording](#card-recording) of the same card model |
| `pipelines.bin` | the shaders to build at boot, as an earlier run logged them. To start without one, use an empty file (`touch`, not tested yet): the renderer logs what macOS asks for as it runs, so the first session stutters |

```sh
sudo ./windfall-desktop install .
sudo /usr/local/windfall/windfall-desktop on
sudo reboot    # first let /var/log/windfall-desktop.log reach "warmed" (no such line with an empty pipelines.bin)
```

`sudo /usr/local/windfall/windfall-desktop off` and a reboot go back to Pectin's own drawing.

### Ampere Altra (Malum)

Start from an Altra that already boots macOS with
[macos-on-ampere](https://github.com/geerlingguy/macos-on-ampere), whose README covers the machine setup. It has
Windfall as `malum/windfall`, and its scripts do the rest. From the control machine, with the Altra running Linux and
`amdgpu` loaded:

```sh
git submodule update --init malum/windfall
harness/astra-machine NAME SERIAL USB GPU    # adds the card's PCI address and BARs to the machine's config
harness/astra-gpu                            # the renderer without the card (llvmpipe) and the toolchain
harness/astra-polaris record                 # the card's recording, once per card
harness/astra-polaris build                  # everything from Windfall, and the firmware from linux-firmware
harness/astra-pack --macos --desktop         # a boot payload that trusts the new Metal bundle
```

Boot that payload, then with macOS running:

```sh
harness/astra-polaris install
harness/astra-polaris start                                                # once per boot: post and start the card
harness/astra-polaris boot MALUM_GPU_SCANOUT=16 MALUM_GPU_SCANOUT_ONLY=1   # or: at every boot, with the desktop on its HDMI
```

`harness/astra-polaris boot-off` goes back to llvmpipe. The Altra draws its desktop with `renderer/`
(checked at `d497b5c`, RX 580, 1080p60), still with its own copy of the WindowServer plug-in;
[docs/MALUM-HANDOFF.md](docs/MALUM-HANDOFF.md) has the steps to move that too.

### Card recording

radeonsi asks Linux's amdgpu about the card when it starts. macOS has no amdgpu, so the renderer replays answers
recorded once on Linux with the same card model: `harness/astra-polaris record` in macos-on-ampere writes
`build/polaris/DEVICE-REV.rec`, for example `67ef-cf.rec` for an RX 460. The same file works on both hosts.
Don't commit recordings, firmware or VBIOS dumps.

## Roadmap: one desktop path

The goal is one desktop path on Mesa's radeonsi for both hosts. Malum's desktop has always used it; Pectin's runs on it
since December 2026 (RX 460), next to its older path, WindowServer's common draws as compute kernels (`compositor/`).
Metal compute (`PectinPolaris.bundle`) is already shared. The steps:

1. radeonsi's connector (`radeonsi/ac_pectin_drm.c`) works on either host: ABI caps, HOSTALLOC, cache
   maintenance when not coherent, its heap in GPU-only VRAM.
2. Card facts (chip, CUs, tiling, VRAM) read from the card and VBIOS instead of a Linux recording.
3. Proven on the Altra (RX 460, then RX 580: done), then brought to the Pi (RX 460: done; RX 580 still to test).
4. Measured against the Pi's compositor (drag bench moves/s, p95/p99, gaps over 50 ms).
5. The card becomes a real macOS display on the Pi (its own IOMobileFramebuffer with the monitor's EDID
   modes), so the Pi's HDMI and the mirror are no longer involved. Until then the card mirrors the Pi's
   display (see [amdgpu/README.md](amdgpu/README.md#mirroring-the-pis-desktop)).

On the Pi, PectinMetal hands WindowServer to the renderer when `/Library/GPUBundles/windfall-desktop.on` is there;
`renderer/desktop/windfall-desktop` ([install](#raspberry-pi-5-pectin)) starts the renderer at boot and flips that
switch, also over SSH. WindowServer goes back to PectinMetal's own drawing when the renderer doesn't start in 45 seconds, or after three
starts in a row that each lasted under five minutes. Frames go from the card's memory straight to its outputs; the
card copies what changed into the hidden one of the Pi's two buffers and shows it once whole, at most 30 times a second.

**Backing out stays possible at every step:**

- The current paths stay in the tree and keep building in CI until the new one has beaten them on hardware.
  `compositor/` is removed only in its own PR after that, so reverting that one PR brings it back.
- The new path is opt-in per host while it is tested: a run-time switch that works over SSH (the
  screen may be blank), off by default, so a machine goes back with a reboot, no rebuild. If the new path can't start, the
  host falls back to its current one and logs why.
- A host that fails a step keeps its current path; the other host can still move on.
- Before each install, the kernel image, bundles and tools are saved together; on the Pi they are restored
  together, because the kernel trusts specific bundle builds.
- Each step is its own PR with the hardware result in it; master is tagged before the switch flips on a
  host (`pre-radeonsi-pectin`, `pre-radeonsi-malum`), and hosts pin Windfall by commit, so a host goes back
  by moving its submodule to the tag.
- Kernel ABI changes only add selectors and caps (ABI version goes up); old user space keeps working.

## Layout

| Path | What | Runs in |
|---|---|---|
| `include/windfall_abi.h` | The user-client interface: selectors, caps, map types (ABI 1) | everywhere |
| `kernel/` | `PectinPolarisAccelerator`: GFX ring, fences, VRAM and host memory allocation, ATOM BIOS interpreter | host kernel |
| `hosts/NAME/windfall_host_impl.hpp` | One glue header per host (see `kernel/windfall_host.hpp`) | host kernel |
| `amdgpu/` | `pectin-amdgpu`: posting, firmware, GFX ring bring-up, power management (Linux powerplay, fetched), display, desktop mirror | user space, root |
| `compiler/`, `aco/` | `pectin-aco` and `libpaco.a`: Metal AIR to NIR to Mesa ACO to GCN code | build host and the bundle |
| `metal/` | `PectinPolaris.bundle`, the Metal device, and `polaris-metal-test`; llama.cpp patches | Metal apps |
| `compositor/` | WindowServer compositor kernels (Pectin only; needs Pectin's mfws headers) | WindowServer |
| `radeonsi/` | Mesa radeonsi winsys for macOS (the all-in-VRAM desktop) | the desktop renderer |
| `renderer/` | Project Malum's desktop renderer (`malum_gpud`) and its WindowServer plug-in; `desktop/windfall-desktop` runs it on the Pi | its own process, WindowServer |
| `mesa/` | Patches to the pinned Mesa 26.3.2 | build |
| `ci/` | Host-independent checks GitHub Actions runs | CI |

## Hosts

Each host sets these in its glue header, and the kernel reports them in INFO so user space adapts:

| | Pectin, Pi 5 (BCM2712) | Malum, Ampere Altra |
|---|---|---|
| PCIe snoops CPU caches | no: user space cleans and invalidates (`dc civac`) | yes (`WF_CAP_COHERENT`) |
| GPU address of host RAM | `1 << 36 \| phys` | `phys` |
| Host memory | `HOSTALLOC`: 16 MiB contiguous regions | `HOST`: a 256 MiB window the loader reserves below 4 GiB |
| AGP aperture | `pectin-amdgpu gfx-init` | the kernel, at `HANDOFF` |
| Memory clock | left to DPM (pinned, the RX 580 dropped off the x1 bus and drew 25 W more) | pinned high (`WF_CAP_MCLK_HIGH`) |
| Service | IOGPU when IOGPUFamily is there | IOAccelerator |
| Posting | the kext, before publish | `pectin-amdgpu post`, after publish |
| Desktop | radeonsi renderer behind a switch, else compositor kernels; VRAM scanout | radeonsi renderer + cursor and flips |

## Build

```sh
amdgpu/build.sh            # pectin-amdgpu (macos on a Mac, linux elsewhere, malum with ZIG=zig)
aco/build.sh               # pectin-aco and libpaco.a; needs LLVM 21+, meson, ninja, mako
metal/build.sh             # PectinPolaris.bundle on a Mac (metal/build-zig.sh without Apple's SDK)
ci/kernel/build.sh         # the kernel module for every host configuration, against stub KPIs
ci/pm_sim.sh [ROM]         # power management against a simulated register file and a VBIOS dump
```

A host builds `kernel/windfall_accel.cpp` and `kernel/atom_bios.cpp` with `kernel/`, `include/` and its
glue header on the include path, then calls `windfall::publish()` from its PCI driver.

GPU firmware, VBIOS dumps and recordings are downloaded or captured on the machine and never committed.

### Changes to Mesa we carry

`radeonsi/build.sh` downloads the Mesa 26.3.2 release (checksum checked) and changes it in two places:
`radeonsi/mesa-26.patch` (a diff) and a few pattern-matched edits in `build.sh` itself, which survive line
shifts between Mesa versions. Drop each one once a Mesa release we use has it.

| Change | Where | Upstream |
|---|---|---|
| Barrier fallback (no pthread barriers, e.g. macOS): `util_barrier_wait()` returned true in every thread, so a thread could destroy the barrier while another was still waking; processes froze on exit with an empty shader cache | `build.sh` edit of `src/util/u_thread.[ch]` | Fixed on main (99c1fd045, MR !45829), not in 26.3 |
| radeonsi writes its own context defaults (`has_clear_state` off; `AC_PECTIN_CLEAR_STATE=1` undoes it) | `build.sh` edit of `src/amd/common/ac_gpu_info.c` | No: our `gfx-init` doesn't load a clear-state table yet |
| Graphics/compute code built without OpenGL or Vulkan (`with_gfx_compute`) | `mesa-26.patch`, `meson.build` | No: build-config only |
| GFX8 16-bit texels: Polaris returns them a dword per channel, and 26.3's ACO reads them packed, so half-float textures came out red-only. The renderer samples at 32 bits instead | `radeonsi/air-gfx8.patch` (renderer builds only) | Fixed on main by MR !45522 (Oct 2026), not in 26.3 |
| `streaming-load-memcpy` asm labels that Apple's assembler rejects | `mesa-26.patch` | Maybe |
| Threads keep SIGBUS unblocked (device memory faults on unaligned access) | `mesa-26.patch`, `u_thread.c` | No: specific to our setup |
| AIR front end (DarwinTV's, MIT) as `src/compiler/air`, for the desktop renderer | `build.sh` with `WINDFALL_AIR=1`, `radeonsi/air.patch`, `radeonsi/air-textures.patch`, `radeonsi/air-submit.patch` | No: not part of Mesa |

Malum's own Mesa build (`radeonsi/mesa.patch`, Mesa `a2ca0acb`) has its own list.

## Licensing

The repository is GPL-3.0-or-later (`LICENSE`). Code that is linked into Apple's kernel or processes
(the kernel module, the Metal bundle, the radeonsi winsys and the headers they share) is MIT
(`LICENSE-MIT`), marked with SPDX lines. See `ACKNOWLEDGMENTS.md` for the projects Windfall learns
from or downloads.

## Provenance

Imported from pectin `53ba281` (Pi 5 tip `d3a6bc8`) and merged with macos-on-ampere `b8e63fc`
(its copy of pectin `58abd00` plus the Altra's changes).

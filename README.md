# Windfall

A Metal driver for AMD Polaris GPUs (GCN 4, gfx8: RX 400 and RX 500 series), and now the first RDNA2 card (gfx10.3:
RX 6700 XT), under macOS on hardware Apple never shipped them with. It is one tree for every host: Pectin on the
Raspberry Pi 5 and Malum on the Ampere Altra today, and any other macOS environment that can publish a PCI device.

<p align="center">
  <img src="docs/images/amd-gpu-raspberry-pi.jpg" alt="A Raspberry Pi 5 next to a Sapphire AMD Radeon graphics card" width="600">
</p>

**Supported:**

- Polaris (GCN 4th gen, "Arctic Islands"): RX 400 and RX 500 series
- RDNA2 ("Navi 2x"): RX 6700 XT, on the Ampere Altra. Other RX 6000 cards are untested, and most need
  [small driver changes](#rdna2-rx-6000-series) first

## Benchmark results

The Pi's RX 580 was capped at 110 W and 1100 MHz; the other two cards had no added limit. Higher is better.

| Benchmark | Pi 5, RX 580 8 GB (110 W cap) | Pi 5, RX 460 4 GB | Ampere Altra, RX 580 8 GB |
|---|---:|---:|---:|
| Geekbench 7 Metal GPU | [1951](https://browser.geekbench.com/v7/gpu/534265) | No score yet | [4682](https://browser.geekbench.com/v7/gpu/533753) |
| Llama 3.2 3B prompt processing (tokens/s) | 369.4 | 191.1 | 423.9 |
| Llama 3.2 3B token generation (tokens/s) | 54.3 | 30.0 | 62.7 |
| Desktop frames while a window moves (capped at 60 fps) | About 60 | About 60 | 57-58 |

- **Llama:** `llama-bench` with Llama 3.2 3B Instruct Q4_K_M, a 512-token prompt and 128 generated tokens, all layers on
  the card, with [Windfall's patch and GCN prompt kernel](metal/llama.cpp).
- **Desktop frames:** frames the card drew during a scripted window move. Each host used its own script. The Pi's own
  HDMI port shows about 28 of those frames a second.
- **More results:** the Altra's runs, settings and logs are in macos-on-ampere's
  [BENCHMARKS.md](https://github.com/geerlingguy/macos-on-ampere/blob/master/docs/BENCHMARKS.md).

## Compatibility

### Polaris (RX 400 and RX 500 series)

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
Metal compute does not. The desktop renderer has run on the RX 460 and the RX 580 on both hosts.

### RDNA2 (RX 6000 series)

One card has been tested, the RX 6700 XT, and only on the Altra. The other rows are estimates from reading the code, not
results.

| Card | Chip | PCI IDs | Firmware | Ampere Altra (Malum) | What it would take |
|---|---|---|---|---|---|
| RX 6700 XT | Navi 22 | 1002:73df (rev c1) | `navy_flounder_*` | Tested (12 GB, Dec 2026) | Works, with the limits below |
| RX 6700, RX 6750 XT, RX 6750 GRE 12GB | Navi 22 | 1002:73df (other revs) | `navy_flounder_*` | Untested | Probably nothing: same chip and PCI ID, so the driver accepts it |
| RX 6600, RX 6600 XT, RX 6650 XT, RX 6750 GRE 10GB, Pro W6600 | Navi 23 | 1002:73ff, 73ef, 73e3 | `dimgrey_cavefish_*` | Not accepted yet | Small changes, good chances |
| RX 6800, RX 6800 XT, RX 6900 XT, RX 6950 XT, Pro W6800 | Navi 21 | 1002:73bf, 73af, 73a5, 73a3 | `sienna_cichlid_*` | Not accepted yet | Small changes, good chances |
| RX 6400, RX 6500 XT, Pro W6400 | Navi 24 | 1002:743f, 7422 | `beige_goby_*` | Not accepted yet | Small changes, less certain: the most cut-down chip |

What the RX 6700 XT does on the Altra:

| Feature | State |
|---|---|
| Metal compute | Buffers, kernels and blits, on all 12 GB. Metal textures don't work yet |
| macOS desktop (radeonsi) | On the card's own HDMI port at 1080p, 60 fps, or copied to the Altra's VGA output. Needs no recording |
| Connecting a monitor | Before power-on only: HDMI keeps the mode UEFI set. No hot-plug or resolution changes yet |
| Power management | None yet: the card stays at its slow boot clocks |
| Raspberry Pi 5 | Not tried. The Pi package only brings Polaris firmware |

**Why the other chips have good chances.** The driver reads the register bases, shader engine layout and memory size
from the card itself. AMD's firmware files for all four chips use the header versions it can read, and the display
registers it uses for page flips and the cursor have the same offsets in AMD's headers for Navi 21 to 24. Metal
kernels are compiled for GFX10.3, which all four chips share.

**What stops them today.** `pectin-amdgpu` accepts only PCI ID 73df and graphics version 10.3.2, loads only the
`navy_flounder_*` files, and sets Navi 22's own tuning registers ("golden settings", which differ per chip). radeonsi's
card description is also fixed to Navi 22. Each chip needs its own entry in those places, and then a test on a real card.
Power management will need a check per chip too, because each has its own power firmware.

Windfall grew out of two projects that wrote the same driver twice: the RX 460 and RX 580 work in
[geerlingguy/pectin](https://github.com/geerlingguy/pectin) and the RX 460 work in
[geerlingguy/macos-on-ampere](https://github.com/geerlingguy/macos-on-ampere).

## Install

On a Raspberry Pi 5, Windfall is a package with one command that installs, updates and removes it. The Ampere Altra
still builds it into its own kernel.

### Raspberry Pi 5 (Pectin or Malum)

The package supports Polaris cards only for now.

You need a Pi that already runs macOS 27.2.1 (26B131) with a Pectin or Malum that has the **add-on slot**. Both have
it on their main branch since Dec 22, 2026. On an older one, the installer says so and changes nothing.

Metal compute needs nothing else. The desktop also needs a host that **shares its display** through the slot. Both
main branches do: Pectin's since `72c8b22`, Malum's since `d4f64e3`. Without it, `windfall mirror` doesn't work, and a
desktop drawn by the card is slow.

For the desktop, keep a monitor or an HDMI EDID emulator (dummy plug) in the Pi's own HDMI port: macOS stops drawing
without one.

Tested on a Pi 5 with an RX 460. Windfall hasn't been tried on a Pi with Malum yet: Malum's slot has only been tested
there with a small test driver.

Build the package on an Apple silicon Mac, with no Pectin or Malum checkout (Command Line Tools, and
`brew install llvm lld meson ninja`):

```sh
package/build.sh        # build/windfall-pi5.tar.gz
scp build/windfall-pi5.tar.gz PI:
```

On the Pi, with internet for the card's firmware (from linux-firmware, checksums checked):

```sh
tar xf windfall-pi5.tar.gz
sudo windfall-pi5/windfall install    # RX 580: add --gfx-init "--power-limit 110 --sclk-max 1100"
sudo reboot
```

The card starts at every boot and Metal compute apps can use it. Check it with
`/usr/local/windfall/polaris-metal-test --system`.

| To | Run |
|:---|:---|
| See what is installed | `sudo windfall status` |
| Update Windfall | `install` from the new package, then restart |
| Put it back after a Pectin or Malum update | `sudo windfall install`, then restart |
| Show the Pi's desktop on the card's HDMI port (needs [display sharing](#raspberry-pi-5-pectin-or-malum), [details](amdgpu/README.md#extending-the-desktop)) | `sudo windfall mirror on` |
| Let the card draw the desktop (use it with the mirror on) | `sudo windfall desktop card.rec pipelines.bin`, then restart |
| Go back to the Pi's GPU, with the card for Metal compute only ([details](#switching-the-desktop-off-and-on)) | `sudo windfall desktop off`, then restart |
| Let the card draw the desktop again | `sudo /usr/local/windfall/windfall-desktop on`, then restart |
| Remove everything | `sudo windfall uninstall`, then restart |

If macOS doesn't start with Windfall in, add `windfall=0` to `cmdline.txt` on the BOOT volume from another computer.
Uninstalling gives back the host's `kernel_2712.img` byte for byte.

**How it works.** macOS on the Pi loads no kexts at run time and runs system plug-ins only when the kernel's trust
cache lists them. The host therefore leaves an empty 64 KiB slot and 32 spare trust cache entries in its
`kernel_2712.img`. The installer links the driver to that kernel's own functions, writes it into the slot, and gives
the spare entries to Windfall's two Metal bundles. [include/addon_slot.h](include/addon_slot.h) is the whole
interface, and nothing in it is about Windfall.

`mirror on` lets your account run `pectin-amdgpu` as root without a password, because the login item that copies the
picture can't ask for one. It needs a host that shares its display through the slot (the four `scanout` functions).

Keep the mirror on when the card draws the desktop. The mirror also sends the card's picture to the Pi's screen, and
without it the CPU copies every frame: window drags on an RX 460 run at 52-60 fps with the mirror and about 18 fps
without.

**The desktop drawn by the card** (radeonsi; tested on the RX 460 and RX 580) needs `card.rec`, a [recording](#card-recording) of
the same card model. `pipelines.bin` is optional: it lists the shaders to build at boot, as an earlier run logged them,
and without it the first session stutters. Before the restart, let `/var/log/windfall-desktop.log` reach "warmed" (no
such line without `pipelines.bin`).

#### Switching the desktop off and on

To let the Pi's own GPU (V3D) draw the desktop and keep the card for Metal compute:

```sh
sudo windfall desktop off
sudo reboot
```

To let the card draw it again, with the recording and pipelines already installed:

```sh
sudo /usr/local/windfall/windfall-desktop on
sudo reboot
```

Until the restart, the desktop stays on the GPU it started with. Both commands work over SSH. `sudo windfall status`
shows the switch and whether the card is running.

| | Desktop on | Desktop off |
|---|---|---|
| Desktop drawn by | the card | the Pi's GPU |
| Metal compute on the card | yes | yes |
| Pi's HDMI | the card's picture, copied over | the Pi's own picture |
| Card's HDMI, with `mirror on` | the card's picture | a copy of the Pi's picture |

Unplugging the monitor from the card doesn't switch anything: the card keeps drawing, and its picture goes to the Pi's
HDMI.

#### Starting the Pi with the card powered off

Windfall can stay installed, with its desktop on or off:

- **Desktop on:** WindowServer waits up to 45 seconds for the renderer, then uses the Pi's GPU. Expect the login screen
  that much later. The switch stays on, and the renderer keeps retrying in the background and logging to
  `/var/log/windfall-desktop.log`. If the card will stay off, run `sudo windfall desktop off` to end both.
- **Desktop off:** the Pi's GPU draws the desktop without that wait.
- **Either way:** Metal compute on the card isn't available, and its HDMI shows nothing.

The card is only looked for while macOS starts, so after powering it on, restart the Pi. With the desktop on, the card
then draws it again. Shut the Pi down before cutting the card's power: Windfall can't handle a card that disappears
while macOS runs. Some eGPU docks power on together with the Pi; to keep the card off, cut the dock's own power.

### Ampere Altra (Malum)

Start from an Altra that already boots macOS with
[macos-on-ampere](https://github.com/geerlingguy/macos-on-ampere), whose README covers the machine setup. It has
Windfall as `malum/windfall`, and its scripts do the rest. From the control machine, with the Altra running Linux and
`amdgpu` loaded:

```sh
git submodule update --init malum/windfall
harness/astra-machine NAME SERIAL USB GPU    # adds the card's PCI address and BARs to the machine's config
harness/astra-gpu                            # the renderer without the card (llvmpipe) and the toolchain
harness/astra-polaris record                 # the card's recording, once per card (not for the RX 6700 XT)
harness/astra-polaris build                  # everything from Windfall, and the firmware from linux-firmware
harness/astra-pack --macos --desktop         # a boot payload that trusts the new Metal bundle
```

Boot that payload, then with macOS running:

```sh
harness/astra-polaris install
harness/astra-polaris start                                                # once per boot: post and start the card
harness/astra-polaris boot MALUM_GPU_SCANOUT=16 MALUM_GPU_SCANOUT_ONLY=1   # or: at every boot, with the desktop on its HDMI
```

`harness/astra-polaris boot-off` goes back to llvmpipe. The kernel module, plug-in, renderer and tools
all come from Windfall (checked at `a318e68`, RX 580, 1080p60, with 8-bit video).

### Card recording

radeonsi asks Linux's amdgpu about the card when it starts. macOS has no amdgpu, so the renderer replays answers
recorded once on Linux with the same card model (the RX 6700 XT needs none: `pectin-amdgpu` describes that card):
`harness/astra-polaris record` in macos-on-ampere writes
`build/polaris/DEVICE-REV.rec`, for example `67ef-cf.rec` for an RX 460. The same file works on both hosts.
Don't commit recordings, firmware or VBIOS dumps.

## Architecture

The desktop is drawn by [radeonsi](radeonsi/), Mesa's OpenGL driver for AMD cards, on both the Pi 5 and the Altra.
WindowServer's drawing goes to a renderer process ([renderer/](renderer/)) that runs radeonsi on Windfall's kernel driver,
and finished frames go from the card's memory straight to its outputs. On the Pi, the card also copies what changed to the
Pi's own display, at most 30 times a second.

Metal compute, for apps such as llama.cpp, is a separate Metal device (`PectinPolaris.bundle`, [metal/](metal/)). It
compiles Metal kernels with ACO, the shader compiler from the same Mesa release.

## Layout

| Path | What | Runs in |
|---|---|---|
| `include/windfall_abi.h` | The user-client interface: selectors, caps, map types (ABI 1) | everywhere |
| `kernel/` | `PectinPolarisAccelerator`: GFX ring, fences, VRAM and host memory allocation, ATOM BIOS interpreter | host kernel |
| `hosts/pi5/` | The Pi 5 kernel module for the add-on slot, one build for Pectin and Malum | host kernel |
| `hosts/malum/windfall_host_impl.hpp` | Glue header for a host that compiles Windfall in: Malum on the Altra (see `kernel/windfall_host.hpp`) | host kernel |
| `package/` | The Pi 5 package: `windfall` (install, update, remove) and `windfall-image`, which edits the kernel image | user space, root |
| `amdgpu/` | `pectin-amdgpu`: posting, firmware, GFX ring bring-up, power management (Linux powerplay, fetched), display, desktop mirror | user space, root |
| `compiler/`, `aco/` | `pectin-aco` and `libpaco.a`: Metal AIR to NIR to Mesa ACO to GCN code | build host and the bundle |
| `metal/` | `PectinPolaris.bundle`, the Metal device, and `polaris-metal-test`; llama.cpp patches | Metal apps |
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
| Service | IOGPU when IOGPUFamily is there | IOAccelerator |
| Posting | the kext, before publish | `pectin-amdgpu post`, after publish |
| Desktop | radeonsi renderer behind a switch, else the Pi's GPU; VRAM scanout | radeonsi renderer + cursor and flips |

## Build

```sh
amdgpu/build.sh            # pectin-amdgpu (macos on a Mac, linux elsewhere, malum with ZIG=zig)
aco/build.sh               # pectin-aco and libpaco.a; needs LLVM 21+, meson, ninja, mako
package/build.sh           # the Pi 5 package on a Mac: everything here and the kernel module
metal/build.sh             # PectinPolaris.bundle on a Mac (metal/build-zig.sh without Apple's SDK)
ci/kernel/build.sh         # the kernel module for every host configuration, against stub KPIs
ci/pm_sim.sh [ROM]         # power management against a simulated register file and a VBIOS dump
ci/gfx10_sim.sh            # Navi 22 bring-up against a simulated card
radeonsi/build.sh linux    # radeonsi for Linux, run against a stand-in for the Navi 22 card
```

A host without the slot builds `kernel/windfall_accel.cpp` and `kernel/atom_bios.cpp` with `kernel/`, `include/` and its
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
| AIR front end (DarwinTV's, MIT) as `src/compiler/air`, for the desktop renderer | `build.sh` with `WINDFALL_AIR=1`, `radeonsi/air.patch`, `radeonsi/air-textures.patch`, `radeonsi/air-submit.patch`, `radeonsi/air-index.patch` | No: not part of Mesa |
| ACO's scratch addresses in the lower half of the address space, where our buffers are (GFX10) | `mesa-26.patch`, `aco_lower_to_hw_instr.cpp` | No: Linux's are in the upper half |

Malum's own Mesa build (`radeonsi/mesa.patch`, Mesa `a2ca0acb`) has its own list.

## Why "Windfall"

Windfall apples are apples that fell out of a tree. Since this driver might let people use their older, unused GPUs and
Pis together to run cleanly on Apple's OS, I thought that was a fun name.

## Licensing

The repository is GPL-3.0-or-later (`LICENSE`). Code that is linked into Apple's kernel or processes
(the kernel module, the Metal bundle, the radeonsi winsys and the headers they share) is MIT
(`LICENSE-MIT`), marked with SPDX lines. See `ACKNOWLEDGMENTS.md` for the projects Windfall learns
from or downloads.

## Provenance

Imported from pectin `53ba281` (Pi 5 tip `d3a6bc8`) and merged with macos-on-ampere `b8e63fc`
(its copy of pectin `58abd00` plus the Altra's changes).

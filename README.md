# Windfall

A Metal driver for AMD Polaris GPUs (RX 400 and RX 500 series), the RX 6700 XT (RDNA2), the Radeon PRO W7700 (RDNA3)
and the RX 9070 XT (RDNA4), under macOS on hardware Apple never shipped them with: the Raspberry Pi 5 (Pectin or Malum)
and the Ampere Altra (Malum).

<p align="center">
  <img src="docs/images/amd-gpu-raspberry-pi.jpg" alt="A Raspberry Pi 5 next to a Sapphire AMD Radeon graphics card" width="600">
</p>

## Benchmark results

| Benchmark | Pi 5, RX 580 8 GB | Pi 5, RX 6700 XT 12 GB | Pi 5, PRO W7700 16 GB | Ampere Altra, RX 580 8 GB | Ampere Altra, RX 6700 XT 12 GB | Ampere Altra, PRO W7700 16 GB | Ampere Altra, RX 9070 XT 16 GB |
|---|---:|---:|---:|---:|---:|---:|---:|
| Geekbench 7 Metal GPU | [25463](https://browser.geekbench.com/v7/gpu/536374) | [90340](https://browser.geekbench.com/v7/gpu/538681) | [93373](https://browser.geekbench.com/v7/gpu/540574) | [4682](https://browser.geekbench.com/v7/gpu/533753) <sup>1</sup> | [119074](https://browser.geekbench.com/v7/gpu/536071) | [117190](https://browser.geekbench.com/v7/gpu/537853) | [158304](https://browser.geekbench.com/v7/gpu/540763) |
| Llama 3.2 3B prompt processing (tokens/s) | 417.7 | 1141.7 | 1360.6 | 423.9 | 1179.5 | 1382.9 | 2534.2 |
| Llama 3.2 3B token generation (tokens/s) | 59.0 | 107.4 | 109.8 | 62.7 | 123.8 | 128.9 | 182.8 |
| Desktop frames while a window moves (capped at 60 fps) | About 60 | About 60 | About 60 | 57-58 | 57-59 | 56-59 | 57-58 |

<sup>1</sup> Probably far too low: this run is from before Windfall stopped copying buffers needlessly
([#48](https://github.com/geerlingguy/windfall/pull/48), [#56](https://github.com/geerlingguy/windfall/pull/56)), and the
card needs a rerun. With both changes and faster waits, the RX 6700 XT went from 6438 to 119074.

- **Llama:** `llama-bench` with Llama 3.2 3B Instruct Q4_K_M, a 512-token prompt and 128 generated tokens, all layers on
  the card, with [Windfall's patch and GCN prompt kernel](metal/llama.cpp) (`GGML_METAL_MUL_MM_GCN=2` on the RX 6700 XT).
- **High clocks:** the RX 6700 XT, the PRO W7700 and the RX 9070 XT idle in a low-power mode, in which short work is
  slower. Their Geekbench runs had the memory clock held high. For benchmarks, do the same with
  `sudo windfall-amdgpu clocks --mclk-level max`, which lasts until the next restart. Llama runs as fast without it.
- **Desktop frames:** frames the card drew during a scripted window move. Each host used its own script. The Pi's own
  HDMI port shows about 28 of those frames a second.
- **More results:** the Altra's runs, settings and logs are in macos-on-ampere's
  [BENCHMARKS.md](https://github.com/geerlingguy/macos-on-ampere/blob/master/docs/BENCHMARKS.md).

## Compatibility

| | RX 460 | RX 580 | RX 6700 XT | PRO W7700 | RX 9070 XT |
|---|:---:|:---:|:---:|:---:|:---:|
| Raspberry Pi 5 | ✅ | ✅ | ✅ | ✅ | Untested |
| Ampere Altra | ✅ | ✅ | ✅ | ✅ | ✅ |

Other cards may work but are not yet verified.

| Card | Chip | PCI ID (1002:) | Expected |
|---|---|---|---|
| RX 470, 480, 570, 590 | Polaris 10, 20, 30 | 67df | Should work |
| RX 560 | Polaris 21 | 67ef, 67ff | Should work |
| RX 540, 550 | Polaris 12 | 6980-699f | Might work |
| RX 6700, 6750 XT | Navi 22 | 73df | Should work |
| RX 6600, 6650 XT | Navi 23 | 73ff, 73ef | Needs driver changes |
| RX 6800, 6900 XT, 6950 XT | Navi 21 | 73bf, 73af, 73a5 | Needs driver changes |
| RX 6400, 6500 XT | Navi 24 | 743f | Needs driver changes |
| RX 7700 XT, 7800 XT | Navi 32 | 747e | Needs driver changes |
| RX 9070 | Navi 48 | 7550 | Should work |

## Supported features

| | RX 460 | RX 580 | RX 6700 XT | PRO W7700 | RX 9070 XT |
|---|:---:|:---:|:---:|:---:|:---:|
| **Displays** | | | | | |
| HDMI | ✅ | ✅ | ✅ | ✅ <sup>1</sup> | ✅ |
| DisplayPort | Untested | Untested | ✅ | ✅ | ✅ |
| DVI | Untested | Untested | – | – | – |
| Changing resolution in macOS | ❌ | ❌ | ✅ | ✅ | ✅ |
| Same picture on several monitors <sup>2</sup> | Untested | ✅ | ❌ | ❌ | ❌ |
| Sound over HDMI and DisplayPort <sup>2</sup> | ❌ | ❌ | Untested | ✅ | ❌ |
| **Graphics and compute** | | | | | |
| Desktop drawn by the card | ✅ | ✅ | ✅ | ✅ | ✅ |
| Metal compute | ✅ | ✅ | ✅ | ✅ | ✅ |
| Metal textures | ✅ | ✅ | ✅ | ✅ | ✅ |
| Metal graphics in apps <sup>3</sup> | Untested | Untested | ✅ | ✅ | ✅ |
| Metal ray tracing in apps <sup>4</sup> | Untested | Untested | Untested | Untested | ✅ |
| Metal mesh shaders in apps | – | – | Untested | ✅ | Untested |
| **Video** | | | | | |
| Hardware video encoder (VCE on Polaris, VCN on newer cards) <sup>5</sup> | ❌ | ❌ | ❌ | ✅ | ✅ |
| Hardware video decoder (UVD on Polaris, VCN on newer cards) <sup>5</sup> | ❌ | ❌ | ❌ | ✅ | ✅ |
| **Power** | | | | | |
| Clock, power and fan control | ✅ | ✅ | ✅ | ✅ | ✅ |

✅ works, ❌ not supported by Windfall yet, – not on this card.

<sup>1</sup> The PRO W7700 has only DisplayPort connectors. An HDMI monitor needs a passive adapter.<br>
<sup>2</sup> On the Raspberry Pi 5.<br>
<sup>3</sup> On the Ampere Altra. On the Raspberry Pi 5, the Pi's own GPU draws apps' Metal graphics, except in apps named with [`windfall apps`](package/README.md#apps-drawn-by-the-card) (tested with Maps on the PRO W7700).<br>
<sup>4</sup> Intersectors and ray queries over triangles, bounding boxes and instances. The shader follows the ray itself, so it needs no ray
tracing hardware and uses none. Not supported: motion and curves, and any ray tracing on Windfall's compute-only Metal device.<br>
<sup>5</sup> H.264 and HEVC, in programs started with [`windfall video`](package/README.md#video-encoding-and-decoding). The PRO W7700 on
the Raspberry Pi 5, the RX 9070 XT on the Ampere Altra.

### Apple silicon Macs

macOS has no AMD driver on Apple silicon. With the card in a Thunderbolt or USB4 dock, Windfall's
[driver extension](hosts/mac) gives a Mac Metal compute on it. Tested on an M4 Mac mini with an RX 9070 XT.

| | |
|---|:---:|
| Metal compute in Windfall's own tests | ✅ |
| llama.cpp, started with `windfall-mac run` | ✅ |
| Connecting the dock while macOS runs | ✅ |
| A test pattern on the card's HDMI port | ✅ |
| Extending the Mac's desktop onto the card's HDMI port | Untested |
| Geekbench | Untested |
| RX 6700 XT and PRO W7700 | Untested |
| Sleep | Untested |
| Desktop and apps drawn by the card | ❌ |
| The card in every app's list of GPUs | ❌ |
| System Integrity Protection on | ❌ |

| Llama 3.2 3B on the M4 Mac mini (tokens/s) | RX 9070 XT | M4's own GPU |
|---|---:|---:|
| Prompt processing | 2557.8 | 549.8 |
| Token generation | 190.9 | 46.6 |

## Install

### Raspberry Pi 5 (Pectin or Malum)

You need:

- A Polaris card, an RX 6700 XT or a PRO W7700
- macOS 27.2.1 (26B131) on a Pectin or Malum main branch from Dec 22, 2026 or later
- For the desktop, a monitor or HDMI dummy plug in the Pi's own HDMI port. With Pectin's main branch from Dec 24, 2026
  or later the port can stay empty, and the desktop takes the resolution of the monitor on the card
  ([details](amdgpu/README.md#mirroring-the-pis-desktop))

Build the package on an Apple silicon Mac (Command Line Tools, and `brew install llvm lld meson ninja`):

```sh
package/build.sh        # build/windfall-pi5.tar.gz
scp build/windfall-pi5.tar.gz PI:
```

On the Pi, with internet for the card's firmware:

```sh
tar xf windfall-pi5.tar.gz
sudo windfall-pi5/windfall install    # if an RX 580 drops out under load: add --gfx-init "--power-limit 110 --sclk-max 1100"
sudo reboot
```

Metal compute apps can now use the card. Check it with `/usr/local/windfall/windfall-metal-test --system`.

| To | Run |
|:---|:---|
| See what is installed | `sudo windfall status` |
| Update Windfall | `install` from the new package, then restart |
| Put it back after a Pectin or Malum update | `sudo windfall install`, then restart |
| Show the desktop on the card's HDMI port | `sudo windfall mirror on` |
| Let the card draw the desktop (needs a [recording](#card-recording); keep the mirror on) | `sudo windfall desktop card.rec pipelines.bin`, then restart |
| The same on an RX 6700 XT or PRO W7700, which need no recording | `sudo windfall desktop on`, then restart |
| Let the card draw an app, such as Maps | `sudo windfall apps Maps`, then open it again |
| Encode video on a PRO W7700 or RX 9070 XT | `windfall video ffmpeg -i in.mp4 -c:v hevc_videotoolbox -b:v 8M out.mp4` |
| The same, decoding on the card too | `windfall video ffmpeg -hwaccel videotoolbox -i in.mp4 -c:v hevc_videotoolbox -b:v 8M out.mp4` |
| Go back to the Pi's GPU for the desktop | `sudo windfall desktop off`, then restart |
| Remove everything | `sudo windfall uninstall`, then restart |

If macOS doesn't start, add `windfall=0` to `cmdline.txt` on the BOOT volume from another computer.
[package/README.md](package/README.md) has the details: how the package works, switching the desktop, and starting with
the card powered off.

### Ampere Altra (Malum)

Start from an Altra that already boots macOS with
[macos-on-ampere](https://github.com/geerlingguy/macos-on-ampere). From the control machine, with the Altra running
Linux and `amdgpu` loaded:

```sh
git submodule update --init malum/windfall
harness/astra-machine NAME SERIAL USB GPU    # adds the card's PCI address and BARs to the machine's config
harness/astra-gpu                            # the renderer without the card (llvmpipe) and the toolchain
harness/astra-polaris record                 # the card's recording, once per card (Polaris only)
harness/astra-polaris build                  # everything from Windfall, and the firmware from linux-firmware
harness/astra-pack --macos --desktop         # a boot payload that trusts the new Metal bundle
```

Boot that payload, then with macOS running:

```sh
harness/astra-polaris install
harness/astra-polaris start                       # once per boot: post and start the card
harness/astra-polaris boot MALUM_GPU_SCANOUT=16   # or: at every boot, with the desktop on its HDMI and the VGA
```

Add `MALUM_GPU_SCANOUT_ONLY=1` to `boot` for HDMI only. `harness/astra-polaris boot-off` goes back to drawing with the CPU.

### Card recording

To draw the desktop on a Polaris card, Windfall needs answers recorded once from Linux's amdgpu with the same card model.
`harness/astra-polaris record` in macos-on-ampere writes `build/polaris/DEVICE-REV.rec`, which works on both hosts. RDNA
cards need none. Don't commit recordings, firmware or VBIOS dumps.

## Architecture

- **Desktop:** [radeonsi](radeonsi/), Mesa's OpenGL driver for AMD cards, draws WindowServer's frames in its own process
  ([renderer/](renderer/)).
- **Metal compute:** a separate Metal device ([metal/](metal/)) compiles kernels with ACO, Mesa's shader compiler.
- **Kernel driver:** [kernel/](kernel/) owns the card's ring and memory. [hosts/](hosts/README.md) has what differs
  between the Pi and the Altra.
- **Card setup:** [amdgpu/](amdgpu/README.md) starts the card and handles firmware, power management and displays.

## Build

```sh
amdgpu/build.sh            # windfall-amdgpu (macos on a Mac, linux elsewhere, malum with ZIG=zig)
aco/build.sh               # windfall-aco and libpaco.a; needs LLVM 21+, meson, ninja, mako
package/build.sh           # the Pi 5 package on a Mac: everything here and the kernel module
metal/build.sh             # WindfallMetal.bundle on a Mac (metal/build-zig.sh without Apple's SDK)
ci/kernel/build.sh         # the kernel module for every host configuration, against stub KPIs
ci/pm_sim.sh [ROM]         # power management against a simulated register file and a VBIOS dump
ci/gfx10_sim.sh            # Navi 22 bring-up against a simulated card
ci/gfx11_sim.sh            # the same for Navi 32
ci/gfx12_sim.sh            # the same for Navi 48
ci/video_stream.sh         # what the video decoder reads from a stream's headers
radeonsi/build.sh linux    # radeonsi for Linux, run against a stand-in for the Navi 22 card
```

[radeonsi/README.md](radeonsi/README.md#changes-to-mesa-we-carry) lists our changes to Mesa.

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

## See also

- **[Pectin](https://github.com/Cosmo/pectin)**: macOS on the Raspberry Pi 5, and where Windfall began
- **[Project Malum](https://github.com/Cam396/ProjectMalum)**: macOS 27 on the Raspberry Pi 5, and Pectin's sister project
- **[macOS on Ampere](https://github.com/geerlingguy/macos-on-ampere)**: macOS on the Ampere Altra, built on Project Malum
- **[AMDRadeonRDNA4](https://github.com/RX4Darwin/AMDRadeonRDNA4)**: a macOS driver for RDNA4 cards on x86 Hackintoshes

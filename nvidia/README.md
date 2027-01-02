# Nvidia cards

## Compatibility

✅ works, Untested: nobody has tried the card, ➖ the Mac's driver extension doesn't accept it yet.

| Card | Chip | PCI ID (10de:) | Raspberry Pi 5 | Ampere Altra | Apple silicon Mac |
|---|---|---|:---:|:---:|:---:|
| RTX 3060 12GB | GA106 | 2503, 2504 | ✅ | ✅ | ✅ |
| RTX A2000 12GB | GA106 | 2571 | ✅ | ✅ | ✅ |
| RTX A2000 6GB | GA106 | 2531 | Untested | Untested | Untested |
| RTX 3050 | GA106, GA107 | 2507, 2582, 2584 | Untested | Untested | Untested |
| RTX A400, A1000 | GA107 | 25b2, 25b0 | Untested | Untested | Untested |
| RTX 3060 Ti, 3070, 3070 Ti | GA104 | 2486, 2489, 2484, 2488, 2482 | Untested | Untested | Untested |
| RTX A4000 | GA104 | 24b0 | ✅ | ✅ | Untested |
| RTX 3080 Ti | GA102 | 2208 | ✅ | Untested | ✅ |
| RTX 3080, 3090, 3090 Ti | GA102 | 2206, 220a, 2216, 2204, 2203 | Untested | Untested | Untested |
| RTX A4500, A5000, A5500, A6000 | GA102 | 2232, 2231, 2233, 2230 | Untested | Untested | Untested |
| RTX 4090 | AD102 | 2684 | Untested | Untested | Untested |
| RTX 4080 SUPER | AD103 | 2702 | Untested | Untested | ✅ |
| RTX 4070 Ti | AD104 | 2782 | Untested | Untested | Untested |
| Other RTX 40 cards | AD102 to AD107 | | Untested | Untested | ➖ |
| RTX 5050 | GB207 | 2d83 | Untested | Untested | Untested |
| RTX 5060, 5060 Ti | GB206 | 2d05, 2d04 | Untested | Untested | Untested |
| RTX PRO 2000 Blackwell | GB206 | 2d30 | Untested | Untested | Untested |
| RTX 5070 | GB205 | 2f04 | Untested | Untested | ✅ |
| RTX 5070 Ti, 5080 | GB203 | 2c05, 2c02 | Untested | Untested | Untested |
| RTX 5090 Laptop GPU | GB203 | 2c18 | Untested | Untested | Untested |
| RTX PRO 4000, 4500 Blackwell | GB203 | 2c34, 2c31 | Untested | Untested | Untested |
| RTX 5090 | GB202 | 2b85 | Untested | Untested | Untested |
| RTX PRO 5000 Blackwell | GB202 | 2bb3 | Untested | Untested | Untested |
| RTX PRO 6000 Blackwell | GB202 | 2bb1 | Untested | Untested | Untested |
| RTX PRO 6000 Blackwell Max-Q | GB202 | 2bb4 | Untested | ✅ | ✅ |

Cards with other chips, such as the GTX series and the RTX 20 series, are not supported. What works on each tested card is in the
[main README](../README.md#supported-features), and the speeds are in the [benchmark charts](https://windfall.jeffgeerling.com/).

### What ran on each card

| Card | Computer | Ran | Power and temperature |
|---|---|---|---|
| RTX 3060 | Raspberry Pi 5 | Desktop on HDMI at 1080p60, sound on DisplayPort, video, ray tracing, mesh shaders, games | About 144 W and 64 °C in 12 minutes of Llama, 6 W idle (31 W with `--clocks max`) |
| | Ampere Altra | Desktop and apps' windows from boot, on HDMI, DisplayPort and the Altra's VGA ([how](../docs/nvidia-desktop.md)) | |
| RTX A2000 12GB | Raspberry Pi 5 | Desktop on DisplayPort at up to 1080p60, sound, video, ray tracing, mesh shaders, [games](#games-on-the-raspberry-pi-5) | |
| | Ampere Altra | Desktop from boot at 1080p60 and 4K60, sound, video, games | 61 °C at most. Its 70 W limit slows Llama |
| RTX A4000 | Raspberry Pi 5 | Desktop on HDMI (adapter) and DisplayPort at 1080p60, sound, video, games | 84 to 85 °C in a long Llama run, at its 140 W limit |
| | Ampere Altra | Desktop from boot at 1080p60 and 4K60, sound, video, games | 73 °C at most. Its 140 W limit slows Llama |
| RTX 3080 Ti | Raspberry Pi 5 | Desktop on HDMI and DisplayPort at 1080p60, sound, video, ray tracing, games | About 303 W and 67 °C in 7 minutes of Llama, 22 to 35 W idle (over 100 W with `--clocks max`) |
| RTX PRO 6000 Blackwell Max-Q | Ampere Altra | Desktop and apps' windows from boot at 4K60, sound, video ([Blackwell](#blackwell)) | See [power](#power-temperature-and-clocks) |

On an M4 Mac mini: [hosts/mac](../hosts/mac/README.md#an-nvidia-card). The RTX 5070 ran on an M4 Pro Mac mini: Metal compute, all of `windfall-mac test` ([Anemll, #531](https://github.com/geerlingguy/windfall/pull/531)), without the channels for copies. The desktop moves to another monitor by itself when the first is unplugged.
The RTX 3080 Ti in the Pi 5 had a 650 W power supply of its own.

### Games on the Raspberry Pi 5

Frames per second on the RTX A2000 12GB (2026-12-29). The Pi's CPU is the limit in most of them.

| Game | Desktop drawn by the Pi's GPU | Desktop drawn by the card |
|---|---:|---:|
| SuperTuxKart, 1280x720 window (its limit is 120) | 115 | 115 |
| vkQuake, 1920x1080 full screen | 24.8 | 72 |
| UZDoom, 1536x864 window (13 if the Pi's GPU also draws the game) | 26 | 61 |
| Godot, a small scene with Vulkan | 31-36 | 58-66 |
| 0 A.D. | 27 | 57 |
| Godot's third-person shooter demo, 1280x720 window, with MetalFX, its default | 8 | 9 |
| The same with FSR 2 | 10 | 11 |

## How it works

`windfall-nvidia` starts an RTX 30, RTX 40 or Blackwell card without a driver, the way `windfall-amdgpu` does for AMD cards.

These cards carry a processor (GSP) that runs Nvidia's signed firmware, which looks after clocks, power, fans and memory.
The tool does what a driver does to get that firmware going:

1. reads the VBIOS from the card's flash and takes the signed program FWSEC out of it;
2. runs FWSEC on the GSP, which protects a part of VRAM (WPR2);
3. runs `booter_load` on SEC2, which checks the GSP firmware and copies it there from host memory;
4. talks to the firmware through two message queues in host memory, until it says it is ready;
5. asks what the card is, then stops the firmware and gives the protected VRAM back.

`compute` goes on after step 4: it makes page tables in VRAM, gives the firmware the memory it wants for a graphics context,
opens a channel (a ring of commands in host memory), and sends fences and a small shader through it. The shader counts
Collatz steps for up to 65,536 numbers, from and to host memory and VRAM, and the CPU checks every result.
Then it does the same work the way Metal's apps will: `shared_test.cpp` plays the kernel and an app, and runs kernels that
went through Windfall's own Metal compiler.

On the Altra, an RTX 3060's firmware started in 1.85 s (2026-12-26). `compute` passed in 3 of 3 runs in Linux and in macOS, and
`windfall-metal-test` passed all 136 checks in 2 of 2 runs in macOS (2026-12-27). In an earlier boot the card was started, used and stopped
twice without a restart.

### RTX 40 series

Written from Nvidia's open driver and nouveau. An RTX 4080 SUPER runs with it in an M4 Mac mini's dock (2027-01-02, [hosts/mac](../hosts/mac/README.md#an-nvidia-card)): it started
at the first try, without a VBIOS file, and passes `windfall-mac test`. Cards with an AD102, AD104, AD106 or AD107 have only run in the simulator, and no RTX 40 card has run on a Raspberry Pi or an Altra.
An RTX 40 card (Ada, AD102 to AD107) starts in the same steps as an RTX 30 card. What differs:

- It uses the same GSP firmware, but its own `booter_load`, `booter_unload` and bootloader, in a subdirectory of FWDIR:
  `nvidia/fetch_firmware.sh ~/nvidia-fw ad102`. `windfall-nvidia check - ~/nvidia-fw` reads them without a card.
- The classes for 3D, compute, the decoder, the encoder and the display are newer. The channel, copy and window classes are the RTX 30's.
- The card clears only the last 256 MiB of its VRAM before the driver starts. Windfall stops with a message if the firmware needs more.
- Shaders are compiled for the RTX 30 series (`sm86`), because Mesa's compiler makes the same code for both.

### Blackwell

An RTX PRO 6000 Blackwell Max-Q's firmware starts in 1.5 s on the Altra, in Linux and in macOS. `windfall-metal-test` passed all 164 checks
in 2 of 2 runs there, and llama.cpp runs on it ([benchmarks](https://windfall.jeffgeerling.com/)). How it differs from the steps above:

- The card's security processor (FSP) starts the firmware, so there is no FWSEC or booter and the VBIOS isn't needed. The tool
  sends it one message with the place of a signed program (`fmc`), which protects the VRAM and starts the GSP.
- The page tables have one more level (version 3), and the launch description (QMD 5.0), the texture headers and the order of
  8- and 16-bit texels in tiled textures are new.
- Its files go in a subdirectory of FWDIR: `nvidia/fetch_firmware.sh ~/nvidia-fw gb202`. `windfall-nvidia check - ~/nvidia-fw`
  reads them without a card.
- In macOS the kernel has 97,264 MiB of its 97,887 MiB of VRAM.
- The window into host memory must start at a multiple of 4 GiB, or the channel stops with error 69.
- The Altra's UEFI gives this card no addresses, because its VRAM window is 128 GiB. macos-on-ampere's kernel driver sets them.
  In an M4 Mac mini's dock the window is 256 MiB after power-on, and macOS gives it an address.
- After a minute without work the card's memory is slow at first: 43 GB/s in the first test of `windfall-metal-test --perf`, about
  1,700 GB/s from the next one on. `--clocks max` avoids that. llama.cpp is as fast without it.
- The built-in shaders for it (`shaders/*_blackwell.hpp`) were made with Mesa 26.3.3.
- The protected VRAM is given back after a stop, and the card then starts again. After a run that didn't stop cleanly, a reset by
  Linux (FLR) was enough; the card's own firmware needs some seconds after it. One [owner of this card](https://forums.developer.nvidia.com/t/rtx-pro-6000-blackwell-max-q-10de-2bb4-flr-fails-on-vfio-pci-release-after-kvm-guest-shutdown-gpu-inaccessible-until-cold-power-cycle/386790) needed a power cycle after a VM.

| File | |
|---|---|
| `gsp.cpp`, `gsp.hpp` | The steps above, for any host: registers and memory come through `Bus` |
| `gsp_abi.hpp` | What firmware 570.144 expects in memory |
| `compute.cpp`, `compute.hpp` | Page tables, a channel and compute shaders |
| `shared_test.cpp`, `shared_test.hpp` | Metal kernels, launched as the kernel and the Metal plug-in do it |
| `../include/windfall_nvidia.h` | The card's commands, and what the tool hands to the kernel |
| `../amdgpu/paco_nvidia.h` | How a Metal kernel is launched: a grid may take several launches |
| `display.cpp`, `display.hpp` | Monitors and a picture on the card's own outputs |
| `displays.hpp`, `../displays/card.hpp` | The card's part of the next four, which AMD's cards share |
| `../displays/screen.cpp`, `screen.hpp` | The macOS desktop on them |
| `../displays/mirror.cpp`, `mirror.hpp` | The same for a host that draws it itself, into RAM (the Pi 5): the card's copy engine fetches each picture |
| `../displays/screens.cpp`, `screens.hpp` | Several monitors, each with a display of the host's |
| `../displays/second_screen.cpp`, `second_screen.hpp` | The first display's frames in host memory, for a second screen that the host's CPU fills (the Altra's VGA) |
| `../displays/host_monitors.cpp`, `host_monitors.hpp` | The way back: frames that the card drew, for monitors on the host's own ports |
| `sensors.cpp`, `sensors.hpp` | Power, temperature and clocks, and the file that `monitor` reads |
| `rm_abi.hpp` | The firmware's calls for all of that |
| `nvdec.hpp`, `nvenc.hpp`, `nvenc_controls.hpp`, `video_abi.hpp` | What the video decoder and encoder are told |
| `video.cpp`, `video.hpp` | Those engines at work: channels and sessions |
| `../video/service.cpp`, `../video/service.hpp` | Shares them between programs, see [Video](#video) |
| `video_test.cpp`, `video_test.hpp` | `video-test` |
| `shaders/` | The test shader, compiled with Mesa's NAK. `generate.sh` makes `collatz.hpp`, `generate-metal.sh` the Metal kernels' and their texture; the build doesn't need Mesa |
| `windfall_nvidia.cpp` | The command line tool, with its Linux backend |
| `kext_bus.hpp` | Its macOS backend, through the kernel's `WindfallAccelerator` |
| `gsp_sim.cpp`, `display_sim.inc` | The simulated card, `ci/nvidia_sim.sh` runs it |
| `test-linux.sh` | The test on a real card |

### Video

GA10x cards have one decoder and one encoder of an older kind (classes C7B0 and C7B7). On an RTX A2000 12GB in the Raspberry Pi 5
(2026-12-29, 806167d) eight H.264 and HEVC streams, one of them with 10 bits and two in 4K, decode exactly like ffmpeg with `video-test`,
and encoding works in both up to 4K. The H.264 encoder stops at a reference picture that isn't whole blocks wide, so its size is
rounded up. ffmpeg through VideoToolbox, the charts' 4K clips:

| 4K, frames per second | RTX A2000, Pi 5 | On the card, for each frame | RTX 3060, Pi 5 | RTX A4000, Pi 5 | RTX 3080 Ti, Pi 5 | RTX A2000, Altra | RTX A4000, Altra |
|---|---:|---:|---:|---:|---:|---:|---:|
| Decode H.264 | 38.7 | 20.7 ms | 39.3 | 39.3 | 39.3 | 89.8 | 98.2 |
| Decode HEVC | 42.8 | 17.9 ms | 43.2 | 43.4 | 43.2 | 132.9 | 144.7 |
| Encode H.264 | 35.1 (47.6 dB) | 20.8 ms | 36.3 | 36.6 | 34.9 | 79.9 | 79.3 |
| Encode HEVC | 35.5 (48.3 dB) | 21.0 ms | 35.2 | 36.5 | 35.3 | 71.9 | 71.3 |

Decoding includes the copy over the Pi's one PCIe lane, 15 ms for a 4K picture. The Pi's CPU decodes 4K faster (66.0 and 48.8).

On an RTX PRO 6000 Blackwell Max-Q (2026-12-29, `video-test`) all four decoders (NVDEC) and three encoders (NVENC) work:
H.264 and HEVC decode exactly like ffmpeg, HEVC also with 10 bits, and encoding works in both up to 4K. For 10 bits the engine needs a bit that no
header names (`reserved7` in `nvdec.hpp`), found by trying on the card. ffmpeg through VideoToolbox, one 4K stream of the charts' clips
(`docs/charts/video-bench.sh`, 0afa55f), in macOS on the Ampere Altra with the card drawing the desktop:

| 4K | Frames per second | On the card, for each frame |
|---|---|---|
| Decode H.264 | 125.3 | 4.85 ms |
| Decode HEVC | 170.4 | 2.45 ms |
| Encode H.264 | 86.4 (47.7 dB) | 10.04 ms |
| Encode HEVC | 93.2 (48.2 dB) | 9.14 ms |

Another 4K clip, HEVC with 10 bits, decodes at 115 fps, or 94 with ffmpeg's copy back to the CPU. ffmpeg waits for each decoded picture, so several
CPU cores unpack and copy it; for encoding, the service prepares the next picture while the card has the current one.

HandBrakeCLI encodes with both codecs too, and OBS records with `org.windfall.video.h264`.

While video keeps the engines busy for more than a third of the time, `serve` asks for the card's fastest state, whatever `--clocks` says:
the firmware left it slow when nothing else ran, and decoding was about half as fast. Playing a film or recording in real time mostly needs less than that.

`serve` offers them to VideoToolbox through the same plug-in as on AMD cards (`windfall video`, see
[the package](../package/README.md#video-encoding-and-decoding)): H.264 and HEVC, which it also decodes with 10 bits. Pictures go
through shared memory; the service turns them into the engines' tiles and back. A channel that fails takes only its engine away.

`video-test FWDIR [--logs DIR] [STREAM.h264|STREAM.hevc ...]` needs no macOS around it. It decodes the streams, each to `STREAM.yuv`
(compare that with `ffmpeg -i STREAM -pix_fmt nv12 -f rawvideo -`, or `p010le` for 10 bits), then encodes pictures of its own, decodes them again and compares.
`encode:HEVC,WIDTH,HEIGHT,PRESET,BITRATE,PICTURES` in place of a stream, with 0 or 1 for `HEVC`, runs one such encoder test alone.

## Test on a card

On the machine's Linux, with the card in. Nothing is written to the card's flash.

```sh
nvidia/fetch_firmware.sh ~/nvidia-fw
sudo nvidia/test-linux.sh record ~/nvidia-out
sudo nvidia/test-linux.sh start ~/nvidia-out ~/nvidia-fw     # ends with PASS or FAIL
sudo nvidia/test-linux.sh compute ~/nvidia-out ~/nvidia-fw   # the same with the shader
sudo nvidia/test-linux.sh restore ~/nvidia-out
```

`start` and `compute` work with physical addresses, so they switch the card's IOMMU group to `identity` while they run. A card can
write to any memory then. The tool stops the firmware and turns the card's DMA off before it gives its memory back, also after an
error or Ctrl-C. If it is killed, its memory stays reserved until the card has been reset.

### macOS

On the Altra, macos-on-ampere's kernel part gives `WindfallAccelerator` the card. The tool needs a payload made for this card,
because the register window of an Nvidia card is larger (16 MiB). Build it on Linux and run it on macOS as root:

```sh
ZIG=path/to/zig nvidia/build.sh malum windfall-nvidia.mac
sudo ./windfall-nvidia.mac identify
sudo ./windfall-nvidia.mac compute FWDIR
```

It takes its memory from the kernel's host window, which nothing else uses while this card is in. macOS can't reset the card
yet: if a run ends with "NOT stopped cleanly" or is killed, restart the machine before the next one.

On the Raspberry Pi 5 the [package](../package/README.md#nvidia-cards) has the tool (`nvidia/build.sh pi5`). The Pi's PCIe doesn't
see the CPU's caches, so there the tool writes them back before the card reads its memory and drops them before it reads the
card's answers (`Bus::sync`). Its host window is made of pieces of 4 to 128 MiB,
because RAM in one large piece isn't always there. `ioreg -rk WindfallState` shows what became of the card, without root. The
simulator runs both cases. An RTX A2000 12GB starts in 2 to 4 s there (2026-12-28).

On a stock Mac with the card in a dock, [hosts/mac](../hosts/mac/README.md)'s driver extension stands in for the kernel part
(`nvidia/build.sh mac`). `compute` and `serve` passed on the RTX 3060 in an M4 Mac mini's USB4 dock on 2026-12-28, and the card started
again after each stop.

### Metal compute

```sh
sudo ./windfall-nvidia.mac serve FWDIR
```

`serve` starts the card, gives the kernel its channel and stays until Ctrl-C or SIGTERM. Apps then find the card as a Metal
device through `WindfallMetal.bundle` ([metal/README.md](../metal/README.md)). When `serve` ends, apps' work on the card fails
and macOS must be restarted before the card is used again if it did not stop cleanly.

`--clocks max` asks the firmware for the card's fastest state while `serve` runs, which costs power. The default, `auto`, leaves the
state to the firmware. Both print the state at the start and at the end. With `auto` the
RTX 3060 goes to its fastest state (P0) by itself under load. The benchmarks were run with `max`.
On a stock Mac and on the Pi 5, `serve` with `auto` also asks for that state while a program or the desktop draws one frame after
another, and lets go 2 s after the last: the firmware can take seconds to notice.

- The kernel puts each app's commands in the card's ring with a fence behind them, as it does for AMD's cards.
- Kernels are compiled by Mesa's NAK. `aco/build.sh` and `metal/build-zig.sh` include it when `rustc` (1.85 or later, with the
  `aarch64-apple-darwin` target for macOS), `bindgen` (0.71.1 or later) and `cbindgen` are there. Without them the plug-in leaves Nvidia cards alone.
- Textures have the card's own tiled layout (blocks of 512-byte pieces, `aco/paco_texture.h`), as Mesa's NIL lays them out. Only
  a 2D texture on a buffer has rows. The card wants tiled memory mapped as a kind of its own, so `serve` maps VRAM a second time
  for them (`WF_NV_TILED`). Shaders name textures and samplers by their places in two tables in VRAM. Each app has its own and
  sets them in every submission. Blits use a kernel that knows the layout (`copy_plane`).
  The plug-in needs a `windfall-nvidia` that is as new as itself.
- Each program has one of 32 channels for itself while there are free ones, so a kernel that stops the card takes only its program off it.
- The card stops at a load that isn't aligned to its size. Neighboring bytes and halves are read as whole words, and vectors in
  buffers element by element, because llama.cpp and Apple's MPS don't keep to Metal's alignment (`aco/test/loads.sh`). If a
  vector's address depends on strides from the arguments, the kernel has both ways and picks one when it starts.
- Loads take hundreds of cycles, so they start early: loads behind a condition carry it themselves, and small loops around
  loads run four rounds at once. `metal/test_loads.m` compares such kernels with the CPU.
- `WINDFALL_NV_CHECK=1` finds kernels that write over the launches, and lists what ran when the card stopped.
- Registers that don't fit and private arrays of more than 8 words are in scratch memory, 4 KiB per thread at most. Each process
  has its own area for as many threads as the largest GA10x or GB20x card runs. Smaller arrays are branches over registers. With 32 words,
  a stack for walking a tree, those took 1.5 times as long as scratch memory.
- Not done: GPU timestamps (`WINDFALL_PROFILE=gpu`), the card's copy engines.

### Power, temperature and clocks

```sh
./windfall-nvidia.mac monitor --seconds 60    # while serve runs; no root needed. Without --seconds: until Ctrl-C
```

`monitor` prints a line per second: the card's power now, its average and its limit, the temperatures, the clocks, the performance state,
how busy the shaders are in percent, and what keeps the clocks down (`power`: the limit; `idle`; `heat`). At the end come the average and the highest
power. This is the card's own measurement, so it is less than what a meter at the wall shows for the whole computer.

The firmware measures twice a second and writes the readings into a page of host memory by itself (`NV00DE_SHARED_DATA` in Nvidia's open
kernel modules). `serve` copies them into `/tmp/windfall-nvidia.sensors`. `compute` prints one line of them, too. A `-` stands for what a card
or its firmware doesn't tell. The clocks are those the firmware has set, not measured ones. The fan's speed is not among the readings.

Run on an RTX PRO 6000 Blackwell Max-Q in macOS on 2026-12-29: 20 W idle, 241 to 248 W while Llama 3.2 3B writes and up to 293 W while it reads
prompts, with a limit of 300 W. That card doesn't tell its memory's temperature. llama.cpp was 0.5 to 0.7% slower than in an earlier run without
the readings; whether they are the cause isn't known.

Run on an RTX 3060 in an M4 Mac mini's dock on the same day, with `--clocks max`: 31 W idle, 148 W while Llama 3.2 3B writes and 160 W at the
highest, with a limit of 170 W. It doesn't tell its memory's temperature either. llama.cpp was as fast as without the readings.
The RTX PRO 6000 in the same dock, also with `--clocks max`: 66 W idle. Llama 3.1 70B takes it to its 300 W limit and 74 °C
in 18 seconds of work.

### Monitors on the card's own outputs

```sh
sudo ./windfall-nvidia.mac outputs FWDIR              # which connectors there are, and the monitors' names and modes
sudo ./windfall-nvidia.mac picture FWDIR --hold 30    # a test picture on HDMI for 30 seconds
```

Run on the RTX 3060 in macOS on 2026-12-27, with a JetKVM on HDMI: color bars, gray ramp and white frame at 1920x1080, 60 Hz, set in 87 ms. The firmware finds the monitors, reads their EDIDs and runs clocks and
links. The picture goes through two channels of the display engine (core and window), whose commands and names for memory are in
VRAM. `picture` uses the monitor's preferred mode up to a pixel clock of 340 MHz (1920x1080 at 60 Hz if there is no EDID).
Then it checks that the line being sent changes.

With `serve FWDIR --monitor hdmi` the macOS desktop is on that monitor too (`screen.cpp`):

- `serve` sets three buffers of 32 MiB in VRAM aside and prints where. The renderer (`MALUM_GPU_SCANOUT`,
  `MALUM_GPU_SCANOUT_STEP`) copies each frame into one of them, GPU to GPU. NVK can't import memory, so
  `radeonsi/nvkmd_windfall.c` puts an ordinary linear image there.
- The kernel tells `serve` which buffer WindowServer swapped in last, and where the pointer is (`WF_SEL_SCREEN`, about once a
  millisecond). `serve` shows that buffer from the next frame on. The pointer is the display engine's own.
- On the Pi 5 the kernel only knows which IOSurface was swapped in last. There the renderer writes into a small shared file whose
  frame is in which buffer (`include/windfall_desktop.h`). While no renderer runs, the card copies the Pi's own picture (`mirror.cpp`).
- macOS offers the monitor's modes in System Settings and picks one. A picture smaller than the mode fills the screen.
- Without a monitor there, or if the display engine refuses something, `serve` says why and goes on without it.

Run on the RTX 3060 in macOS from boot on 2026-12-27, with a JetKVM on HDMI: the desktop, the pointer and changes between
1920x1080 at 60 Hz, 1280x720 at 120 Hz and 1280x720 enlarged to 1080p were right, with no refused draw and a clean stop after 2,287 frames.
Dragging a window runs at 57 frames a second at 1080p60 (17.4 ms each; 33.5 ms before the card wrote the VGA screen's picture itself).
In a drag of 300 frames, 5 to 8 took over 25 ms and the longest 100 ms. The mode
changes were made with a command-line tool, not in System Settings.

On a stock Mac, `windfall-mac start --monitor any` and `windfall-mac desktop` make that monitor a second display (`desktop.cpp`, `mac_screen.hpp`).
The Mac's own GPU draws it and the card's copy engine fetches the frames, 57 a second for full-screen movement at 1280x720 on 2026-12-28.

DisplayPort ran on the RTX 3060 in macOS from boot on 2026-12-28, with an LG Ultra HD: `serve` trained four lanes at 5.4 Gbit/s and set 1920x1080,
then 3840x2160, both at 60 Hz. UEFI's own picture on that port must go off first, in an update of its own: without that, the display engine
got stuck. The picture was right, and still there after the monitor had been off for 10 seconds; that monitor kept its link meanwhile.
With the cable pulled and put back, `serve` noticed the lost link and set it up again. HDMI works with
the same change (1920x1080 at 60 Hz, run `nvidia-hdmi-1228-113604`), also while UEFI's picture is on a DisplayPort monitor beside it.
That monitor is then told to sleep and its link goes off: before, an LG flashed "no input" every 15 to 30 seconds. With this it stays dark.
Slower links and repeaters have only run in the simulator. `--monitor dp` puts the desktop there, and `--monitor any` on the
first connector with a monitor (`picture` also takes these). The EDID and what the monitor can do are read over the AUX channel. The
firmware trains the link: up to four lanes of 5.4 Gbit/s, enough for 4K at 60 Hz, and less if the cable doesn't carry that. When
the firmware reports a change on the port, and otherwise every 32 seconds, `serve` looks whether the monitor still has its link, and
sets it up again after the monitor was off.

Without a monitor, or when it is pulled out, `serve` looks for the next one, on every port that `--monitor` allows, and gives macOS its
name, modes and sound. On December 29, 2026, an RTX A2000 in a Pi 5 went from a monitor on one Mini DisplayPort connector to
another in about 2 seconds, and then to an HDMI device behind a passive adapter, without a restart.

### Several monitors at once

On a host with a display for each (`WF_CAP_DISPLAYS`: the Pi 5 with a Pectin that has it, and macos-on-ampere's kext) and `--monitor any`:
[displays/screens.cpp](../displays/screens.cpp) gives each monitor one of macOS's displays, with a head, a picture and a pointer of its own, so System Settings
arranges or mirrors them. A new monitor gets the first free display. An unplugged one takes its display along after about two seconds,
which leaves time to move the cable to another port; the last one's display stays and waits. All displays share one pool of buffers,
four of 32 MiB for each display, and the renderer never draws into one that a monitor shows (`wf_desktop_pick`).

- **The card draws the desktop** (`serve --desktop card`, which `windfall` adds after `windfall desktop on`): its monitors get Pectin's four displays
  that have no picture in the Pi's RAM. macOS offers all of a monitor's resolutions and refresh rates for them, and starts with the highest rate at
  the monitor's preferred size. If the card stops drawing, they go black.
- **The Pi's own GPU draws it**: the card's monitors borrow the displays of the Pi's two HDMI ports, at one resolution each, and the card copies their pictures.
- **Monitors on the Pi's own ports** while the card draws the desktop: the card's copy engine writes each finished frame into the hidden one of
  Pectin's two buffers for that port (`../displays/host_monitors.cpp`), and Pectin shows it.
- **The Altra's VGA** (`WF_CAP_VGA`): none of its displays has a picture in RAM, so all four are for the card's monitors and need `--desktop card`. The
  copy engine also writes the first display's newest frame to host memory (`../displays/second_screen.cpp`), and the kext puts it on the VGA with the pointer.

On December 29, 2026, an RTX 3060 in a Pi 5 drove a JetKVM on HDMI at 1920x1080, 60 Hz, and an MSI G241 on DisplayPort at 1920x1080, 144 Hz, with a desktop
on each. Changing the MSI to 60 Hz and back left the other picture alone. A day later an EDID emulator on another DisplayPort and a monitor on the Pi's own
HDMI port joined them, four displays in all, which System Settings arranged. The JetKVM lost its power and came back meanwhile, and the MSI kept its picture. The emulator, moved to another DisplayPort, came back in the same place.
A fourth monitor on the card and one on the Pi's second HDMI port have only run in the simulator so far (`gsp_sim --screens`).

Not done: HDMI above 340 MHz (4K at 60 Hz needs scrambling), several monitors on one DisplayPort connector.
Several monitors at once on the Altra have only run in the simulator with an Nvidia card; a Radeon Pro W5500 has run two there.

### Sound

It plays on the RTX PRO 6000 in the Altra: heard from macOS on December 29, 2026, 48 kHz stereo over DisplayPort at 4K60.
An RTX A2000 and an RTX A4000 played there too, on the same day and monitor. On an RTX A2000 in a Pi 5
it was heard, clean, on the same day, over DisplayPort and over HDMI through a passive adapter. Once a picture is on, `serve` tells the card's HD Audio codec what the
monitor plays, through the firmware and in nouveau's order. The firmware wants all 96 bytes of that description (the ELD), not only the ones in
use. The samples come from `windfall-amdgpu audio`, on the Pi 5 and the Altra: the codec takes the HD Audio specification's own verbs, and the
program sends the infoframe for sound, with a checksum on DisplayPort too. On the Altra the kernel driver gives it the controller's registers and
4 MiB at the end of the host window (`HOST` with 4 outputs, `WF_MAP_SOUND`), which no `HANDOFF` gives to anyone else.

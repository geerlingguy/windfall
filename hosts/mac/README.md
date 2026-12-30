# Windfall on a stock Mac

For an Apple silicon Mac with the card in a Thunderbolt or USB4 dock: Metal compute, and a second
display on the card. **Runs on an M4
Mac mini** (macOS 27.2.1, ADT-UT3G dock) with an RX 9070 XT since 2026-12-26, and a PRO W7700, an RX 6700 XT, an RX 580, an RX 460 and an RTX 3060 since 2026-12-28,
an RTX PRO 6000 Blackwell Max-Q since 2026-12-29 and an RTX A2000 12GB since 2026-12-30: `start` and `test` pass on all eight, and Godot ran for two hours on the RX 9070 XT and for 30 minutes on the PRO W7700. [Sleep and restarts](#sleep-restarts-and-the-docks-power) are handled, but untested on a card. Pectin and Malum have Windfall's driver in their own kernel;
a stock Mac can't, so here the same interface ([windfall_abi.h](../../include/windfall_abi.h)) is a DriverKit
extension, and `windfall-amdgpu` and the Metal device work on it as they are.

**Needs:** macOS 26 or later, an RX 9070 XT, PRO W7700, RX 6700 XT, RX 580, RX 460, RTX 3060, RTX A2000 12GB or RTX PRO 6000 Blackwell Max-Q, and a dock that passes PCIe through (an ADT-UT3G
does; comma.ai's chestnut, as shipped, does not), with a power supply that is enough for the card.

## Install

The [latest release](https://github.com/geerlingguy/windfall/releases/latest) has `windfall-mac.tar.gz`. `hosts/mac/package.sh` builds it
on a Mac with Xcode, and the "Mac extension" workflow has one for each change as an artifact (a zip around the tar.gz). Pushing a tag such as
`v0.1.1` has the workflow publish a release with that version. The extension is signed ad hoc, and macOS loads such a driver only with System
Integrity Protection (SIP) off. Leave SIP off only for the test:

1. Shut the Mac down, hold the power button until the startup options appear, then Options, Utilities, Terminal:
   `csrutil disable`, and restart.
2. Run `./windfall-mac install` and allow Windfall in System Settings, General, Login Items & Extensions, Driver
   Extensions.
3. Switch the dock's power on, then connect it. `./windfall-mac status` says whether the driver has the card.
4. Run `./windfall-mac start VBIOS`. The Mac doesn't run the card's VBIOS, so this needs a copy. On Linux:
   `cd /sys/bus/pci/devices/ADDRESS; echo 1 >rom; cat rom >/root/vbios.bin; echo 0 >rom` (as root). An RX 580 or 460 needs no copy: leave VBIOS out, and
   `start` reads it from the card. It needs no password.
5. Run `./windfall-mac test`.

Afterwards run `./windfall-mac uninstall`, then `csrutil enable` in Recovery the same way, and restart.
`csrutil status` should say `enabled`.

## An Nvidia card

An RTX 3060 needs no VBIOS file and no password: `./windfall-mac start` downloads Nvidia's firmware the first time (61 MiB, from
linux-firmware) and leaves `windfall-nvidia serve` ([nvidia/README.md](../../nvidia/README.md)) running in the background, because the
card's firmware wants somebody to answer it.

- For benchmarks, `./windfall-mac start --clocks max` keeps the card in its fastest state. llama.cpp also wants
  `GGML_METAL_SIMDGROUP_MM=1 GGML_METAL_NVIDIA=1`.
- Run `./windfall-mac stop` before you switch the dock off or install another version. A card that wasn't stopped keeps a part of its
  memory locked; the next `start` [resets it](#sleep-restarts-and-the-docks-power).
- Without it, `serve` asks for the fastest state while a program draws frame after frame, or while large parts of a second display change,
  until two seconds after that. A program that hardly loads the card gets it for five seconds.
- `./windfall-nvidia monitor` shows the card's power, temperature and clocks each second while it runs.
- The log is `/tmp/windfall-nvidia.log`. `./windfall-nvidia identify` only reads: which chip it is, and whether firmware is loaded.
- 3D works in single programs, as below. `draw --direct` works too: `windfall-3d-window` and vkQuake ran full screen on a 30 Hz monitor. The first two runs of a program stutter while its shaders are compiled.
- `draw --direct` needs a picture as large as the monitor's mode. With another size the program is an ordinary full-screen one, and slower.
- `package.sh` includes Nvidia's shader compiler only if `rustc`, `bindgen` and `cbindgen` are there.

An RTX A2000 12GB starts the same way, in 1.8 s, passes all 165 checks of `test` and started again after a `stop` (2026-12-30, 23ba285).
Metal has 11,862 MiB of its VRAM. It idles at 7 W and 50 °C without `--clocks max`. llama.cpp takes it to its 70 W limit, which lowers its clock
from 1890 to about 1300 MHz. vkQuake runs at 254 fps at 1920x1080 with `--direct` and at 183 in
a window (162 without the copy engine of its own, below; earlier that day macOS once gave the window only 60 pictures a second, the cause is unknown), Godot's demo at 92 at 1280x720. Qwen4 35B (IQ2_XXS) writes 33 tokens/s with `GGML_METAL_BF16=1` and
`-ot per_layer_token_embd=CPU`, as it is larger than the card's memory. Larger models run on the card and the M4's GPU together
([Multi-GPU acceleration](../../metal/llama.cpp#multi-gpu-acceleration)). A second display at 1920x1080 and 30 Hz (a JetKVM on its Mini DisplayPort) showed all 30 pictures a
second. The card reached 74 °C at most. The driver also accepts an RTX A4000, which is untested on a Mac.
Chess, SuperTuxKart, UZDoom and 0 A.D. draw right on it, too ([3D](#3d-unfinished)). UZDoom is slower than on the M4's own GPU.

An RTX PRO 6000 Blackwell Max-Q starts the same way, with two more firmware files (2026-12-29, 2a0942b):

- It starts in 1.6 to 1.7 s, passes all 165 checks of `test`, and started again after a `stop`.
- Metal has 97,254 MiB of its VRAM. The Mac's CPU reaches 254 MiB of that, as macOS maps 256 MiB of the card.
- For llama.cpp, add `GGML_METAL_CHUNK=44 GGML_METAL_ADD_NORM=1`.
- Llama 3.1 70B Q4_K_M (39.6 GiB) runs in the card's memory on a mini with 32 GB: llama.cpp itself stays under 1 GB. It loads in 28 s.
- 3D works in single programs: vkQuake 269 fps at 1920x1080 and Godot's shooter demo 136 at 1280x720, both in a window. Godot's first two runs gave 106 and 112.
- A monitor on its DisplayPort outputs works as [a second display](#a-display-on-the-card): an MSI G241 at 1920x1080 and 60 Hz,
  55 to 56 frames a second for full-screen movement. vkQuake ran on it full screen with `draw --direct`: the monitor showed 60 frames a second
  and the picture was right. At 144 Hz, vkQuake put 142.7 new pictures a second on it.
- [The whole desktop](../mac-desktop/README.md) drawn by it works, too, as a trial.
- `serve` takes the first monitor it finds on the card's DisplayPort connectors, also an HDMI one behind an adapter.
- Without `--clocks max` it idles at 16 to 19 W and 36 to 47 °C, with it at 88 W and 64 °C. Large changes on the
  second display raise its clocks by themselves, for as long as they last: a full-screen copy then takes 2.5 ms instead of up to 11.7.
- Video is untested on a Mac.

## Sleep, restarts and the dock's power

**Sleep isn't reliable.** On an M4 mini with an RTX A2000 (2026-12-30) the card came back from sleeps of a few seconds, but not from one of
half a minute or from one of a few minutes: the dock's connection to the card stayed down until its USB4 cable was unplugged or its power switched. A restart with the card running
worked. No AMD card has run this yet.

A sleeping Mac turns the connection to the dock off, and the card's firmware doesn't survive that. So `start` leaves `windfall-keeper`
in the background:

- Before the Mac sleeps it stops the card, and on wake it starts the card again with the same options. It waits up to a minute for the dock.
- Before the Mac restarts or shuts down it stops the card too. After a restart, run `start` yourself.
- The Mac doesn't go to sleep by itself while the card is started. The Apple menu's Sleep still works, so run `stop` before you use it, and if
  the card doesn't come back, unplug the dock's USB4 cable for a few seconds, plug it in and run `start`. Switching the dock's power helps too. `start --sleep yes` allows sleep once no program has used the card for a minute.
- Programs that use the card get errors once it stops. Start them again after the wake, `desktop` and `draw` too.
- The log is `/tmp/windfall-keeper.log`.

A card that wasn't stopped, because a program was killed or a start failed half-way, no longer needs its power switched: the next `start` resets
it first. How depends on the card:

| Card | Reset |
|---|---|
| Nvidia | a function reset over PCI, or else a reset of the bus |
| RX 9070 XT, PRO W7700 | the card's own reset (mode 1), then the driver restores its PCI configuration |
| RX 6700 XT, RX 580, RX 460 | a reset of the bus |

If `start` fails twice, switch the dock's power off and on.

## A display on the card

An RX 9070 XT can show a second display of the Mac's on its HDMI port. The Mac's own GPU draws it and the card copies the
frames, 57 a second for full-screen movement at 1280x720. A PRO W7700 does the same with a passive HDMI adapter; a DisplayPort
monitor is untested. The RX 6700 XT can't do this on a Mac yet. In Terminal on the Mac's desktop, not over SSH:

```sh
WINDFALL_ROM=VBIOS ./windfall-amdgpu modeset --mode 1280x720@60 --fw firmware   # one that display-edid lists
WINDFALL_ROM=VBIOS ./windfall-amdgpu desktop --fps 60
```

An RTX 3060's HDMI port does the same at 57 frames a second, and an RTX A2000 at 59 to 60 since `desktop` asks macOS for pictures at twice the
monitor's rate (2026-12-30; the other cards haven't run that yet). The monitor is set when the card starts:

```sh
./windfall-mac stop
./windfall-mac start --monitor any --mode 1280x720@60   # --monitor hdmi or dp for one of several; without --mode its own best
./windfall-mac desktop
```

The second display has the monitor's own rate, 60 Hz at least. While another monitor of the Mac's runs at 60 Hz, macOS may draw only 60 pictures
a second for all of them: on an RTX PRO 6000 with a 144 Hz monitor, full-screen movement was at 60 a second with an LG at 60 Hz beside it, and
at 133 with `desktop --only yes`, which turns the Mac's own monitors off meanwhile.

Its DisplayPort outputs are untested on a Mac. Those of an RTX PRO 6000 and an RTX A2000 work with `--monitor dp`.

`./windfall-mac desktop --only yes` (AMD: `windfall-amdgpu desktop --only`) also turns the Mac's own displays off until it ends. That
is for a Mac you see over the card's monitor or Screen Sharing. If a display doesn't come back, plug it in again or log out.

The Mac's own GPU draws all of that. In a trial, an RTX 3060 draws the whole desktop itself: [../mac-desktop](../mac-desktop/README.md).

macOS asks once to allow screen recording for Terminal. After Ctrl-C macOS still lists the display until the next run.
`desktop` wakes the Mac's own display and keeps it awake: after it slept, macOS sent no picture of any virtual display, and
the monitor stayed black. `desktop` says so when that happens; log out and in again, or restart the Mac.

If all displays stall for a moment every 5 seconds, `./windfall-mac old-displays` lists the displays that macOS remembers: older versions of
`desktop` could add one at each start. With `--forget` it removes the disconnected ones that `desktop` made, never a real monitor. It first
copies macOS's list to a file beside it, and needs your password.

## Video encoding and decoding

`./windfall-mac video PROGRAM` runs a program in which macOS's VideoToolbox finds an RX 9070 XT's encoder and decoder, for H.264 and HEVC (8 bits,
and HEVC with 10 bits to decode). Nvidia cards can't do this on a Mac yet, and the PRO W7700 is untested here.

```sh
./windfall-mac video ffmpeg -hwaccel videotoolbox -i in.mp4 -c:v hevc_videotoolbox -b:v 20M -tag:v hvc1 -c:a copy out.mp4
./windfall-mac video HandBrakeCLI -i in.mp4 -o out.mp4 -e vt_h265 -b 20000 --enable-hw-decoding videotoolbox
```

On an M4 mini (2026-12-30), in 4K frames per second with [video-bench.sh](../../docs/charts/video-bench.sh) and HandBrakeCLI 1.12.0:

| | RX 9070 XT | The M4's own |
|---|---:|---:|
| Encode H.264 | 124.4 | 60.6 |
| Encode HEVC | 78.1 | 58.1 |
| Decode H.264 | 94.6 | 154.2 |
| Decode HEVC | 94.7 | 160.8 |
| HandBrakeCLI, H.264 to H.264, both on the card | 54.9 | 62.7 |
| HandBrakeCLI, H.264 to HEVC, both on the card | 43.5 | 60.9 |

- The Mac has an encoder and decoder of its own, so a program that works doesn't prove that the card did it. `/tmp/windfall-video.log` has a line for
  each stream on the card.
- The first `video` starts a service (`windfall-amdgpu video`) that owns the card's video block until `./windfall-mac stop`.
- Pictures go through shared memory and the host window, because programs reach only 32 MiB of the card's memory in a dock. The service copies each
  one to VRAM before it is encoded: HEVC ran at 16.8 fps when the encoder read them from the Mac's memory.
- HandBrake's app works too, when it is started this way and not from the Dock:
  `./windfall-mac video /Applications/HandBrake.app/Contents/MacOS/HandBrake`. Open it normally once before, for macOS's question about a downloaded
  app. It encodes in sandboxed helpers: `video` passes the plug-in on to those, and the service listens in their containers. Tested with 1.12.0's
  preset "H.265 Apple VideoToolbox 2160p 4K"; hardware decoding (off in HandBrake's settings) and H.264 are untested in the app.
- Programs in macOS's `/usr/bin` can't be started this way: they are arm64e and can't load the plug-in, which is arm64.
- [How it works](../../package/README.md#video-encoding-and-decoding), and options for ffmpeg.

## Good to know

- **While it is installed, any program on the Mac can control the card.** A driver extension can't ask whether a client is
  root. The card reaches only the memory the driver gave it: the Mac's IOMMU stops everything else.
- Unplugging the dock ends the programs that use the card. Run `./windfall-mac stop` first.
- After an update of the extension, macOS keeps the old driver running for as long as it has the card, although it lists the new one as active.
  Unplug the dock's USB4 cable for a few seconds, switch its power off and on, or restart the Mac. `install`, `start` and `status` say so.
- Only one driver can have the card. Uninstall tinygrad's TinyGPU extension first; with SIP off,
  `sudo systemextensionsctl uninstall 9YG3G8543N org.tinygrad.tinygpu.driver2` does it.
- `status` says "No card has the driver" although the dock is connected: check the card's own power cables first.
- The M4 mini maps 256 MiB of the RX 9070 XT's memory, which is enough: Metal can use 15.2 GiB of it.
- Log: `log stream --predicate 'eventMessage CONTAINS "windfall:"'`.
- Without [`list on`](#the-card-in-the-list-of-every-app), Metal lists the card to no app. `./windfall-mac run PROGRAM` adds it to one program's list, by a library that macOS loads
  into it ([metal_devices.m](metal_devices.m)). macOS ignores the library in its own programs. Apps with the
  hardened runtime take it while SIP is off: Geekbench 7 lists the card. llama.cpp works this way, with [Windfall's patch](../../metal/llama.cpp):
  `WINDFALL_DEFAULT_DEVICE=1 ./windfall-mac run llama-bench -m MODEL -ngl 99`.

## The card in the list of every app

**Works on an RTX A2000** on the M4 mini, macOS 27, since 2026-12-30, with SIP off; other cards are untested. Ordinary, hardened and sandboxed programs
list the card and compute on it, also when opened from the Finder and several at once, and Geekbench 7 lists it.

`./windfall-mac list on` installs Windfall's Metal plug-in for the whole Mac. From then on, while the card runs, apps list it however they are started.
It asks for your password, because the plug-in goes into `/Library/GPUBundles`. `list off` or `uninstall` takes it out again.

- The card is for computing here; it can't draw a window. The Mac's own GPU stays the default, but the card is first in the list, so a
  program that takes the first GPU, or an external one, and wants to draw with it fails. Then run `list off`.
- Games don't get the card, and macOS's own programs can't load the plug-in. Programs that insist on Apple's or their own maker's signature (library validation) refuse it
  too. `WINDFALL_SYSTEM=0` hides the card from one program, `1` shows it to a game.
- A program that was open before `start` is told that a GPU was added. After `stop` and another `start`, quit and reopen the programs that used the card.
- After you install another version, run `list on` again.

How it works: the driver extension publishes an `IOAccelerator` that names the plug-in while the card runs, and Metal looks for just that
([issue 320](https://github.com/geerlingguy/windfall/issues/320)). No kernel extension is needed.

## 3D (unfinished)

Not on an RX 580 or 460: there the renderer needs a recording of the card from Linux.

`package.sh --3d` also builds the renderer that draws apps' 3D on the card. Tested on an RX 9070 XT and a PRO W7700 with our own programs,
Godot (Metal) and vkQuake (Vulkan, through MoltenVK), on an RX 6700 XT with our own programs and Godot in a window, and on an RTX 3060 with all of them in a window. With `vid_vsync 2`, vkQuake runs at an even 60 fps at 1280x720, also full screen on the
card's own monitor. Without vsync it's slower than on the M4: it mostly waits for macOS to give back an image to draw into.

- `WINDFALL_DEFAULT_DEVICE=1 ./windfall-mac draw ./windfall-3d-test` draws off screen and checks the pixels.
- `WINDFALL_DEFAULT_DEVICE=1 ./windfall-mac draw ./windfall-3d-window` draws in a window. macOS puts the screen together on
  the Mac's own GPU, so each frame goes from the card to the Mac, and back if the window is on the card's monitor.
- `WINDFALL_DEFAULT_DEVICE=1 ./windfall-mac draw ./windfall-3d-layers --out card.ppm` has Core Animation, which also draws the macOS
  desktop, draw windows, shadows and text on the card, off screen. Without `draw` it runs on the Mac's own GPU; `--compare` tells the two pictures apart.
- `draw --direct` skips that for a program that fills the card's monitor at exactly its resolution (`--full --screen card`),
  while `windfall-amdgpu desktop` (Nvidia: `windfall-mac desktop`) runs. macOS doesn't draw the pointer, menus or alerts over it.

`draw` lists the card once, as the device that draws. A program that also computes on the card, like Blender with Cycles, needs `WINDFALL_BOTH=1` too: then the
card's computing device is in the list as well. Tested on an RX 9070 XT.

In a 4K window an AMD card's renderer can run out of the Mac's memory that it may use, 160 of the 256 MiB that all programs on the card share (`/tmp/windfall-3d.log` says
"out of VRAM"). `AC_WINDFALL_GTT_MB=640` before `draw` lets it take all that is free, until that renderer ends. On the RX 9070 XT, Blender's window then took 24 instead of 30 ms a frame,
but with 256, and the video service running beside it, the memory ran out again and nothing was gained.

Apple's own programs take no library from outside, so Chess runs as a copy with another signature (tested on an RTX A2000):

```sh
cp -R /System/Applications/Chess.app Chess-copy.app && codesign --force --deep --sign - Chess-copy.app
WINDFALL_DEFAULT_DEVICE=1 ./windfall-mac draw Chess-copy.app/Contents/MacOS/Chess -ApplePersistenceIgnoreState YES
```

An RTX 3060 runs vkQuake at 304 fps at 1920x1080 with `--direct`, in a window at 170 fps and at 2560x1440 at 105 fps, and Godot's demo at 105 fps at 1280x720, less in the first two runs
while shaders compile. The CPU reaches only 204 MiB of its memory in the dock, and writes there at 0.66 GB/s, so what the CPU writes goes
through the Mac's memory, and what each draw reads stays on the card. The driver's half of each draw runs in a CPU thread
of its own, which is the limit in Godot's scenes with many draws; `WINDFALL_APP_THREADS=0` turns that thread off (Godot: 81 fps).

`WINDFALL_APP_TIMES=5` makes the renderer write to `/tmp/windfall-3d.log`, every 5 seconds, how long the card took for each kind of
pass, and how much went over the dock for it. It also says why a command buffer's results went back to the app at once, not in the background.

On Nvidia cards before Blackwell, a finished picture goes back to the Mac on a copy engine of its own, while the card draws the next
one (windfall #317). It needs a driver extension of the same version or newer; with an older one, and when `windfall-mac start` finds no such engine
that works, the copy takes its turn with the drawing, as before. `WINDFALL_COPY_CHANNEL=0` before the program chooses that way,
to compare. On an RTX A2000, vkQuake runs at 183 fps in a 1920x1080 window with it and at 162 without it. Other cards are untested.

## Files

- [accel.hpp](accel.hpp): the ring, the fences and the allocator, as in `kernel/windfall_accel.cpp`, without DriverKit. For an Nvidia card, its channels.
  [test.sh](test.sh) runs it against a made-up card on any computer.
- [dext/](dext/): the driver around it: BARs, host window, bus mastering (off until `gfx-init` hands over the ring; an Nvidia card
  has it from the start, because its firmware works from the host window).
- [keeper.cpp](keeper.cpp): the background program, with what it does and when in [keeper.hpp](keeper.hpp). [test_keeper.sh](test_keeper.sh) runs it
  with `windfall-mac` on a Mac without a card.
- [card.sh](card.sh): which renderer draws on the card, and its settings, for `windfall-mac draw` and `../mac-desktop/desktop.sh`.
- [app/](app/): `Windfall.app`, which macOS wants around a driver extension.

The way the extension is built, signed and installed follows tinygrad's TinyGPU (MIT).
- [stand_in/](stand_in/): the driver with memory in place of the card, for a virtual Mac. [try.sh](stand_in/try.sh) checks there which programs list it.

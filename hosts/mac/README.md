# Windfall on a stock Mac

For an Apple silicon Mac with the card in a Thunderbolt or USB4 dock: Metal compute, 3D and video in single programs, and a second
display on the card. What works on each card is in [the main README](../../README.md#apple-silicon-macs).

Pectin and Malum have Windfall's driver in their own kernel. A stock Mac can't, so here the same interface
([windfall_abi.h](../../include/windfall_abi.h)) is a DriverKit extension, and the card's tools and the Metal device work on it as they are.

**Needs:** macOS 26 or later, a card from that table, and a dock that passes PCIe through, with a power supply that is enough for the card. An ADT-UT3G
does; comma.ai's chestnut, as shipped, does not. Most tests ran on an M4 Mac mini with macOS 27.2.1 and an ADT-UT3G, those of the RX 7700 XT on an M5 MacBook Air.

**Not finished:** [sleep](#sleep-restarts-and-the-docks-power), and [3D](#3d) on an RX 580 or RX 460.

## Install

[The main README](../../README.md#apple-silicon-mac-thunderbolt-or-usb4-dock) has the steps, from turning System Integrity Protection (SIP) off to connecting the card. More about them:

- [Build the package](../../docs/building.md#mac-package) on a Mac with Xcode, or take it from a pull request: the "Mac extension" workflow has one for each change as an artifact (a zip
  around the tar.gz). Pushing a tag such as `v0.1.1` has the workflow publish a release with that version.
- The extension is signed ad hoc, and macOS loads such a driver only with SIP off, unless you [sign it yourself](#with-sip-on). Leave SIP off only while Windfall is installed.
  After `uninstall` and `csrutil enable`, `csrutil status` should say `enabled`.
- Without the icon: `./windfall-mac status` says whether the driver has the card, and `./windfall-mac start` starts it. It needs no password. The Mac doesn't run the card's VBIOS,
  so Windfall reads it from the card's ROM chip. If it says that it can't, `./windfall-mac start VBIOS` takes [a file](#save-the-cards-vbios).

### Save the card's VBIOS

Skip this unless Windfall asks for the file.

The VBIOS is a small chip on the card with the card's own settings, such as its power limits and ports. Windfall reads it from the card at each start, and keeps a copy in `~/Library/Caches/Windfall/VBIOS` for commands that come later, such as `modeset`. If that fails, it needs a copy, which you can save on a Linux computer with the card in it:

1. Find the card's address, such as `0000:03:00.0`:

   ```sh
   lspci -D | grep -i vga
   ```

2. As root, save the VBIOS:

   ```sh
   cd /sys/bus/pci/devices/0000:03:00.0    # your card's address
   echo 1 > rom
   cat rom > /root/vbios.bin
   echo 0 > rom
   ```

3. Copy `vbios.bin` to the Mac, click **Connect** in Windfall's menu, then **Choose File…**. Windfall keeps a copy, so it asks only once for each card.

Use the file of your own card: another model's can have the wrong settings.

## The icon in the menu bar

`install` also opens `Windfall.app`, a fan in a box in the menu bar: the box is filled while the card runs, pale without a card, and a triangle takes its place if something went wrong. It works on an M4 mini
with a PRO W7700 (macOS 27.2.1, 2026-12-31): the card connects without a click after a restart, and is stopped cleanly before one. Plugging the dock in and out is only tested on GitHub's virtual Mac, with a stand-in for the card.

- **Connect** and **Disconnect** are `windfall-mac start` and `stop`. Disconnect before you unplug the dock. It first names the programs that have the card open, because they get errors.
- **Connect Automatically** connects the card as soon as macOS finds it: when you plug the dock in, and after a login. The app then opens at login. It asks about this once, when it first opens.
  A card that you disconnected stays so until you plug it in again. If the Mac goes down while the card starts, this turns itself off.
- If Windfall can't read the card's VBIOS, the app asks for a file with it, once. It keeps a copy for each card in `~/Library/Application Support/Windfall/VBIOS`.
- While the card is connected, the menu shows how busy it is and its temperature, every two seconds while it is open. `./windfall-amdgpu load` or `./windfall-nvidia load` prints the same.
- While the card is connected, [the Mac doesn't go to sleep by itself](#sleep-restarts-and-the-docks-power). Disconnect allows that again.
- It only starts and stops the card. Programs still need `windfall-mac run`, `draw` or `video`, or [`list on`](#the-card-in-the-list-of-every-app), and a second display `desktop`.
- It uses the folder that you ran `install` from, so keep that. If you move it, run `install` again there. In Downloads, Desktop or Documents, macOS asks whether Windfall may read it.
- Quitting the icon leaves the card as it is. For a start with options, such as `--clocks max` or `--monitor any`, use Terminal; the icon shows that card, too.

## With SIP on

Works on an M4 MacBook Air (macOS 27.2.1) whose SIP has never been off, with an RTX PRO 6000 in a dock (2026-12-31). macOS loads a driver extension with SIP on if it is signed with an Apple Developer account and has a provisioning profile that
allows it. A paid account can make one for its own Macs without asking Apple. Others can't use such a build:
[issue 321](https://github.com/geerlingguy/windfall/issues/321) has what a release for everyone needs.

In [Certificates, Identifiers & Profiles](https://developer.apple.com/account/resources):

1. Certificates: "Apple Development", if you have none. Xcode makes one: Settings, Accounts, Manage Certificates, +. Its private key has to be in the keychain
   of the Mac you sign on, which needn't be the one with the card.
2. Devices: add the Mac that has the card, platform macOS. `system_profiler SPHardwareDataType | grep Provisioning` on it prints its ID.
3. Identifiers: two App IDs with explicit bundle IDs.
   - `org.windfall.mac` with "System Extension".
   - `org.windfall.mac.driver` with "DriverKit (development)", "DriverKit PCI (development)" and "DriverKit Allow Any UserClient (development)".
4. Profiles: "macOS App Development" for `org.windfall.mac`, and "DriverKit App Development" for `org.windfall.mac.driver`, both with the certificate and the
   Mac from above. A profile doesn't learn of later changes to its App ID: make a new one then.

Bundle IDs are unique across all accounts, so `org.windfall.mac` works for one account only. For another one, replace it in `hosts/mac` and build the package yourself.

Then, in the package's folder. This needs no Xcode, and can be done on another Mac:

```sh
./sign.sh "Apple Development" ~/Downloads/DRIVER.provisionprofile ~/Downloads/APP.provisionprofile
```

GitHub can do that for each build, too. Export the certificate with its key from Keychain Access as a `.p12` with a long password, and set four secrets in the
repository: `MAC_DEV_P12`, `MAC_DEV_DRIVER_PROFILE` and `MAC_DEV_APP_PROFILE` (the files in base64), and `MAC_DEV_P12_PASSWORD`. The "Mac extension"
workflow then also has the artifact `windfall-mac-signed`, encrypted with that password because everyone can download it:

```sh
openssl enc -d -aes-256-cbc -pbkdf2 -iter 600000 -in windfall-mac-signed.tar.gz.enc | tar xz
```

If the Mac has a Windfall driver that was installed with SIP off, run `./windfall-mac uninstall` before you turn SIP on. After that, install and start as above.
A MacBook asks whether to allow a new accessory when you connect the dock: unlock it and allow that. Keep the lid open and the charger connected while the card
runs, because closing the lid is [a sleep](#sleep-restarts-and-the-docks-power).
The profiles hold your name and your Macs' IDs, and so does the signed `Windfall.app`: don't publish them. They expire after a year.

The driver profile can lack "DriverKit Allow Any UserClient" if the app's profile has "DriverKit UserClient Access" for `org.windfall.mac.driver`. macOS then lets only
`Windfall.app` open the driver. `windfall-mac` has launchd start the app's helper when a program needs the card: it makes the calls for the program and shares the card's memory with it.
Programs in the App Sandbox can't reach the helper. `WINDFALL_CONNECT=helper` before `windfall-mac` takes this way with any build, for tests; the helper writes to
`/tmp/windfall-helper.log`. On an M4 mini with SIP off, Llama 3.2 3B
then writes 143.8 instead of 145.4 tokens/s with a PRO W7700, and vkQuake runs at 521 instead of 524 fps with an RTX 3080 Ti. The checks, video and a second display work, too. A build
that only the app may open has run just on GitHub's virtual Mac, with a stand-in for the card. Untested: unplugging the dock while a program uses the card this way.

What works with SIP on. ✅ ran on that MacBook Air; the rest is from Apple's documentation, macOS's code and tests without a card:

| | With SIP on |
|---|---|
| `install`, `start`, `test` | ✅ All checks pass |
| `desktop`, a second display on the card | ✅ 1920x1080 at 60 Hz on DisplayPort, at 58 to 60 fps while most of it moves |
| `monitor` | Should work: it only talks to the driver |
| `run` with llama.cpp | ✅ `llama-server` writes 292 tokens/s with Llama 3.2 3B Q4_K_M, over a 1,449-token answer |
| `draw` with vkQuake | ✅ 286 fps in a window at 1920x1080 |
| Geekbench 7 | ✅ As a copy with another signature (below): [356,362](https://browser.geekbench.com/v7/gpu/565537) in Metal, against 357,621 on an M4 mini with SIP off |
| `run`, `draw` and `video` with other programs without the hardened runtime, such as Homebrew's ffmpeg and HandBrakeCLI | Should work: such programs load the library. ffmpeg loaded a test library |
| Blender 4.2 with Cycles on the card | ✅ As a copy with another signature, which [`blender-demo.sh`](blender-demo.sh) makes. The Mac's own GPU draws the window. 1,024 samples of our scene take 7.1 s |
| Hardened apps as they are: Geekbench 7, Blender, HandBrake's app | No: macOS leaves the library out without a word. A copy with another signature takes it. Untested for HandBrake. An app that allows both `DYLD` variables and other makers' libraries works as it is |
| `list on`, the card in every app's list | No. macOS protects `/Library/GPUBundles` and lets only its own service write there, which takes nothing but Apple's and Nvidia's plug-ins |
| [The whole desktop](../mac-desktop/README.md) drawn by the card | No. WindowServer loads no library from outside |

To give a copy of an app another signature, do it before the copy's first start, because macOS can refuse the change later. Sign each program in it: `codesign --deep`
alone leaves out those in `Resources`, and Geekbench 7 has the one that computes there. In a new folder with the copy:

```sh
APP="Geekbench 7.app"
xattr -cr "$APP"
find "$APP/Contents" -type f | while IFS= read -r f; do if file -b "$f" | grep -q Mach-O; then codesign --force --sign - "$f"; fi; done
codesign --force --deep --sign - "$APP"
WINDFALL_DEFAULT_DEVICE=1 PACKAGE/windfall-mac run "$PWD/$APP/Contents/Resources/geekbench7" --gpu-list
```

## An Nvidia card

An Nvidia card needs no VBIOS file. The first `./windfall-mac start` downloads Nvidia's firmware (61 MiB, from linux-firmware). It leaves
`windfall-nvidia serve` ([nvidia/README.md](../../nvidia/README.md)) running in the background, because the card's firmware wants somebody to answer it.

- For benchmarks, `./windfall-mac start --clocks max` keeps the card in its fastest state. Without it, `serve` asks for that state while a
  program draws frame after frame, or while large parts of a second display change, until two seconds after that. A program that hardly
  loads the card gets it for five seconds.
- If the card drops off an 80 Gb/s (USB4 v2 or Thunderbolt 5) dock while it runs, try `--clocks max`. An RTX 5070 behind an OWC Express 1M2 80G did
  when its clocks, and with them the PCIe link's speed, went up and down ([#531](https://github.com/geerlingguy/windfall/pull/531)). It costs power: the RTX 5070 idles at 20 W that way, larger cards at 66 to over 100 W.
- If `/tmp/windfall-nvidia.log` says `PCIe gen 1` while the card works, try `WINDFALL_PCIE_GEN=3 ./windfall-mac start` after switching the dock off and on.
  Behind a dock with Intel's JHL9480, Nvidia's firmware took an RTX 3080 Ti's link down to gen 1. With 3, copies to the card went from 0.66 to 2.5 GB/s,
  and first starts stopped failing. With 4 the firmware hung there until the dock's power was switched off ([#530](https://github.com/geerlingguy/windfall/issues/530)).
- llama.cpp wants `GGML_METAL_SIMDGROUP_MM=1 GGML_METAL_NVIDIA=1`, and more [for some cards](../../docs/charts/README.md#settings).
- Run `./windfall-mac stop` before you switch the dock off or install another version. A card that wasn't stopped keeps a part of its
  memory locked; the next `start` [resets it](#sleep-restarts-and-the-docks-power).
- `./windfall-nvidia monitor` shows the card's power, temperature and clocks each second while it runs.
- The log is `/tmp/windfall-nvidia.log`. `./windfall-nvidia identify` only reads: which chip it is, and whether firmware is loaded.
- `draw --direct` needs a picture as large as the monitor's mode. With another size the program is an ordinary full-screen one, and slower.
  The first two runs of a program stutter while its shaders are compiled.
- `package.sh` includes Nvidia's shader compiler only if `rustc`, `bindgen` and `cbindgen` are there.

On an M4 Mac mini, December 2026 and January 2027. The cards pass all checks of `test` and start again after a `stop`. Speeds are in the
[benchmark charts](https://windfall.jeffgeerling.com/).

| | RTX 3060 | RTX A2000 12GB | RTX 3080 Ti | RTX 4080 SUPER | RTX PRO 6000 Blackwell Max-Q |
|---|---|---|---|---|---|
| Start | | 1.8 s | 1.6 s | 0.9 s, three more firmware files | 1.6 to 1.7 s, two more firmware files |
| Memory for Metal | | 11,862 MiB | 11,912 MiB | 15,916 MiB | 97,254 MiB |
| Idle, automatic clocks | | 7 W, 50 °C | | 2.5 W, 31 °C | 16 to 19 W, 36 to 47 °C |
| Idle, `--clocks max` | 31 W | | | | 88 W, 64 °C |
| Most seen | 160 W | 70 W (its limit), 74 °C | 385 W, 71 °C | 266 W, 61 °C | 300 W (its limit), 74 °C |

- **RTX A2000:** its 70 W limit lowers the clock from 1890 to about 1300 MHz in llama.cpp. Chess, SuperTuxKart, UZDoom and 0 A.D. draw right on it
  ([3D](#3d)); UZDoom is slower than on the M4's own GPU. The driver also accepts an RTX A4000, which is untested on a Mac.
- **RTX 3080 Ti and RTX 4080 SUPER:** check that the dock's power supply is enough for it.
- **Qwen4 35B (IQ2_XXS)** is larger than 12 GB. It runs with `GGML_METAL_BF16=1` and `-ot per_layer_token_embd=CPU`. Larger models run on the card
  and the M4's GPU together ([Multi-GPU acceleration](../../metal/llama.cpp#multi-gpu-acceleration)).
- **RTX PRO 6000:** the Mac's CPU reaches 254 MiB of its memory, as macOS maps 256 MiB of the card. Llama 3.1 70B Q4_K_M (39.6 GiB) loads in 28 s on a mini
  with 32 GB, where llama.cpp itself stays under 1 GB. Qwen3-Next 80B needs `GGML_METAL_BF16=1`: it writes 108.6 tokens/s with it and 14.8 without.
  At 144 Hz, vkQuake put 142.7 new pictures a second on a monitor on the card. Video is untested.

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
| RX 9070 XT, PRO W7700, RX 7700 XT | the card's own reset (mode 1), then the driver restores its PCI configuration |
| RX 6700 XT, RX 580, RX 460 | a reset of the bus |

If `start` fails twice, switch the dock's power off and on.

## A display on the card

An RX 9070 XT can show a second display of the Mac's on its HDMI port. The Mac's own GPU draws it and the card copies the
frames, 57 a second for full-screen movement at 1280x720. A PRO W7700 does the same with a passive HDMI adapter, and at 1920x1080 on
a DisplayPort monitor. macOS draws that display 60 times a second, also with the monitor at 144 Hz. The code for an RX 6700 XT, RX 580 and RX 460 is there, but has only run against simulated cards on this path; on the Pi
their monitors work. In Terminal on the Mac's desktop, not over SSH:

```sh
./windfall-amdgpu modeset --mode 1280x720@60 --fw firmware   # one that display-edid lists
./windfall-amdgpu desktop --fps 60
```

If the card needs a VBIOS file, put `WINDFALL_ROM=FILE` before both. An RX 580's or 460's modes stop at 340 MHz (2560x1440 at 60 Hz, 3840x2160 at 30 Hz).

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

DisplayPort works on an RTX PRO 6000, an RTX A2000, an RTX 3080 Ti and an RTX 4080 SUPER (`--monitor dp`, which also picks it if an HDMI monitor is connected), and is untested on an RTX 3060. On an AMD card with several
monitors, `modeset --connector N` picks one; `display-edid` lists them.

`./windfall-mac desktop --only yes` (AMD: `windfall-amdgpu desktop --only`) also turns the Mac's own displays off until it ends. That
is for a Mac you see over the card's monitor or Screen Sharing. If a display doesn't come back, plug it in again or log out.

The Mac's own GPU draws all of that. In a trial, an RTX 3060 draws the whole desktop itself: [../mac-desktop](../mac-desktop/README.md).

macOS asks once to allow screen recording for Terminal. After Ctrl-C macOS still lists the display until the next run.
`desktop` wakes the Mac's own display and keeps it awake: after it slept, macOS sent no picture of any virtual display, and
the monitor stayed black. `desktop` says so when that happens; log out and in again, or restart the Mac.

If all displays stall for a moment every 5 seconds, `./windfall-mac old-displays` lists the displays that macOS remembers: older versions of
`desktop` could add one at each start. With `--forget` it removes the disconnected ones that `desktop` made, never a real monitor. It first
copies macOS's list to a file beside it, and needs your password.

## Sound

`./windfall-mac sound on` makes the monitor on an Nvidia card a sound output of the Mac, over HDMI and DisplayPort, in stereo at 48 kHz.
It needs your password once, for a Core Audio plug-in and the program behind it, and SIP off. Then start the card with
`--monitor any` and pick the monitor in System Settings > Sound. `sound off` removes both. Run `sound on` again after an update.
Heard on an RTX 4080 SUPER over DisplayPort (2027-01-02). HDMI and the other Nvidia cards are untested. An AMD card has no sound on a Mac so far. The log is `/var/log/windfall-audio.log`.

## Video encoding and decoding

`./windfall-mac video PROGRAM` runs a program in which macOS's VideoToolbox finds the encoder and decoder of an RX 9070 XT or an Nvidia card, for H.264 and HEVC (8 bits,
and HEVC with 10 bits to decode). It also works on a PRO W7700 and, with 8 bits, on an RX 7700 XT. Of Nvidia's cards, the RTX 3080 Ti and the RTX 4080 SUPER have done it on a Mac so far.

```sh
./windfall-mac video ffmpeg -hwaccel videotoolbox -i in.mp4 -c:v hevc_videotoolbox -b:v 20M -tag:v hvc1 -c:a copy out.mp4
./windfall-mac video HandBrakeCLI -i in.mp4 -o out.mp4 -e vt_h265 -b 20000 --enable-hw-decoding videotoolbox
```

On an M4 mini (2026-12-30, the RTX 3080 Ti and the PRO W7700 on 2026-12-31), in 4K frames per second with [video-bench.sh](../../docs/charts/video-bench.sh) and HandBrakeCLI 1.12.0:

| | RX 9070 XT | PRO W7700 | RTX 3080 Ti | The M4's own |
|---|---:|---:|---:|---:|
| Encode H.264 | 124.4 | 104.3 | 83.2 | 60.6 |
| Encode HEVC | 78.1 | 144.8 | 74.6 | 58.1 |
| Decode H.264 | 94.6 | 94.3 | 88.7 | 154.2 |
| Decode HEVC | 94.7 | 95.5 | 123.8 | 160.8 |
| HandBrakeCLI, H.264 to H.264, both on the card | 54.9 | | | 62.7 |
| HandBrakeCLI, H.264 to HEVC, both on the card | 43.5 | | | 60.9 |

On an RX 7700 XT with an M5 MacBook Air (Thunderbolt 3 dock, 2027-01-01), in 4K frames per second from [`video-bench.sh`](../../docs/charts/video-bench.sh):

| Test | RX 7700 XT | M5 media engine |
|:---|---:|---:|
| Encode H.264 | 104.5 | 71.9 |
| Encode HEVC | 143.9 | 68.9 |
| Decode H.264 | 83.8 | 226.3 |
| Decode HEVC | 29.4 | 239.4 |

Why this card decodes HEVC so much slower than the PRO W7700 (95.5) isn't known. Holding the memory clock high didn't help.

- The Mac has an encoder and decoder of its own, so a program that works doesn't prove that the card did it. `/tmp/windfall-video.log` has a line for
  each stream on the card, or `/tmp/windfall-nvidia.log` with an Nvidia card.
- After the dock was unplugged and connected again, the old video service said `no room for 3840x2160` (RX 7700 XT). `./windfall-mac stop` and `start` cure it.
- With an AMD card, the first `video` starts a service (`windfall-amdgpu video`) that owns the card's video block until `./windfall-mac stop`.
- Pictures go through shared memory and the host window, because programs reach only 32 MiB of the card's memory in a dock. The service copies each
  one to VRAM before it is encoded: HEVC ran at 16.8 fps when the encoder read them from the Mac's memory.
- With an Nvidia card, `start` has the service already. All 600 pictures of both 4K clips came out of the RTX 3080 Ti and the RTX 4080 SUPER as software decodes them.
  HandBrakeCLI runs on the RTX 4080 SUPER (H.264 to HEVC, both on the card). HandBrake's app is untested on an Nvidia card.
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
- macOS gives no address to a window into the card's memory over 1 GiB, and the RTX 5090 Laptop GPU in an ASUS XG Mobile asks for 32 GiB
  (issue 498). `start` then has the driver ask for 256 MiB instead ([large_window.hpp](dext/large_window.hpp)). This is untested: it follows
  Apple's published source, and no such card has run with it yet.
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

## 3D

Not on an RX 580 or 460: there the renderer needs a recording of the card from Linux.

`package.sh --3d` also builds the renderer that draws apps' 3D on the card. Tested on an RX 9070 XT and a PRO W7700 with our own programs,
Godot (Metal) and vkQuake (Vulkan, through MoltenVK), on an RX 6700 XT with our own programs and Godot in a window, and on an RTX 3060 with all of them in a window. With `vid_vsync 2`, vkQuake runs at an even 60 fps at 1280x720, also full screen on the
card's own monitor. Without vsync it's slower than on the M4: it mostly waits for macOS to give back an image to draw into.

On an RX 7700 XT, Minecraft 26.2 runs through MoltenVK. Godot 4.8 starts, but can't create its pipelines (`Shader was generated for a newer Apple GPU`).

- `WINDFALL_DEFAULT_DEVICE=1 ./windfall-mac draw ./windfall-3d-test` draws off screen and checks the pixels.
- `WINDFALL_DEFAULT_DEVICE=1 ./windfall-mac draw ./windfall-3d-window` draws in a window. macOS puts the screen together on
  the Mac's own GPU, so each frame goes from the card to the Mac, and back if the window is on the card's monitor.
- `WINDFALL_DEFAULT_DEVICE=1 ./windfall-mac draw ./windfall-3d-layers --out card.ppm` has Core Animation, which also draws the macOS
  desktop, draw windows, shadows and text on the card, off screen. Without `draw` it runs on the Mac's own GPU; `--compare` tells the two pictures apart.
- `draw --direct` skips that for a program that fills the card's monitor at exactly its resolution (`--full --screen card`),
  while `windfall-amdgpu desktop` (Nvidia: `windfall-mac desktop`) runs. macOS doesn't draw the pointer, menus or alerts over it.

Java programs need `WINDFALL_KEEP_SIGNAL_HANDLERS=1` before `draw`, because Java handles faults in its compiled code itself. Minecraft ran with it and `WINDFALL_DEFAULT_DEVICE=1` in a
wrapper for Java in Prism Launcher, and the game arguments `--graphicsBackend vulkan`. `Using graphics device:` in `logs/latest.log` names the GPU that it took.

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

On an RTX 3060, the CPU reaches only 204 MiB of its memory in the dock, and writes there at 0.66 GB/s, so what the CPU writes goes
through the Mac's memory, and what each draw reads stays on the card. The driver's half of each draw runs in a CPU thread
of its own, which is the limit in Godot's scenes with many draws; `WINDFALL_APP_THREADS=0` turns that thread off (Godot: 81 fps).

`WINDFALL_APP_TIMES=5` makes the renderer write to `/tmp/windfall-3d.log`, every 5 seconds, how long the card took for each kind of
pass, and how much went over the dock for it. It also says why a command buffer's results went back to the app at once, not in the background.

On Nvidia cards, a finished picture goes back to the Mac on a copy engine of its own, while the card draws the next
one (windfall #317). It needs a driver extension of the same version or newer; with an older one, and when `windfall-mac start` finds no such engine
that works, the copy takes its turn with the drawing, as before. `WINDFALL_COPY_CHANNEL=0` before the program chooses that way,
to compare. On an RTX A2000, vkQuake runs at 183 fps in a 1920x1080 window with it and at 162 without it. On an RTX PRO 6000 Blackwell,
1920x1080 pictures that are drawn off screen come back at 405 a second instead of 342. Other cards are untested.

## Files

- [accel.hpp](accel.hpp): the ring, the fences and the allocator, as in `kernel/windfall_accel.cpp`, without DriverKit. For an Nvidia card, its channels.
  [test.sh](test.sh) runs it against a made-up card on any computer.
- [dext/](dext/): the driver around it: BARs, host window, bus mastering (off until `gfx-init` hands over the ring; an Nvidia card
  has it from the start, because its firmware works from the host window).
- [dext/large_window.hpp](dext/large_window.hpp): makes a window into the card's memory small enough for macOS. test.sh runs it, too.
- [keeper.cpp](keeper.cpp): the background program, with what it does and when in [keeper.hpp](keeper.hpp). [test_keeper.sh](test_keeper.sh) runs it
  with `windfall-mac` on a Mac without a card.
- [card.sh](card.sh): which renderer draws on the card, and its settings, for `windfall-mac draw` and `../mac-desktop/desktop.sh`.
- [app/](app/): `Windfall.app`, which macOS wants around a driver extension, with [the icon in the menu bar](app/menu.mm). [The Raspberry Pi 5 package](../../package/README.md#the-icon-in-the-menu-bar) has it too.
- [sign.sh](sign.sh): signs it with your own account. [test_sign.sh](test_sign.sh) runs it with a made-up certificate, and [sign_ci.sh](sign_ci.sh) runs it on GitHub.

- [stand_in/](stand_in/): the driver with memory in place of the card, for a virtual Mac. [try.sh](stand_in/try.sh) checks there which programs list it. [menu.sh](stand_in/menu.sh) clicks through the icon's menu there. [helper.sh](stand_in/helper.sh) checks there that programs reach the driver through the app when macOS refuses them.

The way the extension is built, signed and installed follows tinygrad's TinyGPU (MIT).

# The Raspberry Pi 5 package

`windfall` installs, updates and removes Windfall on a Pi that runs Pectin or Malum. The [README](../README.md#install)
has the commands.

## How it works

macOS on the Pi loads no kexts at run time and runs system plug-ins only when the kernel's trust
cache lists them. The host therefore leaves an empty 64 KiB slot and 32 spare trust cache entries in its
`kernel_2712.img`. The installer links the driver to that kernel's own functions, writes it into the slot, and gives the
spare entries to Windfall's two Metal bundles and its sound plug-in.
[include/addon_slot.h](../include/addon_slot.h) is the whole interface, and nothing in it is about Windfall.

Uninstalling gives back the host's `kernel_2712.img` byte for byte. Windfall hasn't been tried on a Pi with Malum yet:
Malum's slot has only been tested there with a small test driver.

The desktop needs a host that shares its display through the slot: Pectin since `72c8b22`, Malum since `d4f64e3`. Without
that, `windfall mirror` doesn't work, and a desktop drawn by the card is slow.

Navi cards (the RX 6700 XT, the PRO W7700 and the RX 9070 XT) have a PCIe switch on their board. The kernel module numbers its buses,
enlarges the card's VRAM window to 1 GiB and publishes the card; `windfall start` then posts it and loads its firmware.
Such a card drives one display: an HDMI port, or a DisplayPort monitor or passive HDMI adapter.

## The icon in the menu bar

`/Applications/Windfall.app` is [the same app as on an Apple silicon Mac](../hosts/mac/README.md#the-icon-in-the-menu-bar), built to only show the card (`WINDFALL_KERNEL`): here the kernel has the driver and
starts the card at boot, so there is nothing to connect. The menu has Windfall's version, the card, its load and its temperature, read every two seconds while the menu is open.

- `/Library/LaunchAgents/org.windfall.menu.plist` opens it at login. To keep it closed, turn Windfall off in System Settings > General > Login Items & Extensions.
  Quit closes it until the next login, and the card runs on.
- Only root may read an AMD card's registers, so launchd's `org.windfall.load` runs `windfall-amdgpu load` whenever the app connects to `/var/run/windfall-load.sock`. Nothing runs in between.
  An Nvidia card's job passes its readings on by itself (`windfall-nvidia load`).
- Another host whose kernel has the driver, such as the Ampere Altra, can use the same parts: build the app with `hosts/mac/app/build.sh APP VERSION BUILD -DWINDFALL_KERNEL` and sign it with
  `codesign -s -`, install [org.windfall.menu.plist](org.windfall.menu.plist) and [org.windfall.load.plist](org.windfall.load.plist), and have `windfall-amdgpu` and `windfall-nvidia` in `/usr/local/windfall` (links will do).

## Nvidia cards

An RTX A2000 12GB (2026-12-28), an RTX A4000 and an RTX 3080 Ti (2026-12-29) and an RTX 3060 (2026-12-30) give the Pi Metal compute. Other cards with a GA102 to GA107 chip, such as
the RTX 30 series, should too, but haven't been tried on a Pi. The Pi's own GPU keeps drawing the desktop, on the Pi's own HDMI port.
`sudo windfall nvidia start --monitor any` shows the desktop on the card's own ports too (2026-12-28, an HDMI monitor on the A2000's
Mini DisplayPort, 1920x1080), with sound. The card can also draw [apps that you name](#apps-drawn-by-the-card) and the desktop
(`sudo windfall desktop on`), and [encode and decode video](#video-encoding-and-decoding). `sudo windfall nvidia stop`, then
`sudo windfall nvidia video-test [STREAM.h264|STREAM.hevc ...]` tests the video engines alone. `mirror` is for AMD cards.

- The kernel module gives the card a VRAM window of up to 1 GiB, and sets 128 to 256 MiB of the Pi's RAM aside for it at boot.
  If the card has no Metal device, `ioreg -rk WindfallState` shows what the module made of it.
- launchd's `org.windfall.nvidia` starts the card at boot. The first time it downloads the card's firmware (61 MiB) and tries
  again until there is internet. It logs to `/var/log/windfall.log`.
- `sudo windfall nvidia stop` and `start` stop and start the card. `start --clocks max` keeps its clocks high, also after
  restarts; a plain `start` goes back.
- `sudo windfall nvidia start --monitor any` also shows the desktop on the first monitor on the card's HDMI or DisplayPort (`hdmi` or
  `dp`: only there). The card copies each picture out of the Pi's RAM. Without a monitor on the Pi, the desktop takes the size of the
  card's, up to 2560x1440 unless `--mode 3840x2160` asks for more: 4K takes about 40 ms a picture over the Pi's one PCIe lane.
- `sudo windfall nvidia compute` is the card's own test, with the job stopped.
- If the log says "NOT stopped cleanly", or `windfall-nvidia` was killed, cut the card's power before the next start: nothing
  on the Pi can reset it.
- Without Homebrew's `rust`, `bindgen` and `cbindgen` on the Mac that builds the package, Metal leaves the card alone. The
  renderer for apps also needs `libclc`, `spirv-llvm-translator`, `spirv-tools`, `bison` and `flex`.
- The Pi's PCIe doesn't snoop the CPU's caches, so host memory isn't coherent for the renderer (`radeonsi/mesa-snoop.patch`).

## The mirror

`mirror on` adds a job that runs as root from the start of macOS, so the card's monitors also show the login window. Its log
is `/var/log/windfall.log`. Until January 2027 it was a login item, for which your account could run `windfall-amdgpu` as root
without a password: an update changes the item into the job but leaves that right, and `mirror off` takes it back. The
mirror needs a host that shares its display through the slot (the four `scanout` functions).

Keep the mirror on when the card draws the desktop. The mirror also sends the card's picture to the Pi's screen, and
without it the CPU copies every frame: window drags on an RX 460 run at 52-60 fps with the mirror and about 18 fps
without.

With several monitors on an AMD card, each one gets a display of its own if Pectin has them, or else the first one gets the picture. `sudo windfall mirror on 2 1920x1080@60` picks
connector 2 and its mode, also after restarts, and `sudo windfall mirror on` goes back.

[amdgpu/README.md](../amdgpu/README.md#extending-the-desktop) has more on the mirror.

## Video encoding and decoding

The RX 580, the Radeon Pro W5500, the PRO W7700, the RX 9070 XT, the RTX 3060, the RTX A2000, the RTX A4000 and the RTX 3080 Ti encode and decode H.264 and HEVC (4:2:0, up to 4096 and 8192 pixels wide; 8 bits, and HEVC with 10 bits to
decode). The RX 580 encodes up to 4096x2304 and decodes up to 4096x4096. `windfall video` runs a program in which macOS's VideoToolbox finds the card, here Homebrew's ffmpeg:

```sh
windfall video ffmpeg -i in.mp4 -c:v h264_videotoolbox -b:v 8M -c:a copy out.mp4
windfall video ffmpeg -i in.mp4 -c:v hevc_videotoolbox -q:v 60 -tag:v hvc1 -c:a copy out.mp4
windfall video ffmpeg -hwaccel videotoolbox -i in.mp4 -c:v hevc_videotoolbox -b:v 8M -tag:v hvc1 -c:a copy out.mp4
```

The first two decode on the CPU, the last one on the card too. Interlaced H.264 stays with macOS's own decoder.

Under `windfall video`, programs that ask VideoToolbox for OpenGL-compatible pictures, as ffmpeg does, get ordinary ones. For the
others VideoToolbox copies every picture once more, which takes 70 ms at 1080p on the Pi.

ffmpeg asks for a key frame every 12 pictures; `-g 240` spends those bits on quality instead.

- `windfall-amdgpu video` (launchd's `org.windfall.video`) owns the card's video block, shares it between programs and turns it off when
  no one has used it for 5 seconds. It logs to `/var/log/windfall.log`.
- `WindfallVideo.dylib` gives VideoToolbox the encoder and the decoder. macOS loads such plug-ins only from Apple, so `windfall video` puts
  it into the program with `DYLD_INSERT_LIBRARIES`. `WINDFALL_VIDEO_LOG=1` shows what the program asks for.

HandBrake works too, with its VideoToolbox encoders: `windfall video HandBrakeCLI -i in.mp4 -o out.mp4 -e vt_h265 -b 8000`.

OBS records with it too. macOS names the encoders "Dynamically Registered avc1 Video Encoder" (H.264) and "... hvc1 ..."
(HEVC); pick one in OBS's advanced output settings:

```sh
windfall video /Applications/OBS.app/Contents/MacOS/OBS
```

On the Pi 5, set OBS to its Metal renderer first (`Renderer=Metal` under `[Video]` in `~/Library/Application
Support/obs-studio/global.ini`): with OpenGL, which macOS draws in software there, OBS writes no recording.

On the Ampere Altra with an RX 9070 XT, OBS records with either renderer. 1080p encodes at about 115 fps there, 4K at 47 (HEVC) and
61 (H.264).

Without `windfall video`, programs keep macOS's own encoders and decoders.

## Sound

On a Navi card, or an Nvidia card that shows the desktop on its own port (heard on an RTX 3060, an RTX A2000, an RTX A4000 and an RTX 3080 Ti), a monitor that
lists sound in its EDID shows up as a sound output while it is connected: stereo at 48 kHz, over HDMI, DisplayPort or a
passive adapter. Two parts do that, and both start by themselves:

- `/Library/Audio/Plug-Ins/HAL/WindfallSound.driver`, a Core Audio plug-in, hands the samples over
- `windfall-amdgpu audio` (launchd's `org.windfall.audio`) has the card's HD Audio controller, and logs to
  `/var/log/windfall.log`

The card sends silence between sounds: a monitor can stay mute for a moment when sound starts, and would swallow short ones.

The RX 6700 XT sends sound over HDMI only in modes above 165 MHz (not at 1920x1080 and 60 Hz), and Polaris cards send
none.

## The desktop drawn by the card

It is drawn by radeonsi (tested on the RX 460, RX 580, RX 6700 XT and PRO W7700). A Polaris card needs `card.rec`, a
[recording](../amdgpu/README.md#card-recording) of the same card model; a Navi card needs none. An Nvidia card needs none either: Mesa's Zink and
NVK draw there, and `windfall nvidia stop` refuses while the desktop is on. The desktop is then only on the card's own monitor (`windfall nvidia start --monitor any`): the Pi's
screen keeps its last picture. Without a monitor on the card at the start, the Pi's GPU goes on drawing. `pipelines.bin` is optional:
it lists the shaders to build at boot, as an earlier run logged them, and without it the first session stutters. Before the restart, let `/var/log/windfall-desktop.log` reach "warmed" (no
such line without `pipelines.bin`).

## Apps drawn by the card

The Pi's own GPU draws apps' Metal graphics unless you name them. Maps works this way on the PRO W7700, and Maps,
Safari with WebGL and Chess on the RX 7600. Apps that draw with OpenGL work
there too, but slowly: UZDoom's OpenGL mode runs at 15 to 17 fps.

```sh
sudo windfall apps Maps Safari        # one or several names, or all
sudo windfall apps off
```

Each command replaces the whole list. Limits in Safari on the Pi 5: a page that copies a WebGL canvas into a 2D canvas in every frame
runs at about 25 fps, and a WebGL canvas of 16384x16384 doesn't fit into the 2 GB of the card's memory that an app gets.

It takes effect when an app is next opened, with the desktop drawn by either GPU. Names are those of the programs, as Activity
Monitor shows them. `Safari` stands for `com.apple.WebKit.GPU`, the process that draws its pages and WebGL. It does so for
other apps with web pages too. It needs a host that asks the add-on for apps too (`addon_app_device` in
[include/addon_slot.h](../include/addon_slot.h)); with an older one nothing changes. A program named here sees the card
once, as the device that draws. With `all`, or without its name, it also sees Windfall's compute-only device, unless its
bundle says that it is a game: games that went looking for the fastest card picked that one and failed. Another app that
does so has to be named, or started with `WINDFALL_SYSTEM=0`. `WINDFALL_SYSTEM=1` shows the device to any program.

Each app gets a renderer of its own, which logs to `/var/log/windfall.log` ("app 123: ready on ..."). It has up to 2 GiB of
VRAM, up to 256 MiB more of the VRAM that the CPU reaches (80 MiB on Polaris), and up to 16 MiB of the Pi's RAM. An app for
which there isn't enough left is drawn by the Pi's GPU: beside the desktop's 160 MiB (96 on Polaris) of what the CPU
reaches, there is room for about two apps on a Navi card and one on a Polaris card with a 256 MiB window. So name the ones
that need it rather than all.

## Switching the desktop off and on

To let the Pi's own GPU (V3D) draw the desktop and keep the card for Metal compute:

```sh
sudo windfall desktop off
sudo reboot
```

To let the card draw it again, with the recording and pipelines already installed:

```sh
sudo windfall desktop on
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

## Starting the Pi with the card powered off

Windfall can stay installed, with its desktop on or off:

- **Desktop on:** WindowServer waits up to 45 seconds for the renderer, then uses the Pi's GPU. Expect the login screen
  that much later. The switch stays on, and the renderer keeps retrying in the background and logging to
  `/var/log/windfall-desktop.log`. If the card will stay off, run `sudo windfall desktop off` to end both.
- **Desktop off:** the Pi's GPU draws the desktop without that wait.
- **Either way:** Metal compute on the card isn't available, and its HDMI shows nothing.

The card is only looked for while macOS starts, so after powering it on, restart the Pi. With the desktop on, the card
then draws it again. Shut the Pi down before cutting the card's power: Windfall can't handle a card that disappears
while macOS runs. Some eGPU docks power on together with the Pi; to keep the card off, cut the dock's own power.

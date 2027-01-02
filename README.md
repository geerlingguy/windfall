# Windfall

[![CI](https://github.com/geerlingguy/windfall/actions/workflows/ci.yml/badge.svg)](https://github.com/geerlingguy/windfall/actions/workflows/ci.yml)

A modern Metal AMD/Nvidia driver for macOS on Arm.

<p align="center">
  <img src="docs/images/amd-gpu-raspberry-pi.jpg" alt="A Raspberry Pi 5 next to a Sapphire AMD Radeon graphics card" width="600">
</p>

## Compatibility

| | RX 460 | RX 580 | Radeon Pro W5500 | RX 6700 XT | PRO W7700 | RX 7700 XT | RX 7600 | RX 9070 XT | RTX 3060 | RTX A2000 | RTX A4000 | RTX 3080 Ti | RTX 4080 SUPER | RTX 5070 | RTX PRO 6000 Blackwell |
|---|:---:|:---:|:---:|:---:|:---:|:---:|:---:|:---:|:---:|:---:|:---:|:---:|:---:|:---:|:---:|
| Raspberry Pi 5 | ✅ | ✅ | ✅ | ✅ | ✅ | ➖ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | Untested | Untested | Untested |
| Ampere Altra | ✅ | ✅ | ✅ | ✅ | ✅ | Untested | Untested | ✅ | ✅ | ✅ | ✅ | Untested | Untested | Untested | ✅ |
| Apple silicon Mac | ✅ | ✅ | ➖ | ✅ | ✅ | ✅ | Untested | ✅ | ✅ | ✅ | Untested | ✅ | ✅ | ✅ | ✅ |

All cards, tested or not: [AMD](amdgpu/README.md#compatibility), [Nvidia](nvidia/README.md#compatibility). Yours isn't supported? [Add a GPU](docs/porting.md).

## Supported features

<table>
  <thead>
    <tr>
      <th></th>
      <th>RX 460</th>
      <th>RX 580</th>
      <th>Radeon Pro W5500</th>
      <th>RX 6700 XT</th>
      <th>PRO W7700</th>
      <th>RX 7700 XT <sup>12</sup></th>
      <th>RX 7600</th>
      <th>RX 9070 XT</th>
      <th>RTX 3060</th>
      <th>RTX A2000</th>
      <th>RTX A4000</th>
      <th>RTX 3080 Ti</th>
      <th>RTX 4080 SUPER</th>
      <th>RTX 5070 <sup>13</sup></th>
      <th>RTX PRO 6000 Blackwell</th>
    </tr>
  </thead>
  <tbody>
    <tr>
      <th colspan="16" align="left">Displays</th>
    </tr>
    <tr align="center">
      <td align="left">HDMI</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅ <sup>1</sup></td>
      <td>✅</td>
      <td>✅ <sup>1</sup></td>
      <td>➖</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅ <sup>1</sup></td>
      <td>✅ <sup>1</sup></td>
      <td>✅</td>
      <td>✅</td>
      <td>Untested</td>
      <td>✅ <sup>1</sup></td>
    </tr>
    <tr align="center">
      <td align="left">DisplayPort</td>
      <td>Untested</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>Untested</td>
      <td>✅</td>
    </tr>
    <tr align="center">
      <td align="left">DVI</td>
      <td>Untested</td>
      <td>Untested</td>
      <td></td>
      <td></td>
      <td></td>
      <td></td>
      <td></td>
      <td></td>
      <td></td>
      <td></td>
      <td></td>
      <td></td>
      <td></td>
      <td></td>
      <td></td>
    </tr>
    <tr align="center">
      <td align="left">Changing resolution in macOS</td>
      <td>Untested</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>✅</td>
    </tr>
    <tr align="center">
      <td align="left">Multi-display <sup>2</sup></td>
      <td>Untested</td>
      <td>✅</td>
      <td>✅</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>✅</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>✅</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>➖</td>
    </tr>
    <tr align="center">
      <td align="left">Mirroring <sup>3</sup></td>
      <td>Untested</td>
      <td>✅</td>
      <td>✅</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>✅</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>➖</td>
    </tr>
    <tr align="center">
      <td align="left">Sound over HDMI and DisplayPort <sup>4</sup></td>
      <td>➖</td>
      <td>➖</td>
      <td>✅</td>
      <td>Untested</td>
      <td>✅</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>Untested</td>
      <td>✅</td>
    </tr>
    <tr>
      <th colspan="16" align="left">Graphics and compute</th>
    </tr>
    <tr align="center">
      <td align="left">Desktop drawn by the card</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>Untested</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>✅</td>
    </tr>
    <tr align="center">
      <td align="left">Metal compute</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
    </tr>
    <tr align="center">
      <td align="left">Metal textures</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>Untested</td>
      <td>✅</td>
    </tr>
    <tr align="center">
      <td align="left">Metal graphics in apps <sup>5</sup></td>
      <td>Untested</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>Untested</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>Untested</td>
      <td>✅</td>
    </tr>
    <tr align="center">
      <td align="left">Metal ray tracing in apps <sup>6</sup></td>
      <td>Untested</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>Untested</td>
    </tr>
    <tr align="center">
      <td align="left">Metal ray tracing on the card's ray tracing hardware <sup>7</sup></td>
      <td></td>
      <td></td>
      <td></td>
      <td>➖</td>
      <td>➖</td>
      <td>➖</td>
      <td>➖</td>
      <td>✅</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>✅</td>
      <td>✅</td>
      <td>Untested</td>
      <td>✅</td>
    </tr>
    <tr align="center">
      <td align="left">Metal mesh shaders in apps</td>
      <td></td>
      <td></td>
      <td></td>
      <td>Untested</td>
      <td>✅</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>Untested</td>
    </tr>
    <tr align="center">
      <td align="left">Blender's Cycles <sup>8</sup></td>
      <td>Untested</td>
      <td>✅</td>
      <td>✅</td>
      <td>Untested</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>Untested</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>Untested</td>
      <td>✅</td>
    </tr>
    <tr align="center">
      <td align="left">WebGL in Safari <sup>9</sup></td>
      <td>Untested</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>Untested</td>
    </tr>
    <tr>
      <th colspan="16" align="left">Video</th>
    </tr>
    <tr align="center">
      <td align="left">Hardware video encoder <sup>10</sup></td>
      <td>Untested</td>
      <td>✅</td>
      <td>✅</td>
      <td>➖</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>Untested</td>
      <td>✅</td>
    </tr>
    <tr align="center">
      <td align="left">Hardware video decoder <sup>10</sup></td>
      <td>Untested</td>
      <td>✅</td>
      <td>✅</td>
      <td>➖</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>Untested</td>
      <td>✅</td>
    </tr>
    <tr>
      <th colspan="16" align="left">Power</th>
    </tr>
    <tr align="center">
      <td align="left">Clock, power and fan control</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅ <sup>11</sup></td>
      <td>✅</td>
      <td>✅</td>
      <td>Untested</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>Untested</td>
      <td>✅</td>
    </tr>
  </tbody>
</table>

✅ works, ➖ not working yet. An empty cell means the card doesn't have it.

<details>
<summary>View Footnotes</summary>

<sup>1</sup> The card has only DisplayPort connectors. An HDMI monitor needs a passive adapter.<br>
<sup>2</sup> A desktop of its own on every port, arranged in System Settings. Up to six displays on the Raspberry Pi 5: four on the card and two on the Pi's own ports. Tested with four at once. On the Ampere Altra, two at once ran on the Radeon Pro W5500 and the RX 9070 XT. Details for [AMD](amdgpu/README.md#several-monitors-at-once) and [Nvidia](nvidia/README.md#several-monitors-at-once).<br>
<sup>3</sup> On the Raspberry Pi 5, and with HDMI and DisplayPort at 1920x1080 on the Ampere Altra.<br>
<sup>4</sup> On the Raspberry Pi 5, and on the Ampere Altra with the RTX A2000, RTX A4000 and RTX PRO 6000 ([details](package/README.md#sound)). On an M4 Mac mini with the RTX 4080 SUPER, over DisplayPort ([details](hosts/mac/README.md#sound)).<br>
<sup>5</sup> On the Ampere Altra. On the Raspberry Pi 5, the card draws only the apps that you name with [`windfall apps`](package/README.md#apps-drawn-by-the-card).<br>
<sup>6</sup> Intersectors and ray queries over triangles, bounding boxes and instances, computed in the shader. Not supported: motion and curves.<br>
<sup>7</sup> In compute kernels, such as those of Blender's Cycles. Curves and motion work, ray queries don't ([details](metal/README.md#ray-tracing)).<br>
<sup>8</sup> Blender 4.2, with the settings and the changed kernel source that [`blender-bench.sh`](docs/charts/blender-bench.sh) applies. Blender's own window works on the RX 9070 XT and the RTX A4000, EEVEE on the RTX A4000.<br>
<sup>9</sup> On the Ampere Altra, and with the RX 7600 on the Raspberry Pi 5 after [`windfall apps Safari`](package/README.md#apps-drawn-by-the-card).<br>
<sup>10</sup> H.264 and HEVC, in programs started with [`windfall video`](package/README.md#video-encoding-and-decoding), or [`windfall-mac video`](hosts/mac/README.md#video-encoding-and-decoding) on a Mac.<br>
<sup>11</sup> Windfall raises the lowest engine voltage to 750 mV, which one card needs ([details](amdgpu/README.md#navi-14-radeon-pro-w5500)).<br>
<sup>12</sup> Tested only on an M5 MacBook Air, where HDMI gave no picture.<br>
<sup>13</sup> Tested only on an M4 Pro Mac mini, with Metal compute.

</details>

### Apple silicon Macs

macOS has no AMD or Nvidia driver on Apple silicon. With the card in a Thunderbolt or USB4 dock, Windfall's [driver extension](hosts/mac) gives the Mac Metal compute on it ([how to install it](#apple-silicon-mac-thunderbolt-or-usb4-dock)). Tested on an M4 Mac mini, the RX 7700 XT on an M5 MacBook Air and the RTX 5070 on an M4 Pro Mac mini.

| | RX 460 | RX 580 | RX 6700 XT | PRO W7700 | RX 7700 XT | RX 9070 XT | RTX 3060 | RTX A2000 | RTX 3080 Ti | RTX 4080 SUPER | RTX 5070 | RTX PRO 6000 Blackwell |
|---|:---:|:---:|:---:|:---:|:---:|:---:|:---:|:---:|:---:|:---:|:---:|:---:|
| Metal compute | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| llama.cpp <sup>1</sup> | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | Untested | ✅ |
| Geekbench 7 <sup>1</sup> | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | Untested | ✅ |
| Multi-GPU acceleration <sup>2</sup> | Untested | Untested | Untested | Untested | ✅ | ✅ | Untested | ✅ | Untested | Untested | Untested | Untested |
| 3D apps <sup>3</sup> | ➖ | ➖ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | Untested | ✅ |
| Hardware video encoding and decoding <sup>4</sup> | ➖ | ➖ | ➖ | ✅ | ✅ | ✅ | Untested | Untested | ✅ | ✅ | Untested | Untested |
| Blender's Cycles | Untested | Untested | Untested | ✅ | ✅ | ✅ | Untested | Untested | ✅ | ✅ | Untested | ✅ |
| Listed as a GPU in apps <sup>5</sup> | Untested | Untested | Untested | Untested | Untested | Untested | Untested | ✅ | Untested | Untested | Untested | Untested |
| Mac GPU display on eGPU port | Untested | Untested | Untested | ✅ | ➖ | ✅ | ✅ | ✅ | ✅ | ✅ | Untested | ✅ |
| Desktop drawn by the card <sup>6</sup> | ➖ | ➖ | ➖ | ➖ | ➖ | ➖ | Trial | Trial | Untested | Untested | Untested | Trial |
| eGPU hotplug | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | Untested | Untested | Untested | ✅ |
| Sleep <sup>7</sup> | Untested | Untested | Untested | Untested | Untested | Untested | Untested | ➖ | Untested | Untested | Untested | Untested |
| Works with SIP on <sup>8</sup> | Untested | Untested | Untested | Untested | Untested | Untested | Untested | Untested | Untested | Untested | Untested | ✅ |

✅ works, ➖ not working yet.

<details>
<summary>View Footnotes</summary>

<sup>1</sup> Started with `windfall-mac run`.<br>
<sup>2</sup> llama.cpp on the card and the Mac's own GPU together ([details](metal/llama.cpp#multi-gpu-acceleration)).<br>
<sup>3</sup> One at a time, started with `windfall-mac draw`. Tested with vkQuake and Godot, on the RX 6700 XT only with Godot. The RX 7700 XT runs [Minecraft](hosts/mac/README.md#3d), but not Godot yet.<br>
<sup>4</sup> H.264 and HEVC, in programs started with `windfall-mac video` ([details](hosts/mac#video-encoding-and-decoding)).<br>
<sup>5</sup> For compute only ([details](hosts/mac#the-card-in-the-list-of-every-app)).<br>
<sup>6</sup> [How to try it](hosts/mac-desktop).<br>
<sup>7</sup> The RTX A2000 comes back after a few seconds of sleep, but not after about 35 seconds or more. Windfall keeps the Mac awake while the card is started.<br>
<sup>8</sup> With a driver that you sign with your own paid Apple Developer account, and not for everything above ([how, and what works](hosts/mac#with-sip-on)). The released package needs SIP off.

</details>

## Install

### Apple silicon Mac (Thunderbolt or USB4 dock)

<p align="center">
  <img src="docs/images/mac-menu.png" alt="Windfall's open menu in the Mac's menu bar: the PRO W7700 is connected, with its load and temperature" width="360">
</p>

You need:

- An Apple silicon Mac with macOS 26 or later (tested on an M4 Mac mini, an M4 MacBook Air and an M5 MacBook Air with macOS 27.2.1)
- A card from [the Mac table](#apple-silicon-macs)
- A Thunderbolt or USB4 dock that passes PCIe through, such as the ADT-UT3G, with a power supply that is enough for the card

Apple hasn't signed the driver, so macOS loads it only with System Integrity Protection (SIP) off. That makes the whole Mac less secure. With a paid Apple Developer account you can [sign the driver yourself and leave SIP on](hosts/mac/README.md#with-sip-on).

#### 1. Turn SIP off

1. Shut the Mac down, then hold the power button until the startup options appear.
2. Open Options, then Utilities > Terminal.
3. Run `csrutil disable`, then restart.

#### 2. Install Windfall

Download the [latest release](https://github.com/geerlingguy/windfall/releases/latest) (or [build the package yourself](docs/building.md#mac-package)) and install it. Windfall keeps using this folder, so put it where it can stay:

```sh
cd ~
curl -LO https://github.com/geerlingguy/windfall/releases/latest/download/windfall-mac.tar.gz
tar xf windfall-mac.tar.gz
cd windfall-mac
./windfall-mac install
```

macOS asks you to allow the driver. Turn Windfall on in System Settings > General > Login Items & Extensions > Driver Extensions.

#### 3. Connect the card

Windfall's icon, a fan in a box, is now in the menu bar. It first asks if it should connect the card automatically. If you agree, it opens at login and connects the card whenever it's in the dock.

<p align="center">
  <img src="docs/images/mac-automatic.png" alt="Windfall asks: Connect the graphics card automatically?" width="300">
</p>

Switch the dock's power on and plug it into the Mac. If you chose to connect by hand, click the icon, then **Connect**.

- **Nvidia cards** download their firmware at the first start, so the Mac has to be online.
- **Some AMD cards** require a VBIOS to be manually selected. Windfall asks for it if so: [how to get the file](hosts/mac/README.md#save-the-cards-vbios).

The box in the menu bar is filled while the card is connected, and the menu shows how busy the card is and its temperature. Check that everything works:

```sh
./windfall-mac test
```

**Before you unplug the dock or switch it off, click Disconnect.** Programs that still use the card then can lose work. The Mac doesn't go to sleep by itself while the card is connected.

#### 4. Use the card

Apps don't see the card by themselves. Start them through `windfall-mac`, or let every app list it with `list on`. Run these in the `windfall-mac` folder:

| To | Run |
|:---|:---|
| Run a Metal compute program on the card, such as llama.cpp with [Windfall's patch](metal/llama.cpp) | `WINDFALL_DEFAULT_DEVICE=1 ./windfall-mac run llama-bench -m MODEL -ngl 99` |
| Have apps list the card however they are started, [for computing only](hosts/mac#the-card-in-the-list-of-every-app). It asks for your password | `./windfall-mac list on`, and `./windfall-mac list off` to end it |
| Let the card draw one program's 3D (not on an RX 460 or RX 580) | `WINDFALL_DEFAULT_DEVICE=1 ./windfall-mac draw PROGRAM` |
| Use a monitor on an Nvidia card as a second display | `./windfall-mac stop`, `./windfall-mac start --monitor any`, then `./windfall-mac desktop` |
| The same on a PRO W7700 or RX 9070 XT | [Two commands](hosts/mac/README.md#a-display-on-the-card) |
| Connect or disconnect the card in Terminal, for example over SSH | `./windfall-mac start`, `./windfall-mac stop` |
| See what is going on | `./windfall-mac status` |
| Update Windfall | Disconnect, run `install` from the new package, then restart the Mac. If you use `list on`, run it again |
| Remove Windfall | Disconnect, `./windfall-mac uninstall`, then `csrutil enable` the same way as in step 1 |

#### If it doesn't work

- **A warning triangle in the menu bar:** open the menu and click **What Went Wrong…**.
- **The menu says "No graphics card in the dock":** check the dock's power and cable, then that Windfall is turned on under Driver Extensions.
- **The card doesn't start on the second try, or doesn't come back after sleep:** switch the dock's power off and on.
- **"Restart the Mac to finish Windfall's update":** macOS still runs the driver from before the update.

[hosts/mac/README.md](hosts/mac/README.md) has the details.

### Raspberry Pi 5 (Pectin or Malum)

You need:

- A Polaris card, a Radeon Pro W5500, an RX 6700 XT, a PRO W7700, an RX 7600, an RX 9070 XT, an RTX 3060, an RTX A2000, an RTX A4000 or an RTX 3080 Ti ([Nvidia setup](package/README.md#nvidia-cards))
- macOS 27.2.1 (26B131) on a Pectin or Malum main branch from Dec 22, 2026 or later
- For the desktop, a monitor or HDMI dummy plug in the Pi's own HDMI port. With Pectin's main branch from Dec 24, 2026 or later the port can stay empty, and the desktop takes the resolution of the monitor on the card ([details](amdgpu/README.md#mirroring-the-pis-desktop))

Build the package on an Apple silicon Mac (Command Line Tools, and `brew install llvm lld meson ninja`; for an Nvidia card also `rust bindgen cbindgen`):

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

Windfall's icon, a fan in a box, is in the menu bar after the restart. The box is filled while the card runs, and the menu shows the card's name, how busy it is and its temperature.

| To | Run |
|:---|:---|
| See what is installed | `sudo windfall status` |
| Update Windfall | `install` from the new package, then restart |
| Put it back after a Pectin or Malum update | `sudo windfall install`, then restart |
| Show the desktop on the card's HDMI port | `sudo windfall mirror on` |
| Let the card draw the desktop (needs a [recording](amdgpu/README.md#card-recording); keep the mirror on) | `sudo windfall desktop card.rec pipelines.bin`, then restart |
| The same on a Radeon Pro W5500, RX 6700 XT, PRO W7700, RX 7600 or RX 9070 XT, which need no recording | `sudo windfall desktop on`, then restart |
| Let the card draw an app, such as Maps | `sudo windfall apps Maps`, then open it again |
| Encode video on an RX 580, Radeon Pro W5500, PRO W7700, RX 9070 XT, RTX 3060, RTX A2000, RTX A4000, RTX 3080 Ti or RTX PRO 6000 | `windfall video ffmpeg -i in.mp4 -c:v hevc_videotoolbox -b:v 8M out.mp4` |
| The same, decoding on the card too | `windfall video ffmpeg -hwaccel videotoolbox -i in.mp4 -c:v hevc_videotoolbox -b:v 8M out.mp4` |
| Go back to the Pi's GPU for the desktop | `sudo windfall desktop off`, then restart |
| Remove everything | `sudo windfall uninstall`, then restart |

If macOS doesn't start, add `windfall=0` to `cmdline.txt` on the BOOT volume from another computer. [package/README.md](package/README.md) has the details: how the package works, switching the desktop, and starting with the card powered off.

### Ampere Altra (Malum)

[macOS on Ampere](https://github.com/geerlingguy/macos-on-ampere) has Windfall built in. Its README has the steps, from installing macOS to the desktop on the card.

## Benchmarks

All results are in the [benchmark charts](https://windfall.jeffgeerling.com/), for every card and computer tested, next to each computer's built-in CPU or GPU.

| Benchmark | What it runs |
|:---|:---|
| Geekbench 7 | The Metal GPU test |
| Llama 3.2 3B and 1B | `llama-bench` with [Windfall's patch for llama.cpp](metal/llama.cpp), a 512-token prompt and 128 generated tokens, all on the card |
| Qwen4 35B and Qwen3-Next 80B | The same with larger models, which can also use the CPU or the Mac's own GPU |
| Blender | Cycles renders [our own scene](renderer/test/blender/scene.py) at 1920x1080 with 128 samples. A longer run renders 70 frames of a shot from ["Sprite Fright"](https://studio.blender.org/films/sprite-fright/) by the Blender Studio ([CC-BY 4.0](https://creativecommons.org/licenses/by/4.0/)) |
| Godot | The third-person shooter demo in a 1280x720 window |
| vkQuake | `timedemo demo1` at 1920x1080, full screen |
| Video | ffmpeg encodes and decodes 4K H.264 and HEVC |

The charts' README has [the commands and settings](docs/charts/README.md#settings), and [how to add a result](docs/charts/README.md#add-or-update-a-result). Logs of the Ampere Altra's runs are in macos-on-ampere's [BENCHMARKS.md](https://github.com/geerlingguy/macos-on-ampere/blob/master/docs/BENCHMARKS.md).

## Architecture

- **Desktop and apps:** Mesa draws their frames in a process of its own ([renderer/](renderer/)), with [radeonsi](radeonsi/) on AMD cards and [Zink and NVK](docs/nvidia-desktop.md) on Nvidia cards.
- **Metal compute:** a separate Metal device ([metal/](metal/)) compiles kernels with Mesa's shader compilers, ACO for AMD and NAK for Nvidia.
- **Kernel driver:** [kernel/](kernel/) owns the card's ring and memory. [hosts/](hosts/README.md) has what differs between the Pi and the Altra. On a stock Mac, a [driver extension](hosts/mac/README.md) takes its place.
- **Card setup:** [amdgpu/](amdgpu/README.md) starts an AMD card and handles firmware, power management and displays. [nvidia/](nvidia/README.md) does the same for Nvidia cards.

## Documentation

| | |
|:---|:---|
| [Apple silicon Mac](hosts/mac/README.md) | The menu bar icon, SIP, displays, video, 3D and sleep |
| [Raspberry Pi 5](package/README.md) | The package, the desktop and apps on the card, video and sound |
| [AMD cards](amdgpu/README.md), [Nvidia cards](nvidia/README.md) | All cards, the command-line tools, and notes on each chip |
| [Metal compute](metal/README.md) | What works, design and settings |
| [llama.cpp](metal/llama.cpp/README.md) | The patch, its settings, and running one model on two GPUs |
| [Building and testing](docs/building.md) | Every part, the simulators and CI |
| [Add a GPU](docs/porting.md) | How to get another card working |
| [Renderer](radeonsi/README.md), [Nvidia desktop](docs/nvidia-desktop.md), [GPU queues](docs/gpu-queues.md), [Mesa fixes](docs/mesa-fixes.md) | How the desktop and apps are drawn |

## Why "Windfall"

Windfall apples are apples that fell out of a tree. Since this driver might let people use their older, unused GPUs and Pis together to run cleanly on Apple's OS, I thought that was a fun name.

## License

The repository is GPL-3.0-or-later (`LICENSE`). Code that is linked into Apple's kernel or processes (the kernel module, the Metal bundle, the radeonsi winsys and the headers they share) is MIT (`LICENSE-MIT`), marked with SPDX lines.

See [ACKNOWLEDGMENTS.md](ACKNOWLEDGMENTS.md) for the projects Windfall learns from or downloads.

<a href="https://www.vecteezy.com/free-vector/equipment">Fan graphic by Vecteezy</a>

## Related projects

- **[Pectin](https://github.com/Cosmo/pectin)**: macOS on the Raspberry Pi 5, and where Windfall began
- **[Project Malum](https://github.com/Cam396/ProjectMalum)**: macOS 27 on the Raspberry Pi 5, and Pectin's sister project
- **[macOS on Ampere](https://github.com/geerlingguy/macos-on-ampere)**: macOS on the Ampere Altra, built on Project Malum
- **[NVGPUDirect](https://github.com/roman01la/nvgpu-apple-kext)**: Windows games and CUDA on an RTX 5070 in a USB4 dock, on Apple silicon Macs
- **[AMDRadeonRDNA4](https://github.com/RX4Darwin/AMDRadeonRDNA4)**: a macOS driver for RDNA4 cards on x86 Hackintoshes

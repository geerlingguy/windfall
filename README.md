# Windfall

[![CI](https://github.com/geerlingguy/windfall/actions/workflows/ci.yml/badge.svg)](https://github.com/geerlingguy/windfall/actions/workflows/ci.yml)

A modern Metal AMD/Nvidia driver for macOS on Arm.

<p align="center">
  <img src="docs/images/amd-gpu-raspberry-pi.jpg" alt="A Raspberry Pi 5 next to a Sapphire AMD Radeon graphics card" width="600">
</p>

## Compatibility

| | RX 460 | RX 580 | RX 6700 XT | PRO W7700 | RX 9070 XT | RTX 3060 | RTX A2000 | RTX A4000 | RTX 3080 Ti | RTX PRO 6000 Blackwell |
|---|:---:|:---:|:---:|:---:|:---:|:---:|:---:|:---:|:---:|:---:|
| Raspberry Pi 5 | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | Untested |
| Ampere Altra | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | Untested | ✅ |
| M4 Mac mini | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | Untested | Untested | ✅ |

All cards, tested or not: [AMD](amdgpu/README.md#compatibility), [Nvidia](nvidia/README.md#compatibility).

## Supported features

<table>
  <thead>
    <tr>
      <th></th>
      <th>RX 460</th>
      <th>RX 580</th>
      <th>RX 6700 XT</th>
      <th>PRO W7700</th>
      <th>RX 9070 XT</th>
      <th>RTX 3060</th>
      <th>RTX A2000</th>
      <th>RTX A4000</th>
      <th>RTX 3080 Ti</th>
      <th>RTX PRO 6000 Blackwell</th>
    </tr>
  </thead>
  <tbody>
    <tr>
      <th colspan="11" align="left">Displays</th>
    </tr>
    <tr align="center">
      <td align="left">HDMI</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅ <sup>1</sup></td>
      <td>✅</td>
      <td>✅</td>
      <td>✅ <sup>1</sup></td>
      <td>✅ <sup>1</sup></td>
      <td>✅</td>
      <td>✅ <sup>1</sup></td>
    </tr>
    <tr align="center">
      <td align="left">DisplayPort</td>
      <td>Untested</td>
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
    </tr>
    <tr align="center">
      <td align="left">Changing resolution in macOS</td>
      <td>➖</td>
      <td>➖</td>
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
      <td align="left">Multi-display <sup>7</sup></td>
      <td>➖</td>
      <td>➖</td>
      <td>➖</td>
      <td>➖</td>
      <td>➖</td>
      <td>✅</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>➖</td>
    </tr>
    <tr align="center">
      <td align="left">Mirroring <sup>2</sup></td>
      <td>Untested</td>
      <td>✅</td>
      <td>➖</td>
      <td>➖</td>
      <td>➖</td>
      <td>✅</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>Untested</td>
      <td>➖</td>
    </tr>
    <tr align="center">
      <td align="left">Sound over HDMI and DisplayPort <sup>6</sup></td>
      <td>➖</td>
      <td>➖</td>
      <td>Untested</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
    </tr>
    <tr>
      <th colspan="11" align="left">Graphics and compute</th>
    </tr>
    <tr align="center">
      <td align="left">Desktop drawn by the card</td>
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
    </tr>
    <tr align="center">
      <td align="left">Metal graphics in apps <sup>3</sup></td>
      <td>Untested</td>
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
      <td align="left">Metal ray tracing in apps <sup>4</sup></td>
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
    </tr>
    <tr align="center">
      <td align="left">Metal mesh shaders in apps</td>
      <td></td>
      <td></td>
      <td>Untested</td>
      <td>✅</td>
      <td>Untested</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>Untested</td>
    </tr>
    <tr>
      <th colspan="11" align="left">Video</th>
    </tr>
    <tr align="center">
      <td align="left">Hardware video encoder <sup>5</sup></td>
      <td>➖</td>
      <td>➖</td>
      <td>➖</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
    </tr>
    <tr align="center">
      <td align="left">Hardware video decoder <sup>5</sup></td>
      <td>➖</td>
      <td>➖</td>
      <td>➖</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
      <td>✅</td>
    </tr>
    <tr>
      <th colspan="11" align="left">Power</th>
    </tr>
    <tr align="center">
      <td align="left">Clock, power and fan control</td>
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
  </tbody>
</table>

✅ works, ➖ not working yet. An empty cell means the card doesn't have it.

1. <sub>The PRO W7700, the RTX A2000, the RTX A4000 and the RTX PRO 6000 have only DisplayPort connectors. An HDMI monitor needs a passive adapter.</sub>

2. <sub>On the Raspberry Pi 5, and with HDMI and DisplayPort at 1920x1080 on the Ampere Altra.</sub>

3. <sub>On the Ampere Altra. On the Raspberry Pi 5, the Pi's own GPU draws apps' Metal graphics, except in apps named with [`windfall apps`](package/README.md#apps-drawn-by-the-card) (tested with Maps on the PRO W7700 and with games on an RTX 3060, an RTX A2000, an RTX A4000 and an RTX 3080 Ti).</sub>

4. <sub>Intersectors and ray queries over triangles, bounding boxes and instances. The shader follows the ray itself, so it needs no ray tracing hardware and uses none. Not supported: motion and curves, and any ray tracing on Windfall's compute-only Metal device.</sub>

5. <sub>H.264 and HEVC, in programs started with [`windfall video`](package/README.md#video-encoding-and-decoding). The PRO W7700, the RTX 3060 and the RTX 3080 Ti on the Raspberry Pi 5, the RX 9070 XT and the RTX PRO 6000 on the Ampere Altra, the RTX A2000 and the RTX A4000 on both. The encoder is VCE on Polaris, VCN on newer AMD cards and NVENC on Nvidia. The decoder is UVD on Polaris, VCN on newer AMD cards and NVDEC on Nvidia.</sub>

6. <sub>On the Raspberry Pi 5. The RTX PRO 6000 on the Ampere Altra, over DisplayPort, and the RTX A2000 and the RTX A4000 on both.</sub>

7. <sub>A desktop of its own on every port. Up to six displays on the Raspberry Pi 5: four on the card and two on the Pi's own HDMI ports, all drawn by the card. Arrange or mirror them in System Settings, and plug them in and out while macOS runs. Needs a Pectin that has a display for each monitor ([details](nvidia/README.md)). Tested with four at once: three on the card, one of them at 144 Hz, and one on the Pi's own HDMI port.</sub>

## Benchmark results

The [benchmark charts](https://windfall.jeffgeerling.com/) compare all cards and computers, with each computer's built-in CPU or GPU as the baseline. To add a result, see [their README](docs/charts/README.md#add-or-update-a-result).

| Benchmark | Pi 5, RX 580 8 GB | Pi 5, RX 6700 XT 12 GB | Pi 5, PRO W7700 16 GB | Pi 5, RX 9070 XT 16 GB | Pi 5, RTX 3080 Ti 12 GB | Pi 5, RTX A4000 16 GB | Pi 5, RTX 3060 12 GB | Pi 5, RTX A2000 12 GB | Ampere Altra, RX 580 8 GB | Ampere Altra, RX 6700 XT 12 GB | Ampere Altra, PRO W7700 16 GB | Ampere Altra, RX 9070 XT 16 GB | Ampere Altra, RTX 3060 12 GB | Ampere Altra, RTX A4000 16 GB | Ampere Altra, RTX A2000 12 GB | Ampere Altra, RTX PRO 6000 Blackwell Max-Q 96 GB |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| Geekbench 7 Metal GPU | [25463](https://browser.geekbench.com/v7/gpu/536374) | [94220](https://browser.geekbench.com/v7/gpu/554843) | [93373](https://browser.geekbench.com/v7/gpu/540574) | [134044](https://browser.geekbench.com/v7/gpu/554714) | [123054](https://browser.geekbench.com/v7/gpu/558686) | [89329](https://browser.geekbench.com/v7/gpu/558220) | [68967](https://browser.geekbench.com/v7/gpu/559103) | [61830](https://browser.geekbench.com/v7/gpu/555409) | [49889](https://browser.geekbench.com/v7/gpu/558371) | [119074](https://browser.geekbench.com/v7/gpu/536071) | [117190](https://browser.geekbench.com/v7/gpu/537853) | [161493](https://browser.geekbench.com/v7/gpu/554977) | [79398](https://browser.geekbench.com/v7/gpu/554743) | [109244](https://browser.geekbench.com/v7/gpu/558872) | [70070](https://browser.geekbench.com/v7/gpu/558718) | [262208](https://browser.geekbench.com/v7/gpu/555798) |
| Llama 3.2 3B prompt processing (tokens/s) | 417.7 | 1132.4 | 2152.1 <sup>1</sup> | 2436.8 | 3934.5 | 2353.5 | 1709.0 | 1185.3 | 424.9 | 1179.5 | 1382.9 | 2598.0 | 1784 | 2480.5 | 1201.7 | 8081.6 |
| Llama 3.2 3B token generation (tokens/s) | 59.0 | 110.6 | 124.0 <sup>1</sup> | 159.2 | 185.0 | 124.0 | 112.2 | 89.1 | 63.9 | 123.8 | 128.9 | 190.4 | 114.8 | 138.2 | 95.7 | 345.8 |
| vkQuake at 1920x1080, full screen (fps) | Untested | Untested | Untested | Untested | 92 <sup>3</sup> | 87 <sup>3</sup> | 82 <sup>3</sup> | 72 <sup>3</sup> | 118 | Untested | Untested | Untested | Untested | 119 | 117 | 119 |
| Godot's third-person shooter demo, 1280x720 window (fps) | Untested | Untested | Untested | Untested | 9 <sup>2</sup> | 9 <sup>2</sup> | 10 <sup>2</sup> | 9 <sup>2</sup> | 15 | Untested | Untested | Untested | Untested | 16 | 15 | 16 |
| Desktop frames while a window moves (capped at 60 fps) | About 60 | About 60 | About 60 | Untested | Untested | Untested | Untested | About 47 | 57-58 | 57-59 | 56-59 | 57-58 | 57 | 57-58 | 57 | 57-59 |

1. <sub>With newer Windfall and its kernel for RDNA3's matrix instructions. The same card's run on the Ampere Altra is older.</sub>

2. <sub>With MetalFX, the demo's default, and the desktop drawn by the card. With FSR 2, 11 on the RTX A2000 and 12 on the RTX 3060, the RTX A4000 and the RTX 3080 Ti. The Pi's CPU is the limit.</sub>

3. <sub>With the desktop drawn by the card. Each is the middle of six runs. The RTX A2000 reaches 24.8 with the desktop drawn by the Pi's GPU, which gets each picture through the CPU.</sub>

- **Llama:** `llama-bench` with Llama 3.2 3B Instruct Q4_K_M, a 512-token prompt and 128 generated tokens, all layers on the card, with [Windfall's patch and GCN prompt kernel](metal/llama.cpp) (`GGML_METAL_MUL_MM_GCN=2` on the RX 6700 XT, `GGML_METAL_MUL_MM_GCN=1` on the RX 9070 XT in the Pi 5, `GGML_METAL_MUL_MM_WMMA=1` on the PRO W7700 in the Pi 5 and the M4 Mac mini, `GGML_METAL_NVIDIA=1` on the RTX A2000, RTX A4000, RTX 3080 Ti and RTX 3060, and with `GGML_METAL_MUL_MM_GCN=1`, `GGML_METAL_CHUNK=44` and `GGML_METAL_ADD_NORM=1` on the RTX PRO 6000).
- **High clocks:** the RX 6700 XT, the PRO W7700 and the RX 9070 XT idle in a low-power mode, in which short work is slower. Their Geekbench runs had the memory clock held high. For benchmarks, do the same with `sudo windfall-amdgpu clocks --mclk-level max`, which lasts until the next restart. Llama runs as fast without it, except on the RX 460, whose prompts are 25% faster with it. The RX 580 on the Ampere Altra had it held high in Geekbench too: 49889, against [37221](https://browser.geekbench.com/v7/gpu/558358) on automatic. The RTX A2000, the RTX A4000, the RTX 3080 Ti, the RTX 3060 and the RTX PRO 6000's Geekbench ran with [`--clocks max`](nvidia/README.md).
- **Desktop frames:** frames the card drew during a scripted window move. Each host used its own script. The Pi's own HDMI port shows about 28 of those frames a second.
- **More results:** the Altra's runs, settings and logs are in macos-on-ampere's [BENCHMARKS.md](https://github.com/geerlingguy/macos-on-ampere/blob/master/docs/BENCHMARKS.md).

### Video

4K H.264 and HEVC with ffmpeg, in frames per second, measured with [`video-bench.sh`](docs/charts/video-bench.sh) on 2026-12-29 and 2026-12-30. The RX 9070 XT was in the M4 Mac mini's dock. The CPUs use x264 and x265 with the `medium` preset.

| | RX 9070 XT, M4 Mac mini | RTX PRO 6000 Max-Q, Ampere Altra | RTX A4000, Ampere Altra | RTX A2000, Ampere Altra | RTX 3080 Ti, Raspberry Pi 5 | RTX A4000, Raspberry Pi 5 | RTX 3060, Raspberry Pi 5 | RTX A2000, Raspberry Pi 5 | Ampere Altra's CPU, 128 cores | M4 Mac mini's VideoToolbox | Raspberry Pi 5's HEVC decoder | Raspberry Pi 5's CPU | M5 Ultra Mac Studio's VideoToolbox |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| Encode H.264 | 124.4 | 86.4 | 79.3 | 79.9 | 34.9 | 36.6 | 36.3 | 35.1 | 69.1 | 60.5 | | 7.3 | 266.8 |
| Encode HEVC | 78.1 | 93.2 | 71.3 | 71.9 | 35.3 | 36.5 | 35.2 | 35.5 | 19.5 | 57.9 | | 3.5 | 256.1 |
| Decode H.264 | 94.6 | 125.3 | 98.2 | 89.8 | 39.3 | 39.3 | 39.3 | 38.7 | 390.1 | 150.3 | | 66.0 | 236.3 |
| Decode HEVC | 94.7 | 170.4 | 144.7 | 132.9 | 43.2 | 43.4 | 43.2 | 42.8 | 178.9 | 157.2 | 115.3 | 48.8 | 225.9 |

### Blender

Blender 4.2.0 renders [our own scene](renderer/test/blender/scene.py) with Cycles at 1920x1080 with 128 samples, measured with [`blender-bench.sh`](docs/charts/blender-bench.sh) on 2026-12-30. The cards need two changed lines in a copy of Cycles' kernel source, which the script makes.

| | Samples per minute | Whole render |
|---|---:|---:|
| M4 Max Mac Studio's GPU, 40 cores | 3919 | 2.0 s |
| Ampere Altra's CPU, 128 cores | 1397 | 5.5 s |
| RX 9070 XT, M4 Mac mini | 1252 | 6.1 s |
| M4 Mac mini's GPU | 1135 | 6.8 s |
| M4 Max Mac Studio's CPU, 16 cores | 325 | 23.6 s |
| RTX A4000, Ampere Altra | 280 | 27.4 s |
| M4 Mac mini's CPU | 183 | 42.0 s |

### Apple silicon Macs

macOS has no AMD or Nvidia driver on Apple silicon. With the card in a Thunderbolt or USB4 dock, Windfall's [driver extension](hosts/mac) gives the Mac Metal compute on it ([how to install it](#apple-silicon-mac-thunderbolt-or-usb4-dock)). Tested on an M4 Mac mini.

| | RX 460 | RX 580 | RX 6700 XT | PRO W7700 | RX 9070 XT | RTX 3060 | RTX A2000 | RTX PRO 6000 Blackwell |
|---|:---:|:---:|:---:|:---:|:---:|:---:|:---:|:---:|
| Metal compute | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| llama.cpp <sup>1</sup> | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| Geekbench 7 <sup>1</sup> | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| Multi-GPU acceleration <sup>2</sup> | Untested | Untested | Untested | Untested | ✅ | Untested | ✅ | Untested |
| 3D apps <sup>3</sup> | ➖ | ➖ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| Hardware video encoding and decoding <sup>4</sup> | ➖ | ➖ | ➖ | Untested | ✅ | ➖ | ➖ | ➖ |
| Listed as a GPU in apps <sup>5</sup> | Untested | Untested | Untested | Untested | Untested | Untested | ✅ | Untested |
| Mac GPU display on eGPU port | ➖ | ➖ | ➖ | ✅ | ✅ | ✅ | ✅ | ✅ |
| Desktop drawn by the card <sup>6</sup> | ➖ | ➖ | ➖ | ➖ | ➖ | Trial | Trial | Trial |
| eGPU hotplug | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| Sleep <sup>7</sup> | Untested | Untested | Untested | Untested | Untested | Untested | ➖ | Untested |
| Works with SIP on | ➖ | ➖ | ➖ | ➖ | ➖ | ➖ | ➖ | ➖ |

✅ works, ➖ not working yet.

1. <sub>Started with `windfall-mac run`.</sub>

2. <sub>llama.cpp on the card and the Mac's own GPU together ([details](metal/llama.cpp#multi-gpu-acceleration)).</sub>

3. <sub>One at a time, started with `windfall-mac draw`. Tested with vkQuake and Godot, on the RX 6700 XT only with Godot.</sub>

4. <sub>H.264 and HEVC, in programs started with `windfall-mac video` ([details](hosts/mac#video-encoding-and-decoding)).</sub>

5. <sub>For compute only ([details](hosts/mac#the-card-in-the-list-of-every-app)).</sub>

6. <sub>[How to try it](hosts/mac-desktop).</sub>

7. <sub>The RTX A2000 comes back after a few seconds of sleep, but not after about 35 seconds or more. Windfall keeps the Mac awake while the card is started.</sub>

| Benchmark on the M4 Mac mini | RX 460 4 GB | RX 580 | RX 6700 XT | PRO W7700 | RX 9070 XT | RTX 3060 12 GB | RTX A2000 12 GB | RTX PRO 6000 Blackwell Max-Q 96 GB | M4's own GPU (10 cores) | For comparison: M5 Ultra Mac Studio's own GPU (80 cores) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| Geekbench 7 Metal GPU | [23329](https://browser.geekbench.com/v7/gpu/554783) | [45841](https://browser.geekbench.com/v7/gpu/554503) <sup>1</sup> | [137433](https://browser.geekbench.com/v7/gpu/554414) | [157198](https://browser.geekbench.com/v7/gpu/554371) | [225756](https://browser.geekbench.com/v7/gpu/548261) | [88869](https://browser.geekbench.com/v7/gpu/554923) | [77418](https://browser.geekbench.com/v7/gpu/559022) | [314685](https://browser.geekbench.com/v7/gpu/558626) | [55821](https://browser.geekbench.com/v7/gpu/548253) | [363052](https://browser.geekbench.com/v7/gpu/558798) |
| Llama 3.2 3B prompt processing (tokens/s) | 202.4 | 424.1 | 1180 | 2268 | 2584.1 | 1800 | 1209.5 | 8164 | 555.1 | 10170.2 |
| Llama 3.2 3B token generation (tokens/s) | 30.9 | 64.1 | 127.7 | 147.6 | 199.4 | 117.2 | 97.7 | 327.5 | 45.9 | 284.9 |
| vkQuake at 1920x1080, full screen (fps) | ➖ | ➖ | Untested | Untested | 95 | 304 <sup>2</sup> | 254 <sup>2</sup> | 269 <sup>3</sup> | 211 | Untested |
| Godot's third-person shooter demo, 1280x720 window (fps) | ➖ | ➖ | 69 | 66 | 79 | 105 | 92 | 136 | 100 | Untested |

1. <sub>With the memory clock on automatic. The other cards' was held high.</sub>

2. <sub>Straight to the card's own monitor (`draw --direct`). In a window: 170 on the RTX 3060, 183 on the RTX A2000.</sub>

3. <sub>In a window.</sub>

## Install

### Raspberry Pi 5 (Pectin or Malum)

You need:

- A Polaris card, an RX 6700 XT, a PRO W7700, an RX 9070 XT, an RTX 3060, an RTX A2000, an RTX A4000 or an RTX 3080 Ti ([Nvidia setup](package/README.md#nvidia-cards))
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

| To | Run |
|:---|:---|
| See what is installed | `sudo windfall status` |
| Update Windfall | `install` from the new package, then restart |
| Put it back after a Pectin or Malum update | `sudo windfall install`, then restart |
| Show the desktop on the card's HDMI port | `sudo windfall mirror on` |
| Let the card draw the desktop (needs a [recording](#card-recording); keep the mirror on) | `sudo windfall desktop card.rec pipelines.bin`, then restart |
| The same on an RX 6700 XT, PRO W7700 or RX 9070 XT, which need no recording | `sudo windfall desktop on`, then restart |
| Let the card draw an app, such as Maps | `sudo windfall apps Maps`, then open it again |
| Encode video on a PRO W7700, RX 9070 XT, RTX 3060, RTX A2000, RTX A4000, RTX 3080 Ti or RTX PRO 6000 | `windfall video ffmpeg -i in.mp4 -c:v hevc_videotoolbox -b:v 8M out.mp4` |
| The same, decoding on the card too | `windfall video ffmpeg -hwaccel videotoolbox -i in.mp4 -c:v hevc_videotoolbox -b:v 8M out.mp4` |
| Go back to the Pi's GPU for the desktop | `sudo windfall desktop off`, then restart |
| Remove everything | `sudo windfall uninstall`, then restart |

If macOS doesn't start, add `windfall=0` to `cmdline.txt` on the BOOT volume from another computer. [package/README.md](package/README.md) has the details: how the package works, switching the desktop, and starting with the card powered off.

### Ampere Altra (Malum)

Start from an Altra that already boots macOS with [macos-on-ampere](https://github.com/geerlingguy/macos-on-ampere). From the control machine, with the Altra running Linux and `amdgpu` loaded:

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

### Apple silicon Mac (Thunderbolt or USB4 dock)

You need:

- An Apple silicon Mac with macOS 26 or later (tested on an M4 Mac mini with macOS 27.2.1)
- A card from [the Mac table](#apple-silicon-macs), in a dock that passes PCIe through, such as the ADT-UT3G, with a power supply that is enough for the card
- For an RX 6700 XT, PRO W7700 or RX 9070 XT, a copy of the card's VBIOS, [saved on a Linux computer](hosts/mac/README.md#install). The other cards need none
- System Integrity Protection (SIP) off while Windfall is installed, because the driver isn't signed by Apple. This makes the whole Mac less secure

1. Turn SIP off: shut the Mac down and hold the power button until the startup options appear. Open Options, then Utilities > Terminal, run `csrutil disable` and restart.
2. Download the [latest release](https://github.com/geerlingguy/windfall/releases/latest) and install the driver (or [build the package yourself](#build-the-mac-package)):

   ```sh
   curl -LO https://github.com/geerlingguy/windfall/releases/latest/download/windfall-mac.tar.gz
   tar xf windfall-mac.tar.gz
   cd windfall-mac
   ./windfall-mac install
   ```

   Allow Windfall in System Settings > General > Login Items & Extensions > Driver Extensions.
3. Switch the dock's power on, connect it to the Mac, and start the card. The first start of an Nvidia card downloads its firmware.

   ```sh
   ./windfall-mac status            # does the driver have the card?
   ./windfall-mac start             # Nvidia, RX 460 or RX 580
   ./windfall-mac start vbios.bin   # RX 6700 XT, PRO W7700 or RX 9070 XT
   ./windfall-mac test
   ```

Run `start` again after each restart of the Mac, or when the dock was off or unplugged. Apps don't see the card by themselves until you run `list on`; without it, start them through `windfall-mac`:

| To | Run |
|:---|:---|
| Run a Metal compute program on the card, such as llama.cpp with [Windfall's patch](metal/llama.cpp) | `WINDFALL_DEFAULT_DEVICE=1 ./windfall-mac run llama-bench -m MODEL -ngl 99` |
| Have apps list the card however they are started, [for computing only](hosts/mac#the-card-in-the-list-of-every-app). It asks for your password | `./windfall-mac list on`, and `./windfall-mac list off` to end it |
| Let the card draw one program's 3D (not on an RX 460 or RX 580) | `WINDFALL_DEFAULT_DEVICE=1 ./windfall-mac draw PROGRAM` |
| Use a monitor on an Nvidia card as a second display | `./windfall-mac stop`, `./windfall-mac start --monitor any`, then `./windfall-mac desktop` |
| The same on a PRO W7700 or RX 9070 XT | [Two commands with the VBIOS](hosts/mac/README.md#a-display-on-the-card) |
| Stop the card, before you unplug the dock, switch it off or put the Mac to sleep | `./windfall-mac stop` |
| Update Windfall | `stop`, `install` from the new package, then unplug the dock's USB4 cable for a few seconds. If you use `list on`, run it again |
| Remove the driver | `./windfall-mac stop`, `./windfall-mac uninstall`, then `csrutil enable` the same way as in step 1 |

If the card doesn't start on the second try, or doesn't come back after sleep, switch the dock's power off and on. [hosts/mac/README.md](hosts/mac/README.md) has the details.

#### Build the Mac package

On an Apple silicon Mac with Xcode (the Command Line Tools aren't enough):

```sh
brew install llvm lld meson ninja rust bindgen cbindgen    # the last three only for Nvidia cards
python3 -m pip install --user --break-system-packages mako pyyaml packaging
hosts/mac/package.sh        # build/windfall-mac.tar.gz
```

This leaves out `draw`. `hosts/mac/package.sh --3d` includes it and needs [more tools](hosts/mac/package.sh).

### Card recording

To draw the desktop on a Polaris card, Windfall needs answers recorded once from Linux's amdgpu with the same card model. `harness/astra-polaris record` in macos-on-ampere writes `build/polaris/DEVICE-REV.rec`, which works on both hosts. RDNA cards need none. Don't commit recordings, firmware or VBIOS dumps.

## Architecture

- **Desktop:** [radeonsi](radeonsi/), Mesa's OpenGL driver for AMD cards, draws WindowServer's frames in its own process ([renderer/](renderer/)).
- **Metal compute:** a separate Metal device ([metal/](metal/)) compiles kernels with ACO, Mesa's shader compiler.
- **Kernel driver:** [kernel/](kernel/) owns the card's ring and memory. [hosts/](hosts/README.md) has what differs between the Pi and the Altra.
- **Card setup:** [amdgpu/](amdgpu/README.md) starts an AMD card and handles firmware, power management and displays. [nvidia/](nvidia/README.md) does the same for Nvidia cards.

## Build

```sh
amdgpu/build.sh            # windfall-amdgpu (macos on a Mac, linux elsewhere, malum with ZIG=zig)
aco/build.sh               # windfall-aco and libpaco.a; needs LLVM 21+, meson, ninja, mako
package/build.sh           # the Pi 5 package on a Mac: everything here and the kernel module
metal/build.sh             # WindfallMetal.bundle on a Mac (metal/build-zig.sh without Apple's SDK)
ci/kernel/build.sh         # the kernel module for every host configuration, against stub KPIs
ci/pm_sim.sh [ROM]         # power management against a simulated register file and a VBIOS dump
ci/gfx10_sim.sh            # Navi 22 and Navi 14 bring-up against simulated cards
ci/gfx11_sim.sh            # the same for Navi 32
ci/gfx12_sim.sh            # the same for Navi 48
ci/video_stream.sh         # what the video decoder reads from a stream's headers
radeonsi/build.sh linux    # radeonsi for Linux, run against a stand-in for the Navi 22 card
```

[radeonsi/README.md](radeonsi/README.md#changes-to-mesa-we-carry) lists our changes to Mesa.

## Why "Windfall"

Windfall apples are apples that fell out of a tree. Since this driver might let people use their older, unused GPUs and Pis together to run cleanly on Apple's OS, I thought that was a fun name.

## License

The repository is GPL-3.0-or-later (`LICENSE`). Code that is linked into Apple's kernel or processes (the kernel module, the Metal bundle, the radeonsi winsys and the headers they share) is MIT (`LICENSE-MIT`), marked with SPDX lines.

See `ACKNOWLEDGMENTS.md` for the projects Windfall learns from or downloads.

## See also

- **[Pectin](https://github.com/Cosmo/pectin)**: macOS on the Raspberry Pi 5, and where Windfall began
- **[Project Malum](https://github.com/Cam396/ProjectMalum)**: macOS 27 on the Raspberry Pi 5, and Pectin's sister project
- **[macOS on Ampere](https://github.com/geerlingguy/macos-on-ampere)**: macOS on the Ampere Altra, built on Project Malum
- **[AMDRadeonRDNA4](https://github.com/RX4Darwin/AMDRadeonRDNA4)**: a macOS driver for RDNA4 cards on x86 Hackintoshes

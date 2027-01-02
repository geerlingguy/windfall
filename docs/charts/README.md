# Benchmark charts

[index.html](index.html) compares every card and computer tested with Windfall, one chart per benchmark. It is online at https://windfall.jeffgeerling.com/, updated by each push to master that changes this folder. To check a change first, open the file in a browser: there is no build step. "Download PNG" saves a chart as a 3840×2160 image, with the bars and order chosen under "Show" and "Sort". By default each chart shows only a card's fastest result, whichever computer it came from, and every built-in CPU and GPU.

## Add or update a result

Do this in the same pull request as any Windfall work that brings a new benchmark result.

1. In `index.html`, find the card and computer in `RESULTS`, or copy an entry for a new one. The charts, the contents list, the table and the PNGs all follow from it.
2. Enter only what was measured, and leave out the rest. Replace a number when a newer run is faster or uses a newer Windfall.
3. `[4682, 'older driver']` shows a remark beside the number. Use it when a result isn't a fair comparison, and remove it after a rerun. Qwen4 results that wait for a rerun because of [issue 382](https://github.com/geerlingguy/windfall/issues/382) are listed in `RECHECK`.
4. Set `gb` to the number in the Geekbench result's address (`browser.geekbench.com/v7/gpu/NUMBER`). Don't put claim links here.
5. Put the date, the Windfall version and anything unusual in `source`.
6. Open the page and check the charts, with "Show" set to "All results" to see slower ones too. The main README has no results of its own.

A new card goes into [all of these tables](../porting.md#5-add-it-to-the-tables), not only here. It also needs its vendor in `CARDS`, which sets the bar's color: AMD red, Nvidia green, Intel blue, built-in gray. A new computer needs a name in `SYSTEMS`. A new benchmark needs a line in `CHARTS`, under its section (Compute, AI / LLM, 3D / Gaming or Video Acceleration), and a column in `table()`.

The "Geometric Mean" chart has no numbers of its own. The page calculates it from the benchmarks in `GEOMEAN`, for each entry that has all of them, relative to the M4 Mac mini's GPU. A card shows up there by itself once its last missing result is in. Each result counts the same, so Llama's four weigh four times as much as Geekbench's one. To add a benchmark to the mean, first check that most cards have it, because every entry without it drops out.

## Settings

| Benchmark | How to run it |
|---|---|
| Geekbench 7 Metal | Memory clock held high (`windfall-amdgpu clocks --mclk-level max`, or `--clocks max` on Nvidia); the best run counts |
| Llama 3.2 3B and 1B | `llama-bench -ngl 99 -p 512 -n 128` with 3B Instruct Q4_K_M and 1B Q8_0, and the fastest of [Windfall's prompt kernels](../../metal/llama.cpp) for the card. On the Ampere Altra add `-t 8`: the default there is a thread per CPU, and with 128 CPUs generation is about 30% slower |
| Qwen4 35B A3B | UD-IQ2_XXS if the whole model fits on the card, or UD-Q4_K_M with `-ncmoe 33 -nopo 1 -t 24`. They are separate charts, because the models differ |
| Qwen3-Next 80B A3B | UD-IQ3_XXS on the card and the Mac's own GPU together ([Multi-GPU acceleration](../../metal/llama.cpp#multi-gpu-acceleration)), where the system is `m4both`, or on the card alone if it has the memory (over 33 GB) |
| Godot | The third-person shooter demo in a 1280x720 window, without vsync, with FSR 2: [`godot/`](godot) goes into the demo's folder, `settings.ini` into Godot's `app_userdata` for it, then `Godot --path tps-demo --windowed --resolution 1280x720 --rendering-driver metal res://benchdraws.tscn -- secs=20`. The first run compiles shaders and doesn't count |
| vkQuake | 1920x1080, full screen, without vsync: `timedemo demo1` with our own patched build of vkQuake 1.38.0 (a release may be faster or slower) and LibreQuake 0.09-beta |
| Blender | [`blender-bench.sh`](blender-bench.sh) with Blender 4.2.0 (`card DIR NAME`, `apple DIR` or `cpu DIR`): [our own scene](../../renderer/test/blender/scene.py), 1920x1080, 128 samples, without denoising, adaptive sampling or Cycles' light tree, which cards don't have. It fails if the card didn't render, or if its picture isn't the CPU's |
| Blender film shot | `ANIMATION=1 blender-bench.sh card DIR NAME` (or `apple DIR`), a long run for the faster GPUs: 70 frames of a shot from ["Sprite Fright"](https://studio.blender.org/films/sprite-fright/) by the Blender Studio (CC-BY 4.0), 2048x858, 16 samples. On an Nvidia card it needs [PR 480](https://github.com/geerlingguy/windfall/pull/480). Try it with `FRAMES=101-103` first. Kernels aren't compiled for the scene's own values, because Blender would do that again for each frame, on the CPU. It downloads the shot (254 MB) and repairs its characters for Blender 4.2; subdivision is off, and some moss, grass and leaves are missing, because Blender 4.2 dropped the geometry nodes that make them. The last line but one shows whether the computer got slower during the run. Enter it as `blender_film: [frames per hour, 'minutes min']` |
| 4K H.264 and HEVC | [`video-bench.sh`](video-bench.sh), with its two clips from Big Buck Bunny, which `video-bench.sh fetch DIR` downloads from [this release](https://github.com/geerlingguy/windfall/releases/tag/video-clips-1). With a card, set `WRAP="windfall video"`. The charts show the CPUs' `medium` presets |
| WebGL Aquarium (no chart yet) | [`webgl-bench.py`](webgl-bench.py), with a clone of [WebGLSamples](https://github.com/WebGLSamples/WebGLSamples.github.io). It opens the page in Safari and prints frame times for each number of fish |

The settings for Llama on each card, all with `GGML_METAL_SIMDGROUP_MM=1` ([what they do](../../metal/llama.cpp)):

| Card | Settings |
|---|---|
| RX 580 and Radeon Pro W5500, in the Pi 5 | `GGML_METAL_MUL_MM_GCN=2 GGML_METAL_ADD_NORM=1` |
| RX 6700 XT | `GGML_METAL_MUL_MM_GCN=2` |
| PRO W7700, RX 7700 XT | `GGML_METAL_MUL_MM_WMMA=1` |
| RX 7600 | `GGML_METAL_MUL_MM_WMMA=1 GGML_METAL_ADD_NORM=1` |
| RX 9070 XT | `GGML_METAL_MUL_MM_GCN=1`, in the Ampere Altra also `GGML_METAL_ADD_NORM=1 GGML_METAL_CHUNK=44` |
| RTX 3060, A2000, A4000, 3080 Ti, 4080 SUPER | `GGML_METAL_NVIDIA=1`, for the 1B on a 3080 Ti or 4080 SUPER also `GGML_METAL_CHUNK=44 GGML_METAL_ADD_NORM=1` |
| RTX PRO 6000 | `GGML_METAL_NVIDIA=1 GGML_METAL_MUL_MM_GCN=1 GGML_METAL_CHUNK=44 GGML_METAL_ADD_NORM=1` |

Qwen4 on an Nvidia card also needs `GGML_METAL_BF16=1` (an RTX 4080 SUPER writes 34 tokens per second without it, 78 with it) and is faster with `GGML_METAL_FUSE_SMALL=1`.

The RX 6700 XT, RX 7600, PRO W7700 and RX 9070 XT idle in a low-power mode that slows short work down, so Geekbench needs the memory clock held high. Llama runs as fast without it, except on the RX 460, which reads prompts 25% faster with it.

For a stock Mac's own GPU, [`mac-bench.sh`](mac-bench.sh) runs all of these over SSH. It keeps everything in one folder. The games (`mac-bench.sh start games`) also need someone logged in on that Mac's desktop, and vkQuake's folder, with LibreQuake, copied to `~/mac-bench/quake`.

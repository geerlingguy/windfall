# Benchmark charts

[index.html](index.html) compares every card and computer tested with Windfall, one chart per benchmark. It is online at https://windfall.jeffgeerling.com/, updated by each push to master that changes this folder. To check a change first, open the file in a browser: there is no build step. "Download PNG" saves a chart as a 3840×2160 image, with the bars and order chosen under "Show" and "Sort". By default each chart shows only a card's fastest result, whichever computer it came from, and every built-in CPU and GPU.

## Add or update a result

Do this in the same pull request as any Windfall work that brings a new benchmark result.

1. In `index.html`, find the card and computer in `RESULTS`, or copy an entry for a new one. The charts, the contents list, the table and the PNGs all follow from it.
2. Enter only what was measured, and leave out the rest. Replace a number when a newer run is faster or uses a newer Windfall.
3. `[4682, 'older driver']` shows a remark beside the number. Use it when a result isn't a fair comparison, and remove it after a rerun. Qwen4 results that wait for a rerun because of [issue 382](https://github.com/geerlingguy/windfall/issues/382) are listed in `RECHECK`.
4. Set `gb` to the number in the Geekbench result's address (`browser.geekbench.com/v7/gpu/NUMBER`). Don't put claim links here.
5. Put the date, the Windfall version and anything unusual in `source`.
6. Open the page and check the charts, with "Show" set to "All results" to see slower ones too. Then update the tables under "Benchmark results" in the [main README](../../README.md#benchmark-results).

A new card also needs its vendor in `CARDS`, which sets the bar's color: AMD red, Nvidia green, Intel blue, built-in gray. A new computer needs a name in `SYSTEMS`. A new benchmark needs a line in `CHARTS`, under its section (Compute, AI / LLM, 3D / Gaming or Video Acceleration), and a column in `table()`.

## Settings

| Benchmark | How to run it |
|---|---|
| Geekbench 7 Metal | Memory clock held high (`windfall-amdgpu clocks --mclk-level max`, or `--clocks max` on Nvidia); the best run counts |
| Llama 3.2 3B and 1B | `llama-bench -ngl 99 -p 512 -n 128` with 3B Instruct Q4_K_M and 1B Q8_0, and the fastest of [Windfall's prompt kernels](../../metal/llama.cpp) for the card. On the Ampere Altra add `-t 8`: the default there is a thread per CPU, and with 128 CPUs generation is about 30% slower |
| Qwen4 35B A3B | UD-IQ2_XXS if the whole model fits on the card, or UD-Q4_K_M with `-ncmoe 33 -nopo 1 -t 24`. They are separate charts, because the models differ |
| Qwen3-Next 80B A3B | UD-IQ3_XXS on the card and the Mac's own GPU together ([Multi-GPU acceleration](../../metal/llama.cpp#multi-gpu-acceleration)). The system is `m4both` |
| Godot | The third-person shooter demo in a 1280x720 window, without vsync |
| vkQuake | 1920x1080, full screen, without vsync |
| Blender | [`blender-bench.sh`](blender-bench.sh) with Blender 4.2.0 (`card DIR NAME`, `apple DIR` or `cpu DIR`): [our own scene](../../renderer/test/blender/scene.py), 1920x1080, 128 samples, without denoising, adaptive sampling or Cycles' light tree, which cards don't have. It fails if the card didn't render, or if its picture isn't the CPU's |
| 4K H.264 and HEVC | [`video-bench.sh`](video-bench.sh), with its two clips from Big Buck Bunny, which `video-bench.sh fetch DIR` downloads from [this release](https://github.com/geerlingguy/windfall/releases/tag/video-clips-1). With a card, set `WRAP="windfall video"`. The charts show the CPUs' `medium` presets |

For a stock Mac's own GPU, [`mac-bench.sh`](mac-bench.sh) runs all of these except the games over SSH. It keeps everything in one folder.

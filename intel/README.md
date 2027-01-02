# Intel cards

Windfall's driver for Intel's Arc B-series (Battlemage, Xe2), made on an Arc Pro B70 in an Ampere Altra. No other card of the series has run it.

| | In Linux, by hand | In macOS (Malum) |
|---|---|---|
| The GuC firmware starts, every engine runs jobs | Works | Works |
| Metal compute (`windfall-metal-test`), llama.cpp | Not made for it | Works |
| A picture over DisplayPort and HDMI | Right over HDMI; over DisplayPort only the link is checked | The desktop is right over HDMI, at 1080p. macOS has one on DisplayPort too, but the monitor kept losing its signal and nobody has seen a picture there yet |
| A context with its own address space for each program | Works, with the 3D checks | Works |
| 3D: Mesa's anv and Zink over Windfall's kernel part | 72 of the renderer's 74 checks were right; one has a fix since, one is refused on purpose | Draws the desktop |
| Sound | The codec plays a tone over DisplayPort; nobody has listened | Plays without an error to the DisplayPort monitor; nobody has listened |
| Video engines: their own GuC, and jobs | Works | Works |
| Video decode | H.264 and HEVC with 8 or 10 bits: 7 small films, every pixel as ffmpeg has it | ffmpeg through `windfall video`, 1080p: 206 pictures per second of H.264, 310 of HEVC, all as ffmpeg's own decoder has them |
| Video encode | H.264 and HEVC up to 4K, 11 films, read by the card and by ffmpeg, at worst 41 dB. A 4K picture takes the engine 13 ms and 9 ms | ffmpeg through `windfall video`, 1080p: 220 pictures per second of H.264, 216 of HEVC |

Everything also runs against the simulated card (`ci/intel_sim.sh`, `ci/hda_sim.sh`), which can't tell whether a register's number is right.

## Try it in Linux

With the card in, as root. Nothing is written to the card's flash.

```sh
sudo intel/test-linux.sh record ~/intel-out     # changes nothing. Best with Linux's own driver (xe) running
sudo intel/test-linux.sh details ~/intel-out    # takes the card off that driver and looks inside
sudo intel/test-linux.sh start ~/intel-out      # starts and stops the card's GuC firmware, twice
sudo intel/test-linux.sh jobs ~/intel-out       # the same, and runs small jobs on its render, compute and copy engines
sudo intel/test-linux.sh video ~/intel-out      # the same on its video engines
sudo intel/test-linux.sh decode ~/intel-out     # small H.264 and HEVC films on them, compared with ffmpeg's pictures
sudo intel/test-linux.sh encode ~/intel-out     # a moving test picture as H.264 and HEVC, decoded again by the card and by ffmpeg
sudo intel/test-linux.sh shaders ~/intel-out    # the same, and runs small compute shaders
sudo intel/test-linux.sh outputs ~/intel-out    # the monitors
sudo intel/test-linux.sh picture ~/intel-out    # a test picture on all of them
sudo intel/test-linux.sh sound ~/intel-out      # the same, with a quiet tone for the first one that plays sound
sudo intel/test-linux.sh lend ~/intel-out       # for programs that draw: renderer/test/test_nvidia.sh WORKDIR intel
WINDFALL_STORM=compute LEND=120 sudo -E intel/test-linux.sh lend ~/intel-out # beside them a job without an end, of small launches: for looking into hangs (shaders.hpp)
sudo intel/test-linux.sh restore ~/intel-out    # gives it back
```

The firmware file comes from Linux's own folder, or from `GUC=FILE`. The size of the GuC's protected memory stays set until the card's next reset,
to the numbers that Linux uses.

The shaders are in `first_shaders.hpp`, compiled by `first.sh` from `first.ll` and, as `multiply`, from the matrix kernel of `metal/llama.cpp/nvidia.metal`, so the tests need no compiler for the card.

`windfall-intel check bmg_guc_70.bin` reads the card's firmware file, `xe/bmg_guc_70.bin` from
[linux-firmware](https://gitlab.com/kernel-firmware/linux-firmware/-/tree/main/xe).

## What the card needs

From Linux 6.18's [xe and i915 drivers](https://github.com/torvalds/linux/tree/v6.18/drivers/gpu/drm) (MIT):

- Its own firmware starts the clocks and the VRAM after power-on, so there is no VBIOS to run or to save.
- All work goes through the GuC, a small processor on the card. Its firmware is one signed file of 385 KiB, which the card copies from an address
  in the GGTT (the card's own address table, at 8 MiB in BAR0) and checks itself. The file, its queues and its tables stay in VRAM.
- The card has a PCIe switch of its own. The graphics part and the HD Audio function are behind different ports of it, and every bridge needs
  bus mastering on.
- Each program that draws has a context with its own page tables (`share.cpp`).

## Where things are

| Part | Files | Mostly from |
|---|---|---|
| Identify, GuC, contexts | `xe2.cpp`, `guc.cpp`, `work.cpp`, `share.cpp` | `drivers/gpu/drm/xe` |
| Display engine | `display.cpp`, `displays.hpp`, and `displays/` for the desktop | `drivers/gpu/drm/i915/display` |
| Sound | `begin_sound` in `display.cpp`, `amdgpu/hda.hpp`; `windfall-amdgpu audio` plays it | `intel_audio.c` |
| Metal's shader compiler | `aco/`, `compiler/air2nir.c` | Mesa's `src/intel/compiler` |
| 3D | `radeonsi/xe_windfall_drm.c`, `radeonsi/mesa-anv.patch`, `renderer/` with `WINDFALL_INTEL=1` | Mesa's `src/intel/vulkan` and Zink |

## Related

[ArcXe](https://github.com/ctytech/arcxe) (MIT, apart from its shader translator, which is LGPL) runs the older Arc A750 on x86 Macs with macOS 26, with Metal and a desktop. It has no Battlemage
support.

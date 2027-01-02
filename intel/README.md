# Intel cards

**Nothing works yet, and no card has run this code.** It is the first steps for Intel's Arc B-series (Battlemage, Xe2), for an Arc B580
or Arc Pro B70, in Linux: find out what the card is and whether it starts well, then start its firmware and run small jobs on every engine. macOS, Metal and a picture come later.

## Try it

On the machine's Linux, with the card in. Nothing is written to the card's flash, and the tool doesn't turn on the
card's access to the computer's memory.

```sh
sudo intel/test-linux.sh record ~/intel-out     # changes nothing. Best with Linux's own driver (xe) running
sudo intel/test-linux.sh details ~/intel-out    # takes the card off that driver and looks inside
sudo intel/test-linux.sh start ~/intel-out      # starts and stops the card's GuC firmware, twice
sudo intel/test-linux.sh jobs ~/intel-out       # the same, and runs small jobs on its render, compute and copy engines
sudo intel/test-linux.sh shaders ~/intel-out    # the same, and runs small compute shaders
sudo intel/test-linux.sh restore ~/intel-out    # gives it back
```

`start` takes the firmware file from Linux's own folder, or from `GUC=FILE`. It writes to the card's registers and VRAM, and leaves the size
of the GuC's protected memory set until the card's next reset, to the numbers that Linux uses.

The shaders are in `first_shaders.hpp`, compiled by `first.sh` from `first.ll` and, as `multiply`, from the matrix kernel of `metal/llama.cpp/nvidia.metal`, so the tests need no compiler for the card.

`windfall-intel check bmg_guc_70.bin` reads the card's firmware file, `xe/bmg_guc_70.bin` from
[linux-firmware](https://gitlab.com/kernel-firmware/linux-firmware/-/tree/main/xe). `ci/intel_sim.sh` runs the code against a simulated card.

## What the card needs

From Linux 6.18's [xe driver](https://github.com/torvalds/linux/tree/v6.18/drivers/gpu/drm/xe) (MIT):

- Its own firmware starts the clocks and the VRAM after power-on, so there is no VBIOS to run or to save.
- All work goes through the GuC, a small processor on the card. Its firmware is one signed file of 385 KiB, which the card copies from an address
  in the GGTT (the card's own address table, at 8 MiB in BAR0) and checks itself.
- Linux keeps the GuC's file, queues and tables in VRAM once it knows the card. `start` puts them there from the beginning, so that the card
  needs no access to the computer's memory, as on AMD cards here. Whether the card accepts that is open.
- The video part has a second GuC.

## Plan

Each step ends with something to run. Linux comes first, because there a hang costs only a restart.

| Step | Works when | Mostly from |
|---|---|---|
| 1. Identify (written) | `details` shows the card's memory size and the same Xe cores as Linux | `xe_pci.c`, `xe_vram.c`, `xe_gt_topology.c` |
| 2. Start the GuC (written) | It reports that it is ready, and starts again after a stop | `xe_ggtt.c`, `xe_guc.c`, `xe_guc_ads.c`, `xe_wa.c` |
| 3a. First jobs (written) | Every engine writes the right numbers, and the copy engines copy | `xe_guc_ct.c`, `xe_guc_submit.c`, `xe_lrc.c`, `xe_pt.c`, `xe_wa.c` |
| 3b. First compute shaders (pass on the B70) | The shaders of `first.ll` write the right numbers, also in partial threadgroups | Mesa's `src/intel/vulkan` |
| 4. Shader compiler (`windfall-aco --gfx xe2`; textures are missing) | Metal kernels run on the card in Linux | Mesa's `src/intel/compiler`, behind the AIR front end that ACO and NAK have here |
| 5. Metal compute in macOS | `windfall-metal-test` and llama.cpp | `kernel/`, `metal/` |
| 6. Picture, then the desktop | A monitor shows macOS | xe's display code, and Mesa's iris in radeonsi's place |

To find out on the card: whether Linux's `xe` driver runs it on the Ampere Altra at all, how much of its VRAM the CPU can see there, and what
resets it without cutting the power.

## Related

[ArcXe](https://github.com/ctytech/arcxe) (MIT, apart from its shader translator, which is LGPL) runs the older Arc A750 on x86 Macs with macOS 26, with Metal and a desktop. It has no Battlemage
support. Its GuC start and its display code are a second source beside Linux for the same steps in macOS.

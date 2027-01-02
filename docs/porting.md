# Add a GPU

This guide is for getting a card to work that Windfall doesn't accept yet, by hand or with a coding agent. It is mostly about AMD cards, with two worked examples: a card whose [chip already works](#example-the-same-chip-rx-7700-xt), and [another chip](#example-navi-33-rx-7600-rx-7600m-xt-gpd-g1). [Nvidia](#nvidia-cards) is at the end.

Windfall refuses unknown cards on purpose: a start with another chip's registers, firmware or power table can hang the card, or run it without its limits.

## How much work is it?

Look the card up in the tables for [AMD](../amdgpu/README.md#compatibility) and [Nvidia](../nvidia/README.md#compatibility), then:

| The card | Example | What it takes |
|---|---|---|
| Has the same chip as a working card, and another PCI ID | RX 7700 XT (Navi 32, as the PRO W7700), [example](#example-the-same-chip-rx-7700-xt) | Its ID and name in [the lists](#pci-id-and-name), then tests. Its power table, memory and connectors can still differ |
| Has another chip of the same generation | RX 7600 (Navi 33) | The above, and every difference between the two chips: registers, firmware, power tables, shader compiler |
| Is of a generation that Windfall doesn't have | Vega | Its own `amdgpu/gfxN.cpp`, kernel packets, compiler target and Metal plug-in support |

Go by the chip, not by the name on the box. Every card also goes into [the tables and charts](#5-add-it-to-the-tables), in the same pull request.

## Before you start

- **The card**, in something whose power you can switch off. A hung card often needs that.
- **A Linux computer that takes the card**, if at all possible. For a chip that already works, a Mac alone can do. Linux's `amdgpu` shows that the card is fine and what the right register values are, and Windfall's tool runs there without macOS in the way.
- **Linux 6.18's `amdgpu` source.** Windfall follows that version and downloads its headers from there ([pm/fetch.sh](../amdgpu/pm/fetch.sh)). Take register names, values and the order of steps from it, never from memory or from another chip.
- For a Mac: SIP off, and Xcode to [build the package](building.md#mac-package), because the driver extension has to change too.

## 1. Identify the chip

On a Mac, with the card in the dock, this lists the PCI devices. The bytes are in reverse order: an RX 7700 XT has `device-id` `<7e740000>`, which is 747e, and `revision-id` `<ff000000>`.

```sh
ioreg -rc IOPCIDevice -l -w0 | grep -E '"(vendor-id|device-id|revision-id)"'
```

That is enough if the chip already works with Windfall: go on with [step 3](#pci-id-and-name). Any other chip needs Linux here.

On Linux with `amdgpu` loaded, for the card at `0000:03:00.0`:

```sh
lspci -nn -s 03:00.0    # the PCI ID, such as [1002:7480], and the revision
cd /sys/bus/pci/devices/0000:03:00.0/ip_discovery/die/0
for ip in GC MP0 MP1 MMHUB NBIF DMU UVD; do
    [ -d $ip/0 ] && echo "$ip $(cat $ip/0/major).$(cat $ip/0/minor).$(cat $ip/0/revision)"
done
```

These block versions decide everything that follows. `GC` is the graphics engine, `MP0` the security processor (PSP), `MP1` the power controller (SMU), `MMHUB` a memory hub, `NBIF` the bus interface (`NBIO` in Linux's and Windfall's code), `DMU` the display engine (DCN) and `UVD` the video block (VCN). A Polaris or Vega card has no such table.

Also save the card's [VBIOS](../hosts/mac/README.md#save-the-cards-vbios). Keep it, and the firmware, out of the repository.

## 2. Compare it with the nearest working chip

Windfall's start-up code, by `GC` version:

| File | Works on | `GC` |
|---|---|---|
| [gfx8.cpp](../amdgpu/gfx8.cpp) | Polaris | 8 |
| [gfx9.cpp](../amdgpu/gfx9.cpp) | Vega 10 (start under Linux) | 9.0.1 |
| [gfx10.cpp](../amdgpu/gfx10.cpp) with `GFX10_1=1` | Navi 14 | 10.1.1 |
| [gfx10.cpp](../amdgpu/gfx10.cpp) | Navi 22 | 10.3.2 |
| [gfx11.cpp](../amdgpu/gfx11.cpp) | Navi 32, Navi 33 | 11.0.3, 11.0.2 |
| [gfx12.cpp](../amdgpu/gfx12.cpp) | Navi 48 | 12.0.1 |

For each block, search Linux for both chips' versions, such as `IP_VERSION(11, 0, 2)` and `IP_VERSION(11, 0, 3)`. Wherever a `switch` treats them differently, or `amdgpu_discovery.c` picks another file, Windfall needs the same difference. Write the list down before you change code. What to compare:

- **Registers.** Every name that the code uses in `REG(...)` and in the hub macros needs the same offset and `_BASE_IDX` in both chips' `asic_reg/*_offset.h`, and every field the same bits in `*_sh_mask.h`. Compare them with a script, not by eye: a wrong offset writes to some other register, without an error.
- **Firmware.** The file names, and the header version of each file, which `load_firmware` checks.
- **Power.** The SMU's messages (`*_ppsmc.h`), features and tables (`smu*_driver_if_*.h`). Compare the size and the field offsets of the power table and of the metrics, with a small C program. The same name doesn't mean the same place.
- **Reset.** Which message resets the card, and through which mailbox.
- **Shader compiler.** What Mesa's `ac_gpu_info.c` does differently for the chip family, above all the number of registers.

## 3. Change the code

### PCI ID and name

Each of these refuses or misnames a card that it doesn't know:

| Where | What |
|---|---|
| `is_navi...`: search for it in `amdgpu/` and `include/` | Which cards the tool accepts |
| `IOPCIMatch` in [hosts/mac/dext/Info.plist](../hosts/mac/dext/Info.plist) | Which cards the Mac's driver takes. Device ID first, then `1002` or `10de`. Without it, `windfall-mac` finds no card |
| `model` in [hosts/mac/dext/WindfallDriver.cpp](../hosts/mac/dext/WindfallDriver.cpp) | The name on a Mac |
| `run_navi...` in [amdgpu/windfall_amdgpu.cpp](../amdgpu/windfall_amdgpu.cpp) | The name of its display in macOS |
| `cards` and `get_marketing_name` in [radeonsi/ac_windfall_drm.c](../radeonsi/ac_windfall_drm.c) | The name that 3D programs see. Without a change it is that of the card that came first |
| `navi` in [hosts/pi5/pci_nub.hpp](../hosts/pi5/pci_nub.hpp) | Which Navi cards the kernel modules for the Pi and the Altra leave to the tool |
| `model_name` in [kernel/windfall_accel.cpp](../kernel/windfall_accel.cpp) | The name on the Pi and the Altra |

Cards of one chip can share a PCI ID and differ only in the revision. [amdgpu.ids](https://gitlab.freedesktop.org/mesa/drm/-/blob/main/data/amdgpu.ids) has the names.

If others share your card's ID, accept only the revision that you tested. `IOPCIMatch` can't see the revision, so `OpenCard` in `WindfallDriver.cpp` has to refuse the rest. Then run the chip's simulator with your card's ID, revision and memory size as well (`amdgpu/gfxN_sim.cpp`).

### Another chip

| Where | What |
|---|---|
| `amdgpu/gfxN.cpp` | `is_supported`, which checks the block versions: add the new ones, don't remove the check. Then each difference from step 2 |
| [amdgpu/build.sh](../amdgpu/build.sh) | If the headers differ, compile the same file a second time with a define and a namespace of its own, as Navi 14 does with `GFX10_1` and Navi 33 with `NAVI33`. Don't copy the file |
| [amdgpu/windfall_amdgpu.cpp](../amdgpu/windfall_amdgpu.cpp) | `main`, `run_navi...`, `stop_card`, `show_load`, `fw-check` and the video service: search for `is_navi48` and `navi48`. Navi 32 and 33 share `run_navi3` and a table of functions |
| [amdgpu/pm/linux-v6.18.sha256](../amdgpu/pm/linux-v6.18.sha256) | New Linux headers |
| [hosts/mac/firmware.sha256](../hosts/mac/firmware.sha256), [package/firmware.sha256](../package/firmware.sha256) | New firmware files, from the linux-firmware version that the scripts name. The files themselves are never in the repository |
| [aco/paco_compile.c](../aco/paco_compile.c), [aco/paco_compile.h](../aco/paco_compile.h), [amdgpu/paco.h](../amdgpu/paco.h) | A compiler target, if step 2 found a difference |
| [metal/device.m](../metal/device.m), [include/windfall_abi.h](../include/windfall_abi.h) | How the Metal plug-in learns of the chip (`WF_CAP_...`) and picks that target |
| `cards` in [radeonsi/ac_windfall_drm.c](../radeonsi/ac_windfall_drm.c) | For 3D: the `GC` version, Linux's `external_rev_id` and the memory channels |
| `amdgpu/gfxN_sim.cpp` and its script in [ci/](../ci) | A simulated card of the new kind, with its own registers and firmware names |

## 4. Bring it up, one step at a time

Go on only when a step works, and keep each step's output. Start with the simulator. It needs no card and runs on Linux, and it catches a wrong order of steps or a write to the wrong place. It can't tell whether a register value is right for the real chip, because it believes the same headers as the driver.

```sh
CXX=g++ ci/gfx11_sim.sh                                          # or gfx9, gfx10, gfx12
amdgpu/build.sh linux
build/windfall-amdgpu --rom vbios.bin info                       # the VBIOS and its connectors, without the card
build/windfall-amdgpu fw-check --fw firmware --chip navi32       # the firmware files
```

Then on the card, as root. Unload `amdgpu` first, or start Linux without it, and use the card for no picture. `WINDFALL_PCI` is its address:

```sh
export WINDFALL_PCI=0000:03:00.0
build/windfall-amdgpu post                       # runs the VBIOS. The card's memory answers after it
build/windfall-amdgpu gfx-status                 # reads only. The block versions are those from step 1
build/windfall-amdgpu gfx-test --fw firmware     # firmware, power management, rings and a compute shader
build/windfall-amdgpu clocks                     # plausible watts, temperatures and fan speed
build/windfall-amdgpu gfx-reset                  # Navi 32 and 48. Then remove the card from the bus and scan it again
```

`gfx-test` prints each stage. Where it stops tells you where to look:

| The last thing that worked | Look at |
|---|---|
| Nothing: "not posted" | The VBIOS, and whether the card has power |
| IP discovery | `is_supported`, and the memory hub's registers |
| The PSP's bootloader | The `sos` file's name and image list. If the PSP runs already, the card needs a reset first |
| The PSP's ring | The firmware's order and types, and its trusted memory |
| The SMU answers | Its features and power table |
| The RLC's autoload | The SMU's features, and the `rlc`, `imu` and `mes` files |
| The register write from the ring | The command processor's start addresses and the graphics hub |
| The fence | Cache flush and write-back addresses |
| All but the shader | VMID 1's page table, and the shader for this generation |

If a value looks wrong, read the same register under Linux's `amdgpu`, for example with [umr](https://gitlab.freedesktop.org/tomstdenis/umr), and compare.

Then macOS, in this order:

1. The start: `./windfall-mac start` on a Mac, `sudo windfall start` on the Pi. It does what `gfx-test` does and gives the card to macOS. It has to work [without a VBIOS file](../hosts/mac/README.md#save-the-cards-vbios) on a Mac.
2. Metal: `./windfall-mac test`, or `/usr/local/windfall/windfall-metal-test --system` on the Pi.
3. Stop and start again, several times, without cutting the power.
4. A long load, such as `llama-bench`, with `clocks` or `load` beside it: temperature, power and fan stay within the card's limits.
5. A monitor (`modeset`), then the desktop, sound, 3D and video. Each can come later, in a pull request of its own.

## 5. Add it to the tables

People choose a card by these tables, so a card isn't done without them. Do this in the same pull request as the driver:

| Where | What |
|---|---|
| [amdgpu/README.md](../amdgpu/README.md#compatibility) or [nvidia/README.md](../nvidia/README.md#compatibility) | A row of its own for the card that you tested, with its chip and PCI ID. Cards with the same ID that nobody tried stay in another row |
| [README.md](../README.md#compatibility), "Compatibility" | A column, next to its relatives |
| The same, "Supported features" | The same column: one more `<td>` in each row and one more in each `colspan` |
| The same, "Apple silicon Macs" | The same column, if it works on a Mac |
| [docs/charts/index.html](charts/index.html) | Its benchmarks, and the card in `CARDS` ([how](charts/README.md#add-or-update-a-result)). Results go nowhere else |
| [docs/charts/README.md](charts/README.md#settings) | The settings for Llama that were fastest |
| This guide | What differs from the card that was there before, if the next person needs to know |

What goes in a cell:

- ✅ only for what you ran on this card. What a relative can do is "Untested" here.
- ➖ for what doesn't work yet, ❌ only for what never will, and an empty cell for what the card doesn't have.
- No remarks. A short footnote can say what the symbol can't. Logs and details go in the pull request.
- All Macs share one place. If yours isn't the M4 Mac mini, say so in a footnote.
- Repeat a benchmark that varies by more than a few percent, and leave it out if it doesn't settle. Laptops slow down when they get warm.

Then run this. GitHub runs it for each pull request, too:

```sh
ci/cards.py
```

It compares the tables, the PCI IDs of the Mac's driver and the charts, and names each place that is missing. It can't know if a ✅ is true.

**If these tables changed on master meanwhile**, don't merge them line by line: take master's file (`git checkout origin/master -- README.md`) and add your column again. Otherwise old footnotes and lost columns come back easily.

## Keep the card safe

- Leave the power, temperature and fan limits on. If power management doesn't start, the card stays at its boot clocks: don't get around that with fixed clocks or voltages.
- Never send a power table that was made for another card or read with another chip's layout.
- Never write to the VBIOS or its chip.
- Bus mastering stays off until the tests pass. On AMD cards, everything they use is in the card's own memory.
- One change for each run. After a hang, switch the card's power off before the next one.

## With a coding agent

Give it this file, the output of step 1, and the address of the card's computer if it may use that. Ask it for:

1. The list of differences from step 2 first, with Linux's file and function for each, before any code.
2. The script that compared the registers, so that you can run it yourself.
3. A passing simulator before the first run on the card.
4. The real output of each run. A simulator that passes doesn't mean that the card works.
5. [The tables](#5-add-it-to-the-tables), with `ci/cards.py` passing.

If it can't find a value in Linux or Mesa, it should say so instead of guessing.

## Open the pull request

- Say what ran on the real card, on which computer, and what ran only in the simulator. Paste the output of `gfx-test` or `start`, and of the Metal test.
- Run the simulators for the other cards that share the files, and say that those cards need a test.
- [Add the card to the tables](#5-add-it-to-the-tables), and run `ci/cards.py`.
- Leave out firmware, VBIOS dumps and recordings.
- A start that reaches the compute shader is a good first pull request. [#115](https://github.com/geerlingguy/windfall/pull/115) (Navi 14, a sibling of Navi 22) and [#88](https://github.com/geerlingguy/windfall/pull/88) (Navi 32) are examples. Its column then says "Untested" in most rows.
- Keep other changes, such as one for a single game, in a pull request of their own.

## Example: the same chip (RX 7700 XT)

The RX 7700 XT has the PRO W7700's Navi 32, with 12 instead of 16 GB. [#524](https://github.com/geerlingguy/windfall/pull/524) added it with an M5 MacBook Air and a Thunderbolt dock, without a Linux computer. The start-up code in `gfx11.cpp` didn't change at all:

1. **Identify:** PCI ID 747e, revision ff. The RX 7800 XT (c8), RX 7800M (d8) and RX 7700 (db) have the same ID.
2. **Accept:** `is_navi32` takes the revision too, and `OpenCard` refuses the others before it turns the card's memory on. The ID goes in `IOPCIMatch`, the name in `model`.
3. **Simulate:** `gfx11_sim.cpp` starts, stops and restarts a card with 12 GB as well.
4. **Run:** `./windfall-mac test`, then llama.cpp, Geekbench, Blender, video, a game, and the dock unplugged and connected again.
5. **Tables:** the RX 7700 XT is ✅ for what ran, ➖ for HDMI, which gave no picture, and "Untested" for the rest. The same chip doesn't mean the same result: it decodes HEVC at a third of the PRO W7700's speed.

## Example: Navi 33 (RX 7600, RX 7600M XT, GPD G1)

With this, an RX 7600 on a Raspberry Pi 5 passes all Metal checks and shows the macOS desktop over HDMI. Steps 2 and 3 were done without a card, from Linux 6.18, Mesa 26.3.3 and linux-firmware, and against a simulated one. Only the SMU's running flag was wrong on the first real start. The reset, video and sound are still to be tested. Navi 33 is close to the PRO W7700's Navi 32, so `build.sh` compiles `gfx11.cpp` a second time with `NAVI33=1`.

The PCI ID is 7480 for the RX 7600, 7600 XT, 7600S, 7600M XT, 7650 GRE, 7700S and PRO W7600. The RX 7600M XT, which the GPD G1 has, is revision C7. The RX 7600M is 7483 and the PRO W7500 is 7489.

| | Navi 32 (works) | Navi 33 |
|---|---|---|
| `GC` | 11.0.3 | 11.0.2 |
| `MP0`, `MP1` | 13.0.10 | 13.0.7 |
| `MMHUB` | 3.0.0 headers | 3.0.2, with headers of its own |
| Copy engines (SDMA) | 6.0.3 | 6.0.2 |
| `DMU` | 3.2.0 | 3.2.1 |
| `UVD` | 4.0.0 | 4.0.4 |

What differs in the code:

- **Graphics hub:** use `gc_11_0_0_offset.h` and its `sh_mask.h`, as Linux does. Of the graphics registers that `gfx11.cpp` uses, all `GCVM_*` and some `GCMC_*` have another offset than in `gc_11_0_3_offset.h`. The rest are the same. Linux also sets `CPG_UTCL1_ERROR_HALT_DISABLE` in `CP_DEBUG` on this one (`gfxhub_v3_0.c`).
- **Memory hub:** use `mmhub_3_0_2_offset.h` and its `sh_mask.h`. All the registers that `gfx11.cpp` uses move. `is_supported` takes each version in its own build alone.
- **Firmware:** `psp_13_0_7_sos`, `smu_13_0_7`, `sdma_6_0_2`, `gc_11_0_2_` `pfp`, `me`, `mec`, `mes_2`, `mes1`, `imu` and `rlc`, `dcn_3_2_1_dmcub`, and `vcn_4_0_4` for video. The names are also in `navi_display.inc` and `navi_video.inc`.
- **Security processor:** its file has fewer drivers, only the system driver and the OS, and a security table (SPL) that Navi 32's lacks. For that table's step Linux sends the key database a second time instead (`psp_v13_0_bootloader_load_spl`), so Windfall does, too. `fw-check` with the real files found this, not the simulator.
- **Power:** use `smu13_driver_if_v13_0_7.h`, `smu_v13_0_7_ppsmc.h` and `smu_v13_0_7_ppt.c`. The messages that `gfx11.cpp` sends, the clock numbers and the features it checks are the same. So are the power table's size (3972 bytes, 832 into the SMU's table) and the two fields it reads. The metrics are not: 240 bytes instead of 244.
- **SMU's running flag:** `smnMP1_FIRMWARE_FLAGS` is one register further, at 0x3b10028 (`smu_v13_0_7_check_fw_status`). Found on an RX 7600 in a Raspberry Pi 5: with Navi 32's address the SMU answered, but seemed not to run.
- **Reset:** Navi 32 takes its mode 1 reset through the SMU's debug mailbox. Navi 33 takes `PPSMC_MSG_Mode1Reset` through the ordinary one (`smu_v13_0_mode1_reset`).
- **Clock gating:** `soc21.c` doesn't list `AMD_CG_SUPPORT_GFX_MGCG` for 11.0.2, so `gate_clocks` leaves that part out.
- **Compiler:** a Navi 33 has 1024 vector registers for each SIMD in wave32, a Navi 32 has 1536. A kernel for Navi 32 with many registers and a large threadgroup may not fit, so it has a target of its own, `PACO_NAVI33` (`--gfx 1102`), which the Metal plug-in picks by `WF_CAP_NAVI33`.
- **3D:** in `ac_windfall_drm.c`, `external_rev` is 0x10. Mesa works out the cache sizes of this chip itself, because its firmware reports no L3 cache.
- **Display:** the registers that Windfall uses are in `dcn_3_2_1_offset.h` with the same offsets, so mostly the firmware's name changes.
- **Video:** version 4.0.4. Its firmware file is the same as Navi 32's, under another name.

To find out on the card:

- Whether the PSP gives the SMU its power table (`scpm_enabled`). It does on the RX 7600, as on the PRO W7700. On a card where it doesn't, the driver has to, and `gfx11.cpp` can't do that yet: it stops with a message.
- Whether the reset works, and DisplayPort: on the RX 7600 a DisplayPort EDID dummy is noticed, but doesn't answer.
- On a Mac, how the GPD G1's own dock behaves: its link, and its power after a reset.

## Nvidia cards

Windfall starts chips GA102 to GA107 (RTX 30 series), AD102 to AD107 (RTX 40 series) and GB202 to GB207 (RTX 50 series) with Nvidia's own firmware, which knows each card's memory, power and fan. So another card with one of these chips should need only its PCI ID in `IOPCIMatch` and its name in `model` and `model_name`. On the Pi 5 and the Altra even the ID isn't needed. It goes into [the tables](#5-add-it-to-the-tables) like any other card.

- `windfall-nvidia identify` only reads, and prints the chip.
- [nvidia/README.md](../nvidia/README.md#test-on-a-card) has the tests, for Linux first and then macOS.
- `ci/nvidia_sim.sh` runs the code against simulated cards.

Other generations, such as the RTX 20 series, need their own firmware files and boot steps in [gsp.cpp](../nvidia/gsp.cpp), and a compiler target. Nobody has started on that.

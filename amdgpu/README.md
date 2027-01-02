# AMD cards

## Compatibility

✅ works, Untested: the chip is supported but nobody has tried the card, ➖ needs driver changes first.

| Card | Chip | PCI ID (1002:) | Raspberry Pi 5 | Ampere Altra | Apple silicon Mac |
|---|---|---|:---:|:---:|:---:|
| RX 460 | Polaris 11 | 67ef | ✅ | ✅ | ✅ |
| RX 560 | Polaris 21 | 67ef, 67ff | Untested | Untested | Untested |
| RX 580 | Polaris 20 | 67df | ✅ | ✅ | ✅ |
| RX 470, 480, 570, 590 | Polaris 10, 20, 30 | 67df | Untested | Untested | Untested |
| RX 540, 550 | Polaris 12 | 6980-699f | Untested | Untested | ➖ |
| RX Vega 56, Vega 64 <sup>2</sup> | Vega 10 | 687f | ➖ | ➖ | ➖ |
| RX 5600 XT, 5700, 5700 XT | Navi 10 | 731f | ➖ | ➖ | ➖ |
| Radeon Pro W5700 | Navi 10 | 7312 | ➖ | ➖ | ➖ |
| RX 5500 XT | Navi 14 | 7340 | ➖ | ➖ | ➖ |
| Radeon Pro W5500 | Navi 14 | 7341 | ✅ <sup>1</sup> | ✅ <sup>1</sup> | ➖ |
| RX 6800, 6800 XT, 6900 XT, 6950 XT | Navi 21 | 73bf, 73af, 73a5 | ➖ | ➖ | ➖ |
| PRO W6800 | Navi 21 | 73a3 | ➖ | ➖ | ➖ |
| RX 6700 XT | Navi 22 | 73df | ✅ | ✅ | ✅ |
| RX 6700, 6750 XT | Navi 22 | 73df | Untested | Untested | Untested |
| RX 6600, 6600 XT, 6650 XT | Navi 23 | 73ff, 73ef | ➖ | ➖ | ➖ |
| PRO W6600 | Navi 23 | 73e3 | ➖ | ➖ | ➖ |
| RX 6400, 6500 XT | Navi 24 | 743f | ➖ | ➖ | ➖ |
| PRO W6400 | Navi 24 | 7422 | ➖ | ➖ | ➖ |
| RX 7900 GRE, 7900 XT, 7900 XTX | Navi 31 | 744c | ➖ | ➖ | ➖ |
| PRO W7800, W7900 | Navi 31 | 745e, 7449, 7448, 744a | ➖ | ➖ | ➖ |
| PRO W7700 | Navi 32 | 7470 | ✅ | ✅ | ✅ |
| RX 7700 XT | Navi 32 | 747e (revision ff) | ➖ | Untested | ✅ |
| RX 7700, 7800 XT, 7800M | Navi 32 | 747e (other revisions) | ➖ | ➖ | ➖ |
| RX 7600 | Navi 33 | 7480 | ✅ | Untested | Untested |
| RX 7600 XT, 7600M XT (GPD G1), 7700S, PRO W7600 | Navi 33 | 7480 | Untested | Untested | Untested |
| PRO W7500 | Navi 33 | 7489 | ➖ | ➖ | ➖ |
| RX 9070 XT | Navi 48 | 7550 | ✅ | ✅ | ✅ |
| RX 9070, 9070 GRE | Navi 48 | 7550 | Untested | Untested | Untested |
| Radeon AI PRO R9700 | Navi 48 | 7551 | ➖ | ➖ | ➖ |
| RX 9060 XT | Navi 44 | 7590 | ➖ | ➖ | ➖ |

1. <sub>With up to two monitors on the card at 1080p60, and sound over DisplayPort on the Raspberry Pi 5 ([#404](https://github.com/geerlingguy/windfall/pull/404), built on [#115](https://github.com/geerlingguy/windfall/pull/115) by Alex Ballas).</sub>
2. <sub>In progress: `windfall-amdgpu` starts the card under Linux and runs its first tests and two Metal kernels. See [Vega 10](#vega-10-rx-vega-56-rx-vega-64).</sub>

What works on each tested card is in the [main README](../README.md#supported-features). To get another card working, see [Add a GPU](../docs/porting.md).

### Do you need Linux?

Not to build Windfall for a Mac or to use a card that works: [an Apple silicon Mac does all of it](../hosts/mac/README.md#install), down to reading the VBIOS. Linux is needed for a recording of the card, which 3D on a Polaris card uses. It also helps a lot when you [add a new card](../docs/porting.md), because its own driver shows what the right register values are.

## windfall-amdgpu

`windfall-amdgpu` starts the card and handles its firmware, power management and displays. It drives the card's own AtomBIOS tables through the same interpreter that the kernel uses ([kernel/atom_bios.cpp](../kernel/atom_bios.cpp)).

It needs Windfall's kernel module, or its driver extension on a stock Mac, which maps the card's registers (uncached) and VRAM (write-combined) into the tool. On the Pi and the Altra only root may use those, so most commands need `sudo`. On a stock Mac they don't.

### Build

```sh
amdgpu/build.sh
```

The tool is `build/windfall-amdgpu`. The [packages](../docs/building.md) have it already.

### Run

| Command | What it does |
| --- | --- |
| `windfall-amdgpu --rom rx460.rom info` | Parses a VBIOS dump on any machine: connectors, encoders, I2C lines, HPD pins. Touches no hardware. |
| `sudo windfall-amdgpu info` | Same, from the attached card, plus hot-plug state and each monitor's EDID. |
| `sudo windfall-amdgpu modeset` | Sets the best mode for the monitors on the card, usually the preferred one, on the first connector with a monitor, and shows a test pattern. |
| `sudo windfall-amdgpu pattern` | Redraws the test pattern into the scanout buffer. |
| `sudo windfall-amdgpu play FILE` | Plays raw video frames into the screen `modeset` set up, scaled by a whole number and centred. Only rows that change are rewritten. |
| `sudo windfall-amdgpu desktop` | Adds a virtual display the size of the current mode, so macOS extends the desktop onto it, and copies what WindowServer draws there into VRAM. Runs until Ctrl-C. |
| `sudo windfall-amdgpu display-edid` | Lists the modes of the connected monitors that the card can set. |
| `sudo windfall-amdgpu off` | Blanks the CRTC and turns the transmitter off. |
| `sudo windfall-amdgpu gfx-status` | Prints the memory-controller, command-processor and RLC registers. Changes nothing. |
| `sudo windfall-amdgpu gfx-test` | Loads the graphics microcode, starts the GFX command ring in VRAM, runs three ring tests and dispatches a compute shader. See [Graphics engine](#graphics-engine). |
| `sudo windfall-amdgpu run-kernel FILE.paco` | Brings the ring up as `gfx-test` does, then runs a Metal kernel compiled by `windfall-aco` and checks its results (`--check fill-buffer`). See [Metal kernels](#metal-kernels). |
| `sudo windfall-amdgpu gfx-init` | Brings the GPU up like `gfx-test`, without the tests, then hands the GFX ring to the kernel's `WindfallAccelerator`. Run it again after `gfx-test` or `run-kernel`, which restart the ring behind the kernel's back. |
| `windfall-amdgpu client-run FILE.paco` | No root needed. After `gfx-init`, runs the same checks as `run-kernel` through `WindfallAccelerator`: the tool maps only VRAM, writes indirect buffers into a 4 MiB client area and submits them to the kernel's ring. |
| `sudo windfall-amdgpu turns [on\|off]` | How long the desktop's and other programs' work waited for the card since the last call. `off` runs it in the order it comes, to compare. See [GPU queues](../docs/gpu-queues.md). |

Options: `--connector N`, `--mode edid|1080p|720p|1024x768` or `--mode WxH[@HZ]` with a mode that `display-edid` lists, `--hdmi` (HDMI encoder mode instead of DVI), `-v` (trace every command table).

For `play`, convert a video you have on the Mac with ffmpeg. The default input is 480×360, 1 bit per pixel at 30 fps:

```sh
ffmpeg -i input.mp4 -vf scale=480:360 -pix_fmt monob -f rawvideo video.raw
```

Use `--size WxH`, `--fps N`, and `--gray` (with `-pix_fmt gray`) for other material. `-` reads frames from standard input. There is no audio.

The scanout buffer is linear XRGB8888 at VRAM offset 16 MiB.

## DisplayPort

The PRO W7700 and the RX 9070 XT (on the Altra) and the RX 6700 XT (on the Pi) drive a real monitor at 3840x2160 and 60 Hz, and the PRO W7700 on the Pi one at 2560x1440. Active adapters have run only against a simulated monitor (`ci/gfx10_sim.sh`, `ci/gfx11_sim.sh`). On Polaris, an RX 580 (on the Altra) drives one at 1920x1080 and 60 Hz, next to an HDMI monitor with the same picture; its larger modes are untested. There the link status read "not trained" right after `modeset` and "trained" about half a minute later.

- `modeset` reads what the monitor can do and its EDID over the AUX channel, then trains the slowest link that carries the mode, on all lanes. If that fails it tries faster and narrower ones ([dp_link.hpp](dp_link.hpp)).
- A passive DisplayPort to HDMI adapter gets HDMI, up to 165 MHz unless it says more. An active one is a DisplayPort monitor to the card, and limits the modes to what it carries.
- The fastest rate used is 5.4 Gbit/s a lane: 715 MHz with four lanes, enough for 3840x2160 at 60 Hz. On Polaris modes stop at 340 MHz.
- On the Pi, `modeset --mode edid` picks the largest size up to 340 MHz, because the Pi's own display gets the same mode: 2560x1440 on a 4K monitor. `modeset --mode 3840x2160@60` sets 4K by hand.
- `info` (Polaris) and `display-edid` (Navi) tell what is connected and whether the link is trained.
- On Navi `display-watch` looks at the link once a second and trains it again when the monitor lost it, or came back on another connector. With several monitors connected, the first connector that has one gets the desktop, also when that monitor comes back later. On Polaris `desk-auto.sh` does that when a cable is plugged in.
- Missing: 8.1 Gbit/s, compression (DSC), and several monitors on one connector (MST). Polaris cards send no sound.

## Extending the desktop

`desktop` needs no kernel display driver. It creates a virtual display through WindowServer's private `CGVirtualDisplay` interface (the same one Chromium's display tests use), captures that display with ScreenCaptureKit and copies each changed rectangle into the scanout surface. The CPU moves every pixel, so expect a usable desktop rather than smooth video. Run it from Terminal in the Pi's desktop session after `modeset`, and allow Screen & System Audio Recording for Terminal when macOS asks. The display goes away when the tool exits.

`desktop --scanout` mirrors the Pi's own display instead: the card's DMA engine reads the Pi's scanout buffer straight out of Pi RAM (the kernel's accelerator names it) and shows the Pi's cursor as the card's hardware cursor. It needs `gfx-init` first, but no virtual display, no Screen Recording permission and no work from WindowServer. [desk-auto.sh](desk-auto.sh) waits for displays on the card's ports, sets their modes (the first on CRTC 0, the others as clones on CRTCs 1, 2, ... at the same size) and mirrors to all of them; plugging, moving or pulling a cable ends the mirror, which reads the ports' hot-plug pins once a second, and the script starts it again with the new set within about 5 seconds. To keep it running without a Terminal window, install it as a login item (a LaunchAgent in `~/Library/LaunchAgents`, no admin rights needed):

```
sh desk-agent.sh install ~/windfall-amdgpu
sh desk-agent.sh status
sh desk-agent.sh uninstall
```

The agent waits until `gfx-init` has run after each boot, or runs it itself when installed with its arguments, for example `sh desk-agent.sh install --gfx-init "--fw firmware --power-limit 110 --sclk-max 1100" ~/windfall-amdgpu` (paths relative to the tool's folder; `windfall-amdgpu gfx-ready` tells whether it has run). Its log is `~/Library/Logs/windfall-desk.log`. It calls `sudo windfall-amdgpu`, so that command must not ask for a password.

### Several monitors at once

The package needs no login item: `windfall mirror on` runs `desk-auto.sh` as root from the start of macOS, before anyone logs in.

With a Pectin that has a display for each monitor (`WF_CAP_DISPLAYS`), `desk-auto.sh` runs `windfall-amdgpu displays` instead of the mirror. Each monitor gets one of macOS's displays with its own modes, picture and pointer, up to four, so System Settings arranges or mirrors them, and they can be plugged in and out at any time. It shares `../displays/` with the Nvidia cards ([how it behaves](../nvidia/README.md)); [navi_heads.inc](navi_heads.inc) (Navi) and [polaris_heads.inc](polaris_heads.inc) (Polaris) run the display engine, and the command processor copies the pictures ([displays.hpp](displays.hpp)).

- After `windfall desktop on` the card draws into the monitors' buffers itself. Otherwise the Pi's GPU draws, and the card's monitors borrow the displays of the Pi's two HDMI ports, so two is the most.
- On an Ampere Altra all of macOS's displays are for the card, so it needs `--desktop card`, and the BMC's VGA shows the first one's frames. On December 31, 2026, a Radeon Pro W5500 there drove an LG on DisplayPort and a JetKVM, both at 1920x1080, 60 Hz: separate desktops, another mode on one of them, mirroring, and display sleep worked. The same day an RX 9070 XT drove the same two monitors, with the JetKVM on HDMI and the LG at up to 3840x2160, 60 Hz. The card holds its memory clock high for two monitors, so it used 41 to 45 W idle, against 15 W with one. A pulled cable and the other cards are untested there.
- On a Polaris card the memory clock stays at its highest while several monitors are on, as in Linux, because their vertical blanks don't come at the same time. There is no sound yet.
- With an older kernel the command exits with status 3 and the login item mirrors as before.
- The card's monitors stay dark until someone logs in. Sound goes to one monitor.
- On December 30, 2026, a Radeon Pro W5500 in a Pi 5 drove a JetKVM (through a passive HDMI adapter) and an MSI G241 on DisplayPort, both at 1920x1080, 60 Hz. Display sleep, mirroring, a pulled and replugged DisplayPort cable, and a window moved at about 230 moves/s worked, both with the Pi's GPU drawing and with the card drawing the desktop on both and on the Pi's own monitor.
- Without power management (`gfx-init --no-pm`) a monitor gets only modes up to a pixel clock of about 168 MHz, such as 1080p at 60 Hz.
- An RX 580 in a Pi 5 ran two monitors on the card and one on the Pi's own port. Navi 22 and 32, and more than two monitors on one AMD card, have
  only run in the simulator.

### Mirroring the Pi's desktop

macOS stops drawing a display that is gone, so Pectin keeps the Pi's display alive while the mirror runs (main branch since
Dec 24, 2026, [`e84cba8`](https://github.com/Cosmo/pectin/commit/e84cba8)). With an older Pectin, the Pi's HDMI port needs a
monitor or an EDID emulator all the time.

What works on a Pi 5 with it (`pectin_dual_hdmi=1` too), as tested before Pectin merged it:

| Pi's HDMI0 | Card ports | Result |
|---|---|---|
| Monitor or EDID emulator | One or more displays | Same desktop on all of them, at the Pi's resolution |
| Pulled while running | One or more displays | Stays live; the Pi keeps its resolution while the mirror reads it |
| Empty | One or more displays | The size the card shows (below), or 1920x1080 at boot until the mirror runs. On an older Pectin: 1024x768 in the corner of the card's mode, black around it |

On an older Pectin, a card-only setup needs an HDMI EDID emulator (dummy plug) that offers 1920x1080 in HDMI0.
All card displays show one picture at CRTC 0's size. `--mode edid` picks the largest size that every connected HDMI and
DVI monitor lists at 50 Hz or more, and that none of them has to shrink; each runs it at its own rate nearest to 60 Hz.
A monitor without a readable EDID counts as 1080p only. The limit is 340 MHz on HDMI (2560x1440 and 3440x1440 at 60 Hz
fit, 4K at 60 Hz does not) and 165 MHz on DVI. `modeset` then tells the kernel the size of CRTC 0, and Pectin runs the
desktop at it while HDMI0 is empty, also after `--mode 720p`. A monitor in HDMI0 keeps its own size.

System Settings > Displays offers smaller sizes. macOS then keeps the display's timing and draws smaller frames, which an
RX 6700 XT enlarges to the monitor's mode.

While mirroring, a Polaris card doesn't enlarge them (they are in the corner), and macOS can't set another of the card monitor's modes. With
[a display for each monitor](#several-monitors-at-once) it can.

## Graphics engine

`gfx-test` checks the card without macOS's graphics in the way. On a Polaris card it loads the microcode, points VMID 0 at VRAM with no page table, starts the GFX ring and checks four things:

1. A `SET_UCONFIG_REG` packet writes a scratch register (amdgpu's ring test).
2. A `WRITE_DATA` packet writes a dword to VRAM.
3. An `EVENT_WRITE_EOP` fence lands in VRAM after a cache flush.
4. A compute shader runs: 16 workgroups of 64 lanes, dispatched from the GFX ring after the Polaris11 golden registers are applied. Each lane stores `0xC0DE0000 | id` into a VRAM buffer with a buffer instruction (test 4) and `0xF1A70000 | id` into a second buffer with a FLAT store, the kind Mesa's ACO compiler emits (test 5). The shader is hand-assembled GCN 3 code, listed in [gfx8.cpp](gfx8.cpp). If either store fails, the tool searches its VRAM work area for stray stores, then dispatches a shader that spins forever, lists its waves through the SQ debug registers and kills them.

The ring, its write-back slots and the fences sit in the top 1 MiB of the VRAM aperture. The GPU never reaches system memory in these tests, so no bus mastering, GART or interrupts are involved, and completion is polled. The display keeps running.

The microcode is loaded the way Linux loads it on Polaris: the tool starts the SMC (the card's power-management microcontroller) on its firmware, unless it is already running, then places the RLC, CE, PFP, ME and MEC images and a table of contents in VRAM and asks the SMU to load them. The first attempt wrote the microcode straight into the command processor, as amdgpu 4.14 could with `amdgpu.fw_load_type=0`, but on the RX 460 tested the microcode RAM did not keep it. `--direct` still selects that path.

The microcode comes from [linux-firmware](https://gitlab.com/kernel-firmware/linux-firmware/-/tree/main/amdgpu) and is not in this repository. Put the `polaris11_` files `rlc`, `pfp`, `ce`, `me`, `mec`, `smc`, `smc_sk`, `k_smc` and `k2_smc` (each `.bin`) in a directory and pass it with `--fw DIR` (default `./firmware`). The tool picks the SMC image from the card's PCI revision and the SMC's key setting, as amdgpu does. Polaris 10/20/30 cards (RX 470/480/570/580/590, PCI ID 0x67df or 0x6fdf) need the same set of `polaris10_` files instead; the tool picks the prefix from the PCI ID, and `--chip` overrides it. On those cards it also programs the Polaris 10 golden registers and drives all 4 shader engines.

### Vega 10 (RX Vega 56, RX Vega 64)

`info`, `regs`, `post`, `gfx-status`, `gfx-test`, `run-kernel`, `clocks` and `fw-check --chip vega10` know this card (PCI ID 687f); the other commands stop with a message. There is no display, no `gfx-init` and no macOS yet. It started an RX Vega 56 under Linux on an Ampere Altra (2026-12-30), four cold starts out of four, each after a power cycle. Not tried on a card: Vega 64, long load, a second start without a power cycle. `ci/gfx9_sim.sh` and `ci/pm_sim.sh` check it against simulated cards.

[gfx9.cpp](gfx9.cpp) follows Linux 6.18's amdgpu, with fixed register addresses, because Vega 10 has no IP discovery table. It sets up both memory hubs, starts the PSP's own firmware, has the PSP check and load the rest, starts power management, the RLC and the GFX ring, and then runs the tests of the Navi cards. A third shader run writes to an address that has no memory. Everything stays in the first 228 MiB of VRAM, so a BAR of 256 MiB is enough, except for one shader run 64 MiB below the end. Bus mastering stays off.

- Whether the card is posted comes from the VBIOS's scratch register. The memory size register keeps its value over a bus reset that leaves the memory unusable.
- An access to an unmapped address stalled a copy engine until the next power cycle, although Linux's settings send it to a default page. Whether the graphics engine does the same is not known. So no page table entry is left invalid: all addresses without memory lead to one page of VRAM.
- The data fabric's clock gating has to be set before power management starts. After that its registers read as all ones.
- A card whose command processor hangs drew 150 W. After a failed start the tool halts the command processor and holds the lowest engine clock, and says so if it can't.
- The PSP starts once per reset, as on the Navi cards.
- `post` and `gfx-test` or `run-kernel` are two commands, so nothing may reset the card between them. Through `vfio-pci`, where Linux resets a card around every command if it can, this card is untested.

`--fw` needs these linux-firmware files, all `vega10_*.bin`: `sos`, `asd`, `sdma`, `sdma1`, `ce`, `pfp`, `me`, `mec`, `mec2`, `rlc`, `uvd`, `vce`, and `acg_smc` for PCI revisions c0, c1 and c3 or `smc` for the others. The tool takes only the versions of linux-firmware 20261124, by their SHA-256.

`gfx-test` and `run-kernel` turn on [power management](pm/README.md#vega-10): clock levels, fan curve, and the limits of power, current and temperature come from the card's own VBIOS. `--power-limit W`, `--sclk-max MHZ` and `--mclk-max MHZ` lower them, and `--no-pm` leaves the card at its boot clocks. `clocks` prints clocks, load, temperatures, fan and power, and holds or frees the clocks. It waits while a start is at work.

Kernels for it come from `windfall-aco --gfx 9`, and run in waves of 64:

```sh
build/windfall-aco/windfall-aco --builtin copy_bytes --gfx 9 -o copy.paco
sudo WINDFALL_PCI=0000:08:00.0 build/windfall-amdgpu post
sudo WINDFALL_PCI=0000:08:00.0 build/windfall-amdgpu run-kernel copy.paco --check copy-bytes --fw DIR
```

The built-in `copy_bytes` and `fill_buffer` passed on the RX Vega 56 under Linux on the Altra (2027-01-01), all 16 cases each, each after a power cycle. Other kernels, and a kernel that hangs, have not run on a real card.

`run-kernel` looks at the file before it touches the card, because each start needs a reset. Then it starts the card with all the tests of `gfx-test`, and gives the kernel's packets to the ring as a client would, in VMID 1. If a kernel does not finish within 2 seconds, the tool prints the card's state, halts the command processor, holds the clock down and ends, as after a failed start. Kernels with textures or samplers are refused: GFX9's layouts and descriptors are neither GFX8's nor GFX10's. Kernels that need scratch memory compile, but `run-kernel` refuses them, as on the other cards.

### Navi 22 (RX 6700 XT)

These commands know this card: `info`, `regs`, `post`, `modeset`, `desktop --scanout`, `mirror-off`, `display-status`, `display-edid`, `display-watch`, `gfx-status`, `gfx-test`, `fw-check`, `run-kernel`, `gfx-init` and `client-run`. The others stop with a message. Kernels for it come from `windfall-aco --gfx 10`; a `.paco` file for the wrong generation is refused.

**Start.** [gfx10.cpp](gfx10.cpp) follows Linux 6.18's amdgpu:

1. It reads the card's IP discovery table and sets up the memory hubs for VMID 0.
2. It starts the PSP's own firmware, which checks and loads the rest (`navy_flounder_*.bin`: `sos`, `smc`, `sdma`, `ce`, `pfp`, `me`, `mec`, `mec2`, `rlc`).
3. It waits for the RLC, then starts the GFX ring.

The tests are a register write from the ring, a fence, and a wave32 compute shader whose 4096 threads each store their number. They stay in the first 224 MiB of VRAM, except for a second shader run 64 MiB below its end. `gfx-init` posts the card first if nothing has, and then hands the ring to the kernel driver, as on Polaris. `gfx-init --card FILE` writes what radeonsi has to know about the card.

**Memory.** Shaders reach all of VRAM through a page table for VMID 1, one level of 2 MiB pages. It also maps the host window at its bus address (snooped) and VRAM's first 2 GiB at their offset, for 32-bit addresses. Address 0 stays unmapped.

**Power.** Before the ring starts, `gfx-init` gives the SMU the power table from the card's own VBIOS, and turns on its engine, fabric, SoC and memory clock control, fan control and its power, current and temperature limits. GFXOFF, deep sleep and PCIe link levels stay off.

| Option | |
|---|---|
| `gfx-init --no-pm` | Keeps the boot clocks (500 MHz engine). `power` starts the power management later |
| `--power-limit W`, `--sclk-max MHZ` | Lower the card's limits |
| `clocks` | Prints clocks, watts, temperatures and the fan |
| `clocks --sclk MHZ` | Holds the engine clock, 0 releases it |
| `clocks --mclk-level max` | Holds the memory clock at its highest until the next boot, `auto` lets it drop again |
| `gfx-init --mclk-high` | Holds it at every start |

**Memory clock.** The SMU chooses it. The memory answers nobody while its clock changes, up to 404 us, so the SMU has to wait for the display engine's permission: a mode sets the display's watermarks and tells the SMU of the display.

- If the mode leaves less than 413 us between two frames' fetches, as 1440p60 and 720p120 do, or if UEFI set it, the clock stays at its highest.
- There the memory still needs pauses of up to 20 us. The SMU stops answering if the display never allows them.
- On the Pi 5, the free clock idles at 16 W instead of 32 W, and Geekbench 7 Metal gives 48219 instead of 90340 (one run each): after a pause of 0.3 s, short work starts at 96 MHz and takes about three times as long.

**Displays.** `modeset` shows a test pattern (VRAM +16 MiB) in the mode UEFI set. Starting the PSP only switches UEFI's timing generator off, so pointing the pipe at our surface and setting OTG_MASTER_EN brings the picture back. If UEFI set no mode (no monitor at power-on), or with `--own-mode`, it sets 1920x1080 at 60 Hz itself through AMD's display firmware (`navy_flounder_dmcub.bin`), and a monitor connected later shows the desktop. On the Pi, a plain `modeset` sets the monitor's best mode up to 340 MHz instead, and any mode set there also becomes the desktop's size while the Pi's own HDMI0 is empty. `--mode WxH[@HZ]` sets any mode that `display-edid` lists: up to 340 MHz over plain HDMI, and up to 600 MHz (3840x2160 at 60 Hz) with HDMI 2.0 scrambling. Modes above about 160 MHz need the display clock control that `gfx-init` turns on. `display-status` prints the display's registers and changes nothing.

`display-watch` keeps running: it offers the modes of each monitor that is connected to macOS, sets the one macOS picks, and has the card enlarge the frames when macOS draws smaller ones. On the RX 6700 XT, 1920x1080 at 60 and 120 Hz, 1280x720 at 120 Hz, 3440x1440 at 60 Hz, 3840x2160 at 30 Hz and enlarged 800x600 to 1600x900 have run (macos-on-ampere `navi-si-43`). The 120 Hz 1080p, 3440x1440 and 4K modes ran on an EDID emulator, so only the card's registers and the VGA copy confirm them. 4K at 60 Hz, the only one that needs scrambling, is untested on hardware.

The PSP starts once per reset. After amdgpu or `gfx-test` has run, reset the card (on Linux, `echo 1 > /sys/bus/pci/devices/ADDRESS/reset`), then run `post` and `gfx-test`. If that reset leaves C2PMSG_81 set, reset the bus above the card instead.

It passed on an RX 6700 XT under Linux on an Ampere Altra (2026-12-22), seven bus resets out of seven, and then under macOS, where UEFI had already posted the card. `windfall-metal-test` passes there as a normal user, textures included. `ci/gfx10_sim.sh` checks the order of the steps, the addresses and the packets against a simulated card, which also enforces what the real one taught us:

- The graphics ring does nothing while the compute microcontrollers (MEC) are halted, even if they have no work.
- The constant engine reads address 0 when a ring starts. A fault there halts the command processor, so the VMID 0 page table must map it.
- Shaders don't work in VMID 0: they fetched `0xffffffff` instead of their code, without a fault. They run in VMID 1, from an indirect buffer.
- The CPU's VRAM mapping must be plain device memory on the Altra: a write-combined one corrupts writes with gaps (`radeonsi/test/vram_store.c`).

### Navi 32 (RX 7700 XT, RX 7800 XT, Radeon PRO W7700)

The tool accepts the W7700 (PCI ID 7470) and the RX 7700 XT (747e, revision ff), with the commands of the RX 6700 XT and `gfx-reset`. Kernels for them come from `windfall-aco --gfx 11`. The RX 7800 XT, 7800M and 7700 share the ID 747e and are refused until someone tests one. The W7700's connectors are all DisplayPort. They drive a [DisplayPort monitor](#displayport); with a passive adapter they send HDMI (up to 165 MHz: 1920x1080 at 60 Hz).

What the first card showed:

- The security processor wants 167 MiB of VRAM for itself, and loads the power table: the driver may not.
- The memory clock is left to the SMU, which raises it only after half a second or more of work. `clocks --mclk-level max` holds it at its highest until the next boot (Geekbench 7 Metal 115410 instead of 97906, 20 W more at idle); `gfx-init --mclk-high` does so at every start.
- The graphics engine gets its power only when the SMU's features are on, so there is no start without power management.
- The graphics clock stops at idle only after both copy engines have been started. Until then the card draws 100 to 150 W.
- The graphics ring needs a queue descriptor in memory (`CP_GFX_MQD_BASE_ADDR`), even an empty one.
- A bus reset doesn't stop the security processor. `gfx-reset` does (a mode 1 reset through the SMU); scan the PCI bus again afterwards. A restart of the Pi 5 stops it too.
- The VBIOS names no default engine clock. `ASIC_Init` takes 0 for it.
- Without UEFI (the Pi 5) the display engine needs its one-time setup, or I2C transfers to the monitor never end. The display firmware starts the global timer itself, so look at that before loading it.
- HDMI takes the clock channel's pattern from the block of the link in use (`DIG_CLOCK_PATTERN`), but the display firmware sets only the front end's. With the default there is no picture.

`--fw` needs these linux-firmware files: `psp_13_0_10_sos`, `smu_13_0_10`, `sdma_6_0_3` and `gc_11_0_3_` `pfp`, `me`, `mec`, `mes_2`, `mes1`, `imu` and `rlc`, and `dcn_3_2_0_dmcub` for the display (each `.bin`).

### Video encoder and decoder

`sudo windfall-amdgpu video` starts the card's video block (VCN 2.0 on Navi 14, 4.0 on Navi 32, 5.0 on Navi 48, UVD 6.3 and VCE 3.4 on Polaris) for the first program that asks and shares it over a Unix
socket ([video/protocol.hpp](../video/protocol.hpp)). To try it without VideoToolbox, with raw frames:

```sh
ffmpeg -i in.mp4 -t 10 -pix_fmt nv12 -f rawvideo in.nv12
windfall-amdgpu encode in.nv12 --size 1920x1080 --fps 30    # in.nv12.h264 and in.nv12.hevc
windfall-amdgpu decode in.nv12.hevc                         # in.nv12.hevc.yuv, raw frames again
```

- `vcn_encode.hpp` writes the encoder's commands and the streams' headers: one reference picture, no B pictures
- `vcn_decode.hpp` writes the decoder's commands. The card reads a picture's slices itself, but has to be told everything about
  the stream and its reference pictures: [video/stream.hpp](../video/stream.hpp) finds that out, in the program that decodes
- `navi_video.inc` starts the block and runs one command buffer at a time. The card ignores writes to some of the block's
  registers, such as the firmware's address, so the PSP gets the firmware and a list of register values and sets them itself
- The CPU reads VRAM at about 35 MB/s over the Pi's PCIe, 90 ms for a 1080p picture. So on the Pi the decoder writes its pictures
  straight to RAM, through page table entries that reach only the service's own buffer, and programs get them as shared memory
- On Navi 14, `vcn2_video.inc` does it. VCN 2.0 has a ring for decoding, whose packets are writes to its own registers, and others
  for encoding, which work only while the block's own power saving pauses. It pauses from the first picture to encode until the
  service turns the block off. The decoder gets one buffer for all references and divides it itself
- On Polaris, `polaris_video.inc` starts UVD, which decodes both formats and encodes HEVC, and VCE, which encodes H.264.
  `polaris_codec.hpp` writes their commands. VCE's firmware writes the slice headers itself, so `vcn_encode.hpp` has parameter sets
  that fit them. The blocks have no page table here and reach only VRAM, so the graphics engine's DMA copies every picture and
  stream there and back. Pictures to encode go up to 4096x2304, pictures to decode up to 4096x4096
- Two things that Polaris's blocks don't forgive: with UVD's hardware clock gating on, pictures have small errors, different ones
  each time; and VCE's TRAP command makes it wait until its interrupt is acknowledged, so there is none here
- `video_server.cpp` owns every buffer the card writes to, so a program that crashes can't leave it writing into freed VRAM
- `ci/gfx10_sim.sh` (Navi 14), `ci/gfx11_sim.sh`, `ci/gfx12_sim.sh` and `ci/polaris_video_sim.sh` run all of it against simulated cards and have ffmpeg read the streams; `ci/video_stream.sh` checks the
  reading of headers

### Navi 33 (RX 7600, RX 7600 XT, RX 7600M XT)

On an RX 7600 in a Raspberry Pi 5, all Metal checks pass and the macOS desktop runs over HDMI at 1080p60 (2027-01-02). DisplayPort is untested with a monitor: an EDID dummy didn't answer. Encoding and decoding H.264 and HEVC works at up to 4K. Sound and `gfx-reset` have run only against a simulated card (`ci/gfx11_sim.sh`). The tool takes PCI ID 7480 with the commands of Navi 32. `build.sh` compiles [gfx11.cpp](gfx11.cpp) a second time for it, with its own registers. Kernels for it come from `windfall-aco --gfx 1102`. The [porting guide](../docs/porting.md#example-navi-33-rx-7600-rx-7600m-xt-gpd-g1) lists how it differs from Navi 32, and what only a card can tell.

`--fw` needs these linux-firmware files: `psp_13_0_7_sos`, `smu_13_0_7`, `sdma_6_0_2` and `gc_11_0_2_` `pfp`, `me`, `mec`, `mes_2`, `mes1`, `imu` and `rlc`, `dcn_3_2_1_dmcub` for the display and `vcn_4_0_4` for `video` (each `.bin`). `windfall-amdgpu fw-check --chip navi33 --fw DIR` checks them without a card.

### Navi 14 (Radeon Pro W5500)

The tool accepts the W5500 alone (PCI ID 7341), with the commands of the RX 6700 XT. `build.sh` compiles [gfx10.cpp](gfx10.cpp) a second time for it, with GFX10.1's registers. Kernels and power management ran on a real W5500 under Linux ([PR 115](https://github.com/geerlingguy/windfall/pull/115) by Alex Ballas). On a Raspberry Pi 5, all Metal checks pass, and [two monitors at once](#several-monitors-at-once) work at 1080p60, over DisplayPort and through a passive HDMI adapter (2026-12-30). Sound plays over DisplayPort (2027-01-02).

Its display engine (DCN 2.0) has no firmware of its own, so the tool runs the VBIOS's command tables to set up the connectors. The card has four DisplayPorts and no HDMI.

`--fw` needs these linux-firmware files: `navi14_` `sos`, `smc`, `sdma`, `sdma1`, `rlc`, and the workstation cards' own `ce_wks`, `pfp_wks`, `me_wks`, `mec_wks` and `mec2_wks` (each `.bin`), and `vcn` for `video`. `windfall-amdgpu fw-check --chip navi14 --fw DIR` checks them without a card.

On Linux the tool also takes a card that `vfio-pci` holds, as for a virtual machine. That needs access to the card's group in `/dev/vfio`, but no root:

```sh
WINDFALL_PCI=0000:08:00.0 build/windfall-amdgpu gfx-test --fw DIR
```

If Linux can reset the card, it does so before and after each command, so `gfx-status`, `gfx-test` and `run-kernel` post it themselves, and `clocks` starts it. If it cannot, the tool says so, and a second `gfx-test` stops because the PSP already runs. `gfx-test` passed seven times out of seven on a W5500 in an x86 PC (2026-12-24), with the [vendor-reset](https://github.com/gnif/vendor-reset) module doing the resets; without that module it is untested.

Kernels for it come from `windfall-aco --gfx 10.1`, and both built-in ones pass on the W5500, no Mac needed:

```sh
build/windfall-aco/windfall-aco --builtin copy_bytes --gfx 10.1 -o copy.paco
WINDFALL_PCI=0000:08:00.0 build/windfall-amdgpu run-kernel copy.paco --check copy-bytes --fw DIR
```

Power management works as on the RX 6700 XT, with Navi 14's own power table and without the display's clocks. On the W5500 (105 W limit) the engine held about 1840 MHz under load for half a minute: 5.1 TFLOPS of multiply-adds at 90 W, 84 C hotspot, fan at 3400 rpm. The SMU raises the memory clock from 100 to 875 MHz when a kernel uses the memory (170 GB/s written, no errors in the samples checked); at rest the card takes 8 to 9 W, or 17 W with `--mclk-level max`. If a picture is on the display already, the memory clock is held at its highest, which has only run in the simulator.

One W5500 needs a higher lowest engine voltage than its power table's 700 mV. With the table as it is, the SMU stops answering as soon as it controls the memory clock (found with `--pp-step`), on the Ampere Altra and on the Pi, and with Linux's amdgpu on the Altra; another 6-pin cable changed nothing. So `gfx-init` and `power` raise it to 750 mV for every W5500, though another one works with its own table (above). Both machines then ran Blender and llama.cpp right at 1800 to 1900 MHz (2026-12-31). On the Pi the card idles at 7 W with a 1080p picture, and under a steady load its hotspot settles at 94 to 96 C, at the 105 W limit. After the SMU has stopped, only a power cycle brought the card back on the Altra, not a bus reset. Whether the card's power parts or contacts are at fault is open.

`gfx-init --no-pm` leaves the card at its boot clocks (300 MHz engine, 100 MHz memory), where Blender's benchmark scene took 201.6 s instead of 31.7 on the Altra. To look into the power management, `gfx-init` and `power` also take `--pp-step` (the SMU's features one by one), `--pp-pll` (the engine clock from its PLL), `--pp-soft-table` (the firmware's power table) and `--pp-patch OFFSET:HEX` (a 16-bit word of the table; 104 is the lowest engine voltage in quarters of a millivolt), and `power-tables` shows how the two tables differ.

Scratch memory (`COMPUTE_TMPRING_SIZE`) may serve 704 waves, 32 for each of the 22 compute units. With 2048 the card hangs in the first kernel with a small private array, such as Geekbench 7's Feature Matching.

RDNA1 can't be told a texture's row pitch. A texture on a buffer works only if its rows are its width rounded up to 256 bytes; any other `bytesPerRow` is refused.

### Navi 48 (RX 9070, RX 9070 XT)

An RX 9070 XT runs under macOS on an Ampere Altra (2026-12-24, `navi48-mac-1` to `-4`): the desktop on HDMI from boot, resolution changes, Metal compute with textures, apps' windows and power management, also after a cold start. The tool takes PCI ID 7550 with the same commands as Navi 32, and `fw-check --chip navi48`. A [DisplayPort monitor](#displayport) works at up to 3840x2160 and 60 Hz (2026-12-26), also after a replug; that code was checked step by step against Linux 6.18 and [AMDRadeonRDNA4](https://github.com/RX4Darwin/AMDRadeonRDNA4). Kernels for it come from `windfall-aco --gfx 12`. [gfx12.cpp](gfx12.cpp) follows Linux 6.18's amdgpu and takes the same steps as Navi 32. The differences:

- The security processor reserves its memory while the card boots; the tool asks where it is and stays below it.
- Page table entries have another format, and the clear state is a list that only the RLC reads.
- Compute shaders find their workgroup's number in `ttmp9` instead of an SGPR.
- The copy engines read VRAM as compressed when they use it without a page table: the data of a write came out as one repeated value. The two `COMP_EN` bits that are set in `SDMA0_DCC_CNTL` and `SDMA1_DCC_CNTL` have to be cleared.
- After `gfx-reset`, don't reset the bus above the card as well: its link stayed down until a power cycle. Removing the card from Linux and scanning the bus again is enough.
- The display engine is Navi 32's with more switches: each end of a link has its own clock and enable register, and the SMU says separately when a display clock is reached. HDMI needs the front end with its link's number, and the display firmware stops without 0x19f40 bytes of state. The settings come from recordings of amdgpu at 1920x1080 over HDMI and 3840x2160 over DisplayPort.
- Reading a monitor's modes needs the I2C block's own clock on for the port (`DC_I2C_DDCx_CLK_EN`).
- HDMI info frames are lost until the front end has its clock, so they are sent again once the link is connected. Without them the monitor clips dark grays.
- For a new mode, the timing generator has to stop before the link goes off. Otherwise HDMI sometimes stays black: 38 of 165 changes before, none of 400 after.
- The rows of a linear texture are aligned to 128 bytes, where older cards use 256.
- Until clock gating runs, the card draws 300 W with nothing to do. After a failed start the tool holds the engine clock at its lowest; with the start complete it idles at 9 to 10 W, and at 14 to 15 W with a desktop on HDMI (42 W with the memory clock held high).

`--fw` needs these linux-firmware files: `psp_14_0_3_sos`, `smu_14_0_3`, `sdma_7_0_1` and `gc_12_0_1_` `pfp`, `me`, `mec`, `uni_mes`, `imu` and `rlc`, and `dcn_4_0_1_dmcub` (each `.bin`).

It runs on a Raspberry Pi 5 too (2026-12-28): the desktop at 1920x1080 over HDMI and DisplayPort with a hardware pointer, sound over HDMI, Metal compute and apps' windows, at 12 to 15 W idle. There `gfx-init` runs the card's VBIOS first.

## Card recording

To draw the desktop on a Polaris card, Windfall needs answers recorded once from Linux's amdgpu with the same card model. `harness/astra-polaris record` in macos-on-ampere writes `build/polaris/DEVICE-REV.rec`, which works on both hosts. RDNA cards need none. Don't commit recordings, firmware or VBIOS dumps.

## Metal kernels

`windfall-aco` compiles a Metal kernel for the card: Windfall's AIR translator ([air2nir.c](../compiler/air2nir.c)) turns the kernel's AIR into NIR, and Mesa's ACO compiler, the back end of the RADV Vulkan driver, turns that into machine code. The Metal plug-in does the same at run time, with the same code as a library.

```sh
aco/build.sh
build/windfall-aco/windfall-aco --builtin fill_buffer -o fill.paco
```

| Option | |
|---|---|
| `--gfx N` | The card's generation: 8 (the default), 9 (without textures and samplers), 10.1, 10, 11 or 12 |
| `--air FILE --kernel NAME` | A kernel from an AIR file instead of a built-in one |
| `--local X,Y,Z` | The threadgroup size, 64,1,1 by default. It is fixed at compile time |
| `--nir`, `--disasm` | Print the NIR and the machine code |

The build takes a pinned Mesa archive with the patches in [mesa/patches](../mesa/patches), and LLVM from Homebrew. The kernel ABI is in [paco.h](paco.h): a kernel gets the address of a table with its buffers, textures and samplers in its first two user SGPRs, followed by the size of the grid.

`run-kernel` loads the result into the work area next to the ring and checks it. The `fill-buffer` check runs the kernel that `-[MTLBlitCommandEncoder fillBuffer:range:value:]` uses over eight byte ranges, from single bytes at odd offsets to 64 KiB, and compares every byte of a 128 KiB window with the expected result, so stray writes outside the range count as failures too. `--check copy-bytes` does the same for the `copy_bytes` kernel.

## Safety

The tool writes display-engine registers and runs VBIOS tables with no kernel driver arbitrating. A bad sequence can hang the card; if that happens, power-cycle the computer and the GPU dock. The Pi's kernel module lets an AMD card reach the Pi's memory (bus mastering) from boot on. On the other hosts a Navi card can't until `gfx-init` hands its ring to the kernel.

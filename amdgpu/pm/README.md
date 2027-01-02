# Power management for Polaris (SMU7) and Vega 10 (SMU9)

## Polaris

`gfx-init` turns on the SMC's dynamic power management the way amdgpu does: engine
and memory clock levels with their voltages, the VBIOS fan curve, power and
temperature limits. The code that builds the SMC's tables is Linux v6.18's
powerplay (`drivers/gpu/drm/amd/pm/powerplay`), unmodified. `fetch.sh` downloads
the files listed in `linux-v6.18.sha256` into `build/linux-pm-v6.18`, and
`../build.sh` compiles them.

- `windfall_pm.c`: stands in for amdgpu (device structure, CGS register access,
  ATOM entry points) and runs powerplay's init steps. See its header comment for
  what differs from amdgpu (no AVFS, no PCIe DPM, no display reported, PCIe
  width capped at the trained width).
- `shim/`: the kernel and amdgpu headers powerplay includes, reduced to what it uses.
- `windfall_pm_dump.c`: prints the PowerPlay levels and the DPM table sent to the SMC.
- `stubs_other.c`: symbols for SMU families and features that are not built.
- `pm_sim.c`, `pm_sim_atom.cpp`: an offline run against a VBIOS dump and a fake
  register file, to check table parsing without a card. `ci/pm_sim.sh [ROM]` builds and runs it.

`gfx-init --no-pm` skips power management (the card stays at its boot clocks).
Once DPM runs it stays on until the Pi reboots; a later `gfx-init` sees that and
leaves it alone.

## Vega 10

`vega10_pm.c` does the same with Linux's Vega 10 powerplay, unmodified too. `vega10_pm.h` has what the card's start
calls:

- `vega10_pm_start`: after the PSP has loaded the firmware and the data fabric's clock gating is on, before the RLC and
  the gfx ring start. It checks the VBIOS's tables, builds the SMU's table of clocks, voltages, limits and fan curve, turns
  DPM on and asks the SMU whether the limits run. The first message that the SMU refuses or doesn't answer ends the start.
- `vega10_pm_safe`: for a start that fails later. It holds the engine at its lowest clock, or says that it could not: a
  hung command processor at full clocks draws a lot of power. A failed `vega10_pm_start` has called it already.
- `vega10_pm_clocks`: prints engine and memory clock, load, the temperatures at the edge, the hotspot and in the HBM, fan
  speed and power, and holds or frees the clocks. The hotspot is much hotter than the edge under load.

The SMU runs the fan with the VBIOS's curve. BACO is not built, no display is reported. `WINDFALL_PM_TRACE=1` prints
every register write.

`vega10_pm_sim.c` runs all of it against a simulated card and a made-up VBIOS: a good card, then every message without an
answer or refused, broken cards, and wrong or missing bytes in the VBIOS's tables. After each failure the engine must be
at its lowest clock. `ci/pm_sim.sh "" vega10.rom` adds a run with a real card's VBIOS dump.

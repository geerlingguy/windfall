# Moving Malum (macos-on-ampere) onto Windfall

For the Ampere session. macos-on-ampere `b8e63fc` is the baseline; Windfall's first tree merges its GPU work
(`malum/malum-kext/polaris_accel.*`, `malum/altra-gpu/pectin/`) with the Pi's newer work.

## What changed for the Altra

- **ABI 1** (`include/windfall_abi.h`): selectors 0-8 keep the Altra's numbers (6 IDS, 7 MIRROR, 8 HOST). INFO
  returns 9 outputs: `[7]` = ABI version, `[8]` = `WF_CAP_*` bits. User space no longer assumes a host: the bundle
  skips cache maintenance when `WF_CAP_COHERENT` is set and uses the host window when `WF_CAP_HOST_WINDOW` is set;
  `pectin-amdgpu gfx-init` pins mclk only when `WF_CAP_MCLK_HIGH` is set (`--no-mclk-high` opts out).
- **Kernel module**: `kernel/windfall_accel.cpp` replaces `polaris_accel.cpp`. Its entry point is
  `windfall::publish(const windfall::Card &)` (same fields as the old `publish` arguments, in a struct).
  `hw_cursor()` and `flip()` are the same functions in namespace `windfall` (built with `WF_CAP_CURSOR_FLIP`).
- **Glue**: `hosts/malum/windfall_host_impl.hpp` is a DRAFT written from `polaris_accel.cpp`: caps
  HOST_WINDOW|COHERENT|IDS|MIRROR|CURSOR_FLIP|MCLK_HIGH, IOAccelerator only, kernel-programmed AGP, late post,
  IOGraphicsFamily loaded before registering, `altra::KextLock` held while registering, bus address = physical.
  Please check it, especially the log prefix and that nothing machine-specific is compiled in.
- **pectin-amdgpu**: one `amdgpu/build.sh` with modes `macos`, `malum` (zig, no SDK) and `linux` (sysfs). The
  Linux backend, `post`, `mirror`, `regs`, the chip list and refusal are all kept.
- **Metal bundle**: `metal/build-zig.sh` (needs `MALUM_METAL` = Malum's malum-metal directory for the arm64e slice).
  `metal/device.m` is now the Pi's newer one (heaps, host ring, async submission, etc.); `metal/sdk/` stubs may need
  more declarations for it. The Pi-only WindowServer compositor is behind `WINDFALL_COMPOSITOR` and is off for Malum.
- **radeonsi/**: winsys, patches and tests copied unmodified; the daemon-specific `build.sh`, `test/app.py` and
  `test/linux_source.py` were left in macos-on-ampere.

## Steps on the Malum side

1. Add Windfall as a submodule (e.g. `malum/windfall`), on the commit this PR merges.
2. In `build_malum_kext.py`: compile `windfall/kernel/windfall_accel.cpp` and `atom_bios.cpp` with
   `windfall/kernel`, `windfall/include` and `windfall/hosts/malum` on the include path; drop `polaris_accel.*`.
3. `gpu_pci_altra.cpp`: call `windfall::publish({nub, vram, vramSize, regs, regsSize, 0, device, revision,
   subsystem, rom, romBytes, hostPa, hostBytes})`; the renderer's `hw_cursor`/`flip` calls move to `windfall::`.
4. Point `malum/altra-gpu/build.sh` at `windfall/amdgpu/build.sh malum`, `windfall/aco/build.sh` and
   `windfall/metal/build-zig.sh`.
5. Acceptance on the Astra (from `docs/WINDFALL-HANDOFF.md`): `astra-pack --macos --desktop`, `astra-cycle`,
   `astra-desktop`, `astra-polaris install/start`, `si_probe.mac`, the `MALUM_GPU_SCANOUT=16` desktop, move.js
   57-58 fps, `client-run fill.paco`. Check that gfx-init prints the mclk pin line (it must on the Altra).

Report anything that breaks back to the Windfall repo as an issue or PR rather than patching a copy.

## Swapping in the RX 580 (8 GB, Polaris 10/20) on the Astra

Do the RX 460 on Windfall first, so a later failure is the card's, not the merge's. Then:

- **radeonsi recording**: `ac_pectin_drm.c` replays amdgpu's answers from `gpu.rec` (`astra-polaris record`,
  `test/si_probe.c`); they describe the RX 460 (chip, CUs, tiling registers). Record again under Linux with the 580.
  Better: one recording per PCI ID, and refuse to start when none matches.
- **VRAM window**: the renderer takes a 1 GB heap (`AC_PECTIN_HEAP_MB`) in the CPU-visible client area. With a
  256 MiB BAR it doesn't fit: check resizable BAR on the Astra, or lower the heap.
- **mclk pin** (`WF_CAP_MCLK_HIGH`): costs ~25 W idle on the 580; on the Pi's x1 dock the pinned 580 dropped off the
  bus. Watch it; `gfx-init --no-mclk-high` opts out.
- **Firmware and power**: `polaris10_*` firmware (the 460 uses `polaris11_*`); the 580's 8-pin PCIe power.

## The desktop renderer now lives in Windfall (Dec 21)

Jeff chose one copy of Malum's renderer for both hosts. `renderer/metal/` is macos-on-ampere `4524230`'s
`malum/malum-metal/` (plug-in `MalumAltraMetal.m`, `rwa/malum_gpud.c`, `rwa/malum_appd.c`), copied unmodified, plus
`renderer/altra-gpu/` (build.sh, plists, tests). Provenance: `renderer/PROVENANCE.md`.

- From now on, change the renderer and plug-in in Windfall (PR against Windfall master), not in
  `malum/malum-metal/`. Port anything newer than `4524230` over once.
- `renderer/build.sh [mac|zig] [--no-llvm]` builds `malum_gpud` and `rec_replay` on Windfall's own Mesa (26.3.2,
  radeonsi + ACO, no llvmpipe) with DarwinTV's AIR front end plus `radeonsi/air.patch`. Two compat edits for 26.3.2
  live in `radeonsi/build.sh` (`nir_parameter_out` -> `is_return`; no software winsys). The Astra's llvmpipe build
  (`renderer/altra-gpu/build.sh`, Mesa `a2ca0acb`) still works from the copy until the Astra moves over.
- Mesa fixes Windfall carries are listed in the README ("Changes to Mesa we carry"). The barrier fix (exit freeze
  with an empty shader cache) likely applies to the Astra's Mesa too.
- `si_probe.c` now needs Mesa 25.2+ (`pipe_framebuffer_state` embeds `pipe_surface`); `a2ca0acb` should be newer.
- Pi status: `renderer/` draws the Pi's desktop on the RX 460.
- Astra status (Dec 21, `d497b5c`, RX 580): `renderer/`, zig build, draws the desktop from boot: 1080p60, memory clock
  not pinned, nothing refused, warm-up 3.8 s (its own copy: 40 s). Replays match its own renderer but for rounding.
  Left to move and test there: the plug-in (`renderer/metal/MalumAltraMetal.m`, 8-bit video textures) and the kernel
  part's report of the newest desktop swap (SCANOUT).

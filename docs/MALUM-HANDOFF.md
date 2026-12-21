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

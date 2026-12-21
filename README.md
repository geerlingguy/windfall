# Windfall

A Metal driver for old AMD Polaris GPUs (GCN 4, gfx8: RX 460, RX 470/480, RX 570/580) under macOS on
hardware Apple never shipped them with. It is one tree for every host: Pectin on the Raspberry Pi 5 and
Malum on the Ampere Altra today, and any other macOS environment that can publish a PCI device.

Windfall grew out of two projects that wrote the same driver twice: the RX 460 and RX 580 work in
[geerlingguy/pectin](https://github.com/geerlingguy/pectin) and the RX 460 work in
[geerlingguy/macos-on-ampere](https://github.com/geerlingguy/macos-on-ampere). Neither host loads kexts
at run time, so the kernel half is compiled into each host's kernel image from this tree.

## Layout

| Path | What | Runs in |
|---|---|---|
| `include/windfall_abi.h` | The user-client interface: selectors, caps, map types (ABI 1) | everywhere |
| `kernel/` | `PectinPolarisAccelerator`: GFX ring, fences, VRAM and host memory allocation, ATOM BIOS interpreter | host kernel |
| `hosts/NAME/windfall_host_impl.hpp` | One glue header per host (see `kernel/windfall_host.hpp`) | host kernel |
| `amdgpu/` | `pectin-amdgpu`: posting, firmware, GFX ring bring-up, power management (Linux powerplay, fetched), display, desktop mirror | user space, root |
| `compiler/`, `aco/` | `pectin-aco` and `libpaco.a`: Metal AIR to NIR to Mesa ACO to GCN code | build host and the bundle |
| `metal/` | `PectinPolaris.bundle`, the Metal device, and `polaris-metal-test`; llama.cpp patches | Metal apps |
| `compositor/` | WindowServer compositor kernels (Pectin only; needs Pectin's mfws headers) | WindowServer |
| `radeonsi/` | Mesa radeonsi winsys for macOS (Malum's all-in-VRAM desktop) | Malum's renderer |
| `mesa/` | Patches to the pinned Mesa 26.3.2 | build |
| `ci/` | Host-independent checks GitHub Actions runs | CI |

## Hosts

Each host sets these in its glue header, and the kernel reports them in INFO so user space adapts:

| | Pectin, Pi 5 (BCM2712) | Malum, Ampere Altra |
|---|---|---|
| PCIe snoops CPU caches | no: user space cleans and invalidates (`dc civac`) | yes (`WF_CAP_COHERENT`) |
| GPU address of host RAM | `1 << 36 \| phys` | `phys` |
| Host memory | `HOSTALLOC`: 16 MiB contiguous regions | `HOST`: a 256 MiB window the loader reserves below 4 GiB |
| AGP aperture | `pectin-amdgpu gfx-init` | the kernel, at `HANDOFF` |
| Memory clock | left to DPM (pinned, the RX 580 dropped off the x1 bus and drew 25 W more) | pinned high (`WF_CAP_MCLK_HIGH`) |
| Service | IOGPU when IOGPUFamily is there | IOAccelerator |
| Posting | the kext, before publish | `pectin-amdgpu post`, after publish |
| Desktop | WindowServer compositor kernels + VRAM scanout | radeonsi renderer + cursor and flips |

## Build

```sh
amdgpu/build.sh            # pectin-amdgpu (macos on a Mac, linux elsewhere, malum with ZIG=zig)
aco/build.sh               # pectin-aco and libpaco.a; needs LLVM 21+, meson, ninja, mako
metal/build.sh             # PectinPolaris.bundle on a Mac (metal/build-zig.sh without Apple's SDK)
ci/kernel/build.sh         # the kernel module for every host configuration, against stub KPIs
ci/pm_sim.sh [ROM]         # power management against a simulated register file and a VBIOS dump
```

A host builds `kernel/windfall_accel.cpp` and `kernel/atom_bios.cpp` with `kernel/`, `include/` and its
glue header on the include path, then calls `windfall::publish()` from its PCI driver.

GPU firmware, VBIOS dumps and recordings are downloaded or captured on the machine and never committed.

## Licensing

The repository is GPL-3.0-or-later (`LICENSE`). Code that is linked into Apple's kernel or processes
(the kernel module, the Metal bundle, the radeonsi winsys and the headers they share) is MIT
(`LICENSE-MIT`), marked with SPDX lines. See `ACKNOWLEDGMENTS.md` for the projects Windfall learns
from or downloads.

## Provenance

Imported from pectin `53ba281` (Pi 5 tip `d3a6bc8`) and merged with macos-on-ampere `b8e63fc`
(its copy of pectin `58abd00` plus the Altra's changes).

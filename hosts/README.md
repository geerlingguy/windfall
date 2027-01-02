# Hosts

Each host sets these in its glue header, and the kernel reports them in INFO so user space adapts:

| | Pectin, Pi 5 (BCM2712) | Malum, Ampere Altra |
|---|---|---|
| PCIe snoops CPU caches | no: user space cleans and invalidates (`dc civac`) | yes (`WF_CAP_COHERENT`) |
| GPU address of host RAM | `1 << 36 \| phys` | `phys` |
| Host memory | `HOSTALLOC`: 16 MiB contiguous regions | `HOST`: a 256 MiB window the loader reserves below 4 GiB |
| AGP aperture | `windfall-amdgpu gfx-init` | the kernel, at `HANDOFF` |
| Service | IOGPU when IOGPUFamily is there | IOAccelerator |
| Posting | the kext, before publish; Navi: `windfall-amdgpu gfx-init` | `windfall-amdgpu post`, after publish |
| Desktop | radeonsi renderer behind a switch, else the Pi's GPU; VRAM scanout | radeonsi renderer + cursor and flips |

The Altra column is the kernel that compiles Windfall in (`malum/`). With an add-on slot, `hosts/pi5/build.sh OUT altra`
builds a module for it instead (`altra/`): the host finds the card and describes it in `addon_host.card`. The module has
no screen copy, hardware pointer or VGA, and the displays only if the host has `addon_host`'s functions for them. It has
not run on an Altra yet.

A host without the slot builds `kernel/windfall_accel.cpp` and `kernel/atom_bios.cpp` with `kernel/`, `include/` and its
glue header on the include path, then calls `windfall::publish()` from its PCI driver.

A stock Mac can't take a kernel module: [mac/](mac/README.md) has a driver extension with the same interface.

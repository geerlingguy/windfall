<!-- SPDX-License-Identifier: MIT -->
# Where renderer/ comes from

Copied unmodified from [macos-on-ampere](https://github.com/geerlingguy/macos-on-ampere) `4524230` (Dec 21, 2026):

| Here | There | Origin |
|---|---|---|
| `metal/` | `malum/malum-metal/` | Project Malum (MIT, © 2026 cam396, `LICENSE-ProjectMalum`), with the Ampere session's MIT changes listed in its `malum/README.md` |

`metal/MalumAltraMetal.m` is the Metal plug-in WindowServer and apps load; `metal/rwa/malum_gpud.c` is the out-of-process
renderer (AIR to NIR to Mesa: llvmpipe or radeonsi); `metal/rwa/malum_appd.c` serves app Metal. Later commits adapt
them for both hosts; this commit is the unchanged copy.

macos-on-ampere has since removed `malum/malum-metal/` and builds from `metal/` here. Its llvmpipe build and launchd
jobs stay there (`malum/altra-gpu/`).

Windfall's own additions: `metal/rwa/malum_mirror.h` (with its hook in `malum_gpud.c`, under `WINDFALL_MIRROR`),
`metal/windfall_desktop.h` and the `WINDFALL_HOST_PECTIN` parts of `MalumAltraMetal.m`, `desktop/` and `test/cmptex.py`.

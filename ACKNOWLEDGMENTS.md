# Acknowledgments

- **Linux amdgpu** (MIT parts only): `atom.c`'s design informs `kernel/atom_bios.cpp`; register offsets come from
  the MIT-licensed `dce_11_2`, `gfx_8_0`, `gmc_8_1`, `smu_7_1` headers. SMU7 powerplay (`drivers/gpu/drm/amd/pm`,
  MIT) is downloaded at build time by `amdgpu/pm/fetch.sh`, checksummed, and compiled unmodified.
  `amdgpu/gfx10.cpp` follows the start sequence of amdgpu's Navi 22 code (PSP, memory hubs, GFX10, MIT) and includes its
  register, PSP and packet headers, downloaded the same way.
  `amdgpu/navi_video.inc` follows its VCN 4.0 code the same way.
- **libdrm** `amdgpu.ids` (MIT): marketing names by PCI ID and revision.
- **Mesa** (MIT): NIR, ACO, addrlib and radeonsi, from the pinned 26.3.2 release with the patches in `mesa/`.
  `amdgpu/vcn_encode.hpp` follows radeonsi's video encoder code.
- **nvenc** (github.com/mickys/nvenc, MIT) and WebKit's `CMBaseObjectSPI.h`: what a VideoToolbox encoder looks like, for
  `video/encoder_mac.cpp`.
- **Project Malum** (github.com/Cam396/ProjectMalum): the arm64e slice method and the macOS-without-SDK build ideas
  used by `metal/build-zig.sh`.
- **tinygrad** (github.com/tinygrad/tinygrad, MIT): TinyGPU showed how a driver extension for a graphics card is built,
  signed and installed, for `hosts/mac/`.
- **Pectin** (github.com/Cosmo/pectin) and **macos-on-ampere**: the hosts Windfall came from.

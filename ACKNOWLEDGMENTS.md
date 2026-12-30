# Acknowledgments

- **Linux amdgpu** (MIT parts only): `atom.c`'s design informs `kernel/atom_bios.cpp`; register offsets come from
  the MIT-licensed `dce_11_2`, `gfx_8_0`, `gmc_8_1`, `smu_7_1` headers. SMU7 powerplay (`drivers/gpu/drm/amd/pm`,
  MIT) is downloaded at build time by `amdgpu/pm/fetch.sh`, checksummed, and compiled unmodified.
  `amdgpu/gfx10.cpp` follows the start sequence of amdgpu's Navi 22 code (PSP, memory hubs, GFX10, MIT) and includes its
  register, PSP and packet headers, downloaded the same way.
  `amdgpu/navi_video.inc` follows its VCN 4.0 and 5.0 code the same way.
- **Alex Ballas** contributed the Navi 14 (Radeon Pro W5500) start, kernels and power management ([#115](https://github.com/geerlingguy/windfall/pull/115)).
- **libdrm** `amdgpu.ids` (MIT): marketing names by PCI ID and revision.
- **nouveau** (Linux, `drivers/gpu/drm/nouveau`, MIT) and Nvidia's headers in it (MIT, copyright (c) NVIDIA CORPORATION):
  `nvidia/gsp.cpp` follows its start sequence for the GSP firmware, and `nvidia/gsp_abi.hpp` has the layouts.
  `nvidia/compute.cpp` follows its channels, contexts and page tables, with the layouts in `nvidia/rm_abi.hpp`.
- **NAK**, Mesa's shader compiler for Nvidia cards (MIT): it compiled `nvidia/shaders/collatz.hpp`, and the launch description in
  `nvidia/compute.cpp` has the same contents as Mesa's.
- **tinygrad** (MIT): its user-space driver showed that this works without a kernel driver, and served as a second source.
  `nvidia/compute.cpp` opens the video decoder's channel the way it does, and `nvidia/nvdec.hpp` has its extra buffer for Blackwell.
- **open-gpu-doc** (github.com/NVIDIA/open-gpu-doc, MIT, copyright (c) NVIDIA CORPORATION): the video engines' structures and methods,
  in `nvidia/video_abi.hpp`.
- **Mesa** (MIT): NIR, ACO, addrlib and radeonsi, from the pinned 26.3.3 release with the patches in `mesa/`.
  `amdgpu/vcn_encode.hpp` follows radeonsi's video encoder code, and `amdgpu/vcn_decode.hpp` its `ac_vcn_dec.c`.
- **nvenc** (github.com/mickys/nvenc, MIT) and WebKit's `CMBaseObjectSPI.h` and `VTVideoDecoderSPI.h`: what a VideoToolbox
  encoder and decoder look like, for `video/encoder_mac.cpp` and `video/decoder_mac.cpp`. `nvidia/nvdec.hpp` and `nvidia/nvenc.hpp`
  follow the first one's setup of Nvidia's video engines, and `nvidia/nvenc_controls.hpp` has values that it recorded.
- **AMDRadeonRDNA4** (github.com/RX4Darwin/AMDRadeonRDNA4, BSD 3-Clause, copyright (c) 2026 Sunneva N. Mariu): its
  measurements of queues on an RX 9070 XT (`docs/mes-plan.md`, `docs/gpu-parallel-plan.md`) decided the design in
  [docs/gpu-queues.md](docs/gpu-queues.md), and its record of what Linux does on DCN 4.0.1 is what the RX 9070 XT's
  DisplayPort code was checked against. No code of it is used.
- **Project Malum** (github.com/Cam396/ProjectMalum): the arm64e slice method and the macOS-without-SDK build ideas
  used by `metal/build-zig.sh`.
- **tinygrad** (github.com/tinygrad/tinygrad, MIT): TinyGPU showed how a driver extension for a graphics card is built,
  signed and installed, for `hosts/mac/`.
- **Pectin** (github.com/Cosmo/pectin) and **macos-on-ampere**: the hosts Windfall came from.
- **AMDRadeonRDNA4** (github.com/RX4Darwin/AMDRadeonRDNA4): showed that Metal's ray queries work in software on these cards.
  `renderer/metal/rwa/malum_rays.h` and `radeonsi/air-rays.patch` are written from scratch.

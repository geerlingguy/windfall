# Nvidia cards (work in progress)

`windfall-nvidia` starts an Nvidia RTX 30 series card without a driver, the way `windfall-amdgpu` does for AMD cards.
The first card is the RTX 3060 12GB (GA106): on 2026-12-26 its firmware started in 1.85 s and stopped again, on an
Ampere Altra's Linux. Other GA10x cards are untested.
It can also run a compute shader (`compute`): all results were right in 3 of 3 runs on the same card and day.
It does not draw anything. There is a macOS build, which has not run on a card yet.

These cards carry a processor (GSP) that runs Nvidia's signed firmware, which looks after clocks, power, fans and memory.
The tool does what a driver does to get that firmware going:

1. reads the VBIOS from the card's flash and takes the signed program FWSEC out of it;
2. runs FWSEC on the GSP, which protects a part of VRAM (WPR2);
3. runs `booter_load` on SEC2, which checks the GSP firmware and copies it there from host memory;
4. talks to the firmware through two message queues in host memory, until it says it is ready;
5. asks what the card is, then stops the firmware and gives the protected VRAM back.

`compute` goes on after step 4: it makes page tables in VRAM, gives the firmware the memory it wants for a graphics context,
opens a channel (a ring of commands in host memory), and sends fences and a small shader through it. The shader counts
Collatz steps for up to 65,536 numbers, from and to host memory and VRAM, and the CPU checks every result.

| File | |
|---|---|
| `gsp.cpp`, `gsp.hpp` | The steps above, for any host: registers and memory come through `Bus` |
| `gsp_abi.hpp` | What firmware 570.144 expects in memory |
| `compute.cpp`, `compute.hpp` | Page tables, a channel and compute shaders |
| `rm_abi.hpp` | The firmware's calls for that |
| `shaders/` | The test shader, compiled with Mesa's NAK. `generate.sh` makes `collatz.hpp`; the build doesn't need Mesa |
| `windfall_nvidia.cpp` | The command line tool, with its Linux backend |
| `kext_bus.hpp` | Its macOS backend, through the kernel's `WindfallAccelerator` |
| `gsp_sim.cpp` | The simulated card, `ci/nvidia_sim.sh` runs it |
| `test-linux.sh` | The test on a real card |

## Test on a card

On the machine's Linux, with the card in. Nothing is written to the card's flash.

```sh
nvidia/fetch_firmware.sh ~/nvidia-fw
sudo nvidia/test-linux.sh record ~/nvidia-out
sudo nvidia/test-linux.sh start ~/nvidia-out ~/nvidia-fw     # ends with PASS or FAIL
sudo nvidia/test-linux.sh compute ~/nvidia-out ~/nvidia-fw   # the same with the shader
sudo nvidia/test-linux.sh restore ~/nvidia-out
```

`start` and `compute` work with physical addresses, so they switch the card's IOMMU group to `identity` while they run. A card can
write to any memory then. The tool stops the firmware and turns the card's DMA off before it gives its memory back, also after an
error or Ctrl-C. If it is killed, its memory stays reserved until the card has been reset.

### macOS (untested)

On the Altra, macos-on-ampere's kernel part gives `WindfallAccelerator` the card. The tool needs a payload made for this card,
because the register window of an Nvidia card is larger (16 MiB). Build it on Linux and run it on macOS as root:

```sh
ZIG=path/to/zig nvidia/build.sh malum windfall-nvidia.mac
sudo ./windfall-nvidia.mac identify
sudo ./windfall-nvidia.mac compute FWDIR
```

It takes its memory from the kernel's host window, which nothing else uses while this card is in. macOS can't reset the card
yet: if a run ends with "NOT stopped cleanly" or is killed, restart the machine before the next one.

# Nvidia cards (work in progress)

`windfall-nvidia` starts an Nvidia RTX 30 series card without a driver, the way `windfall-amdgpu` does for AMD cards.
The first card is the RTX 3060 12GB (GA106): on 2026-12-26 its firmware started in 1.85 s and stopped again, on an
Ampere Altra's Linux. Other GA10x cards are untested.
It does not draw anything, and it does not run on macOS yet.

These cards carry a processor (GSP) that runs Nvidia's signed firmware, which looks after clocks, power, fans and memory.
The tool does what a driver does to get that firmware going:

1. reads the VBIOS from the card's flash and takes the signed program FWSEC out of it;
2. runs FWSEC on the GSP, which protects a part of VRAM (WPR2);
3. runs `booter_load` on SEC2, which checks the GSP firmware and copies it there from host memory;
4. talks to the firmware through two message queues in host memory, until it says it is ready;
5. asks what the card is, then stops the firmware and gives the protected VRAM back.

| File | |
|---|---|
| `gsp.cpp`, `gsp.hpp` | The steps above, for any host: registers and memory come through `Bus` |
| `gsp_abi.hpp` | What firmware 570.144 expects in memory |
| `windfall_nvidia.cpp` | The command line tool, with a Linux backend |
| `gsp_sim.cpp` | The simulated card, `ci/nvidia_sim.sh` runs it |
| `test-linux.sh` | The test on a real card |

## Test on a card

On the machine's Linux, with the card in. Nothing is written to the card's flash.

```sh
nvidia/fetch_firmware.sh ~/nvidia-fw
sudo nvidia/test-linux.sh record ~/nvidia-out
sudo nvidia/test-linux.sh start ~/nvidia-out ~/nvidia-fw     # ends with PASS or FAIL
sudo nvidia/test-linux.sh restore ~/nvidia-out
```

`start` works with physical addresses, so it switches the card's IOMMU group to `identity` while it runs. A card can
write to any memory then. The tool stops the firmware and turns the card's DMA off before it gives its memory back, also after an
error or Ctrl-C. If it is killed, its memory stays reserved until the card has been reset.

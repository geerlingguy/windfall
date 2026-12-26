# Windfall on a stock Mac

For an Apple silicon Mac with the card in a Thunderbolt or USB4 dock: Metal compute, not the desktop. **Runs on an M4
Mac mini** (macOS 27.2.1, RX 9070 XT in an ADT-UT3G dock): `start` and all 135 checks of `test` passed on 2026-12-26.
The other cards, long loads and sleep are untested there. Pectin and Malum have Windfall's driver in their own kernel;
a stock Mac can't, so here the same interface ([windfall_abi.h](../../include/windfall_abi.h)) is a DriverKit
extension, and `windfall-amdgpu` and the Metal device work on it as they are.

**Needs:** macOS 26 or later, an RX 9070 XT, PRO W7700 or RX 6700 XT, and a dock that passes PCIe through (an ADT-UT3G
does; comma.ai's chestnut, as shipped, does not), with a power supply that is enough for the card.

## Install

`hosts/mac/package.sh` builds `build/windfall-mac.tar.gz` on a Mac with Xcode; the "Mac extension" workflow has it as an
artifact (a zip around the tar.gz). The extension is signed ad hoc, and macOS loads such a driver only with System
Integrity Protection (SIP) off. Leave SIP off only for the test:

1. Shut the Mac down, hold the power button until the startup options appear, then Options, Utilities, Terminal:
   `csrutil disable`, and restart.
2. Run `./windfall-mac install` and allow Windfall in System Settings, General, Login Items & Extensions, Driver
   Extensions.
3. Switch the dock's power on, then connect it. `./windfall-mac status` says whether the driver has the card.
4. Run `./windfall-mac start VBIOS`. The Mac doesn't run the card's VBIOS, so this needs a copy. On Linux:
   `cd /sys/bus/pci/devices/ADDRESS; echo 1 >rom; cat rom >/root/vbios.bin; echo 0 >rom` (as root).
5. Run `./windfall-mac test`.

Afterwards run `./windfall-mac uninstall`, then `csrutil enable` in Recovery the same way, and restart.
`csrutil status` should say `enabled`.

## Good to know

- **While it is installed, any program on the Mac can control the card.** A driver extension can't ask whether a client is
  root. The card reaches only the memory the driver gave it: the Mac's IOMMU stops everything else.
- If `start` fails half-way, switch the dock's power off and on before the next try: the card's security processor starts
  once per reset.
- Unplugging the dock ends the programs that use the card. Keep the Mac awake (`caffeinate`): sleep is not handled.
- Only one driver can have the card. Uninstall tinygrad's TinyGPU extension first; with SIP off,
  `sudo systemextensionsctl uninstall 9YG3G8543N org.tinygrad.tinygpu.driver2` does it.
- `status` says "No card has the driver" although the dock is connected: check the card's own power cables first.
- The M4 mini maps 256 MiB of the RX 9070 XT's memory, which is enough: Metal can use 15.2 GiB of it.
- Log: `log stream --predicate 'eventMessage CONTAINS "windfall:"'`.
- Metal lists the card to no app. `./windfall-mac run PROGRAM` adds it to one program's list, by a library that macOS loads
  into it ([metal_devices.m](metal_devices.m)). macOS ignores the library in its own programs and in apps with the hardened
  runtime. llama.cpp works this way, with [Windfall's patch](../../metal/llama.cpp):
  `WINDFALL_DEFAULT_DEVICE=1 ./windfall-mac run llama-bench -m MODEL -ngl 99`.

## Files

- [accel.hpp](accel.hpp): the ring, the fences and the allocator, as in `kernel/windfall_accel.cpp`, without DriverKit.
  [test.sh](test.sh) runs it against a made-up card on any computer.
- [dext/](dext/): the driver around it: BARs, host window, bus mastering (off until `gfx-init` hands over the ring).
- [app/](app/): `Windfall.app`, which macOS wants around a driver extension.

The way the extension is built, signed and installed follows tinygrad's TinyGPU (MIT).

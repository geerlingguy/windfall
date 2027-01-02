# Building and testing

The [releases](https://github.com/geerlingguy/windfall/releases/latest) have a finished package for Apple silicon Macs. Build it yourself to change something. For the Raspberry Pi 5 you always build the package, and [macOS on Ampere](https://github.com/geerlingguy/macos-on-ampere) builds Windfall for the Ampere Altra.

## Mac package

On an Apple silicon Mac with Xcode (the Command Line Tools aren't enough):

```sh
brew install llvm lld meson ninja rust bindgen cbindgen    # the last three only for Nvidia cards
python3 -m pip install --user --break-system-packages mako pyyaml packaging
hosts/mac/package.sh        # build/windfall-mac.tar.gz
```

This leaves out `draw`. `hosts/mac/package.sh --3d` includes it and needs [more tools](../hosts/mac/package.sh).

## Raspberry Pi 5 package

[The main README](../README.md#raspberry-pi-5-pectin-or-malum) has the steps. An RTX card also needs `rust`, `bindgen` and `cbindgen` from Homebrew, and its renderer for apps `libclc`, `spirv-llvm-translator`, `spirv-tools`, `bison` and `flex`.

## Single parts and tests

The simulators need no card, and run on Linux too.

```sh
amdgpu/build.sh            # windfall-amdgpu (macos on a Mac, linux elsewhere, malum with ZIG=zig)
aco/build.sh               # windfall-aco and libpaco.a; needs LLVM 21+, meson, ninja, mako
package/build.sh           # the Pi 5 package on a Mac: everything here and the kernel module
metal/build.sh             # WindfallMetal.bundle on a Mac (metal/build-zig.sh without Apple's SDK)
ci/kernel/build.sh         # the kernel module for every host configuration, against stub KPIs
ci/pm_sim.sh [ROM]         # Polaris power management against a simulated register file and a VBIOS dump, and
                           # Vega 10's against simulated cards, good and broken
ci/gfx9_sim.sh             # Vega 10 bring-up and run-kernel against a simulated card
ci/gfx10_sim.sh            # Navi 22 and Navi 14 bring-up against simulated cards
ci/gfx11_sim.sh            # the same for Navi 32 and Navi 33
ci/gfx12_sim.sh            # the same for Navi 48
ci/dce11_sim.sh            # displays on Polaris cards
ci/polaris_video_sim.sh    # video on Polaris cards
ci/nvidia_sim.sh           # Nvidia cards; build with nvidia/build.sh first
ci/intel_sim.sh            # Intel cards: a first look and the start of their firmware
ci/hda_sim.sh              # sound
ci/kernel/turns_test.sh    # how programs take turns on the card
ci/video_stream.sh         # what the video decoder reads from a stream's headers
radeonsi/build.sh linux    # radeonsi for Linux, run against a stand-in for the Navi 22 card
```

On a pull request, GitHub runs only the parts that its files can affect (`ci/changed.sh`), and the Mac package waits until the pull request is ready for review, unless it changes `hosts/mac`. After a merge, `master` runs everything.

[radeonsi/README.md](../radeonsi/README.md#changes-to-mesa-we-carry) lists our changes to Mesa.

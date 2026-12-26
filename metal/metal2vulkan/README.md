# Checking Metal results with metal2vulkan's cases

[metal2vulkan](https://github.com/steelbrain/metal2vulkan) has small Metal shaders with fixed inputs, and the output of
each on an M3 Max. Run them on a Windfall Metal device to find wrong results. It isn't an official conformance test.
For the reasons and the risks, see [issue 114](https://github.com/geerlingguy/windfall/issues/114).

`corpus-metal.patch` lets its `corpus-metal` tool run without an Apple GPU, and pick a device by part of its name or
class with `M2V_METAL_DEVICE`. `cases.py` picks the cases whose shaders are public, and compares a run with the M3 Max.

## Run

The Mac under test needs Rust (rustup), Xcode and Apple's Metal toolchain.

```sh
git clone https://github.com/steelbrain/metal2vulkan
cd metal2vulkan
git checkout b9a53082df8e6e95a979919c80d7e5118435c8ef
git apply ../windfall/metal/metal2vulkan/corpus-metal.patch
cargo build --release -p metal2vulkan-validation --bin corpus-metal

export M2V_METAL_DEVICE=AppDevice # or WindfallDevice
target/release/corpus-metal --identity # prints the device it found, and runs nothing on it

cases=../windfall/metal/metal2vulkan/cases.py
target/release/corpus-metal --batch --device-type gpu --environment-id windfall-app --out ../m2v-app \
  $(python3 $cases list . simple 20)
python3 $cases report . ../m2v-app
```

### Without Xcode

With only the Command Line Tools (on a Pi with Pectin, for example), these scripts do the same. They use LLVM 14 and
macOS's own compiler in place of Apple's Metal tools, and put everything in `~/m2v`.

```sh
./setup.sh                            # once: downloads and builds
./run.sh identity AppDevice
./run.sh simple AppDevice 20
python3 cases.py report ~/m2v/src ~/m2v/runs/AppDevice-simple
```

Use another `--out` folder for each device and build. The same command again runs only the cases that haven't finished.

### The conformance suite

metal2vulkan also has about 3,550 Metal programs with what an M3 Max answered: passes, copies, textures, samplers and
indirect commands, not only shaders. This runs them, without Xcode, in `~/m2v/conformance`:

```sh
./conformance.sh AppDevice ~/m2v/conformance-app.tsv
```

It prints how many cases ended with each verdict, and writes one line for each case. `exact`, `announced` (a difference
the suite allows) and `skipped` are fine. `divergent` is another result, `refused` an error. `fault` and `ended` stopped
the program, which goes on with the next case. After a `hang` the run stops: check the card first, then give the same
command again. On a Pi, run `sudo windfall apps conformance` first, and `sudo windfall apps off` afterwards.

### Groups of the older cases

| Group | Cases | What they are |
|---|---:|---|
| `simple` | 289 | Compute with buffers only, no loops |
| `compute` | 640 | The other compute cases |
| `graphics` | 233 | Vertex and fragment. The compute device refuses them |
| `mesh` | 15 | Mesh and object shaders |
| `out-of-bounds` | 62 | Reads or writes outside a resource on purpose. Leave them for last |

## Results

- **match**: the same bytes as the M3 Max, three times.
- **different result**: the shader ran and gave other bytes, none, or not the same each time. Some float math may differ
  between AMD and Apple GPUs without being a bug.
- **refused**: an error. Often a feature that Windfall leaves out.
- **crash or hang**: the batch stops after a hang and leaves a file that blocks further runs. Its message names the
  file; delete it once the card works again. A hung shader can stop the whole desktop.

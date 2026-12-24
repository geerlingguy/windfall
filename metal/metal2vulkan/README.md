# metal2vulkan's test cases on Windfall

[metal2vulkan](https://github.com/steelbrain/metal2vulkan) has 1,239 public shader cases with the exact output of each on
an Apple M3 Max. These scripts run them on Windfall's Metal devices and list the differences
([issue 114](https://github.com/geerlingguy/windfall/issues/114)). metal2vulkan is downloaded, not copied into this
repository.

On a Mac with the Command Line Tools (Xcode isn't needed):

```sh
./setup.sh                          # once: downloads and builds everything in ~/m2v
./run.sh compute default 20         # the 20 simplest compute cases on the device apps use
./run.sh compute headless 20        # the same on the compute device
python3 cases.py compare ~/m2v/src ~/m2v/runs/default-compute
```

Run the groups in this order: `compute`, `fragment`, `vertex`, `mesh`, `out-of-bounds`. The last one reads and writes
past its buffers on purpose. A batch stops at the first hang. To go on, make the card usable again and remove
`~/.local/state/m2v-gpu/hang`.

The comparison is byte for byte. `close` means that every differing 32-bit word is at most 4 steps from the expected
one, read as a float, which is often only rounding. It can't tell integers from floats, so check those by hand.

| File | What it does |
|---|---|
| `metal2vulkan.patch` | Lets `corpus-metal` choose the Metal device, and run without Xcode or an Apple GPU |
| `air-tool.py` | Stands in for `metal-as`, `metal-opt`, `metallib` and `metal`, with LLVM 14 |
| `compile-air.m` | Compiles Metal source to AIR with the compiler in macOS |
| `cases.py` | Chooses the cases and compares the results |

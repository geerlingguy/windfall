#!/bin/bash
# SPDX-License-Identifier: MIT
# Host test of a kernel with 9,000 blocks, mostly for Nvidia cards, after aco/build.sh: compiling it takes less than 350 MiB of memory.
# With sets of live values that grow with blocks times values it took 616 (mesa/patches/nak-live-sets.patch). Then the same with 1,200
# values more, that all blocks only pass on and that don't fit in registers: they took 1705 (mesa/patches/nak-next-uses.patch).
# And with 3,000 for AMD cards: they took 4324, with a hash set entry for each pair of them and all of a block's maps kept (mesa/patches/aco-spill-pairs.patch). No GPU needed.
# Usage: LLVM_CONFIG=llvm-config-21 aco/test/large.sh
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="${WINDFALL_ACO_BUILD:-$HERE/../../build/windfall-aco}"
BIN="$("${LLVM_CONFIG:-llvm-config}" --bindir)"
grep -q /libnak.a "$ROOT/mesa.libs" || { echo "skipped: this build has no compiler for Nvidia cards"; exit 0; }
OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT

for held in 0 1200 3000; do
python3 - "$HERE/addresses.ll" "$OUT/large$held.ll" "$held" <<'PY'
import sys

COUNT, HELD = 3000, int(sys.argv[3])
source = open(sys.argv[1]).read()
at = source.index("!air.kernel")
code = ["define void @large(ptr addrspace(2) %args, ptr addrspace(1) %o, i32 %i) {",
        "  %n = zext i32 %i to i64",
        "  %b0 = getelementptr inbounds i32, ptr addrspace(1) %o, i64 %n",
        "  %v0 = load i32, ptr addrspace(1) %b0, align 4"]
for k in range(HELD):
    code += [f"  %p{k} = getelementptr inbounds i32, ptr addrspace(1) %b0, i64 {5000 + k}", f"  %w{k} = load i32, ptr addrspace(1) %p{k}, align 4"]
code += ["  br label %h1"]
for k in range(1, COUNT + 1):  # if (v > 7k) { 24 values; store one, keep one }
    a, b = f"%v{k - 1}", f"%v{max(0, k - 7)}"
    code += [f"h{k}:", f"  %c{k} = icmp ugt i32 {a}, {k * 7}", f"  br i1 %c{k}, label %t{k}, label %j{k}", f"t{k}:",
             f"  %x{k}_0 = mul i32 {a}, {b}"]
    code += [f"  %x{k}_{m} = {'add' if m % 2 else 'xor'} i32 %x{k}_{m - 1}, {('%i', b, a)[m % 3]}" for m in range(1, 24)]
    code += [f"  %q{k} = getelementptr inbounds i32, ptr addrspace(1) %b0, i64 {k}",
             f"  store i32 %x{k}_20, ptr addrspace(1) %q{k}, align 4", f"  br label %j{k}", f"j{k}:",
             f"  %v{k} = phi i32 [ {a}, %h{k} ], [ %x{k}_23, %t{k} ]", f"  br label %{f'h{k + 1}' if k < COUNT else 'end'}"]
code += ["end:"] + [f"  store i32 %w{HELD - 1 - k}, ptr addrspace(1) %p{k}, align 4" for k in range(HELD)]
code += [f"  store i32 %v{COUNT}, ptr addrspace(1) %b0, align 4", "  ret void", "}"]
listed = source[at:].replace("!16, !17}", "!16, !17, !18}", 1)
assert listed != source[at:]
open(sys.argv[2], "w").write(source[:at] + "\n".join(code) + "\n" + listed + "\n!18 = !{ptr @large, !10, !11}\n")
PY
"$BIN/llvm-as" "$OUT/large$held.ll" -o "$OUT/large$held.air"
done
python3 - "$ROOT/windfall-aco" "$OUT/large" <<'PY'
import resource
import subprocess
import sys

failed = False
for held, most, cards in (0, 350, ("sm86", "sm120")), (1200, 550, ("sm86", "sm120")), (3000, 800, ("12",)):
    for gfx in cards:
        run = subprocess.run([sys.argv[1], "--gfx", gfx, "--air", f"{sys.argv[2]}{held}.air", "--kernel", "large", "--local", "64,1,1",
                              "-o", sys.argv[2] + ".paco"], capture_output=True)
        # the largest so far, so the kernels go from small to large
        peak = resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss // (1 << 20 if sys.platform == "darwin" else 1 << 10)
        good = run.returncode == 0 and peak < most
        print(f"large, {held} values held ({gfx}): {'PASS' if good else 'FAIL'}, at most {peak} MiB")
        if run.returncode:
            print((run.stdout + run.stderr)[-500:])
        failed |= not good
sys.exit(failed)
PY

#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compare two MALUM_GPU_DUMP folders: cmptex.py REFERENCE TEST [TOLERANCE]
Each ID.bin is u32 w, h, bpp, fmt then rows. A pixel differs when any byte is off by more than TOLERANCE (default 2)."""
import os, struct, sys

def load(path):
    with open(path, "rb") as f:
        data = f.read()
    w, h, bpp, fmt = struct.unpack_from("<4I", data)
    return (w, h, bpp, fmt), memoryview(data)[16:]

def compare(a, b, bpp, tol, row):
    bad = worst = 0
    for r in range(0, len(a), row):
        if a[r:r + row] != b[r:r + row]:
            bad, worst = (x + y if k == 0 else max(x, y) for k, (x, y) in
                          enumerate(zip((bad, worst), compare_row(a[r:r + row], b[r:r + row], bpp, tol))))
    return bad, worst

def compare_row(a, b, bpp, tol):
    bad = worst = 0
    for i in range(0, len(a), bpp):
        d = max(abs(x - y) for x, y in zip(a[i:i + bpp], b[i:i + bpp]))
        if d > tol:
            bad += 1
        worst = max(worst, d)
    return bad, worst

def main():
    ref, test = sys.argv[1], sys.argv[2]
    tol = int(sys.argv[3]) if len(sys.argv) > 3 else 2
    names = sorted(n for n in os.listdir(ref) if n.endswith(".bin"))
    same = near = 0
    rows = []
    for n in names:
        tp = os.path.join(test, n)
        if not os.path.exists(tp):
            rows.append((float("inf"), n, "missing in test"))
            continue
        (ha, a), (hb, b) = load(os.path.join(ref, n)), load(tp)
        if ha != hb or len(a) != len(b):
            rows.append((float("inf"), n, "header %s vs %s" % (ha, hb)))
            continue
        if a == b:
            same += 1
            continue
        bad, worst = compare(bytes(a), bytes(b), ha[2], tol, ha[0] * ha[2])
        px = ha[0] * ha[1]
        if not bad:
            near += 1
            continue
        rows.append((bad / px, n, "%dx%d fmt %d: %d of %d pixels differ (%.2f%%), worst byte off by %d"
                     % (ha[0], ha[1], ha[3], bad, px, 100.0 * bad / px, worst)))
    extra = sorted(set(n for n in os.listdir(test) if n.endswith(".bin")) - set(names))
    rows.sort(reverse=True)
    print("%d textures: %d identical, %d within %d, %d differ; %d only in test"
          % (len(names), same, near, tol, len(rows), len(extra)))
    for _, n, why in rows[:40]:
        print("  %s: %s" % (n, why))
    return 1 if rows else 0

if __name__ == "__main__":
    sys.exit(main())

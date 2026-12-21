#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compare two MALUM_GPU_DUMP directories texture by texture: cmptex.py DIR_A DIR_B [PNG_DIR]
Lists the textures whose texels differ by more than 2/255 (or 0.01 for floats), largest difference first.
PNG_DIR: write each differing pair there, A above B."""
import os, sys
import numpy as np


def load(path):
    with open(path, "rb") as f:
        w, h, bpp, fmt = np.frombuffer(f.read(16), np.uint32)
        px = np.frombuffer(f.read(), np.uint8)
    if bpp == 8:
        return fmt, np.nan_to_num(px.view(np.float16).reshape(h, w, 4).astype(np.float32))
    if fmt == 125:  # RGBA32Float
        return fmt, np.nan_to_num(px.view(np.float32).reshape(h, w, 4))
    if bpp == 4:
        a = px.reshape(h, w, 4).astype(np.float32) / 255
        return fmt, a[..., [2, 1, 0, 3]] if fmt == 80 else a
    return fmt, px.reshape(h, w, bpp).astype(np.float32) / 255


def main():
    a, b = sys.argv[1:3]
    out = sys.argv[3] if len(sys.argv) > 3 else None
    rows = []
    for name in sorted(set(os.listdir(a)) & set(os.listdir(b))):
        fa, x = load(os.path.join(a, name))
        _, y = load(os.path.join(b, name))
        if x.shape != y.shape:
            rows.append((1e9, name, fa, x.shape, "shape differs"))
            continue
        d = np.abs(x - y).max(axis=2)
        n = int((d > (0.01 if fa in (115, 125) else 2 / 255)).sum())
        if n:
            rows.append((n, name, fa, x.shape, f"max {d.max():.3f} mean A {x.mean():.3f} B {y.mean():.3f}"))
            if out:
                from PIL import Image
                os.makedirs(out, exist_ok=True)
                img = np.concatenate([x, y])[..., :3]
                Image.fromarray((np.clip(img, 0, 1) * 255).astype(np.uint8)).save(os.path.join(out, name + ".png"))
    print(len(set(os.listdir(a)) & set(os.listdir(b))), "textures in both;", len(rows), "differ")
    for n, name, fmt, shape, what in sorted(rows, reverse=True):
        print(f"{name:20} fmt {fmt:4} {shape[1]}x{shape[0]}  {n} texels  {what}")


main()

# SPDX-License-Identifier: MIT
"""Replay one draw an app made, from MALUM_APP_DUMP's files, on Linux:
replay.py MALUM_GPUD VS.air FS.air DRAW.bin WIDTH HEIGHT FMT[:BLEND] ...
Each FMT is a colour target's MTLPixelFormat; BLEND is on,rgb_op,a_op,src_rgb,dst_rgb,src_a,dst_a,mask as the
renderer's trace prints it. Prints each target's texels as numbers (RG16Float and RGBA16Float as halfs)."""
import struct, sys
import numpy as np
from app import App

DRAW_SIZE, STAGE, V, F, PIPE, DEPTH_STATE = 1528, 688, 152, 840, 8, 12
gpud, vs_path, fs_path, draw_path, w, h = sys.argv[1:4] + [sys.argv[4], int(sys.argv[5]), int(sys.argv[6])]
targets = []
for t in [x for x in sys.argv[7:] if not x.startswith("--")]:
    fmt, _, blend = t.partition(":")
    targets.append((int(fmt), [int(x) for x in blend.split(",")] if blend else [0, 0, 0, 1, 0, 1, 0, 15]))

a = App(gpud)
vs, fs = open(vs_path, "rb").read(), open(fs_path, "rb").read()
pipe = a.id()
blends = b"".join(struct.pack("<9I", fmt, *b) for fmt, b in targets) + bytes(36 * (8 - len(targets)))
head = struct.pack("<6I", pipe, len(targets), 0, 0, 1, 0) + blends + bytes(12 * 31) + bytes(12 * 31)
code = struct.pack("<4I", len(vs), len(fs), 0, 0) + bytes(256) + vs + fs
a.ok(a.cmd("RENDER_PIPE", head + code))

tex = [a.texture(fmt, w, h) for fmt, _ in targets]
d = bytearray(open(draw_path, "rb").read())
draw, at = d[:DRAW_SIZE], DRAW_SIZE
struct.pack_into("<II", draw, PIPE, pipe, 0)
for st in (V, F):
    for i in range(31):
        struct.pack_into("<I", draw, st + 16 * i, 0)
while at < len(d):
    which, offset, size = struct.unpack_from("<3Q", d, at)
    at += 24
    b, mem = a.buffer(size)
    a.mem[mem:mem + size] = d[at:at + size]
    at += size
    st, slot = (F if which >> 32 else V), which & 0xFFFFFFFF
    struct.pack_into("<IIQ", draw, st + 16 * slot, b, 0, offset)

index, = struct.unpack_from("<I", draw, 44)
if index and len(sys.argv) > 7 and "--quads" in sys.argv:
    # the index buffer was not captured: RenderBox's quads, 4 indices each, between restart indices
    count, = struct.unpack_from("<I", draw, 24)
    idx = [0xFFFF if i % 5 == 4 else i // 5 * 4 + i % 5 for i in range(count)]
    ib, mem = a.buffer(len(idx) * 2 + 1024)
    offset, = struct.unpack_from("<Q", draw, 136)
    a.mem[mem + offset:mem + offset + len(idx) * 2] = struct.pack(f"<{len(idx)}H", *idx)
    struct.pack_into("<I", draw, 44, ib)
targets_body = b"".join(struct.pack("<4I4f", t, 0, 0, 1, 0, 0, 0, 0) for t in tex) + bytes(32 * (8 - len(tex)))
a.ok(a.cmd("BEGIN", b""), a.cmd("PASS", targets_body + struct.pack("<4IfI", 0, 0, 0, 0, 0, len(tex))),
     a.cmd("DRAW", bytes(draw[8:])), a.cmd("END", b""))
for (fmt, _), t in zip(targets, tex):
    bpp = {65: 4, 115: 8, 25: 2, 80: 4, 70: 4, 10: 1}[fmt]
    px = a.read(t, w, h, bpp)
    if fmt in (65, 115, 25):
        v = np.frombuffer(px, dtype=np.float16).astype(np.float32).reshape(h, w, -1)
        if "--save" in sys.argv:
            np.save(f"replay-{fmt}.npy", v)
        print(f"format {fmt}: nan {int(np.isnan(v).sum())}, inf {int(np.isinf(v).sum())}, "
              f"nonzero {int((np.nan_to_num(v) != 0).sum())}, range {np.nanmin(v):.3f} to {np.nanmax(v):.3f}")
    else:
        print(f"format {fmt}: {len(px)} bytes")

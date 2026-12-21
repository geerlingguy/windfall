#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Test the renderer for apps on Linux: app.py MALUM_GPUD METALLIB...
Plays an app over malum_app_proto.h: checks clears, copies, mipmaps and linear textures, then makes every kernel it can."""
import ctypes, mmap, os, struct, subprocess, sys, time

ROW, ROWS, DATA = 65536, 1031, 65536
T = {n: i + 1 for i, n in enumerate(
    "ARENA BUFFER TEXTURE VIEW SAMPLER DEPTH FREE COMPUTE_PIPE RENDER_PIPE STITCH BEGIN DISPATCH PASS DRAW TEX_WRITE "
    "TEX_READ COPY_BB COPY_BT COPY_TB COPY_TT FILL MIPS END".split())}


def shm(n, size):
    path = f"/dev/shm/malum-app-{n}"
    with open(path, "wb") as f:
        f.truncate(size)
    f = open(path, "r+b")
    return mmap.mmap(f.fileno(), size), path


class App:
    def __init__(self, gpud):
        base = os.getpid() % 100000 * 10
        self.ctl, p1 = shm(base + 1, ROW * ROWS)
        self.mem, p2 = shm(base + 2, 64 << 20)
        self.ctl[0:16] = struct.pack("<4I", 0x4D475041, 1, os.getpid(), 1)
        self.proc = subprocess.Popen([gpud, "--serve", str(base + 1)], stdout=open("app.log", "w"))
        while struct.unpack_from("<I", self.ctl, 12)[0] != 2:
            assert self.proc.poll() is None, "the renderer ended"
            time.sleep(0.01)
        self.n = 0
        self.word = ctypes.c_uint32.from_buffer(self.ctl, 16)
        self.libc = ctypes.CDLL(None)
        self.next = 1
        self.arena = self.id()
        assert self.send(self.cmd("ARENA", struct.pack("<IIQ", self.arena, base + 2, 64 << 20)))[0] == 0
        os.unlink(p1), os.unlink(p2)
        self.top = 0

    def id(self):
        self.next += 1
        return self.next

    @staticmethod
    def cmd(name, body):
        b = struct.pack("<II", T[name], len(body) + 8) + body
        return b + bytes(-len(b) % 8)

    def send(self, b):
        self.ctl[DATA:DATA + len(b)] = b
        struct.pack_into("<I", self.ctl, 24, len(b))
        self.n += 1
        struct.pack_into("<I", self.ctl, 16, self.n)
        self.libc.syscall(98, ctypes.byref(self.word), 1, 100, None, None, 0)
        while struct.unpack_from("<I", self.ctl, 20)[0] != self.n:
            assert self.proc.poll() is None, "the renderer ended"
            time.sleep(0.0002)
        _, status, _, out, _ = struct.unpack_from("<5I", self.ctl, 24)
        return status, self.ctl[44:1044].split(b"\0")[0].decode(), self.ctl[DATA:DATA + out]

    def ok(self, *cmds):
        st, err, out = self.send(b"".join(cmds))
        assert st == 0, err
        return out

    def buffer(self, size):
        i, at = self.id(), self.top
        self.top += size + 255 & ~255
        self.ok(self.cmd("BUFFER", struct.pack("<IIQQ", i, self.arena, at, size)))
        return i, at

    def texture(self, fmt, w, h, levels=1, mem=0, stride=0):
        i = self.id()
        self.ok(self.cmd("TEXTURE", struct.pack("<12IQ", i, fmt, 2, w, h, 1, 1, levels, 1, 7, mem, stride, 0)))
        return i

    def read(self, t, w, h, bpp=4, level=0):
        return self.ok(self.cmd("TEX_READ", struct.pack("<10I", t, level, 0, w * bpp, 0, 0, 0, w, h, 1)))

    def clear(self, t, color):
        body = struct.pack("<4I4f", t, 0, 0, 1, *color) + bytes(32 * 7) + struct.pack("<4IfI", 0, 0, 0, 0, 0, 1)
        return self.cmd("PASS", body)

    def copy(self, name, src, dst, size=(0, 0, 0), bytes_=0, row=0, value=0):
        return self.cmd(name, struct.pack("<16I5Q", src, dst, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, *size, value, 0, 0, bytes_, row,
                                          row * size[1]))


def functions(path):
    b = open(path, "rb").read()
    b = b[b.index(b"MTLB"):]
    at, = struct.unpack_from("<Q", b, 24)
    code, = struct.unpack_from("<Q", b, 72)
    count, = struct.unpack_from("<I", b, at)
    at += 4
    for _ in range(count):
        size, = struct.unpack_from("<I", b, at)
        f, p = {}, at + 4
        while b[p:p + 4] != b"ENDT":
            n, = struct.unpack_from("<H", b, p + 4)
            f[b[p:p + 4].decode()] = b[p + 6:p + 6 + n]
            p += 6 + n
        off = code + struct.unpack("<3Q", f["OFFT"])[2]
        yield f["NAME"][:-1].decode(), f["TYPE"][0], b[off:off + struct.unpack("<Q", f["MDSZ"])[0]]
        at += size


def main():
    a = App(sys.argv[1])
    t = a.texture(70, 64, 32, levels=3)
    a.ok(a.cmd("BEGIN", b""), a.clear(t, (1, 0, 0.5, 1)), a.copy("MIPS", 0, t), a.cmd("END", b""))
    assert a.read(t, 64, 32) == bytes([255, 0, 128, 255]) * 2048
    assert a.read(t, 16, 8, level=2) == bytes([255, 0, 128, 255]) * 128
    b, at = a.buffer(1 << 20)
    a.ok(a.copy("FILL", 0, b, bytes_=4096, value=7), a.copy("COPY_TB", t, b, (4, 4, 1), row=256))
    assert a.mem[at:at + 20] == bytes([255, 0, 128, 255]) * 4 + b"\7" * 4
    lin, lat = a.buffer(300 * 40)
    surf = a.texture(80, 64, 32, mem=lin, stride=300)
    a.ok(a.cmd("BEGIN", b""), a.clear(surf, (1, 0, 0, 1)), a.cmd("END", b""))
    assert a.mem[lat + 300:lat + 300 + 260] == bytes([0, 0, 255, 255]) * 64 + bytes(4), "a linear texture keeps its row padding"
    a.mem[lat:lat + 4] = b"abcd"
    a.ok(a.cmd("BEGIN", b""), a.copy("COPY_TT", surf, t, (8, 8, 1)), a.cmd("END", b""))
    assert a.read(t, 64, 32)[:4] == b"abcd"
    assert a.send(a.copy("COPY_BB", b, b, bytes_=1 << 30))[0] == 1, "a copy past the end is refused"
    assert a.send(struct.pack("<II", 99, 8))[0] == 1
    assert a.send(struct.pack("<II", 1, 4000))[0] == 1
    print("clears, copies, mipmaps, linear textures and refusals: ok")
    good = bad = 0
    def files(paths):
        for p in paths:
            if p.endswith(".air"):
                yield os.path.basename(p), 2, open(p, "rb").read()
            else:
                yield from functions(p)


    for path in [None]:
        for name, kind, code in files(sys.argv[2:]):
            if kind != 2 or good + bad >= 60:
                continue
            body = struct.pack("<II4I", a.id(), 0, len(code), 0, 0, 0) + (b"" if name.endswith(".air") else name.encode()[:127]).ljust(128, b"\0") + bytes(128) + code
            st, err, out = a.send(a.cmd("COMPUTE_PIPE", body))
            good, bad = good + (st == 0), bad + (st != 0)
            if st:
                print(name, err[:150])
    print(f"kernels: {good} made, {bad} refused")


if __name__ == "__main__":
    main()

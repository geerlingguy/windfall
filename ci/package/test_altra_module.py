# SPDX-License-Identifier: GPL-3.0-or-later
"""Runs Windfall's Ampere Altra module as test_module.py runs the Pi 5's, with a card that the host found and describes
(addon_host.card). Usage: test_altra_module.py WINDFALL_IMAGE MODULE"""
import struct
import subprocess
import tempfile
from pathlib import Path

import fake_image as fi
from test_module import HEAP, HOST, MODULE, TOOL, Kernel, find

ECAM, VRAM, REGS, ROM, SOUND = 0x3BFF_F030_0000, 0x3400_0000_0000, 0x7000_0000, 0x7010_0000, 0x7012_0000
RAM, RAM_BYTES = 0xA000_0000, 768 << 20
STATUS = 0xF900_0000  # error bits that a 1 clears


class Card:
    """Config space of two functions at ECAM, both on at their addresses, as Malum leaves them."""

    def __init__(self, vendor=0x1002, device=0x67DF, revision=0xE7, regs=256 << 10, vram=256 << 20, sound=True):
        nvidia = vendor == 0x10DE
        first = {0: device << 16 | vendor, 4: STATUS | 0x0010_0402, 8: 0x030000 << 8 | revision, 0xC: 0x800000 if sound else 0,
                 0x2C: 0x1DA2E366, 0x30: ROM, 0x34: 0x48, 0x48: 0x5801, 0x58: 0x0010, 0x58 + 0x10: (4 | 16 << 4) << 16}
        self.bars = [(0, 0)] * 6
        for index, at, size, flags in ((1, VRAM, vram, 0xC), (0, REGS, regs, 0)) if nvidia else ((0, VRAM, vram, 0xC), (5, REGS, regs, 0)):
            self.bars[index] = at, size
            first[0x10 + 4 * index] = at & 0xFFFFFFFF | flags
            if flags & 4:
                first[0x14 + 4 * index] = at >> 32
        self.cfg = [first, {0: 0xAAF0 << 16 | vendor, 4: STATUS | 0x0010_0400, 8: 0x040300 << 8, 0xC: 0x800000, 0x10: SOUND | 4, 0x14: 0,
                            0x34: 0x50, 0x50: 0x0001, 0x54: 0x8103}]
        self.regs, self.vram, self.written = {}, {}, []
        self.rom = struct.pack("<I", 0x0074AA55) + bytes(range(256)) * 512

    def find(self, phys):
        for name, at, size in (("cfg", ECAM, 0x2000), ("rom", ROM, 128 << 10), ("regs", REGS, self.bars[5][1] or self.bars[0][1]),
                               ("vram", VRAM, 1 << 40)):
            if at <= phys < at + size:
                return name, phys - at
        raise AssertionError(f"nothing is at {phys:#x}")

    def read(self, phys):
        name, off = self.find(phys)
        if name == "cfg":
            return self.cfg[off >> 12].get(off & 0xFFF, 0)
        if name == "rom":
            assert self.cfg[0][0x30] & 1, "the ROM is off"
            return struct.unpack_from("<I", self.rom, off)[0]
        return (self.regs if name == "regs" else self.vram).get(off // 4 if name == "regs" else off, 0)

    def write(self, phys, value):
        name, off = self.find(phys)
        self.written.append((name, off))
        if name == "cfg":
            at = self.cfg[off >> 12]
            if off & 0xFFF == 4:
                assert not value >> 16, "status bits cleared"
                value |= at[4] & 0xFFFF0000
            at[off & 0xFFF] = value
        else:
            assert name != "rom"
            (self.regs if name == "regs" else self.vram)[off // 4 if name == "regs" else off] = value


def start(image, kc, card, ram=RAM_BYTES, host_bytes=120, listed=True):
    k = Kernel(image, kc, name=b"malum", display=False, card=card)
    bars = [v for bar in card.bars for v in bar]
    k.uc.mem_write(HOST + 0x300, struct.pack("<IIQ12Q2Q2Q", 144, 0, ECAM, *bars, ROM, 128 << 10, RAM if ram else 0, ram))
    k.uc.mem_write(HOST, struct.pack("<IIQQ11QQ", host_bytes, 0, HOST + 0x100, HOST + 0x200, *[0] * 11, HOST + 0x300 if listed else 0))
    k.start()
    return k


def main():
    host, kc = fi.build()
    work = Path(tempfile.mkdtemp())
    (work / "in").write_bytes(host)
    subprocess.run([TOOL, "install", work / "in", work / "out", MODULE, "test"], check=True, capture_output=True)
    image = (work / "out").read_bytes()
    n = fi.slots()
    out, args, ins, outs, mem = HEAP + 0x400, HEAP + 0x500, HEAP + 0x600, HEAP + 0x680, HEAP + 0x780

    def opened(k):
        accel = find(k, "WindfallAccelerator")
        assert accel in k.published, k.log
        assert k.run(k.method(accel, n["kSlotNewUserClient4"]), accel, 1, 2, 0, out) == 0
        client = k.u64(out)

        def method(sel, scalars, outputs):
            k.put(ins, f"<{len(scalars) + 1}Q", *scalars, 0)
            k.put(args, "<IIIIQIIQIIQIIQQIIQIIQII", 2, sel, 0, 0, 0, 0, 0, ins, len(scalars), 0, 0, 0, 0, 0, outs, outputs, 0,
                  0, 0, 0, 0, 0, 0)
            r = k.run(k.method(client, n["kSlotUCExternalMethod"]), client, sel, args, 0, 0, 0) & 0xFFFFFFFF
            return r, struct.unpack("<9Q", k.uc.mem_read(outs, 72))

        def memory(kind):
            assert k.run(k.method(client, n["kSlotUCClientMemoryForType"]), client, kind, mem, mem + 8) == 0, kind
            return k.u64(mem + 8)
        return accel, method, memory

    # An RX 580: bus mastering at once, and the kernel sets its window to the host's RAM at HANDOFF.
    k = start(image, kc, Card())
    print("\n".join("  " + x.rstrip() for x in k.log))
    accel, method, memory = opened(k)
    assert "RX 580" in k.props[accel]["model"] and "__ZN5IOGPUC2EPK11OSMetaClass" not in k.calls and k.lock == 0
    assert [f[4] & 0x407 for f in k.card.cfg] == [0x406, 0x406] and k.card.cfg[0][0x30] == ROM
    assert k.card.cfg[1][0x54] & 3 == 0, "the sound function is in D0"
    assert not k.card.regs and not k.card.vram, "a card that is not started was written to"
    r, v = method(0, [], 9)
    assert r == 0 and v[0] == 0 and v[8] & 0xA4 == 0, (hex(r), v)
    assert k.phys[memory(0)] == (VRAM, 256 << 20) and k.phys[memory(1)] == (REGS, 256 << 10)
    rom = memory(2)
    assert bytes(k.uc.mem_read(rom, 128 << 10)) == k.card.rom[:128 << 10], "the option ROM"
    assert k.phys[memory(3)] == (RAM, RAM_BYTES - (4 << 20)), "the host window, without the sound's part"
    r, _ = method(3, [1 << 20, 1024, 0, (1 << 20) + 4096, 7, 0xF400000000, 64 << 20, 192 << 20], 0)
    assert r == 0, hex(r)
    assert RAM >> 22 in k.card.regs.values(), "the AGP aperture"

    # Navi cards may not reach RAM before HANDOFF brings their page table.
    for device, name, gfx in (0x73DF, "RX 6700 XT", 10), (0x7550, "RX 9070 XT", 12):
        k = start(image, kc, Card(device=device, revision=0xC0 if gfx == 12 else 0xC1, regs=(512 << 10) if gfx == 12 else 1 << 20, vram=16 << 30))
        accel, method, memory = opened(k)
        assert name in k.props[accel]["model"] and k.card.cfg[0][4] & 7 == 2 and not k.card.regs, k.log
        r, _ = method(3, [1 << 20, 1024, 0, (1 << 20) + 4096, 7, 0x8000000000, 224 << 20, 800 << 20, gfx, 0x2000, 0x2001, 0x2002,
                          0x2003 if gfx == 10 else 0, 12272], 0)
        assert r == 0 and k.card.cfg[0][4] & 7 == 6, hex(r)

    # An Nvidia workstation card: the first 16 of its 64 MiB of registers.
    k = start(image, kc, Card(vendor=0x10DE, device=0x2504, revision=0xA1, regs=64 << 20, vram=16 << 30))
    accel, method, memory = opened(k)
    assert k.phys[memory(1)] == (REGS, 16 << 20) and k.phys[memory(0)] == (VRAM, 16 << 30) and k.card.cfg[0][4] & 7 == 6
    r, got = method(8, [], 2)
    assert r == 0 and got[:2] == (RAM, RAM_BYTES - (4 << 20)), got

    # Without RAM for it, a card never masters the bus; without a sound function the window is whole.
    k = start(image, kc, Card(), ram=0)
    opened(k)
    assert [f[4] & 7 for f in k.card.cfg] == [2, 0]
    k = start(image, kc, Card(sound=False))
    _, _, memory = opened(k)
    assert k.phys[memory(3)] == (RAM, RAM_BYTES) and k.card.cfg[1][4] & 7 == 0

    # No card, a host from before addon_host.card, and a card that is not ours: nothing is written.
    for card, more in (Card(), {"listed": False}), (Card(), {"host_bytes": 112}), (Card(vendor=0x8086, device=0xE223), {}):
        k = start(image, kc, card, **more)
        assert not k.published and not card.written, k.log
        print("  " + k.log[-1].rstrip())
    print("the Altra's module runs: cards taken from the host, bus mastering only when allowed; other devices left alone")


main()

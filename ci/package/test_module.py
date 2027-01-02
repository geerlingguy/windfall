# SPDX-License-Identifier: GPL-3.0-or-later
"""Runs Windfall's Pi 5 module out of a patched stand-in image on an emulated CPU, with a small model of the kernel
functions it calls, the BCM2712's root complex and a posted RX 580. Needs unicorn (pip).
Usage: test_module.py WINDFALL_IMAGE MODULE"""
import re
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

from unicorn import UC_ARCH_ARM64, UC_HOOK_CODE, UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE, UC_MODE_ARM, Uc, UcError
from unicorn import arm64_const as reg

import fake_image as fi

TOOL, MODULE = sys.argv[1], sys.argv[2]
X = [getattr(reg, f"UC_ARM64_REG_X{i}") for i in range(31)]
HEAP, HEAP_BYTES = 0x1_0000_0000, 32 << 20
STACK = 0x2_0000_0000
IO = 0x3_0000_0000  # ml_io_map hands out windows here
RETURN = 0x4_0000_0000
HOST = 0x5_0000_0000
BUFFER = 0x6_0000_0000
RC, WIN_CPU, WIN_PCI = 0x1000110000, 0x1B80000000, 0x80000000
MASK = (1 << 64) - 1


class Card:
    """PCI functions 0 (RX 580) and 1 (its audio), config space and registers."""

    def __init__(self, vendor=0x1002, device=0x67DF, cls=0x030000, link=True):
        self.link = link
        self.rc = {}
        self.regs = {0x150A: 8192, 0x3045: 0, 0x21C0: 0}  # CONFIG_MEMSIZE: posted
        self.cfg = {0: {0: device << 16 | vendor, 8: cls << 8 | 0xE7, 0xC: 0x800000, 0x2C: 0x1DA2E366},
                    1: {0: 0xAAF0 << 16 | vendor, 8: 0x040300 << 8, 0xC: 0x800000, 0x2C: 0x1DA2AAF0}}
        # BAR index: (size, flags)
        self.bars = {0: {0: (256 << 20, 0xC), 2: (2 << 20, 0xC), 4: (256, 1), 5: (256 << 10, 0)}, 1: {0: (16 << 10, 4)}}
        self.vram = {}

    def config(self, fn, off, value=None):
        cfg = self.cfg.get(fn)
        if cfg is None:
            return 0xFFFFFFFF
        idx = (off - 0x10) // 4
        if 0 <= idx < 6:
            low = self.bars[fn].get(idx)
            high = self.bars[fn].get(idx - 1)
            if value is None:
                return cfg.get(off, low[1] if low else 0)
            if low:
                cfg[off] = value & ~(low[0] - 1) & 0xFFFFFFFF | low[1]
            elif high and high[1] & 4:
                cfg[off] = value
            return None
        if off == 0x30:
            return 0 if value is None else None  # no option ROM
        if value is None:
            return cfg.get(off, 0)
        cfg[off] = value

    def read(self, phys):
        if RC <= phys < RC + 0x10000:
            off = phys - RC
            if off == 0x4068:
                return 0x30 if self.link else 0
            if off == 0xBC:
                return (3 | 1 << 4) << 16
            if 0x8000 <= off < 0x9000:
                return self.config(self.rc.get(0x9000, 0) >> 12 & 7, off - 0x8000)
            return self.rc.get(off, 0)
        kind, off = self.decode(phys)
        return self.regs.get(off // 4, 0) if kind == "regs" else self.vram.get(off, 0)

    def write(self, phys, value):
        if RC <= phys < RC + 0x10000:
            off = phys - RC
            if 0x8000 <= off < 0x9000:
                self.config(self.rc.get(0x9000, 0) >> 12 & 7, off - 0x8000, value)
            else:
                self.rc[off] = value
            return
        kind, off = self.decode(phys)
        (self.regs if kind == "regs" else self.vram)[off // 4 if kind == "regs" else off] = value

    def decode(self, phys):
        """Through window 0 and the BARs, as the bus does: any wrong address is an error."""
        assert self.rc.get(0x400C) == WIN_PCI and self.rc.get(0x4010) == 0, "window 0's PCI address"
        packed = self.rc[0x4070]
        base = (self.rc[0x4080] << 12 | packed >> 4 & 0xFFF) << 20
        limit = ((self.rc[0x4084] << 12 | packed >> 20) << 20) + 0xFFFFF
        assert base <= phys <= limit, f"{phys:#x} is outside window 0 ({base:#x}-{limit:#x})"
        pci = phys - base + WIN_PCI
        assert self.cfg[0][4] & 2, "memory decode is off"
        for idx, kind in ((0, "vram"), (5, "regs")) if self.cfg[0][0] & 0xFFFF == 0x1002 else ((1, "vram"), (0, "regs")):
            size, _ = self.bars[0][idx]
            at = self.cfg[0][0x10 + 4 * idx] & ~0xF
            if at <= pci < at + size:
                return kind, pci - at
        raise AssertionError(f"no BAR at {pci:#x}")


class Navi(Card):
    """A Navi card (an RX 6700 XT unless told otherwise), not posted, behind the switch on its board: ports on buses 1 and 2, the card on bus 3."""

    def __init__(self, device=0x73DF, revision=0xC1):
        super().__init__(device=device)
        self.regs = {}
        self.cfg[0][8] = 0x030000 << 8 | revision
        self.bars[0][5] = (1 << 20, 0)
        # extended capabilities: something else, then Resizable BAR for BAR0, 256 MiB of up to 16 GiB
        self.cfg[0].update({0x100: 0x200 << 20 | 1 << 16 | 0xB, 0x200: 1 << 16 | 0x15, 0x204: 0x7F00 << 4, 0x208: 1 << 5 | 8 << 8})
        self.ports = {bus: {0: (0x1478 + bus - 1) << 16 | 0x1002, 8: 0x060400 << 8, 0xC: 0x010000} for bus in (1, 2)}

    def route(self, bus, off, value):
        """Which device a configuration cycle reaches, by the bus numbers written so far."""
        at, numbers = 0, self.rc.get(0x18, 1 << 16 | 1 << 8)  # as the host leaves the root port
        while True:
            assert numbers >> 16 & 0xFF >= bus, f"bus {bus} is not behind port {at}"
            if numbers >> 8 & 0xFF == bus:
                return at + 1
            at += 1
            numbers = self.ports[at].get(0x18, 0)

    def config(self, fn, off, value=None):
        index = self.rc.get(0x9000, 0)
        place = self.route(index >> 20, off, value)
        if place == 3:
            if off == 0x208 and value is not None:
                assert not self.cfg[0].get(4, 0) & 2, "a BAR resized while it decodes"
                self.bars[0][0] = (1 << 20 + (value >> 8 & 0x3F), 0xC)
            return super().config(fn, off, value)
        assert fn == 0, "only function 0 of a port"
        if value is None:
            return self.ports[place].get(off, 0)
        self.ports[place][off] = value & ~0x3FFF if off == 0x10 else value

    def decode(self, phys):
        pci = phys - WIN_CPU + WIN_PCI
        for port in self.ports.values():
            assert port[4] & 6 == 6, "a port passes nothing on"
            base, limit = (port[0x20] & 0xFFF0) << 16, port[0x20] & 0xFFF00000 | 0xFFFFF
            assert base <= pci <= limit, f"{pci:#x} is outside a port's window"
            assert port[0x10] > limit, "a port's own registers are in the window or at 0"
        return super().decode(phys)


class Nvidia(Card):
    """An RTX 3060 as it is after power-on: three memory BARs, one for ports, and Resizable BAR for BAR1."""

    def __init__(self, device=0x2504):
        super().__init__(vendor=0x10DE, device=device)
        self.regs = {}
        self.cfg[0][8] = 0x030000 << 8 | 0xA1
        self.cfg[1][0] = 0x228E10DE
        self.bars = {0: {0: (16 << 20, 0), 1: (256 << 20, 0xC), 3: (32 << 20, 0xC), 5: (128, 1)}, 1: {0: (16 << 10, 0)}}
        self.cfg[0].update({0x100: 0xBB0 << 20 | 1 << 16 | 2, 0xBB0: 1 << 16 | 0x15, 0xBB4: 0x7FC0 << 4, 0xBB8: 1 << 5 | 8 << 8 | 1})

    def config(self, fn, off, value=None):
        if fn == 0 and off == 0xBB8 and value is not None:
            assert not self.cfg[0].get(4, 0) & 2, "a BAR resized while it decodes"
            assert value & 7 == 1 and self.cfg[0][0xBB4] >> 4 >> (value >> 8 & 0x3F) & 1, "a size the card doesn't have"
            self.bars[0][1] = (1 << 20 + (value >> 8 & 0x3F), 0xC)
        return super().config(fn, off, value)


class Kernel:
    contiguous = 1 << 40  # the largest piece of RAM there is
    ram = 1 << 40  # and all that an Nvidia card's window can get

    def __init__(self, image, kc, name=b"pectin", display=True, monitor=True, card=None):
        self.card = card or Card()
        self.syms = fi.symbols()
        self.by_addr = {v: k for k, v in self.syms.items()}
        self.other = fi.BASE + fi.FUNCS + 0x3000
        self.log, self.props, self.published, self.calls = [], {}, [], []
        self.pieces = {}  # of an Nvidia card's window: address to the CPU: (physical address, bytes)
        self.heap, self.io, self.lock, self.phys = HEAP + 0x1000, IO, 0, {}
        self.error = None
        uc = self.uc = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
        uc.mem_map(fi.BASE & ~0xFFFF, (fi.KC_BYTES + 0x1FFFF) & ~0xFFFF, 5)  # read and execute only
        uc.mem_write(fi.BASE, bytes(image[kc:kc + fi.KC_BYTES]))
        uc.mem_map(HEAP, HEAP_BYTES, 3)
        uc.mem_map(STACK, 1 << 20, 3)
        uc.mem_map(RETURN, 0x1000, 5)
        uc.mem_map(HOST, 0x1000, 5)
        uc.mem_map(IO, 0x10000000, 3)
        uc.reg_write(reg.UC_ARM64_REG_SP, STACK + (1 << 20) - 64)
        # Only the kernel's functions: a hook on every instruction is slow.
        uc.hook_add(UC_HOOK_CODE, self.code, None, fi.BASE + fi.FUNCS, fi.BASE + fi.TABLES - 1)
        uc.hook_add(UC_HOOK_CODE, self.code, None, HOST + 0x800, HOST + 0x84F)
        uc.hook_add(UC_HOOK_MEM_READ, self.mmio, None, IO, IO + 0x10000000)
        uc.hook_add(UC_HOOK_MEM_WRITE, self.mmio, None, IO, IO + 0x10000000)
        # struct addon_host; the display functions are stubs at HOST + 0x800
        uc.mem_write(HOST + 0x100, name + b"\0")
        uc.mem_write(HOST + 0x200, struct.pack("<Q", 0x1234))  # sKextLock
        fns = [HOST + 0x800 + 16 * i if display else 0 for i in range(4)] + [HOST + 0x840 if monitor and display else 0]
        for f in fns:
            if f:
                uc.mem_write(f, struct.pack("<I", 0xD65F03C0))
        uc.mem_write(HOST, struct.pack("<II7Q", 64 if monitor else 56, 0, HOST + 0x100, HOST + 0x200, *fns))
        self.display = dict(zip(fns, ("view", "target", "flip", "release", "monitor"))) if display else {}
        self.windows = []

    def cstr(self, p):
        out = b""
        while (c := bytes(self.uc.mem_read(p, 1))) != b"\0":
            out += c
            p += 1
        return out.decode()

    def u64(self, p):
        return struct.unpack("<Q", self.uc.mem_read(p, 8))[0]

    def put(self, p, fmt, *v):
        self.uc.mem_write(p, struct.pack(fmt, *v))

    def alloc(self, n):
        p = self.heap
        self.heap = (self.heap + n + 0x3F) & ~0x3F
        assert self.heap < HEAP + HEAP_BYTES, "heap"
        return p

    def mmio(self, uc, access, addr, size, value, _):
        try:
            assert size == 4 and addr % 4 == 0, f"device access of {size} bytes at {addr:#x}"
            for start, phys, n in self.windows:
                if start <= addr < start + n:
                    phys += addr - start
                    if access == 17:  # UC_MEM_WRITE
                        self.card.write(phys, value & 0xFFFFFFFF)
                    else:
                        uc.mem_write(addr, struct.pack("<I", self.card.read(phys)))
                    return
            raise AssertionError(f"unmapped device address {addr:#x}")
        except Exception as e:  # noqa: BLE001 - unicorn drops exceptions in callbacks
            self.error = self.error or e
            uc.emu_stop()

    def code(self, uc, addr, size, _):
        name = self.by_addr.get(addr)
        try:
            if name or addr in self.display or addr == self.other:
                a = [uc.reg_read(X[i]) for i in range(8)]
                r = self.call(name or self.display.get(addr, "an unknown method"), a)
                # what the ABI lets a function destroy, so that the module cannot rely on it
                for i in range(1, 19):
                    uc.reg_write(X[i], 0xDEAD0000 + i)
                uc.reg_write(X[0], (r or 0) & MASK)
        except Exception as e:  # noqa: BLE001
            self.error = self.error or e
            uc.emu_stop()

    def call(self, n, a):
        self.calls.append(n)
        if n == "_IOLog":
            sp = self.uc.reg_read(reg.UC_ARM64_REG_SP)
            fmt, out, i = self.cstr(a[0]), "", 0
            for part in re.split(r"(%[-0-9]*l*[xudsc])", fmt):
                if part.startswith("%"):
                    v = self.u64(sp + 8 * i)
                    i += 1
                    kind = part[-1]
                    out += self.cstr(v) if kind == "s" else (part.replace("l", "")[:-1] + ("d" if kind == "u" else kind)) % v
                else:
                    out += part
            self.log.append(out)
        elif n in ("_IOMallocData",):
            return self.alloc(a[0])
        elif n == "_ml_io_map":
            assert a[0] % 16384 == 0 and a[1] % 16384 == 0, "ml_io_map wants whole pages"
            self.windows.append((self.io, a[0], a[1]))
            self.io += a[1]
            return self.windows[-1][0]
        elif n == "_PE_parse_boot_argn":
            return 0
        elif n == "_IOLockAlloc":
            return self.alloc(16)
        elif n == "_IOCreateThread":
            self.thread = a[0], a[1]
            return 1
        elif n in ("_IOLockWakeup", "_IOLockLock", "_IOLockUnlock", "_IODelay", "_IOSleep", "_IOFreeData"):
            return 0
        elif n == "_IORecursiveLockLock":
            assert a[0] == 0x1234, "the wrong lock"
            self.lock += 1
        elif n == "_IORecursiveLockUnlock":
            self.lock -= 1
        elif n == "_clock_get_uptime":
            self.put(a[0], "<Q", 1000)
        elif n == "_absolutetime_to_nanoseconds":
            self.put(a[1], "<Q", a[0])
        elif n == "_OSKextLoadKextWithIdentifier":
            for cls in ("IOPCIDevice", "IOGPU"):  # their metaclasses exist now
                p = self.syms[f"__ZN{len(cls)}{cls}10gMetaClassE"]
                self.uc.mem_write(p, struct.pack("<Q", 0x5555))
            self.log.append("load " + self.cstr(a[0]))
            return 0
        elif "preModLoad" in n:
            assert self.lock, "class registration without OSKext's lock"
            return 0x77
        elif "postModLoad" in n:
            assert self.lock and a[0] == 0x77
            return 0
        elif n.startswith("__ZN11OSMetaClassC2"):
            self.log.append("class " + self.cstr(a[1]))
        elif "setPropertyEPKcS1_" in n:
            self.props.setdefault(a[0], {})[self.cstr(a[1])] = self.cstr(a[2])
            return 1
        elif "setPropertyEPKcyj" in n:
            self.props.setdefault(a[0], {})[self.cstr(a[1])] = a[2]
            return 1
        elif "setPropertyEPKcP8OSObject" in n:
            return 1
        elif "registerService" in n:
            self.published.append(a[0])
        elif "getPhysicalSegment" in n:
            at, size = self.pieces.get(a[0], (0x8000_0000, 256 << 20))
            self.put(a[2], "<Q", size)
            return at
        elif "7prepareEj" in n or "8completeEj" in n or "7releaseEv" in n:
            return 0
        elif "getBytesNoCopy" in n:
            return a[0]
        elif "24IOBufferMemoryDescriptor11withOptions" in n:
            if a[1] > self.contiguous:
                return 0
            if isinstance(self.card, Nvidia) and a[1] >= 4 << 20:
                if sum(size for _, size in self.pieces.values()) + a[1] > self.ram:
                    return 0
                p, i = BUFFER + (len(self.pieces) << 28), len(self.pieces)
                self.uc.mem_map(p, a[1], 3)
                self.pieces[p] = (0x1_8000_0000 - (i * 0x900_0000), a[1])  # downward, with gaps
                return p
            return HEAP + (16 << 20)  # one region is enough here
        elif "withAddressRanges" in n:
            assert a[2] == 3 and a[3] == 0, "physical ranges, both ways"
            p = self.alloc(64)
            self.phys[p] = [(self.u64(a[0] + 16 * i), self.u64(a[0] + 16 * i + 8)) for i in range(a[1])]
            return p
        elif "withPhysicalAddress" in n:
            p = self.alloc(64)
            self.phys[p] = (a[0], a[1])
            return p
        elif "clientHasPrivilege" in n:
            return 0 if self.root else 0xE00002C1
        elif n == "view":
            self.put(a[0], "<QIIIIQiiIIIIQ", 0x10000000, 1920, 1080, 7680, 9, 0, 0, 0, 0, 0, 0, 0, 5 | 2 << 32)
            return 1
        elif n == "flip":
            return 1
        elif n == "release":
            return 0
        elif n == "monitor":
            self.edid = bytes(self.uc.mem_read(a[0], 128))
            return 0
        elif n == "target":
            return 0xE00002D8
        elif is_plain(n):
            return self.alloc(64) if "with" in n or "getResource" in n else 1
        else:
            raise AssertionError(f"{n} was called")
        return 0

    root = True

    def run(self, addr, *args):
        for i, v in enumerate(args):
            self.uc.reg_write(X[i], v & MASK)
        self.uc.reg_write(X[18], 0x1818)
        self.uc.reg_write(X[30], RETURN)
        saved = {i: 0xC0DE0000 + i for i in range(19, 30)}
        for i, v in saved.items():
            self.uc.reg_write(X[i], v)
        sp = self.uc.reg_read(reg.UC_ARM64_REG_SP)
        try:
            self.uc.emu_start(addr, RETURN, count=200_000_000)
        except UcError as e:
            pc = self.uc.reg_read(reg.UC_ARM64_REG_PC)
            raise SystemExit(f"FAIL: {e} at slot+{pc - fi.BASE - fi.SLOT:#x}; {self.error}") from e
        if self.error:
            raise SystemExit(f"FAIL: {self.error}; log: {self.log}")
        assert self.uc.reg_read(reg.UC_ARM64_REG_PC) == RETURN, "did not return"
        assert self.uc.reg_read(reg.UC_ARM64_REG_SP) == sp, "stack"
        assert all(self.uc.reg_read(X[i]) == v for i, v in saved.items()), "callee-saved registers"
        return self.uc.reg_read(X[0])

    def start(self):
        entry = struct.unpack("<I", self.uc.mem_read(fi.BASE + fi.SLOT + 20, 4))[0]
        self.run(fi.BASE + fi.SLOT + entry, HOST)

    def method(self, obj, slot):
        return self.u64(self.u64(obj) + 8 * slot)


def is_plain(n):
    return any(s in n for s in ("IOServiceC2", "IOUserClientC2", "IOAcceleratorC2", "IOGPUC2", "instanceConstructed",
                                "4initE", "6attachE", "5startE", "setName", "withBytes", "withNumber", "withCapacity",
                                "setObject", "getResourceService", "initWithTask", "terminate"))


def find(k, cls):
    return next((o for o, p in k.props.items() if p.get("IOClass") == cls), None)


def main():
    host, kc = fi.build()
    work = Path(tempfile.mkdtemp())
    (work / "in").write_bytes(host)
    subprocess.run([TOOL, "install", work / "in", work / "out", MODULE, "test"], check=True, capture_output=True)
    image = (work / "out").read_bytes()
    n = fi.slots()

    k = Kernel(image, kc)
    k.start()
    print("\n".join("  " + x.rstrip() for x in k.log))
    gpu, accel = find(k, "WindfallPCIDevice"), find(k, "WindfallAccelerator")
    assert gpu and accel and accel in k.published, "the service is not published"
    assert "RX 580" in k.props[accel]["model"] and k.props[accel]["VRAM,totalMB"] == 8192, k.props[accel]
    assert k.lock == 0 and "__ZN5IOGPUC2EPK11OSMetaClass" in k.calls
    assert k.card.cfg[0][4] & 7 == 6 and k.card.cfg[1][4] & 7 == 6, "bus mastering for the GPU and its sound"

    # A process opens the service and uses it.
    out = HEAP + 0x400
    assert k.run(k.method(accel, n["kSlotNewUserClient4"]), accel, 1, 2, 0, out) == 0
    client = k.u64(out)
    args, ins, outs = HEAP + 0x500, HEAP + 0x600, HEAP + 0x680

    def method(sel, scalars, outputs, data=b""):
        k.uc.mem_write(HEAP + 0x1000, data)
        k.put(ins, f"<{len(scalars) + 1}Q", *scalars, 0)
        k.put(args, "<IIIIQIIQIIQIIQQIIQIIQII", 2, sel, 0, 0, 0, 0, 0, ins, len(scalars), 0,
              HEAP + 0x1000 if data else 0, len(data), 0, 0, outs, outputs, 0,
              0, 0, 0, 0, 0, 0)
        r = k.run(k.method(client, n["kSlotUCExternalMethod"]), client, sel, args, 0, 0, 0) & 0xFFFFFFFF
        return r, struct.unpack("<9Q", k.uc.mem_read(outs, 72))

    r, v = method(0, [], 9)
    assert r == 0 and v[0] == 0 and v[2] == 8192 and v[7] == 1 and v[8] == 0x2A4, (hex(r), v)
    # HANDOFF: ring at 1 MiB, fence behind it, clients from 64 MiB
    r, _ = method(3, [1 << 20, 1024, 0, (1 << 20) + 4096, 7, 0xF400000000, 64 << 20, 192 << 20], 0)
    assert r == 0, hex(r)
    r, v = method(1, [0xF404000000, 16], 1)
    assert r == 0 and v[0] == 8 and k.card.regs[0x3045] == 16, (hex(r), v, k.card.regs)
    assert k.card.vram[1 << 20] >> 8 & 0xFF == 0x3F, "INDIRECT_BUFFER"
    k.card.vram[(1 << 20) + 4096] = 8
    r, v = method(2, [8, 1000], 1)
    assert r == 0 and v[0] == 8, "WAIT"
    r, v = method(4, [100000], 1)
    assert r == 0 and v[0] == 64 << 20, "ALLOC"
    r, v = method(9, [1 << 20], 2)
    assert r == 0 and v[0] == 1 << 36 | 0x80000000, "HOSTALLOC"
    index = v[1]
    assert method(10, [index], 0)[0] == 0, "HOSTFREE"
    r, v = method(9, [1 << 16], 2)
    assert r == 0 and v[1] != index, "a small HOSTALLOC takes the Metal driver's region"
    r, v = method(9, [1 << 20], 2)
    assert r == 0 and v[1] == index, "HOSTALLOC does not take the kept region again"
    r, v = method(11, [], 8)
    assert r == 0 and v[0] == 1 << 36 | 0x10000000 and v[1] == 1920 | 1080 << 32 and v[7] == 5 | 2 << 32, "SCANOUT"
    r, _ = method(11, [1], 4)
    assert r == 0xE00002D8, "SCANOUT target"
    r, _ = method(11, [2, 1], 4)
    assert r == 0 and "flip" in k.calls
    edid = bytes(range(128))
    shown = struct.pack("<II128s", 1, 0, edid) + struct.pack("<I8HI", 241500, 2560, 2608, 2640, 2720, 1440, 1443, 1448, 1481, 2)
    r, _ = method(12, [1, 0], 2, shown.ljust(136 + 32 * 24, b"\0"))
    assert r == 0 and k.edid == edid, "DISPLAY"
    assert method(12, [1, 0], 2)[0] == method(12, [2, 0], 2)[0] == method(12, [3, 0], 2)[0] == 0xE00002C2, "DISPLAY arguments"
    mem = HEAP + 0x780
    assert k.run(k.method(client, n["kSlotUCClientMemoryForType"]), client, 0, mem, mem + 8) == 0
    assert k.phys[k.u64(mem + 8)] == (WIN_CPU, 256 << 20), "VRAM mapping"
    assert k.run(k.method(client, n["kSlotUCClientClose"]), client) == 0 and "release" in k.calls

    # Without root there is no HANDOFF and no scanout.
    k.root = False
    k.run(k.method(accel, n["kSlotNewUserClient4"]), accel, 1, 2, 0, out)
    client = k.u64(out)
    assert method(3, [0] * 8, 0)[0] == 0xE00002C1 and method(11, [], 4)[0] == 0xE00002C1

    # A host from before addon_host.monitor keeps its scanout.
    k = Kernel(image, kc, monitor=False)
    k.start()
    accel = find(k, "WindfallAccelerator")
    assert k.run(k.method(accel, n["kSlotNewUserClient4"]), accel, 1, 2, 0, out) == 0
    client = k.u64(out)
    assert method(0, [], 9)[1][8] == 0xA4 and method(11, [], 8)[0] == 0
    assert method(12, [1, 0], 2, shown.ljust(136 + 32 * 24, b"\0"))[0] == 0xE00002C2

    # Malum: an IOAccelerator, and no display functions means no scanout capability.
    m = Kernel(image, kc, name=b"malum", display=False)
    m.start()
    assert find(m, "WindfallAccelerator") and "__ZN13IOAcceleratorC2EPK11OSMetaClass" in m.calls
    assert "__ZN5IOGPUC2EPK11OSMetaClass" not in m.calls and "load com.apple.iokit.IOGraphicsFamily" in m.log
    k, accel = m, find(m, "WindfallAccelerator")
    assert k.run(k.method(accel, n["kSlotNewUserClient4"]), accel, 1, 2, 0, out) == 0
    client = k.u64(out)

    # Behind a switch and not posted: published without a VRAM size, which HANDOFF brings.
    v = Kernel(image, kc, card=Navi())
    v.start()
    print("\n".join("  " + x.rstrip() for x in v.log if "function 0" in x or "switch" in x))
    k, accel = v, find(v, "WindfallAccelerator")
    assert accel in k.published and k.props[accel]["model"] == "AMD Radeon RX 6700 XT" and "VRAM,totalMB" not in k.props[accel]
    assert not k.card.regs, "a register of a card that is not posted was written"
    assert k.run(k.method(accel, n["kSlotNewUserClient4"]), accel, 1, 2, 0, out) == 0
    client = k.u64(out)
    r, _ = method(3, [1 << 20, 1024, 0, (1 << 20) + 4096, 7, 0x8000000000, 224 << 20, 800 << 20, 10, 0x2000, 0x2001, 0x2002,
                      0x2003, 12272], 0)
    assert r == 0, hex(r)
    r, got = method(0, [], 9)
    assert r == 0 and got[0] == 1 and got[1] == 1 << 30 and got[2] == 12272 and got[8] == 0x3A4, got
    assert k.props[accel]["VRAM,totalMB"] == 12272
    assert k.run(k.method(client, n["kSlotUCClientMemoryForType"]), client, 0, mem, mem + 8) == 0
    assert k.phys[k.u64(mem + 8)] == (WIN_CPU, 1 << 30), "VRAM mapping"

    # A PRO W7700, an RX 7600 and an RX 9070 XT the same way: none of their registers are where Polaris has them, so the module may not touch any.
    for device, revision, name, gfx in ((0x7470, 0, "PRO W7700", 11), (0x7480, 0xCF, "RX 7600", 1102), (0x7550, 0xC0, "RX 9070 XT", 12)):
        w = Kernel(image, kc, card=Navi(device, revision))
        w.start()
        k, accel = w, find(w, "WindfallAccelerator")
        assert accel in k.published and k.props[accel]["model"] == f"AMD Radeon {name}" and "VRAM,totalMB" not in k.props[accel]
        assert not k.card.regs and not k.card.vram, "a card that is not posted was written to"
        assert k.run(k.method(accel, n["kSlotNewUserClient4"]), accel, 1, 2, 0, out) == 0
        client = k.u64(out)
        r, _ = method(3, [1 << 20, 1024, 0, (1 << 20) + 4096, 7, 0x8000000000, 224 << 20, 800 << 20, gfx, 0x2000, 0x2001, 0x2002,
                          0, 16368] + ([15856 << 20, 0xA700000] if gfx != 12 else []), 0)
        r2, got = method(0, [], 9)
        assert r == 0 and r2 == 0 and got[1] == 1 << 30 and got[2] == 16368 and k.props[accel]["VRAM,totalMB"] == 16368, got
        print(f"  {name}: capabilities {got[8]:#x}")
        if gfx != 12: # the firmware's memory, 512 MiB below the end, goes to nobody
            r, v = method(4, [(15856 - 1024) << 20, 1], 1)
            assert r == 0 and v[0] == 1 << 30, (hex(r), v)
            r, v = method(4, [1 << 20, 1], 1)
            assert r == 0 and v[0] == (15856 << 20) + 0xA700000, (hex(r), v)
            assert method(4, [400 << 20, 1], 1)[0] != 0, "more than what is left"

    # An RTX 3060: the other build of the service, with a host window of its own.
    c = Kernel(image, kc, card=Nvidia())
    c.contiguous, c.ram = 16 << 20, 152 << 20
    c.start()
    print("\n".join("  " + x.rstrip() for x in c.log if "function 0" in x))
    k, accel = c, find(c, "WindfallAccelerator")
    assert accel in k.published and k.props[accel]["model"] == "NVIDIA GeForce RTX 3060" and "VRAM,totalMB" not in k.props[accel]
    pieces = list(k.pieces.values())
    assert [size >> 20 for _, size in pieces] == [16] * 9 + [8] and k.thread[1], "the host window, and the thread for clients that wait"
    nub = k.props[find(k, "WindfallPCIDevice")]
    assert (nub["WindfallHostMiB"], nub["WindfallHostPieceMiB"], nub["WindfallState"]) == (152, 16, "the service is next"), nub
    assert not k.card.regs and not k.card.vram, "a card that is not started was written to"
    assert k.card.cfg[0][4] & 0x407 == 0x406 and k.card.cfg[1][4] & 7 == 6, "bus mastering for the GPU and its sound, and no INTx"
    assert k.run(k.method(accel, n["kSlotNewUserClient4"]), accel, 1, 2, 0, out) == 0
    client = k.u64(out)
    r, got = method(0, [], 9)
    assert r == 0 and got[0] == 0 and got[8] == 0x22AD, (hex(r), got)
    r, got = method(11, [], 8) # for windfall-nvidia's copies
    assert r == 0 and got[0] == 1 << 36 | 0x10000000 and got[1] == 1920 | 1080 << 32 and got[7] == 5 | 2 << 32, "SCANOUT"
    r, _ = method(12, [1, 0], 2, shown.ljust(136 + 32 * 24, b"\0"))
    assert r == 0 and k.edid == edid, "DISPLAY"
    r, got = method(6, [], 7)
    assert r == 0 and got[0] == 0x2504 and got[1] == 0xA1 and got[5] == 16 << 20 and got[6] == 1 << 30, got
    r, got = method(8, [], 2)
    assert r == 0 and got[:2] == (1 << 36, 152 << 20), got
    at = 0
    for start, size in pieces:
        for off in (0, 4096, size - 4096):
            r, got = method(8, [at + off], 2)
            assert r == 0 and got[:2] == (1 << 36 | start + off, size - off), (hex(at + off), got)
        at += size
    assert method(8, [at], 2)[0] == 0xE00002C2, "behind the window"
    maps = {}
    for kind in (0, 1, 3):
        assert k.run(k.method(client, n["kSlotUCClientMemoryForType"]), client, kind, mem, mem + 8) == 0, kind
        maps[kind] = k.phys[k.u64(mem + 8)]
    regs = WIN_CPU + (k.card.cfg[0][0x10] & ~0xF) - WIN_PCI
    assert maps == {0: (WIN_CPU, 1 << 30), 1: (regs, 16 << 20), 3: pieces}, maps
    # As windfall-nvidia hands it over (nvidia/compute.cpp): two channels, 90 MiB of the host window taken
    ring, stride, fence, userd = 0x200000, 0x10000, 0xE000, 0x208000
    r, _ = method(3, [ring, 1024, 0, ring + fence, 5, 1 << 37, 4 << 20, 900 << 20, 86, userd, 7 << 16 | 2, 90 << 20,
                      2 | stride << 32, 12000], 0)
    assert r == 0, hex(r)
    r, got = method(0, [], 9)
    assert r == 0 and got[0] == 0 and got[8] == 0x22AD | 1 << 15 | 1 << 17 and got[2] == 12000, got
    r, got = method(4, [1 << 20, 2], 1)
    assert r == 0 and got[0] == (1 << 48) + (90 << 20), "host memory behind the tool's"
    r, got = method(9, [72 << 10], 2) # for windfall-amdgpu audio
    assert r == 0 and got[0] >> 36 == 1 and not got[0] & 0xFFFF and got[1] == 0, ("HOSTALLOC", hex(r), got)
    assert k.run(k.method(client, n["kSlotUCClientMemoryForType"]), client, 0x10, mem, mem + 8) == 0, "its mapping"
    r, got = method(15, [0], 1, struct.pack("<Q", 8 << 42 | 0x2000000000 + (5 << 20)))
    assert r == 0 and got[0] == 1 and k.card.regs[0xBB0090 // 4] == 7 << 16 | 3, (hex(r), got, k.card.regs)
    r, got = method(1, [(1 << 37) + (6 << 20), 16], 1)
    assert r == 0xE00002C2, "SUBMIT after PUSH"

    for device, name in (0x2571, "NVIDIA RTX A2000"), (0x24B0, "NVIDIA RTX A4000"), (0x2206, "NVIDIA GeForce RTX 3080"), (0x2208, "NVIDIA GeForce RTX 3080 Ti"), (0x2482, "NVIDIA Graphics"):
        q = Kernel(image, kc, card=Nvidia(device))
        q.start()
        assert q.props[find(q, "WindfallAccelerator")]["model"] == name, q.props

    # What there is in RAM for the window: one piece, less than wanted, too little
    for contiguous, ram, want in ((128, 4096, [128, 128]), (4, 4096, [4] * 64), (64, 128, [64, 64]), (16, 124, None), (2, 4096, None)):
        q = Kernel(image, kc, card=Nvidia())
        q.contiguous, q.ram = contiguous << 20, ram << 20
        q.start()
        got, state = [size >> 20 for _, size in q.pieces.values()], q.props[find(q, "WindfallPCIDevice")]["WindfallState"]
        if want:
            assert got == want and find(q, "WindfallAccelerator") in q.published, (got, state)
        else:
            assert not find(q, "WindfallAccelerator") and state.startswith("less than 128 MiB"), (got, state)

    # No card, and a card that is not ours: nothing is written to it.
    for card in (Card(link=False), Card(vendor=0x144D, device=0xA808, cls=0x010802), Card(vendor=0x8086)):
        q = Kernel(image, kc, card=card)
        q.start()
        assert not q.published and not any(0x4000 <= o < 0x4100 for o in card.rc) and 4 not in card.cfg[0], q.log
        print("  " + q.log[-1].rstrip())
    print("the module runs: card found, service published, every call answered; other devices left alone")


main()

# SPDX-License-Identifier: GPL-3.0-or-later
"""A stand-in for a host's kernel_2712.img, for tests: the Mach-O file set, symbols, method tables, add-on slot and
trust cache that windfall-image reads, with none of Apple's code. Every function is one RET at its own address."""
import hashlib
import re
import struct
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
BASE = 0xFFFFFE0007004000
KC_BYTES = 0x40000
SLOT = 0x20000  # file offset of the slot in the kernel cache
FUNCS, TABLES, SYMTAB = 0x4000, 0x8000, 0x30000
SPARES, PREFIX = 32, b"ADDON SPARE HASH"
KPI = (ROOT / "hosts/pi5/vma2_kpi.hpp").read_text() + (ROOT / "hosts/pi5/kpi.cpp").read_text()


def slots():
    return {k: int(v) for k, v in re.findall(r"\b(k(?:Slot|VtableSlots)\w+) = (\d+)", KPI)}


def symbols():
    """Every kernel symbol the module names, at an address of its own."""
    names = sorted(set(re.findall(r'(?:KPI\(|METHOD\(\w+, )"(\w+)"', KPI)) | {"_IOLog"})
    out, func, table = {}, FUNCS, TABLES
    for n in names:
        if n.startswith("__ZTV"):
            out[n] = BASE + table
            table += 0xA00  # room for 316 methods...
            if n == "__ZTV5IOGPU":
                table += 0x200
        else:
            out[n] = BASE + func
            func += 16
    return out


def spare(i):
    return PREFIX + struct.pack(">I", i) + bytes([2, 0, 0, 0])


def build(break_slot=None, drop=None, slot=True, chained=True, clash=None):
    syms = symbols()
    n = slots()
    kc = bytearray(KC_BYTES)
    for name, va in syms.items():
        if not name.startswith("__ZTV"):
            struct.pack_into("<I", kc, va - BASE, 0xD65F03C0)
    other = BASE + FUNCS + 0x3000  # what the slots nobody checks hold
    struct.pack_into("<I", kc, other - BASE, 0xD65F03C0)
    want = {
        ("__ZTV11OSMetaClass", n["kSlotMetaClassAlloc"]): "___cxa_pure_virtual",
        ("__ZTV9IOService", n["kSlotGetMetaClass"]): "__ZNK9IOService12getMetaClassEv",
        ("__ZTV9IOService", n["kSlotMatchPropertyTableScore"]): "__ZN9IOService18matchPropertyTableEP12OSDictionaryPi",
        ("__ZTV9IOService", n["kSlotMatchPropertyTable"]): "__ZN9IOService18matchPropertyTableEP12OSDictionary",
        ("__ZTV9IOService", n["kSlotNewUserClient5"]):
            "__ZN9IOService13newUserClientEP4taskPvjP12OSDictionaryPP12IOUserClient",
        ("__ZTV9IOService", n["kSlotNewUserClient4"]): "__ZN9IOService13newUserClientEP4taskPvjPP12IOUserClient",
        ("__ZTV12IOUserClient", n["kSlotUCExternalMethod"]):
            "__ZN12IOUserClient14externalMethodEjP25IOExternalMethodArgumentsP24IOExternalMethodDispatchP8OSObjectPv",
        ("__ZTV12IOUserClient", n["kSlotUCClientClose"]): "__ZN12IOUserClient11clientCloseEv",
        ("__ZTV12IOUserClient", n["kSlotUCClientMemoryForType"]):
            "__ZN12IOUserClient19clientMemoryForTypeEjPjPP18IOMemoryDescriptor",
    }
    for cls, const in (("__ZTV11OSMetaClass", "OSMetaClass"), ("__ZTV9IOService", "IOService"),
                       ("__ZTV12IOUserClient", "IOUserClient"), ("__ZTV13IOAccelerator", "IOAccelerator"),
                       ("__ZTV5IOGPU", "IOGPU")):
        count = n["kVtableSlots" + const]
        for i in range(count):
            target = syms.get(want.get((cls, i)), other)
            if break_slot == (cls, i):
                target = other + 4
            word = (target - BASE) | 1 << 63 if chained else target
            struct.pack_into("<Q", kc, syms[cls] - BASE + 16 + 8 * i, word)
    if slot:
        struct.pack_into("<16sII", kc, SLOT, b"PI5 ADDON SLOT 1", 0x10000, 0)
    # As in a real kernel cache, the file set has no symbol table of its own: the kernel and each driver have one,
    # with offsets from the start of the file set. The IOGPU and IOAccelerator classes are in a driver.
    def member(header, at, chosen, local=()):
        entries, strings = b"", b"\0"
        for kind, name, va in [(0x0F, n, v) for n, v in chosen.items()] + [(0x0E, n, v) for n, v in local]:
            if name == drop:
                continue
            entries += struct.pack("<IBBHQ", len(strings), kind, 1, 0, va)
            strings += name.encode() + b"\0"
        kc[at:at + len(entries)] = entries
        stroff = at + len(entries)
        kc[stroff:stroff + len(strings)] = strings
        assert stroff + len(strings) <= at + 0x7000
        cmd = struct.pack("<IIIIII", 2, 24, at, len(entries) // 16, stroff, len(strings))
        struct.pack_into("<IIIIIIII", kc, header, 0xFEEDFACF, 0x0100000C, 0, 11, 1, len(cmd), 0, 0)
        kc[header + 32:header + 32 + len(cmd)] = cmd
    driver = {k: v for k, v in syms.items() if "IOGPU" in k or "IOAccel" in k}
    member(0x1000, SYMTAB, {k: v for k, v in syms.items() if k not in driver})
    # a driver's private symbol of the same name must not win over the kernel's
    member(0x1800, SYMTAB + 0x7000, driver, [("_IOLog", other)] + ([(clash, other)] if clash else []))
    if clash:  # a second global one
        table = struct.unpack_from("<I", kc, 0x1800 + 40)[0]
        kc[table + 16 * (struct.unpack_from("<I", kc, 0x1800 + 44)[0] - 1) + 4] = 0x0F
    seg = struct.pack("<II16sQQQQiiII", 0x19, 72, b"__TEXT_EXEC", BASE, KC_BYTES, 0, KC_BYTES, 5, 5, 0, 0)
    sets = b"".join(struct.pack("<IIQQII8s", 0x80000035, 40, BASE + h, h, 32, 0, name)
                    for h, name in ((0x1000, b"kernel"), (0x1800, b"iogpu")))
    kc[:32] = struct.pack("<IIIIIIII", 0xFEEDFACF, 0x0100000C, 0, 12, 3, len(seg) + len(sets), 0, 0)
    kc[32:32 + len(seg) + len(sets)] = seg + sets
    # trust cache
    hashes = [hashlib.sha256(b"%d" % i).digest()[:20] + bytes([2, 0, 0, 0]) for i in range(500)]
    hashes += [spare(i) for i in range(SPARES)] if slot else []
    trust = struct.pack("<III16sI", 1, 8, 2, b"U" * 16, len(hashes)) + b"".join(sorted(hashes))
    trust += bytes(-len(trust) % 64)
    return b"stage 1".ljust(0x1000, b"\0") + trust + bytes(kc), len(trust) + 0x1000


def macho(tag, fat=False):
    """A signed Mach-O program as far as windfall-image looks, and its code hashes."""
    def one(t):
        cd = struct.pack(">IIIIIIIIIBBBB", 0xFADE0C02, 200, 0x20400, 2, 0, 0, 0, 0, 0, 32, 2, 0, 12)
        cd = (cd + t).ljust(200, b"\0")
        sig = struct.pack(">III", 0xFADE0CC0, 20 + len(cd), 1) + struct.pack(">II", 0, 20) + cd
        head = struct.pack("<IIIIIIII", 0xFEEDFACF, 0x0100000C, 0, 8, 1, 16, 0, 0) + struct.pack("<IIII", 0x1D, 16, 48, len(sig))
        return head + sig, hashlib.sha256(cd).digest()[:20]
    if not fat:
        data, h = one(tag)
        return data, [h]
    (a, ha), (b, hb) = one(tag + b" a"), one(tag + b" b")
    head = struct.pack(">II", 0xCAFEBABE, 2) + struct.pack(">IIIII", 0x0100000C, 0, 0x1000, len(a), 12) + \
        struct.pack(">IIIII", 0x0100000C, 0x80000002, 0x2000, len(b), 12)
    return head.ljust(0x1000, b"\0") + a.ljust(0x1000, b"\0") + b, [ha, hb]

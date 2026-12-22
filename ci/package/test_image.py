# SPDX-License-Identifier: GPL-3.0-or-later
"""windfall-image on a stand-in kernel image. Usage: test_image.py WINDFALL_IMAGE MODULE"""
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

import fake_image as fi

TOOL, MODULE = sys.argv[1], sys.argv[2]
work = Path(tempfile.mkdtemp())
passed = 0


def run(*args):
    r = subprocess.run([TOOL, *map(str, args)], capture_output=True, text=True)
    return r.returncode, r.stdout + r.stderr


def check(what, ok, detail=""):
    global passed
    if not ok:
        sys.exit(f"FAIL {what}: {detail}")
    passed += 1


def trust(img):
    count = struct.unpack_from("<I", img, 0x1000 + 28)[0]
    return [img[0x1000 + 32 + 24 * i:][:24] for i in range(count)]


host, kc = fi.build()
img, out = work / "kernel.img", work / "out.img"
img.write_bytes(host)
fat, fatHashes = fi.macho(b"bundle", fat=True)
thin, thinHashes = fi.macho(b"tool")
(work / "fat").write_bytes(fat)
(work / "thin").write_bytes(thin)

rc, text = run("status", img)
check("status of a host without Windfall", rc == 3 and "ready" in text, text)
rc, text = run("install", img, out, MODULE, "1.0", work / "fat", work / "thin")
check("install", rc == 0, text)
check("the input is untouched", img.read_bytes() == host)
new = out.read_bytes()
check("same size", len(new) == len(host))
before, after = trust(host), trust(new)
check("trust cache stays sorted", after == sorted(after) and len(after) == len(before))
check("programs trusted", {h + bytes([2, 0, 0, 0]) for h in fatHashes + thinHashes} == set(after) - set(before))
check("only spares were used", all(e.startswith(fi.PREFIX) for e in set(before) - set(after)))
changed = [i for i in range(kc, len(host)) if new[i] != host[i]]
check("only the slot changed in the kernel", kc + fi.SLOT <= changed[0] and changed[-1] < kc + fi.SLOT + 0x10000)
rc, text = run("status", out)
check("status with Windfall", rc == 0 and "1.0" in text, text)

rc, text = run("install", out, out, MODULE, "1.1", work / "thin")
check("update in place", rc == 0 and "1.1" in run("status", out)[1], text)
check("old hashes are gone after an update", set(trust(out.read_bytes())) - set(before) == {thinHashes[0] + bytes([2, 0, 0, 0])})
rc, text = run("remove", out, out)
check("remove", rc == 0, text)
check("remove gives back the host's image", out.read_bytes() == host)
check("remove twice is harmless", run("remove", out, out)[0] == 0 and out.read_bytes() == host)


def refuses(what, image, says, programs=(), module=MODULE):
    img.write_bytes(image)
    out.unlink(missing_ok=True)
    rc, text = run("install", img, out, module, "1.0", *programs)
    check(what, rc == 1 and says in text and not out.exists(), text)


refuses("a host without the hook", fi.build(slot=False)[0], "no add-on slot")
refuses("a kernel without a symbol", fi.build(drop="_ml_io_map")[0], "no _ml_io_map")
refuses("two global symbols of one name", fi.build(clash="_ml_io_map")[0], "two _ml_io_map")
refuses("a changed method table", fi.build(break_slot=("__ZTV12IOUserClient", 272))[0], "at slot 272")
refuses("not a kernel", b"x" * 100000, "no macOS kernel")
refuses("an unsigned program", host, "not a 64-bit Mach-O", [Path(__file__)])
refuses("a wrong module", host, "not a Windfall module", module=work / "thin")
other = bytearray(host)
struct.pack_into("<I", other, kc + fi.SLOT + 20, 0x1000)
other[kc + fi.SLOT + 32:kc + fi.SLOT + 37] = b"other"
refuses("another add-on", bytes(other), "another add-on (other)")
many = []
for i in range(17):
    p = work / f"p{i}"
    p.write_bytes(fi.macho(b"%d" % i, fat=True)[0])
    many.append(p)
refuses("more programs than spares", host, "spare trust entries", many)
img.write_bytes(fi.build(chained=False)[0])
check("plain method table pointers", run("install", img, out, MODULE, "1.0")[0] == 0)
print(f"windfall-image: {passed} checks passed")

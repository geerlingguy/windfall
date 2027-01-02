# SPDX-License-Identifier: MIT
"""Prints the symbols that a 64-bit Mach-O program needs from no library in particular (-undefined dynamic_lookup) and that
aren't weak. Usage: undefined.py PROGRAM"""
import struct
import sys

data = open(sys.argv[1], "rb").read()
magic, _, _, _, commands = struct.unpack_from("<5I", data)
assert magic == 0xFEEDFACF, "not a 64-bit Mach-O file"
at = 32
for _ in range(commands):
    command, size = struct.unpack_from("<2I", data, at)
    if command == 2:  # LC_SYMTAB
        symbols, count, strings, _ = struct.unpack_from("<4I", data, at + 8)
        for i in range(count):
            name, kind, _, desc, _ = struct.unpack_from("<IBBHQ", data, symbols + i * 16)
            # external, undefined, looked up everywhere or, as Zig 0.17 writes it, in the program itself, and no N_WEAK_REF
            if kind & 0xEF == 1 and desc >> 8 in (0, 0xFE) and not desc & 0x40:
                print(data[strings + name:data.index(0, strings + name)].decode())
    at += size

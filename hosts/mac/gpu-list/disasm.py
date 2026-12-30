# SPDX-License-Identifier: MIT
"""Prints the functions of a dyld_info disassembly that mention a word: disasm.py FILE WORD..."""
import re, sys
words = [w.lower() for w in sys.argv[2:]]
def out(f):
    if f and any(w in l.lower() for l in f for w in words): sys.stdout.write("".join(f[:400]) + "\n")
f = []
for l in open(sys.argv[1], errors="replace"):
    if re.match(r"^\S.*:\s*$", l): out(f); f = []
    f.append(l)
out(f)

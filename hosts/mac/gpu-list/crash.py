# SPDX-License-Identifier: MIT
"""Prints what matters in a crash report's body."""
import json, sys
d = json.load(sys.stdin)
im = d["usedImages"]
print({k: d.get(k) for k in ("procName", "exception", "termination", "asi", "lastExceptionBacktrace")})
for x in d["threads"][d.get("faultingThread", 0)]["frames"][:30]:
    print(" ", im[x["imageIndex"]].get("name"), x.get("symbol"), x.get("symbolLocation"), hex(x["imageOffset"]))

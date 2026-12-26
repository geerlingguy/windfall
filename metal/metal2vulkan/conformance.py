#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Run metal2vulkan's conformance suite on one of this Mac's Metal devices, and compare with the M3 Max.

conformance.py TOOL OUT [--limit SECONDS] [CASE ...]

TOOL is the `conformance` program built with conformance.patch. OUT gets one line for each case, and OUT.log what
the program printed. A case that ends the program is noted and the next one runs; a case without an answer after
SECONDS (60) stops the run, because the card may hang. The same command again goes on after the last case.
"""
import os
import re
import selectors
import signal
import subprocess
import sys
import time

args = sys.argv[1:]
limit = 60
if "--limit" in args:
    at = args.index("--limit")
    limit = int(args[at + 1])
    del args[at:at + 2]
tool, out, wanted = args[0], args[1], args[2:]
done = {}
if os.path.exists(out):
    for line in open(out):
        done[line.split("\t")[0]] = line.rstrip("\n").split("\t")[1]
names = wanted or [line.split("  ")[0] for line in subprocess.run(
    [tool, "cases"], capture_output=True, text=True, check=True).stdout.splitlines()]
todo = [name for name in names if name not in done]
result, log = open(out, "a"), open(out + ".log", "a")


def note(name, verdict):
    done[name] = verdict
    result.write(f"{name}\t{verdict}\n")
    result.flush()


hung = False
while todo and not hung:
    run = subprocess.Popen([tool, "check", *todo[:100]], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    wait = selectors.DefaultSelector()
    wait.register(run.stdout, selectors.EVENT_READ)
    now, rest = None, b""
    while True:
        if not wait.select(limit):
            hung = True
            run.send_signal(signal.SIGKILL)
            break
        data = os.read(run.stdout.fileno(), 65536)
        if not data:
            break
        lines = (rest + data).split(b"\n")
        rest = lines.pop()
        for line in (part.decode(errors="replace") for part in lines):
            log.write(line[:600] + "\n")
            if match := re.match(r"checking (\S+)", line):
                now = match[1]
            elif match := re.match(r"checked (\S+) (\S+)", line):
                note(match[1], match[2])
                now = None
    code = run.wait()
    log.flush()
    if now:
        note(now, "hang" if hung else "fault" if code == 86 else f"ended:{code}")
    elif code not in (0, 1):
        print(f"the program ended with {code} between two cases")
        break
    left = [name for name in todo if name not in done]
    if len(left) == len(todo):
        print("the program answered for no case")
        break
    todo = left
count = {}
for name in names:
    count[done.get(name, "not run")] = count.get(done.get(name, "not run"), 0) + 1
print("---")
print("\n".join(f"{number:6} {verdict}" for verdict, number in sorted(count.items(), key=lambda item: -item[1])))

#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Choose metal2vulkan's public test cases, and compare a run with its Apple M3 Max results.

  cases.py list SRC GROUP          the case IDs of a group, simplest first
  cases.py compare SRC RUN_DIR...  sort the runs' results and list every difference

Groups: compute, fragment, vertex, mesh, and out-of-bounds (compute cases that reach past
their buffers on purpose, which can hang or fault a GPU).
"""
import base64
import collections
import glob
import json
import os
import re
import struct
import sys

CORPUS = "crates/metal2vulkan-validation/corpus"
STAGES = {"kernel": "compute", "fragment": "fragment", "vertex": "vertex", "mesh": "mesh", "object": "mesh"}


def rows(pattern):
    for path in sorted(glob.glob(pattern)):
        with open(path) as file:
            for line in file:
                yield json.loads(line)


def group(case):
    stage = STAGES[case["stage"]]
    return "out-of-bounds" if stage == "compute" and case.get("out_of_bounds") else stage


def public(src):
    return {case["case_id"]: case for case in rows(f"{src}/{CORPUS}/cases/*.jsonl") if case.get("public_source")}


def effort(case):
    """Loop-free cases with few kinds of resources first."""
    plain = {"buffers", "dispatch"}
    extras = [key for key, value in case.items()
              if isinstance(value, (list, dict)) and value and key not in plain | {"compare", "output"}]
    grid = case.get("dispatch", {}).get("grid", [1, 1, 1])
    return (case["execution_safety"] != "loop_free", len(extras), grid[0] * grid[1] * grid[2], case["case_id"])


REFUSED = re.compile(r"not supported|unsupported|not implemented|isn't supported|aren't supported|"
                     r"doesn't support|does not support|can't|cannot|unrecognized selector|returned nil", re.I)


def outcome(run, logs):
    """refused, crash or hang, or failed, with the reason, for a run that gave no result."""
    text = run["detail"]
    for path in glob.glob(os.path.join(logs, f"*{run['case']}*")):
        with open(path, errors="replace") as file:
            text += "\n" + file.read()
    lines = [line.strip() for line in text.splitlines() if line.strip()]
    reason = next((line for line in lines if line.startswith("corpus-metal:")), lines[0] if lines else "")
    if run["outcome"] in ("device_crash", "wait_timeout", "timeout"):
        return "crash or hang", reason
    if run["outcome"] == "refused":
        return "failed", "not run: " + reason
    return ("refused" if REFUSED.search(text) else "failed"), reason


def describe(want, got):
    """How two outputs differ: words that differ, and the first one read as float and integer."""
    size = 4 if len(want) % 4 == 0 else 1
    differ = [at for at in range(0, len(want), size) if want[at:at + size] != got[at:at + size]]
    first = differ[0]
    text = f"{len(differ)} of {len(want) // size} {'words' if size == 4 else 'bytes'}, first at byte {first}: "
    if size == 1:
        return text + f"{want[first]:#x} expected, {got[first]:#x}"
    a, b = want[first:first + 4], got[first:first + 4]
    return text + (f"{a[::-1].hex()} ({struct.unpack('<f', a)[0]:.7g}) expected, "
                   f"{b[::-1].hex()} ({struct.unpack('<f', b)[0]:.7g})")


def close(want, got):
    """The largest difference in units in the last place, read as 32-bit floats, or None."""
    if len(want) % 4:
        return None
    worst = 0
    for (a,), (b,) in zip(struct.iter_unpack("<i", want), struct.iter_unpack("<i", got)):
        if a != b:
            exponents = (a >> 23 & 255, b >> 23 & 255)
            if (a ^ b) < 0 or 0 in exponents or 255 in exponents:
                return None
            worst = max(worst, abs(a - b))
    return worst


def compare(src, runs):
    cases = public(src)
    expected = {row["case_id"]: row for row in rows(f"{src}/{CORPUS}/observations/metal/*.jsonl")
                if row["environment_id"] == "apple-m3-max-macos27.0.1"}
    results = {}
    for run_dir in runs:
        got = {row["case_id"]: row for row in rows(os.path.join(run_dir, "rows.jsonl"))}
        with open(os.path.join(run_dir, "done.tsv")) as file:
            for line in file:
                fields = line.rstrip("\n").split("\t")
                if len(fields) < 6 or fields[0] not in cases:
                    continue
                run = dict(zip(("case", "pass", "outcome", "ended", "seconds", "detail"), fields))
                case = cases[run["case"]]
                row = got.get(run["case"])
                if row and row["status"] == "qualified":
                    want = base64.b64decode(expected[run["case"]]["output_b64"])
                    have = base64.b64decode(row["output_b64"])
                    if want == have:
                        results[run["case"]] = (case, "match", "")
                    else:
                        ulp = close(want, have)
                        results[run["case"]] = (case, "close" if ulp is not None and ulp <= 4 else "different",
                                                describe(want, have) + (f", at most {ulp} ULP" if ulp is not None else ""))
                else:
                    results[run["case"]] = (case, *outcome(run, os.path.join(run_dir, "logs")))
    kinds = ["match", "close", "different", "refused", "failed", "crash or hang"]
    print("| Group | " + " | ".join(kinds) + " | Total |\n|---|" + "---:|" * (len(kinds) + 1))
    for name in ["compute", "fragment", "vertex", "mesh", "out-of-bounds"]:
        counts = collections.Counter(kind for case, kind, _ in results.values() if group(case) == name)
        if counts:
            print(f"| {name} | " + " | ".join(str(counts[kind]) for kind in kinds) + f" | {sum(counts.values())} |")
    print()
    for case, kind, detail in sorted(results.values(), key=lambda r: (kinds.index(r[1]), r[2], r[0]["name"])):
        if kind != "match":
            print("\t".join([kind, group(case), case["case_id"][:12],
                             os.path.basename(case["public_source"]), case["name"], detail]))


def main():
    if len(sys.argv) == 4 and sys.argv[1] == "list":
        chosen = [case for case in public(sys.argv[2]).values() if group(case) == sys.argv[3]]
        print("\n".join(case["case_id"] for case in sorted(chosen, key=effort)))
    elif len(sys.argv) >= 4 and sys.argv[1] == "compare":
        compare(sys.argv[2], sys.argv[3:])
    else:
        raise SystemExit(__doc__)


main()

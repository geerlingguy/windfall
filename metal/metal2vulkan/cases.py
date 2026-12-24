#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Pick metal2vulkan's public Metal cases, and compare a run with its M3 Max results. See README.md.

  cases.py list METAL2VULKAN GROUP [LIMIT]   the case IDs of a group, as arguments for corpus-metal
  cases.py report METAL2VULKAN OUT           what became of each case that `corpus-metal --batch --out OUT` ran
"""
import base64
import collections
import json
import pathlib
import struct
import sys

CORPUS = "crates/metal2vulkan-validation/corpus"
GROUPS = ("simple", "compute", "graphics", "mesh", "out-of-bounds")
# A failed run whose message says that the shader ran and gave a wrong or changing result
WRONG = ("left the selected output exactly as authored", "but Metal changed the selected output", "nondeterministic")


def rows(folder):
    for path in sorted(pathlib.Path(folder).glob("*.jsonl")):
        with open(path, encoding="utf-8") as lines:
            yield from map(json.loads, lines)


def group(case):
    if case.get("out_of_bounds"):
        return "out-of-bounds"
    if case["stage"] in ("mesh", "object"):
        return "mesh"
    if case["stage"] != "kernel":
        return "graphics"
    simple = case["execution_safety"] == "loop_free" and case["output"]["kind"] == "buffer" and not any(
        case.get(k) for k in ("textures", "texture_arrays", "samplers", "threadgroup_memory", "imageblock", "command_buffers",
                              "acceleration_structures", "visible_function_references", "visible_function_tables",
                              "intersection_function_tables", "argument_buffer_buffers", "argument_buffer_textures"))
    return "simple" if simple else "compute"


def public_cases(repo):
    cases = {c["case_id"]: c for c in rows(pathlib.Path(repo) / CORPUS / "cases") if c.get("public_source")}
    if not cases:
        sys.exit(f"no public cases in {repo}/{CORPUS}")
    return cases


def difference(got, want):
    if len(got) != len(want):
        return f"{len(got)} bytes instead of {len(want)}"
    bad = [i for i in range(len(want)) if got[i] != want[i]]
    text = f"{len(bad)} of {len(want)} bytes, the first at {bad[0]}"
    at = bad[0] & ~3
    if at + 4 <= len(want):
        g, w = got[at:at + 4], want[at:at + 4]
        text += f": {g.hex()} instead of {w.hex()} (as floats {struct.unpack('<f', g)[0]:.9g}, {struct.unpack('<f', w)[0]:.9g})"
    return text


def list_cases(repo, wanted, limit=None):
    if wanted not in GROUPS:
        sys.exit(f"unknown group {wanted}: one of {', '.join(GROUPS)}")
    ids = sorted(i for i, c in public_cases(repo).items() if group(c) == wanted)
    for i in ids[:int(limit) if limit else None]:
        print("--case-id", i)


def report(repo, out):
    cases = public_cases(repo)
    reference = {r["case_id"]: r for r in rows(pathlib.Path(repo) / CORPUS / "observations/metal")}
    out = pathlib.Path(out)
    # a line without its end was cut short, and corpus-metal runs that case again
    done = [l.split("\t", 5) for l in (out / "done.tsv").read_text(encoding="utf-8").split("\n")[:-1] if l]
    ours = {}
    if (out / "rows.jsonl").exists():
        for line in (out / "rows.jsonl").read_text(encoding="utf-8").split("\n")[:-1]:
            row = json.loads(line)
            ours[row["case_id"]] = row
    found = collections.defaultdict(list)
    for case_id, _, outcome, ended, _, detail in {l[0]: l for l in done}.values():
        case = cases.get(case_id)
        if not case:
            kind, note = "not run", "not a public case"
        elif reference.get(case_id, {}).get("status") != "qualified":
            kind, note = "not run", "the M3 Max has no result either"
        elif outcome == "qualified":
            if case_id not in ours:
                sys.exit(f"{out}/rows.jsonl has no result for {case_id}")
            got, want = (base64.b64decode(r["output_b64"]) for r in (ours[case_id], reference[case_id]))
            if ours[case_id]["input_sha256"] != reference[case_id]["input_sha256"]:
                kind, note = "not run", "the M3 Max's result is of other inputs"
            else:
                kind, note = ("match", "") if got == want else ("different result", difference(got, want))
        elif outcome == "failed" and any(w in detail for w in WRONG):
            kind, note = "different result", detail
        elif outcome == "failed" and ended == "exit=1":
            kind, note = "refused", detail
        elif outcome in ("refused", "reference_gap"):
            kind, note = "refused", detail
        else:
            kind, note = "crash or hang", f"{outcome} {ended} {detail}"
        found[kind].append((pathlib.Path(case["public_source"]).stem if case else "?", case["name"] if case else "?", case_id, note))
    print(", ".join(f"{len(found[k])} {k}" for k in ("match", "different result", "refused", "crash or hang", "not run")))
    for kind in ("crash or hang", "different result", "refused", "not run"):
        by_source = collections.defaultdict(list)
        for source, *rest in sorted(found[kind]):
            by_source[source].append(rest)
        if by_source:
            print(f"\n{kind}")
        for source, those in sorted(by_source.items(), key=lambda s: -len(s[1])):
            print(f"  {source} ({len(those)})")
            for name, case_id, note in those:
                print(f"    {case_id[:12]} {name}: {note}")
    return 1 if found["different result"] or found["crash or hang"] else 0


if __name__ == "__main__":
    if len(sys.argv) in (4, 5) and sys.argv[1] == "list":
        list_cases(*sys.argv[2:])
    elif len(sys.argv) == 4 and sys.argv[1] == "report":
        sys.exit(report(*sys.argv[2:]))
    else:
        sys.exit(__doc__)

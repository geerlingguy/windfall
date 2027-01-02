#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Checks that a card is in every table that has to list it (docs/porting.md, "Add it to the tables"). Needs only Python.

Usage: ci/cards.py [DIR]    DIR is a checkout, by default the one with this script
"""
import glob
import os
import re
import sys

root = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
PLIST, NAMES, CHARTS = "hosts/mac/dext/Info.plist", "hosts/mac/dext/WindfallDriver.cpp", "docs/charts/index.html"
MAC = re.compile(r"\bMac\b")
YES, NO = "✅", "➖"
# Where the vendor's table and the charts have a name that can't be told from the main README's
FULL_NAMES = {"RTX PRO 6000 Blackwell": "RTX PRO 6000 Blackwell Max-Q"}
CHART_NAMES = {"RTX PRO 6000 Blackwell": "RTX PRO 6000 Max-Q"}
problems, notes = [], []


def read(path):
    with open(os.path.join(root, path), encoding="utf-8") as f:
        return f.read()


def plain(cell):  # without footnotes and links
    return re.sub(r"\[([^]]*)\]\([^)]*\)", r"\1", re.sub(r"<sup>.*?</sup>", "", cell)).strip()


def tables(path):
    """Each Markdown table as a list of rows, without the |---| line."""
    found, rows = [], []
    for line in read(path).split("\n") + [""]:
        if line.startswith("|"):
            rows.append([c.strip() for c in re.split(r"(?<!\\)\|", line.strip())[1:-1]])
        elif rows:
            if any(len(r) != len(rows[0]) for r in rows):
                problems.append(f"{path}: a row of the table '{' | '.join(rows[0][:4])} ...' has too many or too few cells")
            found.append([rows[0]] + rows[2:])
            rows = []
    return found


def section(text, heading):
    at = text.find(f"\n{heading}\n")
    if at < 0:
        sys.exit(f"README.md has no '{heading}'")
    level = heading.split()[0]
    end = re.search(rf"\n#{{1,{len(level)}}} ", text[at + len(heading):])
    return text[at:at + len(heading) + end.start()] if end else text[at:]


readme = read("README.md")
# The main README: compatibility, features (HTML) and Macs
main, mac = None, None
for t in tables("README.md"):
    if t[0][0] == "" and len(t[0]) > 2:
        if main is None:
            main = t
        elif mac is None:
            mac = t
if not main or not mac:
    sys.exit("README.md: the tables of cards are missing")
cards = [plain(c) for c in main[0][1:]]
hosts = {plain(r[0]): dict(zip(cards, map(plain, r[1:]))) for r in main[1:]}
mac_hosts = [h for h in hosts if MAC.search(h)]

features = re.sub(r"<!--.*?-->", "", section(readme, "## Supported features"), flags=re.S).split("</table>")[0]
columns = [plain(c) for c in re.findall(r"<th>(.*?)</th>", features.split("</thead>")[0], re.S)][1:]
if columns != cards:
    problems.append("README.md: 'Supported features' needs the same cards as 'Compatibility', in the same order. "
                    f"Different: {', '.join(sorted(set(columns) ^ set(cards))) or 'the order'}")
for row in re.findall(r"<tr.*?</tr>", features.split("</thead>")[-1], re.S):
    cells = re.findall(r"<td[^>]*>", row)
    span = re.search(r'colspan="(\d+)"', row)
    if (int(span.group(1)) if span else len(cells)) != len(columns) + 1:
        what = re.search(r'align="left">(.*?)</t', row, re.S)
        problems.append(f"README.md: 'Supported features', row '{plain(what.group(1)) if what else row[:40]}' needs {len(columns) + 1} cells")

ran_on_mac = [c for c in cards if any(hosts[h].get(c) == YES for h in mac_hosts)]
if [plain(c) for c in mac[0][1:]] != ran_on_mac:
    problems.append("README.md: the table under 'Apple silicon Macs' needs the cards that have a ✅ for a Mac in 'Compatibility', in the same order. "
                    f"Different: {', '.join(sorted(set(map(plain, mac[0][1:])) ^ set(ran_on_mac))) or 'the order'}")

# Footnotes: each number that a table has, and no others
for heading in ("## Supported features", "### Apple silicon Macs"):
    text = section(readme, heading)
    if heading.startswith("## "):
        text = text.split("\n### ")[0]
    body, _, foot = text.partition("<details>")
    used, given = set(re.findall(r"<sup>(\d+)</sup>", body)), set(re.findall(r"^<sup>(\d+)</sup>", foot, re.M))
    for n in sorted(used ^ given, key=int):
        problems.append(f"README.md: '{heading.lstrip('# ')}', footnote {n} is " + ("missing" if n in used else "not used in the table"))

# Every card, tested or not: the vendors' tables
listed = {}  # PCI ID -> the Mac cells of its rows
rows = []
for path in sorted(glob.glob(os.path.join(root, "*/README.md"))):
    path = os.path.relpath(path, root)
    for t in tables(path):
        vendor = next((m.group(1) for m in (re.fullmatch(r"PCI ID \(([0-9a-f]{4}):\)", c) for c in t[0]) if m), None)
        if not vendor:
            continue
        ids_at, names = t[0].index(f"PCI ID ({vendor}:)"), [plain(c) for c in t[0]]
        for h in hosts:
            if h not in names:
                problems.append(f"{path}: the table of cards has no column '{h}', as the main README's row")
        for r in t[1:]:
            cells = dict(zip(names, map(plain, r)))
            rows.append((path, cells[names[0]], cells))
            on_mac = [v for k, v in cells.items() if MAC.search(k)]
            for a, b in re.findall(r"\b([0-9a-f]{4})(?:-([0-9a-f]{4}))?\b", re.sub(r"\(.*?\)", "", r[ids_at])):
                for i in range(int(a, 16), int(b or a, 16) + 1):
                    listed.setdefault((vendor, f"{i:04x}"), []).append((path, cells[names[0]], on_mac))


def of(card):  # the rows for a card of the main README, whose names there can be longer ("RTX 3060 12GB")
    same = [r for r in rows if r[1] == FULL_NAMES.get(card, card)]
    return same or [r for r in rows if r[1].startswith(card + " ")]


covered = set()
for c in cards:
    mine = of(c)
    covered |= {r[1] for r in mine}
    if not mine:
        problems.append(f"{c}: has a column in the main README, but no row of its own in a vendor's table (amdgpu/README.md, nvidia/README.md)")
    for h in hosts:
        if mine and (hosts[h].get(c) == YES) != any(r[2].get(h) == YES for r in mine):
            problems.append(f"{c}: '{h}' is {hosts[h].get(c)} in the main README, but {', '.join(sorted({str(r[2].get(h)) for r in mine}))} in {mine[0][0]}")
for path, name, cells in rows:
    if YES in cells.values() and name not in covered:
        problems.append(f"{name}: works according to {path}, but has no column in the main README's tables")

# The Mac's driver extension
match = re.search(r"<key>IOPCIMatch</key>\s*<string>(.*?)</string>", read(PLIST), re.S)
taken = {(v, d) for d, v in re.findall(r"0x([0-9a-f]{4})([0-9a-f]{4})", match.group(1))}
code = read(NAMES)
named = set(re.findall(r"case 0x([0-9a-f]{4}):", code[code.index("*model("):]))
for vendor, device in sorted(taken):
    where = listed.get((vendor, device))
    if not where:
        problems.append(f"{vendor}:{device}: {PLIST} has it, but no table of cards")
    elif all(v == NO for _, _, on_mac in where for v in on_mac):
        problems.append(f"{where[0][1]}: {PLIST} has the PCI ID, so it isn't ➖ for a Mac in {where[0][0]}")
    if device not in named:
        problems.append(f"{vendor}:{device}: has no name in model() in {NAMES}")
for (vendor, device), where in sorted(listed.items()):
    for path, name, on_mac in where:
        if any(v != NO for v in on_mac) and (vendor, device) not in taken:
            problems.append(f"{vendor}:{device} ({name}): not ➖ for a Mac in {path}, but {PLIST} doesn't have it")

# The charts
charts = read(CHARTS)
block = re.search(r"var CARDS = \{(.*?)\};", charts, re.S).group(1)
known = set(re.findall(r"'([^']+)':", block))
systems = set(re.findall(r"(\w+): '", re.search(r"var SYSTEMS = \{(.*?)\};", charts, re.S).group(1)))
results = re.findall(r"\{ card: '([^']+)', system: '([^']+)'", charts)
for card, system in results:
    if card not in known:
        problems.append(f"{card}: has a result in {CHARTS}, but isn't in CARDS there")
    if system not in systems:
        problems.append(f"{system}: has a result in {CHARTS}, but isn't in SYSTEMS there")
for c in cards:
    if CHART_NAMES.get(c, c.replace("Radeon ", "")) not in {card for card, _ in results}:
        notes.append(f"{c}: has no benchmark in {CHARTS} yet")

for n in notes:
    print("note: " + n)
for p in dict.fromkeys(problems):
    print("PROBLEM: " + p)
if problems:
    sys.exit("The tables of cards don't agree. docs/porting.md says which ones a card has to be in.")
print(f"{len(cards)} tested cards, {len(rows)} rows in the vendors' tables and {len(taken)} PCI IDs on Macs agree")

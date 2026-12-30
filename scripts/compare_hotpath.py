#!/usr/bin/env python3
"""Runs two cpeed_hotpath builds alternately (so both see the same machine noise) and
prints the median of each row's mean and p99 for each, plus instruction counts if given.

    scripts/compare_hotpath.py OLD_BINARY NEW_BINARY [RUNS] [--ir OLD.md NEW.md]
"""
import re, statistics, subprocess, sys

old, new = sys.argv[1], sys.argv[2]
runs = int(sys.argv[3]) if len(sys.argv) > 3 and sys.argv[3].isdigit() else 5
ir = {}
if "--ir" in sys.argv:
    k = sys.argv.index("--ir")
    for tag, path in (("old", sys.argv[k + 1]), ("new", sys.argv[k + 2])):
        for line in open(path):
            m = re.match(r"\|\s*(.+?)\s*\|\s*([\d.]+)\s*\|", line)
            if m: ir[(tag, m.group(1))] = float(m.group(2))

def run(binary):
    out = subprocess.run([binary, "--core", "1"], capture_output=True, text=True).stdout
    rows = {}
    for line in out.splitlines():
        m = re.match(r"\| (.+?) \| ([\d.]+) ns/\w+ \| (\d+) \| (\d+) \|", line)
        if m: rows[m.group(1)] = (float(m.group(2)), float(m.group(4)))
    return rows

res = {"old": {}, "new": {}}
for _ in range(runs):
    for tag, b in (("old", old), ("new", new)):
        for name, v in run(b).items(): res[tag].setdefault(name, []).append(v)

print("| Component | Before: mean, p99 | After: mean, p99 | Instructions before → after |")
print("|---|---|---|---|")
for name in res["new"]:
    o, n = res["old"].get(name), res["new"][name]
    def fmt(v):
        return f"{statistics.median(x[0] for x in v):.1f} ns, {statistics.median(x[1] for x in v):.0f} ns" if v else "n/a"
    short = re.sub(r" \(.*\)$", "", name)
    i_old = ir.get(("old", name)) or ir.get(("old", short)); i_new = ir.get(("new", name)) or ir.get(("new", short))
    ins = f"{i_old:,.0f} → {i_new:,.0f}" if i_old and i_new else ""
    print(f"| {name} | {fmt(o)} | {fmt(n)} | {ins} |")

#!/usr/bin/env python3
"""Interleaved A/B runs of cpeed_itch builds on a real ITCH day.

ab_itch.py FILE REPS SPEC...   SPEC = label=binary[,extra,args]  (args comma-separated)

Runs every build once per round, REPS rounds, so that all builds see the same machine
state; prints a markdown table with the minimum and median ns/msg of each, the state
digest (builds that differ in speed only must agree on it) and every run. A file whose
name ends in day.itch is streamed through stdin instead of mmap'd (a full day is larger
than the memory of a CI runner).
"""
import statistics, subprocess, sys, re

file, reps, specs = sys.argv[1], int(sys.argv[2]), sys.argv[3:]
runs = {s.split('=')[0]: [] for s in specs}
digests = {}
for r in range(reps):
    for s in specs:
        label, rest = s.split('=', 1)
        parts = rest.split(',')
        stdin = file.endswith('day.itch')  # the full day streams from disk instead of being mmap'd into RAM
        cmd = [parts[0], '-' if stdin else file, '--no-timing'] + ' '.join(parts[1:]).split()
        with open(file, 'rb') if stdin else open('/dev/null', 'rb') as f:
            out = subprocess.run(cmd, stdin=f, capture_output=True, text=True).stdout
        m = re.search(r'([0-9.]+) ns/msg mean', out)
        d = re.search(r'digest[^:]*: ([0-9a-f]+)', out)
        runs[label].append(float(m.group(1)) if m else float('nan'))
        digests[label] = d.group(1) if d else '?'
        print(f'run {r + 1} {label}: {runs[label][-1]} ns/msg', file=sys.stderr, flush=True)
base = min(runs[specs[0].split('=')[0]])
print('| variant | min ns/msg | median | vs first (min) | state digest | runs |')
print('|---|---|---|---|---|---|')
for label, v in runs.items():
    print(f'| {label} | {min(v):.1f} | {statistics.median(v):.1f} | {100 * (min(v) / base - 1):+.1f}% | {digests[label]} | {", ".join(f"{x:.1f}" for x in v)} |')

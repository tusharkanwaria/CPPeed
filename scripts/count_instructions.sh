#!/usr/bin/env bash
# Instructions per operation for each cpeed_hotpath benchmark, counted by Callgrind
# around the measured loop only. Deterministic: the same build gives the same counts on
# any machine, so before/after comparisons are not at the mercy of a noisy host.
#   scripts/count_instructions.sh [path/to/cpeed_hotpath] [--only GROUP]
set -euo pipefail
bin="${1:-build/cpeed_hotpath}"; shift || true
out=$(mktemp -d)
valgrind --tool=callgrind --collect-atstart=no --callgrind-out-file="$out/cg.%p" "$bin" "$@" >/dev/null 2>"$out/log" || { cat "$out/log"; exit 1; }
echo "| Component | Instructions per operation |"
echo "|---|---|"
for f in "$out"/cg.*; do
  label=$(sed -n 's/^desc: Trigger: Client Request: //p' "$f")
  [[ -z "$label" ]] && continue
  ir=$(sed -n 's/^summary: //p;s/^totals: //p' "$f" | head -1 | awk '{print $1}')
  name="${label%|*}"; n="${label##*|}"
  awk -v name="$name" -v ir="$ir" -v n="$n" 'BEGIN { printf "| %s | %.1f |\n", name, ir / n }'
done | sort -t'|' -k2
rm -rf "$out"

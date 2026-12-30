#!/usr/bin/env bash
# Builds tools/decisions.cpp against this tree and against another commit, runs both and
# compares: every order hash, PnL and counter must match. Usage:
#   scripts/same_decisions.sh [BASE_COMMIT]   (default: HEAD)
set -euo pipefail
src="$(cd "$(dirname "$0")/.." && pwd)"
base="${1:-HEAD}"
work=$(mktemp -d)
git -C "$src" worktree add -q "$work/base" "$base"
cxx="${CXX:-g++}"
flags=(-std=c++20 -O3 -DNDEBUG -pthread)
"$cxx" "${flags[@]}" -I"$work/base/include" "$src/tools/decisions.cpp" -o "$work/base.bin"
"$cxx" "${flags[@]}" -I"$src/include" "$src/tools/decisions.cpp" -o "$work/new.bin"
"$work/base.bin" > "$work/base.txt"
"$work/new.bin" > "$work/new.txt"
git -C "$src" worktree remove --force "$work/base"
if diff -u "$work/base.txt" "$work/new.txt"; then
  echo "identical decisions: $(wc -l < "$work/new.txt") fingerprints match $base"
  rm -rf "$work"
else
  echo "DECISIONS DIFFER from $base"
  exit 1
fi

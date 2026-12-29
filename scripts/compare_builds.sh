#!/usr/bin/env bash
# Builds cpeed_itch with different optimisation settings and replays the same input
# through each, so the effect of every compiler option is measured, not assumed.
#
#   scripts/compare_builds.sh                       # synthetic day, 20 M messages
#   scripts/compare_builds.sh 01302019.NASDAQ_ITCH50.gz
#
# Variants: -O2, -O3, -O3 -march=native, + LTO, + PGO (profile from a different
# synthetic day, so the profile is not fitted to the measured input). Prints a table.
set -euo pipefail
src="$(cd "$(dirname "$0")/.." && pwd)"
input="${1:-}"
cxx="${CXX:-g++}"
work="${WORK:-$src/build-variants}"
core="${CORE:-1}"
mkdir -p "$work"

synthetic=""
if [[ -z "$input" ]]; then
  synthetic="$work/synthetic.itch"
fi

build() {  # name, cmake args...
  local dir="$work/$1"; shift
  cmake -S "$src" -B "$dir" -DCMAKE_CXX_COMPILER="$cxx" "$@" >/dev/null
  cmake --build "$dir" -j --target cpeed_itch >/dev/null
}

run() {  # dir -> "ns/msg"
  local bin="$work/$1/cpeed_itch" args=(--no-timing --core "$core")
  if [[ -n "$synthetic" ]]; then
    "$bin" "$synthetic" "${args[@]}" --repeat 3
  elif [[ "$input" == *.gz ]]; then
    gzip -dc "$input" | "$bin" - "${args[@]}"
  else
    "$bin" "$input" "${args[@]}" --repeat 3
  fi | sed -n 's/.*= \([0-9.]*\) M msgs\/s, \([0-9.]*\) ns\/msg.*/\2 ns\/msg (\1 M msgs\/s)/p'
}

release=(-DCMAKE_BUILD_TYPE=Release)
build O2 "${release[@]}" -DCMAKE_CXX_FLAGS_RELEASE="-O2 -DNDEBUG"
if [[ -n "$synthetic" ]]; then
  "$work/O2/cpeed_itch" --synthetic 20000000 --write "$synthetic" 2>/dev/null
fi
build O3 "${release[@]}" -DCMAKE_CXX_FLAGS_RELEASE="-O3 -DNDEBUG"
build native "${release[@]}" -DCMAKE_CXX_FLAGS_RELEASE="-O3 -DNDEBUG" -DCPEED_NATIVE=ON
build lto "${release[@]}" -DCMAKE_CXX_FLAGS_RELEASE="-O3 -DNDEBUG" -DCPEED_NATIVE=ON -DCPEED_LTO=ON
# PGO: instrument, train on a different synthetic day, rebuild with the profile.
pgo=(-DCMAKE_CXX_FLAGS_RELEASE="-O3 -DNDEBUG" -DCPEED_NATIVE=ON -DCPEED_LTO=ON -DCPEED_PGO_DIR="$work/pgo-profile")
rm -rf "$work/pgo-profile"
build pgo "${release[@]}" "${pgo[@]}" -DCPEED_PGO=generate
"$work/pgo/cpeed_itch" --synthetic 5000000 --no-timing >/dev/null 2>&1
if [[ "$cxx" == *clang* ]]; then
  llvm-profdata merge -o "$work/pgo-profile/merged.profdata" "$work/pgo-profile"/*.profraw
fi
build pgo "${release[@]}" "${pgo[@]}" -DCPEED_PGO=use

echo "| Build | Parse + book, mean |"
echo "|---|---|"
for v in "O2:-O2" "O3:-O3" "native:-O3 -march=native" "lto:-O3 -march=native + LTO" "pgo:-O3 -march=native + LTO + PGO"; do
  echo "| ${v#*:} | $(run "${v%%:*}") |"
done

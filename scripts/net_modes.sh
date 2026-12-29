#!/usr/bin/env bash
# Runs the venue and the trading client once per receive mode (spin, epoll, io_uring)
# and prints a table of kernel->user wake-up and tick-to-trade latencies.
#   scripts/net_modes.sh [build-dir] [messages] [rate]
set -euo pipefail
b="${1:-build}"
n="${2:-200000}"
rate="${3:-100000}"
echo "| Receive mode | Wake-up p50 / p99 (us) | Tick-to-trade in process p50 / p99 (us) | Wire to wire p50 / p99 (us) | CPU when idle |"
echo "|---|---|---|---|---|"
for mode in spin epoll uring; do
  "$b/cpeed_venue" --synthetic "$n" --rate "$rate" --core 0 --linger 1 > /tmp/venue.$mode 2>/dev/null &
  sleep 0.3
  "$b/cpeed_t2t" --mode "$mode" --core 1 > /tmp/client.$mode 2>/dev/null || true
  wait
  pq() { sed -n "s/.*$1.*p50 \([0-9.]*\), p90 [0-9.]*, p99 \([0-9.]*\),.*/\1 \/ \2/p" "$2" | head -1; }
  idle=$([[ $mode == epoll ]] && echo "~0 (sleeps in epoll_wait)" || echo "one core at 100%")
  echo "| $mode | $(pq 'wake-up' /tmp/client.$mode) | $(pq 'tick-to-trade' /tmp/client.$mode) | $(pq 'wire to wire' /tmp/venue.$mode) | $idle |"
done

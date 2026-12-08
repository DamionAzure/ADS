#!/usr/bin/env bash
# run_bench.sh -- one command to reproduce every ADS latency/contention
# number:     bash bench/run_bench.sh [quick]
# Builds libads + the benchmarks into build/bench, runs them, and writes a
# timestamped report to bench/results/ (machine info included, because a
# latency number without its CPU count and wait strategy is not a result).
set -euo pipefail
cd "$(dirname "$0")/.."
CC="${CC:-gcc}"
OUT=build/bench; mkdir -p "$OUT" bench/results
ROUNDS=20000; TSEC=3; [ "${1:-}" = quick ] && { ROUNDS=3000; TSEC=1; }

echo "== build ($CC)"
$CC -std=c11 -O2 -shared -fPIC -DADS_BUILD_DLL -fvisibility=hidden -Wall -Wextra -Iinclude -o "$OUT/libads.so" src/*.c -lpthread
$CC -std=gnu11 -O2 -Wall -Wextra -Iinclude -o "$OUT/bench_pingpong" bench/bench_pingpong.c -L"$OUT" -lads -lpthread -Wl,-rpath,'$ORIGIN'
$CC -std=gnu11 -O2 -Wall -Wextra -Iinclude -o "$OUT/bench_threads"  bench/bench_threads.c  -L"$OUT" -lads -lpthread -lm -Wl,-rpath,'$ORIGIN'

REPORT="bench/results/$(date -u +%Y%m%dT%H%M%SZ).txt"
{
  echo "ADS benchmark report"
  echo "date:    $(date -u +%FT%TZ)"
  echo "kernel:  $(uname -sr)"
  echo "cpu:     $(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2- | sed 's/^ //')"
  echo "cpus:    $(nproc) online"
  echo "abi:     $(python3 -I tools/abi_tools.py check "$OUT/libads.so")"
  echo
  echo "== C <-> C round trip, 1 pair, explicit address (Test 1)"
  "$OUT/bench_pingpong" --pairs 1 --rounds "$ROUNDS" --wait yield
  "$OUT/bench_pingpong" --pairs 1 --rounds "$ROUNDS" --wait spin
  echo; echo "== 1000-byte payload (overflow arena)"
  "$OUT/bench_pingpong" --pairs 1 --rounds "$ROUNDS" --payload 1000 --wait yield
  echo; echo "== contention: 8 pairs = 16 processes on one region (Test 4)"
  "$OUT/bench_pingpong" --pairs 8 --rounds "$((ROUNDS/4))" --wait yield
  echo; echo "== Python (ctypes) <-> C"
  python3 -I bench/bench_py.py --lib "$OUT/libads.so" --pong "$OUT/bench_pingpong" --rounds "$((ROUNDS/2))"
  echo; echo "== threads on one address (spinlock fairness), ${TSEC}s each"
  for t in 2 8 32; do
    "$OUT/bench_threads" "$((900000 + t))" "$t" "$TSEC" 2>&1 | grep -E '^CSV,' | awk -F, '{printf "  threads=%-3s ops/s=%-10.0f fairness(min/max wins)=%s\n",$2,$5,$13}'
  done
} 2>&1 | tee "$REPORT"
echo; echo "report written to $REPORT"

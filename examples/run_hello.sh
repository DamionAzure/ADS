#!/usr/bin/env bash
# Two-language Hello World: C <-> Python through one ADS region.
# Usage: bash examples/run_hello.sh [build-dir]   (default: build)
set -euo pipefail
cd "$(dirname "$0")/.."
B="${1:-build}"
[ -f "$B/libads.so" ] || { cmake -S . -B "$B" >/dev/null && cmake --build "$B" >/dev/null; }
rm -f /dev/shm/ads_7_* 2>/dev/null || true
gcc -std=gnu11 -Iinclude -o "$B/hello_c" examples/hello_c.c -L"$B" -lads -Wl,-rpath,"$PWD/$B"
python3 examples/hello.py "$B/libads.so" > "$B/hello_py.out" &
PY=$!
timeout 20 "$B/hello_c"
wait $PY
cat "$B/hello_py.out"

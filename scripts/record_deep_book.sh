#!/usr/bin/env bash
# Measures add + cancel in a 5,000-level book with the old level search and the
# new one (README issue 25), and draws the chart.
# Usage: scripts/record_deep_book.sh [cpu]      Needs a full clone.
set -euo pipefail
cd "$(dirname "$0")/.."
CPU="${1:-2}"
OLD=4da62e7                 # last commit before the change
OUT=docs/deep-book.txt
W="$(mktemp -d)"; trap 'rm -rf "$W"' EXIT
mkdir "$W/old"
git archive "$OLD" include src | tar -x -C "$W/old"
F="-std=c++20 -O3 -DNDEBUG"
g++ $F -I"$W/old/include" bench/bench_deep_book.cpp "$W/old/src/core/order_book.cpp" -o "$W/before"
g++ $F -Iinclude          bench/bench_deep_book.cpp src/core/order_book.cpp          -o "$W/after"
{
    echo "Add + cancel in a deep book (bench/bench_deep_book.cpp), $(date +%Y-%m-%d)"
    grep -m1 "model name" /proc/cpuinfo | sed 's/.*: //'
    echo "$(g++ --version | head -1), $F, Linux $(uname -r)"
    if grep -qi microsoft /proc/version; then echo "WSL2: pinned to CPU $CPU, not isolated"; else echo "pinned to CPU $CPU"; fi
    for v in before after; do echo; echo "== $v"; taskset -c "$CPU" "$W/$v" 5000; done
} > "$OUT.tmp"
mv "$OUT.tmp" "$OUT"
cat "$OUT"
python3 scripts/chart_deep_book.py

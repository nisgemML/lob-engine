#!/usr/bin/env bash
# Measures the best-price fix (README issue 19) on one core with hardware
# counters: the old order book against the current one, at several depths.
#
# Usage: sudo scripts/hw_bench.sh <cpu>        (output also goes to hw_bench.txt)
#
# For numbers worth quoting: native Linux (not WSL2 or a VM), <cpu> isolated at
# boot with isolcpus/nohz_full/rcu_nocbs, laptop plugged in. The script prints
# which of these hold, so the output cannot be mistaken for something it is not.
set -u
cd "$(dirname "$0")/.."
CPU="${1:?usage: sudo scripts/hw_bench.sh <cpu>}"
OLD=793c9f0                 # last commit before the fix
RUNS=5
exec > >(tee hw_bench.txt) 2>&1

echo "== Machine"
grep -m1 "model name" /proc/cpuinfo
uname -r
g++ --version | head -1
if grep -qi microsoft /proc/version; then echo "WARNING: WSL2. No real isolation; do not quote as isolated."
elif [ "$(systemd-detect-virt 2>/dev/null)" != "none" ]; then echo "WARNING: virtual machine ($(systemd-detect-virt 2>/dev/null))"
else echo "native Linux"; fi
ISO="$(cat /sys/devices/system/cpu/isolated 2>/dev/null)"
echo "isolated CPUs: ${ISO:-none}   measuring on CPU $CPU"
in_list() { python3 - "$1" "$2" <<'PY'
import sys
cpu, spec = int(sys.argv[1]), sys.argv[2]
cpus = set()
for part in filter(None, spec.split(",")):
    a, _, b = part.partition("-"); cpus.update(range(int(a), int(b or a) + 1))
sys.exit(0 if cpu in cpus else 1)
PY
}
in_list "$CPU" "$ISO" || echo "WARNING: CPU $CPU is NOT isolated"
if [ -r /sys/devices/cpu_core/cpus ]; then
    P="$(cat /sys/devices/cpu_core/cpus)"
    in_list "$CPU" "$P" && echo "CPU $CPU is a performance core" || echo "WARNING: CPU $CPU is not a performance core ($P)"
fi
C=/sys/devices/system/cpu/cpu$CPU
echo "SMT siblings: $(cat $C/topology/thread_siblings_list 2>/dev/null)"
for i in $C/cache/index*; do [ "$(cat $i/type 2>/dev/null)" = Instruction ] || echo "L$(cat $i/level) data cache: $(cat $i/size)"; done
GOV=$C/cpufreq/scaling_governor
if [ -w "$GOV" ]; then echo performance > "$GOV" && echo "governor set to performance until reboot"
else echo "governor: $(cat $GOV 2>/dev/null || echo unknown)"; fi

echo; echo "== Build (same benchmark, old and new order book)"
W="$(mktemp -d)"; trap 'rm -rf "$W"' EXIT
mkdir -p "$W/old"
git -c safe.directory="$PWD" archive "$OLD" include src | tar -x -C "$W/old" || { echo "commit $OLD not found: use a full clone"; exit 1; }
F="-std=c++20 -O3 -march=native -DNDEBUG"
g++ $F -I"$W/old/include" bench/bench_best_level.cpp "$W/old/src/core/order_book.cpp" -o "$W/bench_old" || exit 1
g++ $F -Iinclude          bench/bench_best_level.cpp src/core/order_book.cpp          -o "$W/bench_new" || exit 1
echo "done"

EV="instructions,L1-dcache-load-misses,branch-misses"
HAVE_PERF=no
if command -v perf >/dev/null && perf stat -x, -e "$EV" true >/dev/null 2>&1; then HAVE_PERF=yes; fi
[ $HAVE_PERF = yes ] || echo "WARNING: perf counters unavailable; timing only"

echo; echo "== Add + cancel at a NEW best price, per pair (median of $RUNS runs)"
printf '%-5s %7s %10s %14s %12s %14s\n' book levels ns instructions L1-misses branch-misses
for levels in 10 500 1000 1500 2000 2500 3000 4000; do
    for v in old new; do
        if [ $HAVE_PERF = yes ]; then
            taskset -c "$CPU" perf stat -x, -o "$W/perf" -e "$EV" "$W/bench_$v" $RUNS $levels new_best > "$W/out"
        else
            : > "$W/perf"; taskset -c "$CPU" "$W/bench_$v" $RUNS $levels new_best > "$W/out"
        fi
        python3 - "$v" "$levels" "$W/out" "$W/perf" <<'PY'
import re, sys
v, levels, out, perf = sys.argv[1:]
m = re.search(r"pairs=(\d+) ns=([\d.]+)", open(out).read())
pairs, ns = int(m[1]), float(m[2])
total = {}
for line in open(perf):
    f = line.strip().split(",")
    if len(f) < 3 or not f[0].replace(".", "").isdigit(): continue   # "<not counted>" on the other core type
    for name in ("instructions", "L1-dcache-load-misses", "branch-misses"):
        if name in f[2]: total[name] = total.get(name, 0) + float(f[0])
col = lambda n, w: f"{total[n] / pairs:{w}.2f}" if n in total else "n/a".rjust(w)
print(f"{v:<5} {levels:>7} {ns:>10.1f} {col('instructions', 14)} {col('L1-dcache-load-misses', 12)} {col('branch-misses', 14)}")
PY
    done
done
echo
echo "Counters include process start and the initial fill of the book, spread over"
echo "millions of pairs. The question this answers: do L1 misses in the old book jump"
echo "between 2,000 and 3,000 levels, where 24 bytes per level outgrows a 48 KB L1?"

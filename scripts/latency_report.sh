#!/usr/bin/env bash
# p50 / p99 / p99.9 on ordinary cores against isolated cores, on the same machine.
#
# Usage: sudo scripts/latency_report.sh <client_cpu> <engine_cpu> [plain_client] [plain_engine]
#   The first two should be isolated at boot and sit on DIFFERENT physical cores.
#   The last two (default 0 and the next core) are ordinary cores for comparison.
# Output also goes to latency_report.txt. The header states what really holds,
# so a run without isolation cannot be mistaken for one with it.
set -u
cd "$(dirname "$0")/.."
A="${1:?usage: sudo scripts/latency_report.sh <client_cpu> <engine_cpu> [plain_client] [plain_engine]}"
B="${2:?two CPUs needed}"
exec > >(tee latency_report.txt) 2>&1
cpu_list() { python3 -c '
import sys
out=[]
for p in filter(None, sys.argv[1].split(",")):
    a,_,b=p.partition("-"); out += range(int(a), int(b or a)+1)
print(*out)' "$1"; }
sib() { cpu_list "$(cat /sys/devices/system/cpu/cpu$1/topology/thread_siblings_list 2>/dev/null || echo "$1")"; }
has() { case " $2 " in *" $1 "*) return 0;; esac; return 1; }
ISO="$(cpu_list "$(cat /sys/devices/system/cpu/isolated 2>/dev/null)")"
C="${3:-0}"; D="${4:-}"
if [ -z "$D" ]; then
    for c in $(cpu_list "$(cat /sys/devices/system/cpu/online)"); do
        if ! has "$c" "$ISO" && ! has "$c" "$(sib "$C")" && [ "$c" != "$A" ] && [ "$c" != "$B" ]; then D=$c; break; fi
    done
fi
[ -n "$D" ] || { echo "no ordinary core left to compare with"; exit 1; }

echo "== Machine"
grep -m1 "model name" /proc/cpuinfo; uname -r; g++ --version | head -1
if grep -qi microsoft /proc/version; then echo "WARNING: WSL2, no real isolation"
elif [ "$(systemd-detect-virt 2>/dev/null)" != none ]; then echo "WARNING: virtual machine or container"
else echo "native Linux"; fi
echo "boot options: $(tr ' ' '\n' < /proc/cmdline | grep -E '^(isolcpus|nohz_full|rcu_nocbs)=' | tr '\n' ' ')"
OK=yes
for c in "$A" "$B"; do has "$c" "$ISO" || { echo "WARNING: CPU $c is NOT isolated"; OK=no; }; done
has "$B" "$(sib "$A")" && { echo "WARNING: CPUs $A and $B share one physical core"; OK=no; }
if [ -r /sys/devices/cpu_core/cpus ]; then
    P="$(cpu_list "$(cat /sys/devices/cpu_core/cpus)")"
    for c in "$A" "$B" "$C" "$D"; do has "$c" "$P" || echo "WARNING: CPU $c is not a performance core"; done
fi
for c in "$A" "$B" "$C" "$D"; do
    G=/sys/devices/system/cpu/cpu$c/cpufreq/scaling_governor
    [ -w "$G" ] && echo performance > "$G"
done
echo "governor: $(cat /sys/devices/system/cpu/cpu$A/cpufreq/scaling_governor 2>/dev/null || echo unknown)"

RT=/proc/sys/kernel/sched_rt_runtime_us
RT_OLD="$(cat $RT 2>/dev/null)"
W="$(mktemp -d)"
cleanup() { rm -rf "$W"; [ -w $RT ] && [ -n "$RT_OLD" ] && echo "$RT_OLD" > $RT; }
trap cleanup EXIT
# By default Linux stops a real-time thread for about 50 ms in every second.
# That is lifted for the isolated runs only, and put back afterwards.
throttle() { [ -w $RT ] && echo "$1" > $RT; echo "real-time throttling: $([ "$(cat $RT 2>/dev/null)" = -1 ] && echo off || echo "on (default)")"; }
g++ -std=c++20 -O3 -march=native -DNDEBUG -Iinclude bench/bench_latency.cpp src/core/order_book.cpp src/core/matching_engine.cpp -pthread -o "$W/bench" || exit 1
for run in 1 2 3; do
    echo; echo "== Run $run: ordinary cores (client $C, engine $D)"
    throttle "$RT_OLD"
    "$W/bench" "$C" "$D" || exit 1
    echo; echo "== Run $run: $([ $OK = yes ] && echo isolated || echo 'NOT properly isolated') cores (client $A, engine $B)"
    [ $OK = yes ] && throttle -1 || throttle "$RT_OLD"
    "$W/bench" "$A" "$B" || exit 1
done

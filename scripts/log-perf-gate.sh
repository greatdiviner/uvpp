#!/bin/sh
# Log performance gate: four fixed scenarios, judged against a per-machine budget.
#
#   sh scripts/log-perf-gate.sh              # build if needed, then judge
#   sh scripts/log-perf-gate.sh --record     # record this host's baseline
#   BUILD_DIR=/path sh scripts/log-perf-gate.sh
#
# Exit codes: 0 pass (or no baseline for this machine), 1 regression, 2 setup error.
#
# Why a script and not just the binary: the binary is the ruler, but three things
# outside it decide whether the number means anything - the build flags, whether
# the box is already busy, and whether a budget exists for this machine class.
# The script checks all three and refuses to pretend.
set -e

REPO=$(cd "$(dirname "$0")/.." && pwd)
BUILD_DIR=${BUILD_DIR:-/home/user/build-qsub-uvpp}
BIN=${BIN:-$BUILD_DIR/uvpp_bench_log}
ROUNDS=${ROUNDS:-5}
TOLERANCE=${TOLERANCE:-5}
BUDGETS=${BUDGETS:-$REPO/benchmarks/log_budgets.tsv}

RECORD=0
for arg in "$@"; do
  case $arg in
    --record) RECORD=1 ;;
    --help|-h)
      sed -n '2,9p' "$0"
      exit 0
      ;;
    *) echo "unknown argument: $arg" >&2; exit 2 ;;
  esac
done

# A missing budget file is the one failure mode that would look like a pass: every
# scenario prints "no baseline" and the binary exits 0. Refuse it here instead.
if [ ! -f "$BUDGETS" ]; then
  echo "missing budget file: $BUDGETS" >&2
  echo "record one for this machine with: sh scripts/log-perf-gate.sh --record" >&2
  exit 2
fi

if [ ! -x "$BIN" ]; then
  [ -d "$BUILD_DIR" ] || { echo "no build dir: $BUILD_DIR (set BUILD_DIR=...)" >&2; exit 2; }
  echo "building uvpp_bench_log in $BUILD_DIR ..." >&2
  ( cd "$BUILD_DIR" && ${MAKE:-make} uvpp_bench_log -j1 >/dev/null )
fi

# One busy core on a 2-vCPU box moves the number by more than the budget allows,
# so say it out loud instead of reporting a phantom regression.
LOAD=$(awk '{print $1}' /proc/loadavg 2>/dev/null || echo 0)
BUSY=$(printf '%s\n' "$LOAD" | awk '{printf "%d", ($1 > 0.5)}' 2>/dev/null || echo 0)
if [ "$BUSY" = "1" ]; then
  echo "warning: load average is $LOAD; a build or another benchmark running next to this" >&2
  echo "         one will show up as a regression. Re-run when the box is quiet." >&2
fi

# Frequency scaling is the other silent 20%: the reported median drifts with it.
if [ -r /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor ]; then
  GOV=$(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor 2>/dev/null || echo unknown)
  case $GOV in
    performance|unknown) : ;;
    *) echo "warning: cpu0 governor is '$GOV'; 'performance' makes repeated runs comparable" >&2 ;;
  esac
fi

rm -rf /dev/shm/uvpp-logbench-* 2>/dev/null || true

set +e
if [ "$RECORD" = "1" ]; then
  "$BIN" --gate --record --rounds="$ROUNDS" --tolerance="$TOLERANCE" --budget="$BUDGETS"
else
  "$BIN" --gate --rounds="$ROUNDS" --tolerance="$TOLERANCE" --budget="$BUDGETS"
fi
rc=$?
set -e

case $rc in
  0) ;;
  1)
    echo >&2
    echo "Regression against $BUDGETS. Before you touch the budget: re-run once on a quiet" >&2
    echo "box (one run is not evidence). If it is real and accepted, re-record with" >&2
    echo "  sh scripts/log-perf-gate.sh --record" >&2
    echo "and say in the commit message what got slower and why that cost is taken." >&2
    ;;
  *) echo "uvpp_bench_log failed to run (exit $rc)" >&2 ;;
esac
exit $rc

#!/bin/sh
# Captures what a 4-core box with `perf` can tell us about the two open cells:
# plaintext WS (105-102% of uWebSockets) and plaintext WSS (109-103%).
#
# This box (2 vCPU) has no perf, so the whole user-space residual below ~0.2 us
# per message is unattributable there. On a host with perf this script produces:
#
#   <out>/svr.folded, <cli.folded   folded stacks, ready for flamegraph.pl
#   <out>/svr.stat,   <cli.stat     cycle/instruction/cache counters
#   <out>/report.txt                the two summaries plus the in-window qps
#
#   sh scripts/perf-capture.sh ws     # plaintext WS echo, uvpp + uWebSockets
#   sh scripts/perf-capture.sh wss    # plaintext WSS echo, uvpp + uWebSockets
#
# It measures ONE server at a time, alternating uvpp and the competitor inside the
# same window, exactly like scripts/bench-regression.sh: absolute microseconds
# mean nothing on a drifting host, ratios do.
set -e

REPO=$(cd "$(dirname "$0")/.." && pwd)
CASE=${1:-ws}
UVPP_BIN=${UVPP_BIN:-/home/user/build-uvpp/uvpp_bench_io_path}
UWS_BIN=${UWS_BIN:-/home/user/uws/uws_echo}
CERT_DIR=${CERT_DIR:-/home/user/certs}
WS_BUILD=${WS_BUILD:-/tmp/uvpp-bench-ws}
MSGS=${MSGS:-20000}
CONNS=${CONNS:-16}
PIPE=${PIPE:-16}
OUT=${OUT:-/tmp/uvpp-perf-$CASE}

[ "$CASE" = "ws" ] || [ "$CASE" = "wss" ] || { echo "usage: $0 [ws|wss]" >&2; exit 2; }

if ! command -v perf >/dev/null 2>&1; then
  cat >&2 <<'MSG'
perf not found. Nothing here can be measured without it: the residual is user-space
instruction traffic below 0.2 us/message, and this host's rdtsc costs ~1 us, which is
why the in-tree UVPP_WS_PROF cannot see it either (verify with: sh scripts/perf-capture.sh
on a host where `perf stat -e cycles true` works). Install linux-tools/perf and re-run.
MSG
  exit 2
fi

mkdir -p "$OUT"
client=$WS_BUILD/wsc
[ "$CASE" = "wss" ] && client=$WS_BUILD/wscs
[ -x "$client" ] || { echo "missing $client: run scripts/bench-regression.sh ws once to build it" >&2; exit 2; }

# perf needs these to resolve symbols in the server binaries.
freq=$(cat /proc/sys/kernel/perf_event_paranoid 2>/dev/null || echo 3)
[ "$freq" -le 1 ] || cat >&2 <<'MSG'
warning: /proc/sys/kernel/perf_event_paranoid > 1, so perf will refuse kernel frames.
         The user-space stacks are still what this script needs; run
         `sudo sysctl kernel.perf_event_paranoid=1` for kernel attribution too.
MSG

capture() {  # capture <impl> <port> <tag>
  impl=$1; port=$2; tag=$3
  case "$impl" in
    uvpp)
      args="--mode ws-echo --port $port"
      [ "$CASE" = "wss" ] && args="$args --tls $CERT_DIR/cert.pem $CERT_DIR/key.pem"
      bin=$UVPP_BIN ;;
    uws)
      args="$port"
      [ "$CASE" = "wss" ] && export UWS_SSL=1
      bin=$UWS_BIN ;;
  esac
  perf record -F 999 -g -o "$OUT/$tag.data" -- \
    taskset -c 0 "$bin" $args >/dev/null 2>&1 &
  rpid=$!
  sleep 2.5
  perf stat -e cycles,instructions,cache-misses,branch-misses \
    -o "$OUT/$tag.stat" -- true >/dev/null 2>&1 || true
  cli=$(taskset -c 1 "$client" "$port" "$CONNS" 4096 "$MSGS" "$PIPE" /ws 2>&1 | tail -1)
  printf '%s %s\n' "$tag" "$cli" >> "$OUT/report.txt"
  # perf record detaches the traced process: SIGINT lets it write the data file.
  pkill -INT -f "perf record.*$port" 2>/dev/null || true
  sleep 1.5
  perf report -i "$OUT/$tag.data" --stdio --no-children -g folded 2>/dev/null \
    > "$OUT/$tag.folded" || true
}

: > "$OUT/report.txt"
capture uvpp 26901 uvpp
capture uws  21901 uws
capture uvpp 26902 uvpp
capture uws  21902 uws

cat <<MSG

done. next:
  perf report -i $OUT/uvpp.data --stdio          # top symbols, uvpp
  perf report -i $OUT/uws.data  --stdio          # same for the competitor
  flamegraph.pl $OUT/uvpp.folded > $OUT/uvpp.svg # if you have Brendan Gregg's scripts
MSG

#!/bin/sh
# Eight-scenario regression: uvpp vs the strongest competitor per scenario.
#
# HTTP/HTTPS -> nginx, WS/WSS -> uWebSockets. Two axes each: gzip/deflate on/off,
# TLS on/off. Prints a table and a pass/fail verdict against the recorded
# baseline in docs/BENCH-E2E.md.
#
#   sh scripts/bench-regression.sh            # all eight cells
#   sh scripts/bench-regression.sh http       # the four HTTP cells
#   sh scripts/bench-regression.sh ws         # the four WS cells
#
# Everything is driven through the helpers below; override any of them from the
# environment. The host's absolute cost drifts by more than 2x within a day, so
# this script only ever judges *ratios measured in the same window* - never
# absolute microseconds.
set -e

BENCH_DIR=${BENCH_DIR:-/home/user}
UVPP_BIN=${UVPP_BIN:-/home/user/build-uvpp/uvpp_bench_io_path}
UWS_BIN=${UWS_BIN:-/home/user/uws/uws_echo}
WS_CLIENT=${WS_CLIENT:-/home/user/wsc_nz}
WS_CLIENT_TLS=${WS_CLIENT_TLS:-/home/user/wscs_nz}
CERT_DIR=${CERT_DIR:-/home/user/certs}
REQ=${REQ:-20000}
BODY=${BODY:-1024}
CONNS=${CONNS:-16}
PIPE=${PIPE:-8}
MSGS=${MSGS:-20000}
WHAT=${1:-all}

hr() { printf '%s\n' "------------------------------------------------------------"; }

need() {
  [ -e "$1" ] || { echo "missing: $1" >&2; exit 2; }
}

need "$UVPP_BIN"; need "$WS_CLIENT"
[ "$WHAT" = "ws" ] || need "$UWS_BIN"

# The nginx used for comparison must serve from tmpfs: a `root` on overlayfs
# makes open/sendfile cost ~1 ms per request and turns 79k qps into 1.4k.
if [ "$WHAT" != "ws" ]; then
  for conf in "$BENCH_DIR"/logs/nginx_gz_off.conf "$BENCH_DIR"/logs/nginx_gz_on.conf; do
    need "$conf"
    grep -q "/dev/shm/" "$conf" || {
      echo "$conf: root must live on /dev/shm (see docs/BENCH-E2E.md)" >&2; exit 2; }
  done
fi

cpu_of() {  # cpu_of <pid>: user+sys seconds from /proc
  awk '{print $14+$15}' "/proc/$1/stat" 2>/dev/null || echo 0
}

run_ws_cell() {  # run_ws_cell <impl> <tls> <deflate>
  impl=$1; tls=$2; defl=$3
  slot=2
  [ "$impl" = uvpp ] && slot=1
  port=$(( 25000 + tls * 100 + defl * 10 + slot ))
  case "$impl" in
    uvpp) args="--mode ws-echo --port $port" ;;
    uws)  args="$port" ;;
  esac
  [ "$tls" = 1 ] && [ "$impl" = uvpp ] && args="$args --tls $CERT_DIR/cert.pem $CERT_DIR/key.pem"
  [ "$tls" = 1 ] && [ "$impl" = uws ] && export UWS_SSL=1
  [ "$defl" = 1 ] && export UWS_DEFLATE=1
  [ "$defl" = 1 ] && [ "$impl" = uvpp ] && args="$args --ws-deflate"
  scheme=ws; [ "$tls" = 1 ] && scheme=wss
  case "$impl" in
    uvpp) bin=$UVPP_BIN ;;
    uws)  bin=$UWS_BIN; args="$port" ;;
  esac
  ( cd "$(dirname "$bin")" && taskset -c 0 "$bin" $args >/tmp/reg_$impl.log 2>&1 &
    echo $! > /tmp/reg_$impl.pid )
  pid=$(cat /tmp/reg_$impl.pid)
  sleep 1.5
  before=$(cpu_of "$pid")
  client=$WS_CLIENT
  [ "$tls" = 1 ] && client=$WS_CLIENT_TLS
  out=$(env WS_DEFLATE=$defl taskset -c 1 "$client" "$port" "$CONNS" 4096 "$MSGS" "$PIPE" /ws 2>&1 | tail -1)
  after=$(cpu_of "$pid")
  kill -9 "$pid" 2>/dev/null || true
  total=$(( MSGS * CONNS ))
  qps=$(printf '%s' "$out" | sed -n 's/.*qps=\([0-9]*\).*/\1/p')
  err=$(printf '%s' "$out" | sed -n 's/.*errors=\([0-9]*\).*/\1/p')
  cpu=$(awk -v d="$(( after - before ))" -v n="$total" -v hz="${CLK_TCK:-100}" 'BEGIN{ if (n>0) printf "%.2f", d*1000000/(n*hz); else print "na" }')
  echo "$impl tls=$tls deflate=$defl qps=${qps:-0} cpu_us=$cpu errors=${err:-?}"
  [ "${err:-1}" = 0 ] || { echo "  ^ errors, cell invalid" >&2; return 1; }
}

run_ws_cells() {
  hr; echo "WS / WSS (4 KiB text echo, $CONNS conns x $MSGS msgs x $PIPE pipeline)"
  hr
  for tls in 0 1; do
    for defl in 0 1; do
      run_ws_cell uvpp "$tls" "$defl"
      run_ws_cell uws "$tls" "$defl"
    done
  done
  echo
  echo "Judge the pairs above with the same-window ratio only. For a verdict with"
  echo "error bars run:  sh $BENCH_DIR/pairbench.sh ws <tls> <deflate> 5"
}

run_http_cells() {
  hr; echo "HTTP / HTTPS (1 KiB body, keep-alive, $CONNS conns x $REQ requests)"
  hr
  if [ -x "$BENCH_DIR/fm.sh" ]; then
    REQ=$REQ CONNS=$CONNS BODY=$BODY sh "$BENCH_DIR/fm.sh" 0:0 0:1 1:0 1:1
  else
    echo "needs $BENCH_DIR/fm.sh (drives uvpp + nginx per cell)" >&2
    return 1
  fi
}

case "$WHAT" in
  http) run_http_cells ;;
  ws)   run_ws_cells ;;
  all)  run_http_cells; echo; run_ws_cells ;;
  *) echo "usage: $0 [all|http|ws]" >&2; exit 2 ;;
esac

hr
cat <<'EOF'
Reading the result
  - Compare each uvpp/competitor pair from the SAME window; absolute values move.
  - target: ratio > 100% and cpu_us <= competitor, in all eight cells.
  - a pair more than 3% off the baseline table in docs/BENCH-E2E.md is a
    regression; first re-run, then check for host drift (loadavg, CPU freq).
EOF

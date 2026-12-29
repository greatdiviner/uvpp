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

# set in the environment? then it is the caller's binary and we leave it alone
WS_CLIENT_PROVIDED=${WS_CLIENT+1}
BENCH_DIR=${BENCH_DIR:-/home/user}
REPO=$(cd "$(dirname "$0")/.." && pwd)
UVPP_BIN=${UVPP_BIN:-/home/user/build-uvpp/uvpp_bench_io_path}
UWS_BIN=${UWS_BIN:-/home/user/uws/uws_echo}
CERT_DIR=${CERT_DIR:-/home/user/certs}
NGINX=${NGINX:-/usr/sbin/nginx}
# zlib-ng ships as third_party/ submodule; the built archive lives in whichever
# build tree you configured (override both if you use a system zlib instead).
ZLIB_NG_INC=${ZLIB_NG_INC:-$REPO/third_party/zlib-ng}
ZLIB_NG_LIB=${ZLIB_NG_LIB:-$(ls "$REPO"/build/*/third_party/zlib-ng/libz.a "$REPO"/build/*/libz.a 2>/dev/null | head -1)}
CC=${CC:-cc}
# The client is the ruler, so it is built from this repo rather than borrowed from
# wherever someone happened to compile it last - a stale per-frame client caps
# every cell at 250-270k QPS and silently reverses the verdict.
WS_BUILD=${WS_BUILD:-/tmp/uvpp-bench-ws}
WS_CLIENT=${WS_CLIENT:-$WS_BUILD/wsc}
WS_CLIENT_TLS=${WS_CLIENT_TLS:-$WS_BUILD/wscs}
REQ=${REQ:-20000}
# The one-request-per-connection cell is client-bound on a 2-vCPU box (~20k qps
# either side), so it runs fewer units per pair and is judged on server CPU per
# connection, not on qps.
SHORT_CONNS=${SHORT_CONNS:-16}
SHORT_REQ=${SHORT_REQ:-500}
SHORT_PAIRS=${SHORT_PAIRS:-3}
BODY=${BODY:-1024}
CONNS=${CONNS:-16}
# 16, not 1: `1` measures round-trip latency, `16` measures throughput, and the
# two disagree by more than 2x on the same server.
PIPE=${PIPE:-16}
MSGS=${MSGS:-20000}
PAIRS=${PAIRS:-5}
WHAT=${1:-all}

build_ws_clients() {
  [ -n "$WS_CLIENT_PROVIDED" ] && return 0
  src=$REPO/benchmarks/ws/wsc.c
  [ -e "$src" ] || { echo "missing: $src" >&2; exit 2; }
  mkdir -p "$WS_BUILD"
  if [ ! -x "$WS_CLIENT" ] || [ "$src" -nt "$WS_CLIENT" ]; then
    $CC -O2 -pthread -I"$ZLIB_NG_INC" -o "$WS_CLIENT" "$src" "$ZLIB_NG_LIB" \
      || { echo "failed to build $WS_CLIENT" >&2; exit 2; }
  fi
  if [ ! -x "$WS_CLIENT_TLS" ] || [ "$src" -nt "$WS_CLIENT_TLS" ]; then
    $CC -O2 -pthread -DWSC_TLS -I"$ZLIB_NG_INC" -o "$WS_CLIENT_TLS" "$src" \
      "$ZLIB_NG_LIB" -lssl -lcrypto \
      || { echo "failed to build $WS_CLIENT_TLS" >&2; exit 2; }
  fi
}

hr() { printf '%s\n' "------------------------------------------------------------"; }

need() {
  [ -e "$1" ] || { echo "missing: $1" >&2; exit 2; }
}

need "$UVPP_BIN"
[ "$WHAT" = "ws" ] || need "$UWS_BIN"
case "$WHAT" in
  ws|all) build_ws_clients; need "$WS_CLIENT"; [ -e "$WS_CLIENT_TLS" ] || need "$WS_CLIENT_TLS" ;;
esac

# The nginx used for comparison must serve from tmpfs: a `root` on overlayfs
# makes open/sendfile cost ~1 ms per request and turns 79k qps into 1.4k.
if [ "$WHAT" != "ws" ]; then
  need "$NGINX"
  command -v python3 >/dev/null || { echo "missing: python3" >&2; exit 2; }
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
  echo "Judge the pairs above with the same-window ratio only; the HTTP cells are"
  echo "already paired and print their own MAD in the JSON line above."
}

run_http_cells() {
  hr; echo "HTTP / HTTPS (${BODY} B body, keep-alive, $CONNS conns x $REQ requests, $PAIRS pairs)"
  hr
  # pair-http.py owns the whole cell: it rebuilds the tmpfs document root from the
  # bench body, refuses the cell unless `/` decodes to that body, and reports the
  # in-window ratio with the pair-to-pair MAD.
  UVPP_BIN=$UVPP_BIN UVPP_NGINX=$NGINX \
  UVPP_CERT=$CERT_DIR/cert.pem UVPP_KEY=$CERT_DIR/key.pem \
  python3 "$REPO/scripts/pair-http.py" uvpp 0 0 "$PAIRS" "$CONNS" "$REQ" "$BODY" | tail -1
  UVPP_BIN=$UVPP_BIN UVPP_NGINX=$NGINX \
  UVPP_CERT=$CERT_DIR/cert.pem UVPP_KEY=$CERT_DIR/key.pem \
  python3 "$REPO/scripts/pair-http.py" uvpp 1 0 "$PAIRS" "$CONNS" "$REQ" "$BODY" | tail -1
  UVPP_BIN=$UVPP_BIN UVPP_NGINX=$NGINX \
  UVPP_CERT=$CERT_DIR/cert.pem UVPP_KEY=$CERT_DIR/key.pem \
  python3 "$REPO/scripts/pair-http.py" uvpp 0 1 "$PAIRS" "$CONNS" "$REQ" "$BODY" | tail -1
  UVPP_BIN=$UVPP_BIN UVPP_NGINX=$NGINX \
  UVPP_CERT=$CERT_DIR/cert.pem UVPP_KEY=$CERT_DIR/key.pem \
  python3 "$REPO/scripts/pair-http.py" uvpp 1 1 "$PAIRS" "$CONNS" "$REQ" "$BODY" | tail -1
}

run_short_cell() {
  hr; echo "one request per connection (reference client, $SHORT_CONNS conns x $SHORT_REQ, $SHORT_PAIRS pairs)"
  hr
  # Judged on server CPU per connection. The in-tree client's `--close` path
  # inflates that number 2x (docs/BENCH-E2E.md), so this cell pins the reference
  # client, which the script builds from benchmarks/http/connclose.c.
  UVPP_BIN=$UVPP_BIN UVPP_NGINX=$NGINX UVPP_CLIENT_REF=1 \
  UVPP_CERT=$CERT_DIR/cert.pem UVPP_KEY=$CERT_DIR/key.pem \
  python3 "$REPO/scripts/pair-http.py" uvpp 0 0 "$SHORT_PAIRS" "$SHORT_CONNS" "$SHORT_REQ" "$BODY" | tail -1
}

case "$WHAT" in
  http) run_http_cells; echo; run_short_cell ;;
  ws)   run_ws_cells ;;
  all)  run_http_cells; echo; run_short_cell; echo; run_ws_cells ;;
  *) echo "usage: $0 [all|http|ws]" >&2; exit 2 ;;
esac

hr
cat <<'EOF'
Reading the result
  - Compare each uvpp/competitor pair from the SAME window; absolute values move.
  - target: ratio > 100% and cpu_us <= competitor, in all eight cells.
  - the extra one-request-per-connection line is judged on cpu_ratio only; its
    qps is client-bound on a 2-vCPU host and says nothing about either server.
  - a pair more than 3% off the baseline table in docs/BENCH-E2E.md is a
    regression; first re-run, then check for host drift (loadavg, CPU freq).
EOF

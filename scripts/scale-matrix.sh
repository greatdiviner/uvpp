#!/bin/sh
# Level scaling matrix: the three shapes uvpp supports, on one endpoint.
#
#     sh scripts/scale-matrix.sh [port] [conns] [requests]
#
#   1 process, 1 worker    - the baseline shape (`http_server.cc`)
#   1 process, N workers   - LoopPool + SO_REUSEPORT, one http::Server per worker
#   N processes, 1 worker  - the same flag across processes, which the kernel
#                            hashes over just as it does over threads
#   N processes, N workers - both at once
#
# All four bind the same port; every cell reuses the same client so the numbers
# compare with each other and not across runs.
#
# Read the output as "does it serve every connection and how does the share of
# CPU move", NOT as a scaling curve: this box has 2 cores, so the load generator
# is competing with the server for them. The script prints the core count and
# says so. Four cores or more is where a slope becomes meaningful.
set -eu
PORT=${1:-26970}
CONNS=${2:-16}
REQS=${3:-4000}

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BUILD=${BUILD:-/home/user/build-uvpp}
SERVER=$BUILD/uvpp_example_pooled_http_server
CLIENT=$BUILD/uvpp_bench_io_path

CORES=$(nproc 2>/dev/null || echo 2)
echo "cores=$CORES  port=$PORT  conns=$CONNS  requests=$REQS"

cell() {  # cell <procs> <workers>
  procs=$1
  workers=$2
  pids=""
  i=0
  while [ "$i" -lt "$procs" ]; do
    "$SERVER" --port "$PORT" --workers "$workers" --grace-ms 0 >/dev/null 2>&1 &
    pids="$pids $!"
    i=$((i + 1))
  done
  # Wait for the listeners instead of sleeping a fixed amount: the first accept
  # is what the client needs, and a slow start should not read as a failure.
  slept=0
  while [ "$slept" -lt 100 ] && ! "$CLIENT" --mode client --port "$PORT" --conns 1 \
      --requests 1 --no-latency >/dev/null 2>&1; do
    sleep 0.1
    slept=$((slept + 1))
  done
  out=$("$CLIENT" --mode client --port "$PORT" --conns "$CONNS" --requests "$REQS" \
        --body 64 --no-latency 2>&1 | sed -n 2p)
  kill -TERM $pids 2>/dev/null || true
  wait $pids 2>/dev/null || true
  printf 'procs=%-2s workers=%-2s %s\n' "$procs" "$workers" "$out"
}

cell 1 1
cell 1 2
cell 2 1
cell 2 2

if [ "$CORES" -lt 4 ]; then
  echo "note: $CORES cores - the client shares them with the server, so the QPS"
  echo "      column says nothing about scaling slope. Re-run on 4+ cores."
fi

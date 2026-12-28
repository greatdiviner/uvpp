# Where the remaining plaintext gap is, and how to measure it

Two cells are level rather than ahead of the strongest competitor: plaintext WS
(~101-105% of uWebSockets' throughput at 1.10-1.13x its CPU) and plaintext WSS
(~103-109% at 1.11-1.12x). Everything else is ahead by 1.3x-2.4x, and the
compressed cells win because the deflate loop, not the frame path, dominates.

`sys` is already lower than uWebSockets on both cells; the deficit is in `user`:
about **+0.16 us per message on WS** and **+0.66 us on WSS** (4 KiB frames). That
is roughly 500 and 2 000 cycles - too big to be one instruction, small enough
that it has resisted every non-profiled attempt.

## Why this cannot be finished on the reference host

- no `perf`, no `strace`, no `gdb`, no `valgrind`, no hardware counters;
- `rdtsc` costs ~1 us on this VM, so the in-tree `UVPP_WS_PROF` / `UVPP_TLS_PROF`
  self-timers cannot resolve a 0.16 us span: with `UVPP_WS_PROF=1` the WS echo
  cell drops from 446k to 7.5k qps, i.e. the instrument costs ~60x the signal.
  Treat any profiler run taken here as unusable, and check `rdtsc` cost on a new
  host before trusting the buckets.

So the residual needs a 4-core host with `perf`. `scripts/perf-capture.sh`
(added in 5.51.0) does the capture: it records one server at a time, alternating
uvpp and uWebSockets inside one window, and writes folded stacks plus `perf stat`
counters per arm.

    sh scripts/perf-capture.sh ws     # or wss
    perf report -i /tmp/uvpp-perf-ws/uvpp.data --stdio

## Ranked hypotheses, with the signature that would confirm each

1. **The batch buffer copy on the write side** (WS, ~0.13 us of the 0.16).
   4 KiB of payload is `memcpy`d into `out_buf_` per message; uWebSockets writes
   from its own buffer instead. Signature: `memcpy` / `std::string::append` /
   `TcpStream::TryAppendParts` high in `uvpp.data`.
   *Do not* fix this by sending each message with `uv_try_write` - measured, 5x
   worse (BENCH-E2E, "ruled out"). The fix that keeps batching is **ownership
   batching**: hand `uv_write` iovecs that point into the read buffer, and keep
   that buffer alive until the write completes (allocate a fresh one per read
   burst instead of reusing libuv's). Costs one allocation per read burst (0.12
   per message here) and saves one 4 KiB copy per message. Risks to design for:
   the buffer must not be reused while a write is in flight, a backed-up socket
   must fall back to copying, and the pool must be bounded per connection.
2. **Per-message dispatch overhead** (~0.03 us on WS). Signature: a flat profile
   of small functions (`ReadMessageView`, `WriteMessageFast`, `TryTakeBorrowed`,
   `TryWriteFast`, `Result`/`BorrowedMessage` construction) rather than one hot
   spot. Fix: fuse the peek+unmask+validate and the header-build+append into one
   pass over the frame; drop the `TryLock` (it only runs when deflate is on).
3. **WSS: the BIO round trip** (~0.4 of the 0.66 us). Signature: `SSL_read`,
   `SSL_write`, `BIO_s_custom_*` and the ciphertext `memcpy` in the top frames.
   Already ruled out here: `--tls-fd`/socket BIO (+2.80 us), sharing one BIO
   pair per loop, `SSL_CTX_set_read_ahead(1)`, two-segment BIO, a memory-BIO
   sink with pre-reserved capacity. What has not been tried: **fewer, larger
   records** (cork several pipelined messages into one `SSL_write` record) -
   chunk size 16 -> 32 -> 64 KiB measured 6.51 / 6.40 / 6.72 us per message, so
   the record size is not the lever either; the remaining candidate is to stop
   copying ciphertext between `BIO_s_mem` and the socket, which needs the
   ownership trick from (1) applied to the BIO output queue.
4. **WSS: double syscall per record.** Signature: `send`/`recv` share of `sys`
   close to 2 per message in `perf stat` plus strace counts on a host that has
   it. Fix would be record coalescing, which is (3).

## Protocol for the 4-core host

1. `sh scripts/bench-regression.sh all` - confirm the eight cells and the
   short-connection line still behave (ratios only).
2. `sh scripts/perf-capture.sh ws` and `... wss` - capture both arms twice.
3. Attribute, then change **one** thing, then re-run step 1 and compare ratios in
   the same window. Anything that is not an in-window ratio is noise on these
   hosts; the absolute microseconds drift by more than 2x within a day.

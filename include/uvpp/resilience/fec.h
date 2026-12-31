// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/features.h>

#if UVPP_HAS_FEC

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp {

namespace fec {

// ---------------------------------------------------------------------------
// Forward error correction over datagrams
// ---------------------------------------------------------------------------
//
// FEC is *not* a `filter` layer, and the difference is structural rather than
// stylistic: the unit here is a datagram block, not a message.
//
//   * The encoder eats `k` source symbols and produces `k + r` symbols, so the
//     out/in counts differ; the decoder may swallow one symbol and emit nothing,
//     or swallow the last missing one and emit a whole block. A `MessageFilter`
//     is one-in-at-most-one-out by contract.
//   * Recovery needs "which block, which index, what k/r" - that is a datagram
//     header. A `Codec` header is for a byte stream.
//   * FEC only pays on a transport that loses packets. On TCP a retransmission
//     already covers it, and redundancy is pure cost.
//
// So the shape is: a byte stream goes in, fixed-size datagram symbols come out,
// and the receiver hands contiguous bytes back - reporting the holes it had to
// give up on, because a byte stream with a hole in it is corrupt data, not data.
//
// Erasure decoding, not error correction: every symbol carries its block id and
// index, so the receiver always knows *which* symbols are missing. That turns
// Reed-Solomon into "invert the k x k matrix of the rows we have", with no
// Berlekamp-Massey, no Forney, and no assumption about where the damage is.
//
// Dependency free: GF(256) is ~40 lines of tables, and the systematic Cauchy
// construction is MDS (any k of the k + r rows are independent).

/// The field construction. `kXor` needs `r <= 1` and recovers one loss per block
/// for almost no CPU; `kReedSolomon` recovers any `r` losses per block.
enum class Scheme : std::uint8_t {
  kXor = 1,
  kReedSolomon = 2,
};

/// One struct, both roles. `Sender` reads the first four fields; `Receiver` reads
/// the last two (it learns k/r/scheme/symbol_size from each symbol header, which
/// is what makes the parameters changeable mid-stream).
struct Options {
  /// Sender: field / scheme. Receiver: ignored.
  Scheme scheme = Scheme::kReedSolomon;
  /// Sender: source symbols per block (k). 1..64.
  int source_symbols = 10;
  /// Sender: repair symbols per block (r). 0..32, and <= 1 for `kXor`.
  int repair_symbols = 3;
  /// Sender: payload bytes per symbol; `k * symbol_size <= 65535` (the block
  /// payload length travels in a u16). Keep it under the path MTU.
  std::size_t symbol_size = 1200;

  /// Receiver: refuse a symbol larger than this (header included).
  std::size_t max_symbol_size = 65535;
  /// Receiver: how many undecodable blocks may be held while waiting for a hole
  /// to fill. Past this, the oldest hole is abandoned and reported.
  std::size_t max_buffered_blocks = 64;
};


/// 0 when the fields *this role* uses are sane, otherwise `UV_EINVAL`.
int ValidateConfig(const Options& config, bool for_sender);
/// Bytes of header in front of every symbol's payload (16).
std::size_t HeaderSize() noexcept;
/// Header + `config.symbol_size`: the largest datagram the sender emits.
std::size_t MaxSymbolSize(const Options& config) noexcept;

struct Stats {
  std::uint64_t blocks = 0;
  std::uint64_t source_symbols = 0;
  std::uint64_t repair_symbols = 0;
  std::uint64_t payload_bytes = 0;
};

struct ReceiverStats {
  std::uint64_t blocks_delivered = 0;
  std::uint64_t blocks_recovered = 0;  ///< needed at least one repair symbol
  std::uint64_t blocks_lost = 0;
  std::uint64_t symbols_received = 0;
  std::uint64_t symbols_dropped = 0;
  std::uint64_t bytes_delivered = 0;
};

/// Encodes a byte stream into `k + r` datagram symbols per block.
///
///     fec::Options config;                       // k = 10, r = 3, 1200-byte symbols
///     auto sender = fec::Sender::Create(config, &error);
///     auto symbols = co_await ...;              // not a coroutine: pure CPU
///     for (auto& symbol : *sender->Add(payload)) co_await udp->SendTo(symbol, peer);
///
/// `Add` emits source symbols as they fill and the repair symbols when the block
/// completes, so a live stream is never held back waiting for `k` symbols. A
/// partial block is only emitted by `Flush` (deadline or frame boundary driven).
class UVPP_API Sender {
 public:
  Sender(const Sender&) = delete;
  Sender& operator=(const Sender&) = delete;
  ~Sender();

  /// `nullptr` (with `*error` set) on an invalid config.
  static std::shared_ptr<Sender> Create(const Options& config, int* error = nullptr);

  /// Appends payload; returns the symbols to transmit now (frequently empty).
  Result<std::vector<std::string>> Add(std::string_view payload);
  /// Ends the current block early, zero-padding the last symbol.
  Result<std::vector<std::string>> Flush();

  /// Applies from the *next* block. Safe mid-stream: every symbol header carries
  /// its own k/r/scheme/symbol_size, so the receiver follows automatically.
  int SetConfig(const Options& config);
  Options config() const;
  Stats stats() const;

 private:
  Sender();
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

/// Reassembles the byte stream, in order, from whatever symbols arrive.
///
///     auto out = receiver->Put(datagram);
///     if (!out) break;                          // malformed symbol
///     if (out->lost_blocks != 0) { /* discontinuity: resync your framing */ }
///     Consume(out->bytes);
///
/// Delivery is contiguous: a block is handed over only when everything before it
/// has been handed over, so `bytes` is always the next stretch of the stream. A
/// hole that cannot be filled is reported once, in the `Output` that jumps over
/// it - never silently spliced.
class UVPP_API Receiver {
 public:
  struct Output {
    std::string bytes;
    /// Block id the delivery starts at, or the id that would come next when
    /// `bytes` is empty.
    std::uint32_t first_block = 0;
    /// Holes abandoned before this delivery (deadline / memory bound): the stream
    /// skipped that many blocks, so the payload is not contiguous with the
    /// previous one.
    std::uint64_t lost_blocks = 0;
    std::uint64_t lost_symbols = 0;
    /// This delivery required at least one repair symbol.
    bool recovered = false;
  };

  Receiver(const Receiver&) = delete;
  Receiver& operator=(const Receiver&) = delete;
  ~Receiver();

  static std::shared_ptr<Receiver> Create(const Options& config, int* error = nullptr);

  /// One datagram in. Errors are `UV_EINVAL`/`UV_EPROTO` (not a symbol of ours)
  /// and `UV_EMSGSIZE` (larger than `Options::max_symbol_size`); a symbol that is
  /// merely useless (duplicate, or a block that is not decodable yet) is *not* an
  /// error and yields an empty `Output`.
  Result<Output> Put(std::string_view symbol);

  /// Abandons every block before `block` (a deadline the app owns, not a timeout
  /// inside the library) and delivers what is buffered from there.
  Output SkipTo(std::uint32_t block);

  /// Declares where the stream starts: block ids below this are late, not "the
  /// beginning". Without it the first symbol received defines the start - which is
  /// only correct when the first datagram really is the first block, so a byte
  /// stream over a reordering link should call this (typically `Expect(1)` after a
  /// handshake, or the resumed position when resynchronising).
  void Expect(std::uint32_t block);

  /// Id of the next block the stream expects; 0 until the first symbol arrives or
  /// `Expect` is called.
  std::uint32_t next_block() const;
  ReceiverStats stats() const;

 private:
  Receiver();
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// ---------------------------------------------------------------------------
// Adaptive parameters
// ---------------------------------------------------------------------------
//
// The library cannot measure the network: the sender cannot see loss, and the
// receiver cannot see what the sender decided to send. So adaptation is an
// explicit loop the application closes - the receiver reports what it saw, the
// sender turns that into (k, r) - and everything below is a pure function so the
// decision is testable and reproducible.

/// Exponentially weighted loss rate over the symbols of one block at a time.
/// A block whose symbols were all lost contributes a rate of 1, which is why the
/// estimator takes counts rather than a per-block boolean.
class UVPP_API LossEstimator {
 public:
  explicit LossEstimator(double alpha = 0.2) : alpha_(alpha) {}

  /// One observation: how many symbols of one block were sent, how many never
  /// arrived (counted at the receiver and reported back, or inferred from NACKs).
  void OnBlock(int sent_symbols, int lost_symbols);
  void Reset();

  /// Current estimate, 0..1.
  double rate() const noexcept { return rate_; }
  std::uint64_t sent() const noexcept { return sent_; }
  std::uint64_t lost() const noexcept { return lost_; }

 private:
  double alpha_ = 0.2;
  double rate_ = 0.0;
  std::uint64_t sent_ = 0;
  std::uint64_t lost_ = 0;
};

struct Policy {
  int min_source_symbols = 4;
  int max_source_symbols = 32;
  int max_repair_symbols = 16;
  /// Acceptable chance that a block stays undecodable after FEC.
  double target_residual = 1e-3;
  /// Only change parameters when the overhead moves by this fraction: a policy
  /// that reacts to every wobble makes the decoder's history useless.
  double hysteresis = 0.10;
  /// Never spend more than this on redundancy: `(k + r) / k`.
  double max_overhead = 2.0;
};

struct Feedback {
  /// Loss rate measured at the receiver, 0..1 (feed `LossEstimator::rate()`).
  double loss_rate = 0.0;
  /// No traffic to judge: hold the current parameters.
  bool idle = false;
};

struct Recommendation {
  int source_symbols = 0;
  int repair_symbols = 0;
  /// `(k + r) / k`: how many bytes on the wire per payload byte.
  double overhead = 1.0;
  /// `true` when this differs from the config that was passed in.
  bool changed = false;
};

/// Chance that a block survives with more than `r` losses, for `k` symbols and a
/// per-symbol loss rate `p` (binomial tail). Exposed because it is the number the
/// whole policy is built on, and because tests should assert on it directly.
UVPP_API double BlockLossProbability(int k, int r, double p);

/// Smallest `r` such that `BlockLossProbability(k, r, p) <= target`; -1 when even
/// `r = max_repair` cannot reach the target.
UVPP_API int RequiredRepair(int k, double p, double target, int max_repair);

/// The decision, as a pure function of the policy, the current config and the
/// feedback. Picks the `(k, r)` with the lowest overhead that still meets
/// `target_residual`, applies hysteresis, and clamps to the policy's bounds.
UVPP_API Recommendation Recommend(const Policy& policy, const Options& current,
                                  const Feedback& feedback);

/// `Recommend` folded into a config ready for `Sender::SetConfig`.
UVPP_API Options RecommendedConfig(const Policy& policy, const Options& current,
                                  const Feedback& feedback);

}  // namespace fec

}  // namespace uvpp

#endif  // UVPP_HAS_FEC

// FEC over a lossy, reordering, duplicating link - with parameters that follow the
// measured loss rate.
//
// There is no socket here on purpose: FEC is arithmetic on datagrams, and a
// simulated link is the only way to make the loss pattern reproducible. The same
// `Sender::Add` / `Receiver::Put` pair wraps a real `Udp` send and receive; the
// only extra thing a real deployment needs is a way to carry the receiver's loss
// report back to the sender (an RTCP-style packet, or your own control message).
//
// SPDX-License-Identifier: MIT

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include <uvpp/uvpp.h>

namespace {

namespace fec = uvpp::fec;

using uvpp::fec::Receiver;
using uvpp::fec::ReceiverStats;
using uvpp::fec::Sender;

/// Small deterministic PRNG: the example must print the same numbers every run.
class Rng {
 public:
  explicit Rng(std::uint32_t seed) : state_(seed) {}

  std::uint32_t Next() {
    state_ = state_ * 1664525u + 1013904223u;
    return state_ >> 8;
  }

  bool Chance(double probability) {
    return static_cast<double>(Next() % 10000u) < probability * 10000.0;
  }

 private:
  std::uint32_t state_;
};

std::string Pattern(std::size_t size, std::uint32_t seed) {
  std::string bytes(size, '\0');
  std::uint32_t state = seed * 2654435761u + 7u;
  for (std::size_t i = 0; i < size; ++i) {
    state = state * 1664525u + 1013904223u;
    bytes[i] = static_cast<char>((state >> 16) & 0xff);
  }
  return bytes;
}

struct Phase {
  const char* name;
  double loss;
  int blocks;
};

/// Checks every delivery against the bytes the sender put in, using the block
/// table: with a gap the receiver says which block an `Output` starts at, so a
/// hole is expected and a wrong byte is not.
struct Sink {
  const std::string* payload = nullptr;
  const std::vector<std::pair<std::size_t, std::size_t>>* blocks = nullptr;
  std::size_t verified = 0;
  std::size_t mismatched = 0;
  std::uint64_t lost_blocks = 0;

  void Take(const Receiver::Output& out) {
    lost_blocks += out.lost_blocks;
    if (out.bytes.empty()) return;
    const std::size_t index = static_cast<std::size_t>(out.first_block) - 1;
    if (index >= blocks->size()) {
      ++mismatched;
      return;
    }
    const std::size_t offset = (*blocks)[index].first;
    if (payload->compare(offset, out.bytes.size(), out.bytes) != 0) ++mismatched;
    verified += out.bytes.size();
  }
};

struct Totals {
  std::size_t payload = 0;
  std::size_t delivered = 0;
  std::uint64_t recovered = 0;
  std::uint64_t lost_blocks = 0;
  std::size_t mismatched = 0;
  int peak_repair = 0;
};

/// One phase: a loss rate, and a policy that may retune once per block.
void RunPhase(const Phase& phase, Rng* rng, const fec::Policy& policy,
              fec::LossEstimator* estimator, Totals* totals) {
  int error = 0;
  fec::Options send_config;
  send_config.scheme = fec::Scheme::kReedSolomon;
  send_config.source_symbols = 8;
  send_config.repair_symbols = 0;  // start optimistic, add redundancy when it hurts
  send_config.symbol_size = 512;

  auto sender = Sender::Create(send_config, &error);
  if (sender == nullptr) {
    std::fprintf(stderr, "sender: %s\n", uvpp::StrError(error).c_str());
    return;
  }

  fec::Options recv_config;
  recv_config.max_buffered_blocks = 32;
  auto receiver = Receiver::Create(recv_config, &error);
  if (receiver == nullptr) {
    std::fprintf(stderr, "receiver: %s\n", uvpp::StrError(error).c_str());
    return;
  }
  // The link reorders, so "the first datagram is the first block" is false here -
  // tell the receiver where the stream starts instead of letting it guess.
  receiver->Expect(1);

  std::string payload;
  std::vector<std::pair<std::size_t, std::size_t>> blocks;  // offset, length per block id
  std::vector<std::string> wire;

  int first_k = 0;
  int first_r = 0;
  int last_k = 0;
  int last_r = 0;

  for (int i = 0; i < phase.blocks; ++i) {
    // The sender may have retuned itself after the previous block, so the block
    // size follows the current configuration.
    send_config = sender->config();
    const std::size_t block_bytes =
        static_cast<std::size_t>(send_config.source_symbols) * send_config.symbol_size;
    const std::string chunk = Pattern(block_bytes, static_cast<std::uint32_t>(i + 1));
    const std::size_t offset = payload.size();
    payload += chunk;

    auto emitted = sender->Add(chunk);
    if (!emitted) {
      std::fprintf(stderr, "add: %s\n", uvpp::StrError(emitted.error()).c_str());
      return;
    }
    if (emitted->empty()) continue;
    blocks.emplace_back(offset, chunk.size());
    for (auto& symbol : *emitted) wire.push_back(std::move(symbol));

    if (i == 0) {
      first_k = send_config.source_symbols;
      first_r = send_config.repair_symbols;
    }
    last_k = send_config.source_symbols;
    last_r = send_config.repair_symbols;
    totals->peak_repair = std::max(totals->peak_repair, send_config.repair_symbols);

    // What the link did to this block. In a real deployment the receiver measures
    // this and reports it back; here the simulated link can simply say it.
    const int sent = send_config.source_symbols + send_config.repair_symbols;
    int lost = 0;
    for (int s = 0; s < sent; ++s) {
      if (rng->Chance(phase.loss)) ++lost;
    }
    estimator->OnBlock(sent, lost);

    fec::Feedback feedback;
    feedback.loss_rate = estimator->rate();
    const fec::Options tuned = fec::RecommendedConfig(policy, send_config, feedback);
    if (tuned.source_symbols != send_config.source_symbols ||
        tuned.repair_symbols != send_config.repair_symbols) {
      (void)sender->SetConfig(tuned);  // takes effect from the next block
    }
  }

  // The link: drop, duplicate and reorder. A real one does all three.
  std::vector<std::string> arriving;
  for (std::size_t i = 0; i < wire.size(); ++i) {
    if (rng->Chance(phase.loss)) continue;
    arriving.push_back(wire[i]);
    if (rng->Chance(0.02)) arriving.push_back(wire[i]);  // duplicate
  }
  for (std::size_t i = arriving.size(); i > 1; --i) {
    const std::size_t j = rng->Next() % i;
    if (i - 1 != j) std::swap(arriving[i - 1], arriving[j]);
  }

  Sink sink;
  sink.payload = &payload;
  sink.blocks = &blocks;
  for (const std::string& symbol : arriving) {
    auto out = receiver->Put(symbol);
    if (!out) {
      ++sink.mismatched;  // not one of ours; a real receiver drops the datagram
      continue;
    }
    sink.Take(*out);
  }

  // A hole the repair symbols could not fill never resolves on its own - the
  // application owns the deadline. This is that deadline: give up one hole at a
  // time and keep whatever is behind it.
  const auto last_block = static_cast<std::uint32_t>(blocks.size());
  while (receiver->next_block() <= last_block) {
    const std::uint32_t next = receiver->next_block();
    sink.Take(receiver->SkipTo(next + 1));
  }

  const ReceiverStats stats = receiver->stats();
  totals->payload += payload.size();
  totals->delivered += sink.verified;
  totals->recovered += stats.blocks_recovered;
  totals->lost_blocks += sink.lost_blocks;
  totals->mismatched += sink.mismatched;

  std::printf(
      "  %-9s loss %4.0f%%  k/r %2d/%d -> %2d/%d | blocks %2llu (via repair %2llu, "
      "lost %2llu) | %5.1f%% of %6zu B%s\n",
      phase.name, phase.loss * 100.0, first_k, first_r, last_k, last_r,
      static_cast<unsigned long long>(stats.blocks_delivered),
      static_cast<unsigned long long>(stats.blocks_recovered),
      static_cast<unsigned long long>(sink.lost_blocks),
      100.0 * static_cast<double>(sink.verified) / static_cast<double>(payload.size()),
      payload.size(), sink.mismatched == 0 ? "" : "  <-- CONTENT MISMATCH");
}

}  // namespace

int main() {
  std::printf("fec: k + r symbols per block over GF(256), erasure-only decoding\n");

  fec::Policy policy;
  policy.min_source_symbols = 4;
  policy.max_source_symbols = 16;
  policy.max_repair_symbols = 6;
  policy.target_residual = 1e-3;  // tolerate one undecodable block in a thousand

  const Phase phases[] = {
      {"clean", 0.00, 24},
      {"light", 0.03, 24},
      {"heavy", 0.20, 24},
      {"settled", 0.00, 24},
  };

  Rng rng(12345);
  fec::LossEstimator estimator(0.25);
  Totals totals;

  for (const Phase& phase : phases) RunPhase(phase, &rng, policy, &estimator, &totals);

  const double efficiency = totals.payload == 0
                                ? 0.0
                                : 100.0 * static_cast<double>(totals.delivered) /
                                      static_cast<double>(totals.payload);
  std::printf(
      "total: %zu payload bytes, %zu delivered (%.1f%%), %llu blocks via repair, "
      "%llu blocks lost, peak r=%d%s\n",
      totals.payload, totals.delivered, efficiency,
      static_cast<unsigned long long>(totals.recovered),
      static_cast<unsigned long long>(totals.lost_blocks), totals.peak_repair,
      totals.mismatched == 0 ? "" : "  <-- CONTENT MISMATCH");
  return totals.mismatched == 0 ? 0 : 1;
}

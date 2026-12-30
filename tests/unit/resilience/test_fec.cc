// Tests for the FEC module: block encoding, erasure decoding, gaps, and the
// adaptive parameter policy.
//
// Everything here is pure computation, so no loop is involved.
//
// SPDX-License-Identifier: MIT

#include <uv.h>

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

#include <uvpp/uvpp.h>

#include "test_framework.h"

namespace {

namespace fec = uvpp::fec;

using uvpp::fec::Receiver;
using uvpp::fec::ReceiverStats;
using uvpp::fec::Sender;

/// Deterministic bytes, so a failure is reproducible.
std::string Pattern(std::size_t size, std::uint32_t seed) {
  std::string bytes(size, '\0');
  std::uint32_t state = seed * 2654435761u + 1u;
  for (std::size_t i = 0; i < size; ++i) {
    state = state * 1664525u + 1013904223u;
    bytes[i] = static_cast<char>((state >> 16) & 0xff);
  }
  return bytes;
}

fec::Options MakeConfig(fec::Scheme scheme, int k, int r, std::size_t symbol_size) {
  fec::Options config;
  config.scheme = scheme;
  config.source_symbols = k;
  config.repair_symbols = r;
  config.symbol_size = symbol_size;
  config.max_buffered_blocks = 16;
  return config;
}

std::vector<std::string> Encode(const fec::Options& config, std::string_view payload, bool flush) {
  std::vector<std::string> symbols;
  int error = -1;
  auto sender = Sender::Create(config, &error);
  if (sender == nullptr) return symbols;

  auto added = sender->Add(payload);
  if (!added) return symbols;
  for (auto& symbol : *added) symbols.push_back(std::move(symbol));

  if (flush) {
    auto rest = sender->Flush();
    if (!rest) return symbols;
    for (auto& symbol : *rest) symbols.push_back(std::move(symbol));
  }
  return symbols;
}

std::vector<std::string> Without(const std::vector<std::string>& symbols,
                                 std::initializer_list<std::size_t> drop) {
  std::vector<std::string> kept;
  for (std::size_t i = 0; i < symbols.size(); ++i) {
    bool skip = false;
    for (std::size_t d : drop) {
      if (d == i) skip = true;
    }
    if (!skip) kept.push_back(symbols[i]);
  }
  return kept;
}

struct Delivery {
  std::string bytes;
  std::uint64_t lost_blocks = 0;
  std::uint64_t lost_symbols = 0;
  int error = 0;
};

Delivery Deliver(Receiver* receiver, const std::vector<std::string>& symbols) {
  Delivery delivery;
  for (const std::string& symbol : symbols) {
    auto out = receiver->Put(symbol);
    if (!out) {
      delivery.error = out.error();
      return delivery;
    }
    delivery.bytes += out->bytes;
    delivery.lost_blocks += out->lost_blocks;
    delivery.lost_symbols += out->lost_symbols;
  }
  return delivery;
}

// --- validation ------------------------------------------------------------------

UVPP_TEST(fec, config_and_symbol_validation) {
  CHECK_EQ(fec::HeaderSize(), static_cast<std::size_t>(16));

  fec::Options config = MakeConfig(fec::Scheme::kReedSolomon, 4, 2, 64);
  CHECK_EQ(fec::ValidateConfig(config, true), 0);
  CHECK_EQ(fec::ValidateConfig(config, false), 0);
  CHECK_EQ(fec::MaxSymbolSize(config), static_cast<std::size_t>(16 + 64));

  fec::Options bad = config;
  bad.source_symbols = 0;
  CHECK_EQ(fec::ValidateConfig(bad, true), UV_EINVAL);
  bad = config;
  bad.repair_symbols = 33;
  CHECK_EQ(fec::ValidateConfig(bad, true), UV_EINVAL);
  bad = config;
  bad.scheme = fec::Scheme::kXor;
  bad.repair_symbols = 2;  // XOR carries one repair symbol
  CHECK_EQ(fec::ValidateConfig(bad, true), UV_EINVAL);
  bad = config;
  bad.source_symbols = 64;
  bad.symbol_size = 2000;  // 64 * 2000 > 65535: the block length must fit a u16
  CHECK_EQ(fec::ValidateConfig(bad, true), UV_EINVAL);
  bad = config;
  bad.max_buffered_blocks = 0;
  CHECK_EQ(fec::ValidateConfig(bad, false), UV_EINVAL);

  fec::Options no_sources = config;
  no_sources.source_symbols = 0;
  int error = 1;
  CHECK_TRUE(Sender::Create(no_sources, &error) == nullptr);
  CHECK_EQ(error, UV_EINVAL);
  error = 1;
  auto receiver = Receiver::Create(config, &error);
  CHECK_TRUE(receiver != nullptr);
  CHECK_EQ(error, 0);
}

UVPP_TEST(fec, malformed_symbols_are_rejected) {
  const fec::Options config = MakeConfig(fec::Scheme::kReedSolomon, 2, 1, 32);
  const std::string payload = Pattern(64, 1);
  std::vector<std::string> symbols = Encode(config, payload, false);
  CHECK_EQ(symbols.size(), static_cast<std::size_t>(3));

  int error = -1;
  auto receiver = Receiver::Create(config, &error);
  CHECK_TRUE(receiver != nullptr);

  auto empty = receiver->Put("");
  CHECK_TRUE(!empty);
  CHECK_EQ(empty.error(), UV_EINVAL);

  std::string garbage = symbols[0];
  garbage[0] = 'X';
  auto bad_magic = receiver->Put(garbage);
  CHECK_TRUE(!bad_magic);
  CHECK_EQ(bad_magic.error(), UV_EPROTO);

  std::string truncated = symbols[0];
  truncated.resize(truncated.size() - 1);
  auto short_symbol = receiver->Put(truncated);
  CHECK_TRUE(!short_symbol);
  CHECK_EQ(short_symbol.error(), UV_EPROTO);

  std::string wrong_index = symbols[0];
  wrong_index[6] = static_cast<char>(9);  // k + r = 3, so index 9 cannot exist
  auto bad_index = receiver->Put(wrong_index);
  CHECK_TRUE(!bad_index);
  CHECK_EQ(bad_index.error(), UV_EPROTO);

  std::string oversized = symbols[0];
  oversized[5] = static_cast<char>(0);  // r = 0 with a payload that needs it
  oversized[4] = static_cast<char>(1);  // k = 1: payload length now exceeds the block
  auto bad_block = receiver->Put(oversized);
  CHECK_TRUE(!bad_block);
  CHECK_EQ(bad_block.error(), UV_EPROTO);

  // A clean symbol still passes after all that noise.
  auto good = receiver->Put(symbols[0]);
  CHECK_TRUE(good.has_value());
}

// --- round trips ------------------------------------------------------------------

UVPP_TEST(fec, round_trip_without_loss) {
  const fec::Options config = MakeConfig(fec::Scheme::kReedSolomon, 4, 2, 64);
  const std::string payload = Pattern(256, 7);
  std::vector<std::string> symbols = Encode(config, payload, false);
  CHECK_EQ(symbols.size(), static_cast<std::size_t>(6));
  for (const std::string& symbol : symbols) {
    CHECK_EQ(symbol.size(), static_cast<std::size_t>(16 + 64));
  }

  int error = -1;
  auto receiver = Receiver::Create(config, &error);
  CHECK_TRUE(receiver != nullptr);
  const Delivery delivery = Deliver(receiver.get(), symbols);
  CHECK_EQ(delivery.error, 0);
  CHECK_EQ(delivery.bytes, payload);
  CHECK_EQ(delivery.lost_blocks, static_cast<std::uint64_t>(0));

  const ReceiverStats stats = receiver->stats();
  CHECK_EQ(stats.blocks_delivered, static_cast<std::uint64_t>(1));
  CHECK_EQ(stats.blocks_recovered, static_cast<std::uint64_t>(0));
  CHECK_EQ(stats.symbols_received, static_cast<std::uint64_t>(6));
  CHECK_EQ(stats.bytes_delivered, payload.size());
}

UVPP_TEST(fec, every_single_and_double_erasure_is_recovered) {
  const fec::Options config = MakeConfig(fec::Scheme::kReedSolomon, 4, 2, 32);
  const std::string payload = Pattern(4 * 32, 11);
  const std::vector<std::string> symbols = Encode(config, payload, false);
  CHECK_EQ(symbols.size(), static_cast<std::size_t>(6));

  // All 1-loss patterns, then all 2-loss patterns: C(6,1) + C(6,2) = 21 cases.
  for (std::size_t a = 0; a < symbols.size(); ++a) {
    int error = -1;
    auto receiver = Receiver::Create(config, &error);
    CHECK_TRUE(receiver != nullptr);
    const Delivery delivery = Deliver(receiver.get(), Without(symbols, {a}));
    CHECK_EQ(delivery.error, 0);
    CHECK_EQ(delivery.bytes, payload);
    // Losing a repair symbol costs nothing: all k sources are already there.
    CHECK_EQ(receiver->stats().blocks_recovered, a < 4 ? 1u : 0u);
  }

  for (std::size_t a = 0; a < symbols.size(); ++a) {
    for (std::size_t b = a + 1; b < symbols.size(); ++b) {
      int error = -1;
      auto receiver = Receiver::Create(config, &error);
      CHECK_TRUE(receiver != nullptr);
      const Delivery delivery = Deliver(receiver.get(), Without(symbols, {a, b}));
      CHECK_EQ(delivery.error, 0);
      CHECK_EQ(delivery.bytes, payload);
      const bool lost_a_source = a < 4 || b < 4;
      CHECK_EQ(receiver->stats().blocks_recovered, lost_a_source ? 1u : 0u);
    }
  }

  // One loss more than r and the block is gone - not silently corrupt.
  int error = -1;
  auto receiver = Receiver::Create(config, &error);
  CHECK_TRUE(receiver != nullptr);
  const Delivery lost = Deliver(receiver.get(), Without(symbols, {0, 1, 2}));
  CHECK_EQ(lost.error, 0);
  CHECK_EQ(lost.bytes, std::string());
}

UVPP_TEST(fec, xor_scheme_recovers_exactly_one_loss) {
  const fec::Options config = MakeConfig(fec::Scheme::kXor, 5, 1, 24);
  const std::string payload = Pattern(5 * 24, 3);
  const std::vector<std::string> symbols = Encode(config, payload, false);
  CHECK_EQ(symbols.size(), static_cast<std::size_t>(6));

  for (std::size_t drop = 0; drop < symbols.size(); ++drop) {
    int error = -1;
    auto receiver = Receiver::Create(config, &error);
    CHECK_TRUE(receiver != nullptr);
    const Delivery delivery = Deliver(receiver.get(), Without(symbols, {drop}));
    CHECK_EQ(delivery.error, 0);
    CHECK_EQ(delivery.bytes, payload);
  }

  int error = -1;
  auto receiver = Receiver::Create(config, &error);
  CHECK_TRUE(receiver != nullptr);
  const Delivery two_losses = Deliver(receiver.get(), Without(symbols, {0, 3}));
  CHECK_EQ(two_losses.bytes, std::string());
}

UVPP_TEST(fec, reed_solomon_handles_realistic_blocks) {
  struct Case {
    int k;
    int r;
    std::size_t symbol_size;
  };
  const Case cases[] = {{10, 3, 256}, {32, 8, 128}, {2, 1, 1200}, {64, 16, 512}};

  for (const Case& item : cases) {
    const fec::Options config = MakeConfig(fec::Scheme::kReedSolomon, item.k, item.r, item.symbol_size);
    const std::string payload =
        Pattern(static_cast<std::size_t>(item.k) * item.symbol_size, static_cast<std::uint32_t>(item.k));
    const std::vector<std::string> symbols = Encode(config, payload, false);
    CHECK_EQ(symbols.size(), static_cast<std::size_t>(item.k + item.r));

    // Lose exactly r symbols, picked with a stride so the pattern is deterministic
    // but not always the same corner of the block.
    std::vector<std::string> kept;
    int dropped = 0;
    for (std::size_t i = 0; i < symbols.size(); ++i) {
      if (dropped < item.r && i % 3 == 1) {
        ++dropped;
        continue;
      }
      kept.push_back(symbols[i]);
    }
    CHECK_EQ(dropped, item.r);

    int error = -1;
    auto receiver = Receiver::Create(config, &error);
    CHECK_TRUE(receiver != nullptr);
    const Delivery delivery = Deliver(receiver.get(), kept);
    CHECK_EQ(delivery.error, 0);
    CHECK_EQ(delivery.bytes, payload);
    CHECK_TRUE(receiver->stats().blocks_recovered == 1);
  }
}

UVPP_TEST(fec, stream_splits_at_arbitrary_boundaries) {
  const fec::Options config = MakeConfig(fec::Scheme::kReedSolomon, 4, 2, 16);
  const std::string payload = Pattern(100, 5);  // not a multiple of 16: needs a flush

  int error = -1;
  auto sender = Sender::Create(config, &error);
  CHECK_TRUE(sender != nullptr);
  std::vector<std::string> symbols;
  std::size_t offset = 0;
  const std::size_t chunks[] = {1, 15, 16, 17, 3, 48};
  for (std::size_t chunk : chunks) {
    const std::size_t take = std::min(chunk, payload.size() - offset);
    auto emitted = sender->Add(std::string_view(payload).substr(offset, take));
    CHECK_TRUE(emitted.has_value());
    for (auto& symbol : *emitted) symbols.push_back(std::move(symbol));
    offset += take;
  }
  CHECK_EQ(offset, payload.size());
  auto tail = sender->Flush();
  CHECK_TRUE(tail.has_value());
  for (auto& symbol : *tail) symbols.push_back(std::move(symbol));

  // 100 bytes = 6 full 16-byte symbols + 4 bytes -> one block of k=4 (64 bytes) and
  // one flushed block with 3 symbols.
  CHECK_EQ(symbols.size(), static_cast<std::size_t>(4 + 2 + 3 + 2));

  auto receiver = Receiver::Create(config, &error);
  CHECK_TRUE(receiver != nullptr);
  const Delivery delivery = Deliver(receiver.get(), symbols);
  CHECK_EQ(delivery.error, 0);
  CHECK_EQ(delivery.bytes, payload);
  CHECK_EQ(delivery.lost_blocks, static_cast<std::uint64_t>(0));
  CHECK_EQ(receiver->stats().blocks_delivered, static_cast<std::uint64_t>(2));
}

UVPP_TEST(fec, partial_block_flush_keeps_the_tail) {
  const fec::Options config = MakeConfig(fec::Scheme::kReedSolomon, 8, 2, 64);
  const std::string payload = Pattern(40, 9);  // less than one symbol

  const std::vector<std::string> symbols = Encode(config, payload, true);
  CHECK_EQ(symbols.size(), static_cast<std::size_t>(1 + 2));  // k collapses to 1, plus repairs

  int error = -1;
  auto receiver = Receiver::Create(config, &error);
  CHECK_TRUE(receiver != nullptr);
  const Delivery delivery = Deliver(receiver.get(), symbols);
  CHECK_EQ(delivery.error, 0);
  CHECK_EQ(delivery.bytes, payload);
}

UVPP_TEST(fec, duplicates_are_ignored) {
  const fec::Options config = MakeConfig(fec::Scheme::kReedSolomon, 2, 1, 16);
  const std::string payload = Pattern(32, 13);
  const std::vector<std::string> symbols = Encode(config, payload, false);

  int error = -1;
  auto receiver = Receiver::Create(config, &error);
  CHECK_TRUE(receiver != nullptr);

  std::string bytes;
  for (const std::string& symbol : symbols) {
    auto out = receiver->Put(symbol);
    CHECK_TRUE(out.has_value());
    bytes += out->bytes;
    auto duplicate = receiver->Put(symbol);  // in flight twice
    CHECK_TRUE(duplicate.has_value());
    CHECK_EQ(duplicate->bytes, std::string());
  }
  CHECK_EQ(bytes, payload);
  CHECK_EQ(receiver->stats().blocks_delivered, static_cast<std::uint64_t>(1));
  CHECK_TRUE(receiver->stats().symbols_dropped >= 3);
}

// --- gaps -------------------------------------------------------------------------

UVPP_TEST(fec, a_lost_block_is_reported_as_a_gap) {
  const fec::Options config = MakeConfig(fec::Scheme::kReedSolomon, 2, 0, 16);
  int error = -1;
  auto sender = Sender::Create(config, &error);
  CHECK_TRUE(sender != nullptr);

  const std::string first = Pattern(32, 17);
  const std::string second = Pattern(32, 19);
  const std::string third = Pattern(32, 21);
  auto first_symbols = sender->Add(first);
  CHECK_TRUE(first_symbols.has_value());
  auto second_symbols = sender->Add(second);  // block 2, lost in transit
  CHECK_TRUE(second_symbols.has_value());
  auto third_symbols = sender->Add(third);
  CHECK_TRUE(third_symbols.has_value());
  CHECK_EQ(first_symbols->size(), static_cast<std::size_t>(2));
  CHECK_EQ(third_symbols->size(), static_cast<std::size_t>(2));

  auto receiver = Receiver::Create(config, &error);
  CHECK_TRUE(receiver != nullptr);

  Delivery delivery;
  auto head = receiver->Put((*first_symbols)[0]);
  CHECK_TRUE(head.has_value());
  delivery.bytes += head->bytes;
  auto head2 = receiver->Put((*first_symbols)[1]);
  CHECK_TRUE(head2.has_value());
  delivery.bytes += head2->bytes;
  CHECK_EQ(delivery.bytes, first);
  CHECK_EQ(receiver->next_block(), static_cast<std::uint32_t>(2));

  // Block 2 never arrives; block 3 decodes but must not be spliced onto block 1.
  for (const std::string& symbol : *third_symbols) {
    auto out = receiver->Put(symbol);
    CHECK_TRUE(out.has_value());
    CHECK_EQ(out->bytes, std::string());
  }
  CHECK_EQ(receiver->next_block(), static_cast<std::uint32_t>(2));

  const Receiver::Output skipped = receiver->SkipTo(3);
  CHECK_EQ(skipped.lost_blocks, static_cast<std::uint64_t>(1));
  CHECK_EQ(skipped.bytes, third);
  CHECK_EQ(receiver->stats().blocks_lost, static_cast<std::uint64_t>(1));
}

UVPP_TEST(fec, expect_pins_the_start_of_the_stream) {
  const fec::Options config = MakeConfig(fec::Scheme::kReedSolomon, 1, 0, 16);
  int error = -1;
  auto sender = Sender::Create(config, &error);
  CHECK_TRUE(sender != nullptr);

  std::vector<std::string> symbols[3];
  std::string blocks[3];
  for (int i = 0; i < 3; ++i) {
    blocks[i] = Pattern(16, static_cast<std::uint32_t>(200 + i));
    auto emitted = sender->Add(blocks[i]);
    CHECK_TRUE(emitted.has_value());
    symbols[i] = std::move(*emitted);
  }

  auto receiver = Receiver::Create(config, &error);
  CHECK_TRUE(receiver != nullptr);
  receiver->Expect(1);

  // Arrives 3, 2, 1: nothing can be handed over until block 1 shows up, and then
  // the whole run comes out in one contiguous stretch.
  std::string bytes;
  for (int i = 2; i >= 0; --i) {
    auto out = receiver->Put(symbols[i][0]);
    CHECK_TRUE(out.has_value());
    bytes += out->bytes;
  }
  CHECK_EQ(bytes, blocks[0] + blocks[1] + blocks[2]);
  CHECK_EQ(receiver->next_block(), static_cast<std::uint32_t>(4));
}

UVPP_TEST(fec, memory_bound_jumps_forward_and_reports_it) {
  fec::Options config = MakeConfig(fec::Scheme::kReedSolomon, 1, 0, 8);
  config.max_buffered_blocks = 2;
  int error = -1;
  auto sender = Sender::Create(config, &error);
  CHECK_TRUE(sender != nullptr);

  std::string blocks[5];
  std::vector<std::string> symbols[5];
  for (int i = 0; i < 5; ++i) {
    blocks[i] = Pattern(8, static_cast<std::uint32_t>(100 + i));
    auto emitted = sender->Add(blocks[i]);
    CHECK_TRUE(emitted.has_value());
    CHECK_EQ(emitted->size(), static_cast<std::size_t>(1));
    symbols[i] = std::move(*emitted);
  }

  auto receiver = Receiver::Create(config, &error);
  CHECK_TRUE(receiver != nullptr);

  // Block 1 arrives, block 2 is lost, blocks 3 and 4 fill the buffer.
  Delivery delivery;
  auto first = receiver->Put(symbols[0][0]);
  CHECK_TRUE(first.has_value());
  delivery.bytes += first->bytes;
  delivery.lost_blocks += first->lost_blocks;
  CHECK_EQ(delivery.bytes, blocks[0]);

  for (int i = 2; i < 4; ++i) {
    auto buffered = receiver->Put(symbols[i][0]);
    CHECK_TRUE(buffered.has_value());
    CHECK_EQ(buffered->bytes, std::string());
  }
  CHECK_EQ(receiver->next_block(), static_cast<std::uint32_t>(2));

  // Block 5 pushes past the bound: the hole at block 2 is abandoned, and the
  // delivery that jumps over it says so.
  auto jumped = receiver->Put(symbols[4][0]);
  CHECK_TRUE(jumped.has_value());
  CHECK_EQ(jumped->lost_blocks, static_cast<std::uint64_t>(1));
  CHECK_EQ(jumped->bytes, blocks[2] + blocks[3] + blocks[4]);
  CHECK_EQ(receiver->next_block(), static_cast<std::uint32_t>(6));
}

UVPP_TEST(fec, configurations_can_change_between_blocks) {
  const fec::Options config = MakeConfig(fec::Scheme::kReedSolomon, 4, 1, 32);
  int error = -1;
  auto sender = Sender::Create(config, &error);
  CHECK_TRUE(sender != nullptr);

  const std::string first = Pattern(4 * 32, 23);
  const std::string second = Pattern(6 * 32, 29);

  auto symbols = sender->Add(first);
  CHECK_TRUE(symbols.has_value());

  const fec::Options changed = MakeConfig(fec::Scheme::kReedSolomon, 6, 2, 32);
  CHECK_EQ(sender->SetConfig(changed), 0);
  auto more = sender->Add(second);
  CHECK_TRUE(more.has_value());
  for (auto& symbol : *more) symbols->push_back(std::move(symbol));

  auto receiver = Receiver::Create(config, &error);
  CHECK_TRUE(receiver != nullptr);
  const Delivery delivery = Deliver(receiver.get(), *symbols);
  CHECK_EQ(delivery.error, 0);
  CHECK_EQ(delivery.bytes, first + second);
  CHECK_EQ(receiver->stats().blocks_delivered, static_cast<std::uint64_t>(2));
}

UVPP_TEST(fec, sender_accounting_matches_the_wire) {
  const fec::Options config = MakeConfig(fec::Scheme::kReedSolomon, 4, 2, 16);
  int error = -1;
  auto sender = Sender::Create(config, &error);
  CHECK_TRUE(sender != nullptr);

  std::vector<std::string> symbols;
  const std::string payload = Pattern(64, 31);  // exactly one block
  auto emitted = sender->Add(payload);
  CHECK_TRUE(emitted.has_value());
  for (auto& symbol : *emitted) symbols.push_back(std::move(symbol));

  const fec::Stats stats = sender->stats();
  CHECK_EQ(stats.blocks, static_cast<std::uint64_t>(1));
  CHECK_EQ(stats.source_symbols, static_cast<std::uint64_t>(4));
  CHECK_EQ(stats.repair_symbols, static_cast<std::uint64_t>(2));
  CHECK_EQ(stats.payload_bytes, payload.size());

  std::size_t wire = 0;
  for (const std::string& symbol : symbols) wire += symbol.size();
  CHECK_EQ(wire, (payload.size() / 4 + fec::HeaderSize()) * 6);
}

// --- adaptive policy ---------------------------------------------------------------

UVPP_TEST(fec, block_loss_probability_matches_the_binomial_tail) {
  // No redundancy, no loss: always survives.
  CHECK_EQ(fec::BlockLossProbability(10, 0, 0.0), 0.0);
  // Without repair symbols the block survives only if nothing is lost.
  CHECK_TRUE(fec::BlockLossProbability(4, 0, 0.5) > 0.9);
  // With r >= k the tail is empty.
  CHECK_EQ(fec::BlockLossProbability(4, 4, 0.5), 0.0);
  // Monotone in r and in p.
  CHECK_TRUE(fec::BlockLossProbability(20, 2, 0.1) > fec::BlockLossProbability(20, 3, 0.1));
  CHECK_TRUE(fec::BlockLossProbability(20, 3, 0.1) < fec::BlockLossProbability(20, 3, 0.2));
  // p == 1 loses everything that is not redundant.
  CHECK_EQ(fec::BlockLossProbability(4, 3, 1.0), 1.0);

  CHECK_EQ(fec::RequiredRepair(10, 0.0, 1e-3, 16), 0);
  CHECK_EQ(fec::RequiredRepair(10, 1.0, 1e-3, 16), -1);
  const int repair = fec::RequiredRepair(20, 0.05, 1e-3, 16);
  CHECK_TRUE(repair > 0);
  CHECK_TRUE(fec::BlockLossProbability(20, repair, 0.05) <= 1e-3);
}

UVPP_TEST(fec, policy_spends_more_on_redundancy_as_loss_grows) {
  fec::Policy policy;
  const fec::Options start = MakeConfig(fec::Scheme::kReedSolomon, 10, 0, 512);

  int previous_repair = -1;
  const double rates[] = {0.0, 0.001, 0.01, 0.05, 0.1, 0.2, 0.4};
  for (double rate : rates) {
    fec::Feedback feedback;
    feedback.loss_rate = rate;
    const fec::Recommendation recommendation = fec::Recommend(policy, start, feedback);
    CHECK_TRUE(recommendation.source_symbols >= policy.min_source_symbols);
    CHECK_TRUE(recommendation.source_symbols <= policy.max_source_symbols);
    CHECK_TRUE(recommendation.repair_symbols >= 0);
    CHECK_TRUE(recommendation.repair_symbols <= policy.max_repair_symbols);
    CHECK_TRUE(recommendation.overhead <= policy.max_overhead + 1e-9);
    CHECK_TRUE(recommendation.repair_symbols >= previous_repair);
    previous_repair = recommendation.repair_symbols;

    if (rate > 0.0 && recommendation.repair_symbols < policy.max_repair_symbols) {
      // Whatever the policy picked must actually meet the target.
      CHECK_TRUE(fec::BlockLossProbability(recommendation.source_symbols,
                                          recommendation.repair_symbols, rate) <=
                 policy.target_residual * 1.001);
    }
  }
  CHECK_TRUE(previous_repair > 0);
}

UVPP_TEST(fec, policy_does_not_flap_within_the_hysteresis_band) {
  fec::Policy policy;
  const fec::Options start = MakeConfig(fec::Scheme::kReedSolomon, 10, 0, 512);

  fec::Feedback calm;
  calm.loss_rate = 0.02;
  const fec::Recommendation first = fec::Recommend(policy, start, calm);
  CHECK_TRUE(first.changed);

  fec::Options settled = start;
  settled.source_symbols = first.source_symbols;
  settled.repair_symbols = first.repair_symbols;

  fec::Feedback wobble;
  wobble.loss_rate = 0.0205;  // well inside the band
  const fec::Recommendation second = fec::Recommend(policy, settled, wobble);
  CHECK_FALSE(second.changed);
  CHECK_EQ(second.source_symbols, first.source_symbols);
  CHECK_EQ(second.repair_symbols, first.repair_symbols);

  fec::Feedback storm;
  storm.loss_rate = 0.2;
  const fec::Recommendation third = fec::Recommend(policy, settled, storm);
  CHECK_TRUE(third.changed);
  CHECK_TRUE(third.repair_symbols > first.repair_symbols);

  // And back to a clean link: the redundancy is given up again.
  fec::Options loaded = settled;
  loaded.source_symbols = third.source_symbols;
  loaded.repair_symbols = third.repair_symbols;
  fec::Feedback clean;
  clean.loss_rate = 0.0;
  const fec::Recommendation fourth = fec::Recommend(policy, loaded, clean);
  CHECK_TRUE(fourth.changed);
  CHECK_EQ(fourth.repair_symbols, 0);

  // Idle means "no opinion": parameters are held as they are.
  fec::Feedback idle;
  idle.idle = true;
  idle.loss_rate = 0.5;
  const fec::Recommendation held = fec::Recommend(policy, loaded, idle);
  CHECK_FALSE(held.changed);
  CHECK_EQ(held.repair_symbols, loaded.repair_symbols);
}

UVPP_TEST(fec, policy_respects_the_overhead_budget) {
  fec::Policy policy;
  policy.max_overhead = 1.5;
  policy.max_repair_symbols = 8;
  const fec::Options start = MakeConfig(fec::Scheme::kReedSolomon, 8, 1, 256);

  fec::Feedback hopeless;
  hopeless.loss_rate = 0.6;  // no (k, r) inside the budget can meet 1e-3
  const fec::Recommendation recommendation = fec::Recommend(policy, start, hopeless);
  CHECK_TRUE(recommendation.overhead <= policy.max_overhead + 1e-9);

  const fec::Options applied = fec::RecommendedConfig(policy, start, hopeless);
  CHECK_EQ(fec::ValidateConfig(applied, true), 0);
  CHECK_TRUE(static_cast<double>(applied.source_symbols + applied.repair_symbols) /
                 applied.source_symbols <=
             policy.max_overhead + 1e-9);
}

UVPP_TEST(fec, estimator_tracks_the_observed_loss) {
  fec::LossEstimator estimator(0.2);
  CHECK_EQ(estimator.rate(), 0.0);

  for (int i = 0; i < 50; ++i) estimator.OnBlock(10, 0);
  CHECK_EQ(estimator.rate(), 0.0);
  CHECK_EQ(estimator.lost(), static_cast<std::uint64_t>(0));

  for (int i = 0; i < 200; ++i) estimator.OnBlock(10, 5);
  CHECK_TRUE(estimator.rate() > 0.45 && estimator.rate() < 0.55);
  CHECK_EQ(estimator.sent(), static_cast<std::uint64_t>(50 * 10 + 200 * 10));
  CHECK_EQ(estimator.lost(), static_cast<std::uint64_t>(200 * 5));

  estimator.Reset();
  CHECK_EQ(estimator.rate(), 0.0);
  CHECK_EQ(estimator.sent(), static_cast<std::uint64_t>(0));

  // A total block loss is a legitimate sample, not an error.
  estimator.OnBlock(10, 10);  // alpha 0.2: one total-loss block moves the estimate a fifth
  CHECK_TRUE(estimator.rate() > 0.19 && estimator.rate() < 0.21);
  // Nonsense counts are clamped instead of producing a negative rate.
  estimator.Reset();
  estimator.OnBlock(10, -3);
  CHECK_EQ(estimator.rate(), 0.0);
  estimator.OnBlock(0, 5);
  CHECK_EQ(estimator.sent(), static_cast<std::uint64_t>(10));
}

}  // namespace

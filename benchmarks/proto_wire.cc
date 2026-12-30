// uvpp - index value wire codec micro-benchmark (PLAN-PROTOBUF §7.4).
//
// "index 的 block value 编解码与现状同量级（微基准 ±10% 内）" needs a number,
// not a claim. This measures the three shapes a block value goes through:
//
//   * legacy   - `EncodeBlockEntry` / `DecodeBlockEntry` (u16 tag + u32 len TLV)
//   * proto    - `EncodeBlockEntryProto` / `DecodeBlockEntryProto` (v1::BlockEntry)
//   * on-wire  - what Redis actually holds since P3a: legacy fields + `0x00FF`
//                protobuf copy, written by `AppendProtoCopy` and read back by
//                `FindProtoCopy` + `DecodeBlockEntryProto`
//
// Built only with UVPP_BUILD_BENCHMARKS=ON && UVPP_WIRE_PROTOBUF=ON.
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn.h>
#include <uvpp/pcdn/resource/wire_proto.h>
#include <uvpp/proto.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

namespace resource = uvpp::pcdn::resource;

resource::Digest MakeDigest(std::uint8_t seed) {
  resource::Digest d{};
  for (std::size_t i = 0; i < d.size(); ++i) d[i] = static_cast<std::uint8_t>(seed + i);
  return d;
}

resource::BlockEntry MakeEntry(std::size_t replicas) {
  resource::BlockEntry entry;
  entry.file_id_sha256 = MakeDigest(1);
  entry.block_id = 3;
  entry.total_size = resource::kBlockSize * 8;
  entry.block_sha256 = MakeDigest(9);
  entry.status = resource::BlockStatus::kConfirmed;
  entry.created_at = 1700000000;
  entry.updated_at = 1700000100;
  entry.manifest_ref = "manifest://file-1/block-3";
  entry.confirmed_at = 1700000200;
  for (std::size_t i = 0; i < replicas; ++i) {
    resource::ReplicaInfo r;
    r.node_id = "node-" + std::to_string(i);
    r.endpoint_ref = "10.0.0.1:7000";
    r.state = resource::ReplicaState::kReady;
    r.reported_hash = MakeDigest(static_cast<std::uint8_t>(20 + i));
    r.last_report_at = 1700000300 + i;
    r.load = 10 + static_cast<std::uint32_t>(i);
    r.weight = 100;
    r.priority = 1;
    r.capability_flags = 7;
    r.verified = 1;
    r.endpoint_type = 1;
    r.zone_ref = "cn-xa";
    entry.replicas.push_back(std::move(r));
  }
  entry.replica_count = static_cast<std::uint32_t>(entry.replicas.size());
  return entry;
}

template <typename Fn>
double TimeNs(Fn&& fn, int iters) {
  const auto start = Clock::now();
  for (int i = 0; i < iters; ++i) fn();
  const auto end = Clock::now();
  return std::chrono::duration<double, std::nano>(end - start).count() / iters;
}

}  // namespace

int main() {
  constexpr int kIters = 200000;
  for (std::size_t replicas : {std::size_t{1}, std::size_t{8}}) {
    const resource::BlockEntry entry = MakeEntry(replicas);

    auto legacy_bytes = resource::EncodeBlockEntry(entry);
    auto proto_bytes = resource::EncodeBlockEntryProto(entry);
    if (!legacy_bytes || !proto_bytes) {
      std::fprintf(stderr, "encode failed\n");
      return 1;
    }
    auto wire = resource::AppendProtoCopy(*legacy_bytes, *proto_bytes);
    if (!wire) {
      std::fprintf(stderr, "append proto copy failed\n");
      return 1;
    }

    const auto legacy = *legacy_bytes;
    const auto proto = *proto_bytes;
    const auto stored = *wire;

    // Calls go through the shared library (no LTO), so the optimizer cannot drop them.
    const double legacy_enc = TimeNs([&] { (void)resource::EncodeBlockEntry(entry); }, kIters);
    const double legacy_dec = TimeNs([&] { (void)resource::DecodeBlockEntry(legacy); }, kIters);
    const double proto_enc = TimeNs([&] { (void)resource::EncodeBlockEntryProto(entry); }, kIters);
    const double proto_dec = TimeNs([&] { (void)resource::DecodeBlockEntryProto(proto); }, kIters);
    const double read_stored = TimeNs([&] {
      auto copy = resource::FindProtoCopy(stored);
      if (copy) (void)resource::DecodeBlockEntryProto(*copy);
    }, kIters);

    std::printf("block value, replicas=%zu (legacy %zu B, proto %zu B, stored %zu B)\n",
                replicas, legacy.size(), proto.size(), stored.size());
    std::printf("  legacy encode   %8.0f ns/op\n", legacy_enc);
    std::printf("  legacy decode   %8.0f ns/op\n", legacy_dec);
    std::printf("  proto  encode   %8.0f ns/op\n", proto_enc);
    std::printf("  proto  decode   %8.0f ns/op\n", proto_dec);
    std::printf("  stored read     %8.0f ns/op  (FindProtoCopy + DecodeBlockEntryProto)\n",
                read_stored);
  }
  return 0;
}
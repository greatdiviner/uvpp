// uvpp - signaling L6 push delivery pipeline.
//
// SPDX-License-Identifier: MIT
//
// Covers the P0 push path from the task sheet §12:
//   * target expansion: single peer and room members, then one batched route
//     lookup (room targets never issue one lookup per peer);
//   * aggregation by node: PushDeliver messages for the same Access node are
//     batched together (bounded by count and bytes);
//   * stream fallback: when the Signaling->Access stream for a node is broken
//     or a send fails, deliveries are appended to `sig:deliver:{node_id}`
//     (bounded Stream, 15 min TTL) and replayed on reconnect;
//   * ACK ledger: unacknowledged PushDeliver entries are tracked by
//     (peer_id, push_id); timeout retry resends the pending wire message with
//     the *same* push_id, and duplicate ACKs are idempotent;
//   * backpressure wiring: LocalPushDispatcher writes through
//     AccessConnection::SendPacket(packet, droppable) so the connection's
//     1000-entry / 2 MiB SendQueue policy applies, and maps UV_EAGAIN /
//     UV_ENOSPC / UV_EPIPE to dropped / rejected / offline counters.
//
// Redis-backed route resolution (MGET sig:route:*) and Stream fallback
// (XADD MAXLEN / PEXPIRE / XRANGE / XDEL) are compiled only when
// UVPP_HAS_REDIS=1; memory implementations keep OFF builds and tests green.

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/signaling/access.h>
#include <uvpp/signaling/signaling_cluster.h>
#include <uvpp/signaling/signaling_wire.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <list>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace uvpp {
namespace signaling {

// ---------------------------------------------------------------------------
// Keys / constants
// ---------------------------------------------------------------------------

inline constexpr std::size_t kPushFallbackDefaultLimit = 200;
inline constexpr std::chrono::milliseconds kPushFallbackDefaultTtl{15 * 60 * 1000};
inline constexpr std::size_t kPushBatchDefaultDeliveries = 32;
inline constexpr std::size_t kPushBatchDefaultBytes = 512 * 1024;
inline constexpr std::chrono::milliseconds kPushAckDefaultTimeout{5000};
inline constexpr std::size_t kPushAckDefaultMaxEntries = 4096;

/// `sig:deliver:{node_id}` Stream 与 `sig:route:{peer_id}` String 的键名生成。
struct UVPP_API PushDeliveryKeys {
  std::string prefix = "sig";

  std::string Deliver(std::string_view node_id) const;
  std::string Route(std::string_view peer_id) const;
};

// ---------------------------------------------------------------------------
// Request / response and aggregation records
// ---------------------------------------------------------------------------

enum class PushTargetKind : std::uint8_t {
  kPeer = 1,
  kRoom = 2,
  kTag = 3,        // reserved (P2)
  kBroadcast = 4,  // reserved (P2)
};

struct UVPP_API PushRequest {
  std::string tenant_id;
  std::string app_id;
  PushTargetKind target = PushTargetKind::kPeer;
  /// peer_id for kPeer, room_id for kRoom (kTag/kBroadcast reserved, return UV_ENOTSUP).
  std::string target_id;
  /// Business push id; retries/resends must keep this id unchanged.
  std::string push_id;
  /// Serialized TenantPacket bytes.
  std::string tenant_packet;
  std::uint64_t seq = 0;
  std::uint64_t expire_at_ms = 0;
  bool ack_required = true;
  bool droppable = false;
  /// 展开目标时要跳过的 peer（例如"房间扇出不回给发送者"）。命中的计入
  /// `PushResponse::excluded_targets`，不投递、不报错。
  std::vector<std::string> exclude_peers;
  /// 上限：展开后最多投递多少个目标，0 = 不限制。超出部分只计入
  /// `PushResponse::over_cap_targets`，不投递也不截断成员表（保留顺序不保证）。
  std::size_t max_targets = 0;
};

struct UVPP_API PushResponse {
  std::string push_id;
  std::size_t resolved_peers = 0;
  std::size_t online_targets = 0;
  std::size_t offline_targets = 0;
  std::size_t aggregated_nodes = 0;
  std::size_t batches_sent = 0;
  std::size_t deliveries_sent = 0;
  std::size_t fallback_queued = 0;
  std::size_t dropped = 0;
  std::size_t failed = 0;
  std::size_t duplicate_push_ids = 0;
  /// 被 `PushRequest::exclude_peers` 跳过的目标数（房间成员里命中的那些）。
  std::size_t excluded_targets = 0;
  /// 超过 `PushRequest::max_targets` 而未投递的目标数。
  std::size_t over_cap_targets = 0;
  bool fallback_used = false;
};

struct UVPP_API PushNodeBatch {
  std::string node_id;
  std::vector<wire::PushDeliver> deliveries;
};

struct UVPP_API PushDeliveryOptions {
  PushDeliveryKeys keys;
  std::chrono::milliseconds fallback_ttl = kPushFallbackDefaultTtl;
  std::size_t fallback_limit = kPushFallbackDefaultLimit;
  std::size_t max_batch_deliveries = kPushBatchDefaultDeliveries;
  std::size_t max_batch_bytes = kPushBatchDefaultBytes;
  std::chrono::milliseconds ack_timeout = kPushAckDefaultTimeout;
  std::size_t ack_max_entries = kPushAckDefaultMaxEntries;
};

struct UVPP_API PushDeliveryStats {
  std::uint64_t pushes = 0;
  std::uint64_t resolved_peers = 0;
  std::uint64_t online_targets = 0;
  std::uint64_t offline_targets = 0;
  std::uint64_t batches_sent = 0;
  std::uint64_t deliveries_sent = 0;
  std::uint64_t fallback_queued = 0;
  std::uint64_t fallback_replayed = 0;
  std::uint64_t redelivered = 0;
  std::uint64_t failed = 0;
};

// ---------------------------------------------------------------------------
// Route resolution (batched) and room membership
// ---------------------------------------------------------------------------

struct UVPP_API PushRoute {
  std::string peer_id;
  std::string node_id;
};

/// Resolves many peers in one logical lookup. Missing peers are simply absent
/// from the returned map (treated as offline). Memory/Redis implementations
/// must keep this as a batch operation for room fan-out.
class UVPP_API PushRouteResolver {
 public:
  virtual ~PushRouteResolver() = default;
  virtual Task<Result<std::map<std::string, PushRoute>>> ResolveBatch(
      const std::vector<std::string>& peer_ids) = 0;
};

/// P0 room member source; members may be returned in any order, duplicates are
/// deduplicated by the coordinator while preserving first-seen order.
class UVPP_API PushRoomMemberProvider {
 public:
  virtual ~PushRoomMemberProvider() = default;
  virtual Task<Result<std::vector<std::string>>> Members(std::string_view room_id) = 0;
};

class UVPP_API MemoryPushRouteResolver final : public PushRouteResolver {
 public:
  Task<Result<std::map<std::string, PushRoute>>> ResolveBatch(
      const std::vector<std::string>& peer_ids) override;

  void SetRoute(std::string peer_id, std::string node_id);
  bool RemoveRoute(std::string_view peer_id);
  void Clear();
  std::size_t size() const noexcept { return routes_.size(); }

 private:
  std::map<std::string, std::string> routes_;  // peer_id -> node_id
};

class UVPP_API MemoryPushRoomMemberProvider final : public PushRoomMemberProvider {
 public:
  Task<Result<std::vector<std::string>>> Members(std::string_view room_id) override;

  void SetMembers(std::string room_id, std::vector<std::string> members);
  void AddMember(std::string room_id, std::string peer_id);
  bool RemoveMember(std::string_view room_id, std::string_view peer_id);
  void Clear();
  std::size_t room_count() const noexcept { return rooms_.size(); }

 private:
  std::map<std::string, std::vector<std::string>> rooms_;
};

// ---------------------------------------------------------------------------
// Signaling -> Access per-node stream port
// ---------------------------------------------------------------------------

/// One Access node peer stream carrying batches of PushDeliver frames. P0 is
/// in-process; P1 swaps in gRPC/UVPP internal RPC without changing the
/// coordinator.
class UVPP_API PushNodeTransport {
 public:
  virtual ~PushNodeTransport() = default;
  virtual bool Connected(std::string_view node_id) const = 0;
  /// Send one aggregated batch to |node_id|. Error means the stream broke or
  /// the node rejected the batch; the coordinator will fall back to the node
  /// Stream and retry later.
  virtual Task<Result<void>> Send(std::string_view node_id,
                                  const std::vector<wire::PushDeliver>& batch) = 0;
};

class UVPP_API MemoryPushNodeTransport final : public PushNodeTransport {
 public:
  bool Connected(std::string_view node_id) const override;
  Task<Result<void>> Send(std::string_view node_id,
                          const std::vector<wire::PushDeliver>& batch) override;

  void SetConnected(std::string node_id, bool connected);
  void DisconnectAll();
  /// Fail the next N Send calls for |node_id| (connected state unchanged).
  void SetFailNext(std::string node_id, std::uint32_t count = 1);

  const std::vector<PushNodeBatch>& batches() const noexcept { return batches_; }
  void ClearBatches() { batches_.clear(); }

 private:
  std::map<std::string, bool> connected_;
  std::map<std::string, std::uint32_t> fail_next_;
  std::vector<PushNodeBatch> batches_;
};

// ---------------------------------------------------------------------------
// `sig:deliver:{node_id}` fallback store (bounded Stream / TTL)
// ---------------------------------------------------------------------------

struct UVPP_API PushFallbackEntry {
  std::string entry_id;
  wire::PushDeliver deliver;
};

class UVPP_API PushFallbackStore {
 public:
  virtual ~PushFallbackStore() = default;
  virtual Task<Result<void>> Append(std::string_view node_id,
                                    const wire::PushDeliver& deliver) = 0;
  /// Non-destructive bounded peek in stream order. Caller removes entry ids
  /// after the corresponding batch has been handed to the node stream.
  virtual Task<Result<std::vector<PushFallbackEntry>>> Peek(std::string_view node_id,
                                                            std::size_t limit) = 0;
  virtual Task<Result<void>> Remove(std::string_view node_id,
                                    const std::vector<std::string>& entry_ids) = 0;
  virtual Task<Result<void>> Clear(std::string_view node_id) = 0;
};

class UVPP_API MemoryPushFallbackStore final : public PushFallbackStore {
 public:
  explicit MemoryPushFallbackStore(std::size_t limit = kPushFallbackDefaultLimit);

  Task<Result<void>> Append(std::string_view node_id,
                            const wire::PushDeliver& deliver) override;
  Task<Result<std::vector<PushFallbackEntry>>> Peek(std::string_view node_id,
                                                    std::size_t limit) override;
  Task<Result<void>> Remove(std::string_view node_id,
                            const std::vector<std::string>& entry_ids) override;
  Task<Result<void>> Clear(std::string_view node_id) override;

  std::size_t Size(std::string_view node_id) const;
  std::size_t limit() const noexcept { return limit_; }

 private:
  struct NodeState {
    std::uint64_t next_id = 1;
    std::vector<PushFallbackEntry> entries;
  };
  std::map<std::string, NodeState> nodes_;
  std::size_t limit_ = kPushFallbackDefaultLimit;
};

// ---------------------------------------------------------------------------
// ACK ledger
// ---------------------------------------------------------------------------

struct UVPP_API PushAckOptions {
  std::chrono::milliseconds timeout = kPushAckDefaultTimeout;
  std::size_t max_entries = kPushAckDefaultMaxEntries;
};

struct UVPP_API PushAckEntry {
  std::string push_id;
  std::string tenant_id;
  std::string peer_id;
  std::string node_id;
  wire::PushDeliver deliver;
  std::uint64_t created_ms = 0;
  std::uint64_t deadline_ms = 0;
  std::uint64_t last_redelivered_ms = 0;
  std::uint32_t attempts = 1;
};

struct UVPP_API PushAckLedgerStats {
  std::uint64_t tracked = 0;
  std::uint64_t acked = 0;
  std::uint64_t duplicate_acks = 0;
  std::uint64_t unknown_acks = 0;
  std::uint64_t duplicate_tracks = 0;
  std::uint64_t timeouts = 0;
  std::uint64_t evicted = 0;
  std::uint64_t expired = 0;
};

/// Unacknowledged delivery ledger keyed by (peer_id, push_id). Entries are
/// bounded; duplicate Track/Ack calls are idempotent and reported in stats.
class UVPP_API PushAckLedger {
 public:
  explicit PushAckLedger(PushAckOptions options = {});

  /// Returns false when the same (peer_id, push_id) is already pending.
  bool Track(const wire::PushDeliver& deliver, std::string node_id, std::uint64_t now_ms);
  /// Returns true only for the first ACK of a pending entry; repeated ACKs are
  /// idempotent and return false (counted as duplicate_acks).
  bool Ack(std::string_view peer_id, std::string_view push_id);
  bool Contains(std::string_view peer_id, std::string_view push_id) const;

  /// Returns entries whose ACK deadline elapsed at |now_ms|, incrementing
  /// attempts and extending their deadline by timeout. Entries past
  /// deliver.expire_at_ms are dropped instead of retried.
  std::vector<PushAckEntry> CollectDue(std::uint64_t now_ms, std::size_t limit);

  bool Remove(std::string_view peer_id, std::string_view push_id);
  void Clear();
  std::size_t size() const noexcept { return entries_.size(); }
  const PushAckLedgerStats& stats() const noexcept { return stats_; }

 private:
  static std::string MakeKey(std::string_view peer_id, std::string_view push_id);
  using EntryList = std::list<PushAckEntry>;
  EntryList::iterator FindIterator(std::string_view peer_id, std::string_view push_id);

  PushAckOptions options_;
  EntryList entries_;
  std::unordered_map<std::string, EntryList::iterator> index_;
  std::unordered_set<std::string> acked_recent_;
  std::list<std::string> acked_order_;
  PushAckLedgerStats stats_;
};

// ---------------------------------------------------------------------------
// Access node local dispatcher (backpressure / drop policy wiring)
// ---------------------------------------------------------------------------

struct UVPP_API LocalPushBatchResult {
  std::size_t total = 0;
  std::size_t accepted = 0;
  /// Droppable frame rejected because the connection queue is above high water.
  std::size_t dropped_new = 0;
  /// Older droppable frames evicted from the connection queue while fitting
  /// a delivery (SendQueue accepted-with-drop path).
  std::size_t dropped_oldest = 0;
  /// Critical frame rejected at hard water / non-retryable encoding error.
  std::size_t rejected = 0;
  std::size_t not_online = 0;
  std::size_t malformed = 0;
  std::size_t draining_rejected = 0;
};

/// Runs on the Access node loop thread: maps PushDeliver.target_peer_id to the
/// local connection and writes a kPushDeliver packet through SendPacket with
/// the deliver's kPushFlagDroppable bit. Draining rejects new pushes.
class UVPP_API LocalPushDispatcher {
 public:
  explicit LocalPushDispatcher(const LocalConnectionTable* connections);

  void SetDraining(bool draining) noexcept { draining_ = draining; }
  bool draining() const noexcept { return draining_; }
  std::uint64_t next_packet_id() const noexcept { return next_packet_id_; }

  Result<LocalPushBatchResult> DeliverBatch(const std::vector<wire::PushDeliver>& deliveries);

 private:
  const LocalConnectionTable* connections_ = nullptr;
  bool draining_ = false;
  std::uint64_t next_packet_id_ = 1;
};

// ---------------------------------------------------------------------------
// Coordinator
// ---------------------------------------------------------------------------

struct UVPP_API PushFlushResult {
  std::size_t replayed = 0;
  std::size_t batches_sent = 0;
  std::size_t duplicate_push_ids = 0;
};

struct UVPP_API PushRedeliveryReport {
  std::size_t due = 0;
  std::size_t redelivered = 0;
  std::size_t fallback_queued = 0;
  std::size_t failed = 0;
};

class UVPP_API PushCoordinator {
 public:
  static Result<std::shared_ptr<PushCoordinator>> Create(
      PushDeliveryOptions options,
      std::shared_ptr<PushRouteResolver> routes,
      std::shared_ptr<PushRoomMemberProvider> rooms,
      std::shared_ptr<PushNodeTransport> transport,
      std::shared_ptr<PushFallbackStore> fallback = {});

  ~PushCoordinator();

  Task<Result<PushResponse>> Push(PushRequest request, std::uint64_t now_ms = 0);

  /// Deliver fallback entries for |node_id| after its stream reconnected.
  /// Returns UV_ENOTCONN when the node is still disconnected and keeps the
  /// fallback intact; entries are removed only after Send succeeds.
  Task<Result<PushFlushResult>> ReplayFallback(std::string node_id, std::uint64_t now_ms = 0);

  /// ACK timeout retry: resends due entries with the original push_id/body.
  Task<Result<PushRedeliveryReport>> RetryUnacked(std::uint64_t now_ms,
                                                  std::size_t limit = 64);

  /// ACK handling (idempotent). HandleAckPacket uses Ack.request_id as push_id.
  bool HandleAck(std::string_view peer_id, std::string_view push_id);
  bool HandleAckPacket(std::string_view peer_id, const wire::Ack& ack);

  PushAckLedger& ack_ledger() noexcept { return ledger_; }
  const PushAckLedger& ack_ledger() const noexcept { return ledger_; }
  const PushDeliveryStats& stats() const noexcept { return stats_; }
  const PushDeliveryOptions& options() const noexcept { return options_; }

 private:
  PushCoordinator(PushDeliveryOptions options, std::shared_ptr<PushRouteResolver> routes,
                  std::shared_ptr<PushRoomMemberProvider> rooms,
                  std::shared_ptr<PushNodeTransport> transport,
                  std::shared_ptr<PushFallbackStore> fallback);

  Task<Result<void>> QueueFallback(const std::string& node_id,
                                   const std::vector<wire::PushDeliver>& batch,
                                   std::size_t* queued, std::size_t* failed);

  PushDeliveryOptions options_;
  std::shared_ptr<PushRouteResolver> routes_;
  std::shared_ptr<PushRoomMemberProvider> rooms_;
  std::shared_ptr<PushNodeTransport> transport_;
  std::shared_ptr<PushFallbackStore> fallback_;
  PushAckLedger ledger_;
  PushDeliveryStats stats_;
};

// ---------------------------------------------------------------------------
// Redis-backed implementations (UVPP_HAS_REDIS=1 only)
// ---------------------------------------------------------------------------

#if UVPP_HAS_REDIS

/// Batched route lookup via one (or chunked) `MGET sig:route:{peer}`.
class UVPP_API RedisPushRouteResolver final : public PushRouteResolver {
 public:
  static std::shared_ptr<RedisPushRouteResolver> Create(
      std::shared_ptr<RedisCommandExecutor> executor, PushDeliveryKeys keys = {});
  static std::shared_ptr<RedisPushRouteResolver> Create(
      std::shared_ptr<store::redis::Client> client, PushDeliveryKeys keys = {});

  Task<Result<std::map<std::string, PushRoute>>> ResolveBatch(
      const std::vector<std::string>& peer_ids) override;

 private:
  RedisPushRouteResolver(std::shared_ptr<RedisCommandExecutor> executor,
                         PushDeliveryKeys keys);
  std::shared_ptr<RedisCommandExecutor> executor_;
  PushDeliveryKeys keys_;
};

/// `sig:deliver:{node_id}` Redis Stream fallback:
///   XADD key MAXLEN limit * payload <bytes>
///   PEXPIRE key ttl_ms
///   XRANGE key - + COUNT limit
///   XDEL key id...
class UVPP_API RedisPushFallbackStore final : public PushFallbackStore {
 public:
  static std::shared_ptr<RedisPushFallbackStore> Create(
      std::shared_ptr<RedisCommandExecutor> executor, PushDeliveryKeys keys = {},
      std::size_t limit = kPushFallbackDefaultLimit,
      std::chrono::milliseconds ttl = kPushFallbackDefaultTtl);
  static std::shared_ptr<RedisPushFallbackStore> Create(
      std::shared_ptr<store::redis::Client> client, PushDeliveryKeys keys = {},
      std::size_t limit = kPushFallbackDefaultLimit,
      std::chrono::milliseconds ttl = kPushFallbackDefaultTtl);

  Task<Result<void>> Append(std::string_view node_id,
                            const wire::PushDeliver& deliver) override;
  Task<Result<std::vector<PushFallbackEntry>>> Peek(std::string_view node_id,
                                                    std::size_t limit) override;
  Task<Result<void>> Remove(std::string_view node_id,
                            const std::vector<std::string>& entry_ids) override;
  Task<Result<void>> Clear(std::string_view node_id) override;

 private:
  RedisPushFallbackStore(std::shared_ptr<RedisCommandExecutor> executor,
                         PushDeliveryKeys keys, std::size_t limit,
                         std::chrono::milliseconds ttl);
  Task<Result<store::redis::Reply>> Exec(const store::redis::Command& command);

  std::shared_ptr<RedisCommandExecutor> executor_;
  PushDeliveryKeys keys_;
  std::size_t limit_ = kPushFallbackDefaultLimit;
  std::chrono::milliseconds ttl_ = kPushFallbackDefaultTtl;
};

#endif  // UVPP_HAS_REDIS

}  // namespace signaling
}  // namespace uvpp

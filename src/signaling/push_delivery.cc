// uvpp - signaling L6 push delivery pipeline implementation.
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/push_delivery.h>

#include <uvpp/core/clock.h>

#include <algorithm>
#include <limits>
#include <set>
#include <utility>

namespace uvpp {
namespace signaling {
namespace {

std::uint64_t NowMs() { return MonotonicNanos() / 1'000'000ull; }

std::uint64_t ToDeadline(std::uint64_t now_ms, std::chrono::milliseconds timeout) {
  return now_ms + static_cast<std::uint64_t>(std::max<std::int64_t>(0, timeout.count()));
}

std::size_t EffectiveBatchBytes(std::size_t configured) {
  return configured == 0 ? kPushBatchDefaultBytes : configured;
}

std::size_t EffectiveBatchCount(std::size_t configured) {
  return configured == 0 ? kPushBatchDefaultDeliveries : configured;
}

}  // namespace

// ---------------------------------------------------------------------------
// Keys
// ---------------------------------------------------------------------------

std::string PushDeliveryKeys::Deliver(std::string_view node_id) const {
  std::string key;
  key.reserve(prefix.size() + 9 + node_id.size());
  key += prefix;
  key += ":deliver:";
  key.append(node_id.data(), node_id.size());
  return key;
}

std::string PushDeliveryKeys::Route(std::string_view peer_id) const {
  std::string key;
  key.reserve(prefix.size() + 7 + peer_id.size());
  key += prefix;
  key += ":route:";
  key.append(peer_id.data(), peer_id.size());
  return key;
}

// ---------------------------------------------------------------------------
// Memory route / room providers
// ---------------------------------------------------------------------------

Task<Result<std::map<std::string, PushRoute>>> MemoryPushRouteResolver::ResolveBatch(
    const std::vector<std::string>& peer_ids) {
  std::map<std::string, PushRoute> out;
  for (const auto& peer : peer_ids) {
    const auto it = routes_.find(peer);
    if (it == routes_.end() || it->second.empty()) {
      continue;
    }
    PushRoute route;
    route.peer_id = peer;
    route.node_id = it->second;
    out[peer] = std::move(route);
  }
  co_return out;
}

void MemoryPushRouteResolver::SetRoute(std::string peer_id, std::string node_id) {
  if (peer_id.empty() || node_id.empty()) {
    routes_.erase(peer_id);
    return;
  }
  routes_[std::move(peer_id)] = std::move(node_id);
}

bool MemoryPushRouteResolver::RemoveRoute(std::string_view peer_id) {
  return routes_.erase(std::string(peer_id)) != 0;
}

void MemoryPushRouteResolver::Clear() { routes_.clear(); }

Task<Result<std::vector<std::string>>> MemoryPushRoomMemberProvider::Members(
    std::string_view room_id) {
  const auto it = rooms_.find(std::string(room_id));
  if (it == rooms_.end()) {
    co_return std::vector<std::string>{};
  }
  co_return it->second;
}

void MemoryPushRoomMemberProvider::SetMembers(std::string room_id,
                                              std::vector<std::string> members) {
  rooms_[std::move(room_id)] = std::move(members);
}

void MemoryPushRoomMemberProvider::AddMember(std::string room_id, std::string peer_id) {
  auto& members = rooms_[std::move(room_id)];
  if (std::find(members.begin(), members.end(), peer_id) == members.end()) {
    members.push_back(std::move(peer_id));
  }
}

bool MemoryPushRoomMemberProvider::RemoveMember(std::string_view room_id,
                                                std::string_view peer_id) {
  const auto it = rooms_.find(std::string(room_id));
  if (it == rooms_.end()) {
    return false;
  }
  const auto pos = std::find(it->second.begin(), it->second.end(), std::string(peer_id));
  if (pos == it->second.end()) {
    return false;
  }
  it->second.erase(pos);
  if (it->second.empty()) {
    rooms_.erase(it);
  }
  return true;
}

void MemoryPushRoomMemberProvider::Clear() { rooms_.clear(); }

// ---------------------------------------------------------------------------
// Memory node transport
// ---------------------------------------------------------------------------

bool MemoryPushNodeTransport::Connected(std::string_view node_id) const {
  const auto it = connected_.find(std::string(node_id));
  return it != connected_.end() && it->second;
}

Task<Result<void>> MemoryPushNodeTransport::Send(std::string_view node_id,
                                                 const std::vector<wire::PushDeliver>& batch) {
  const std::string node(node_id);
  if (!Connected(node)) {
    co_return Error(UV_ENOTCONN);
  }
  auto fail_it = fail_next_.find(node);
  if (fail_it != fail_next_.end() && fail_it->second > 0) {
    --fail_it->second;
    co_return Error(UV_EIO);
  }
  PushNodeBatch record;
  record.node_id = node;
  record.deliveries = batch;
  batches_.push_back(std::move(record));
  co_return Result<void>{};
}

void MemoryPushNodeTransport::SetConnected(std::string node_id, bool connected) {
  connected_[std::move(node_id)] = connected;
}

void MemoryPushNodeTransport::DisconnectAll() {
  for (auto& [node, state] : connected_) {
    state = false;
  }
}

void MemoryPushNodeTransport::SetFailNext(std::string node_id, std::uint32_t count) {
  fail_next_[std::move(node_id)] = count;
}

// ---------------------------------------------------------------------------
// Memory fallback store
// ---------------------------------------------------------------------------

MemoryPushFallbackStore::MemoryPushFallbackStore(std::size_t limit)
    : limit_(limit == 0 ? kPushFallbackDefaultLimit : limit) {}

Task<Result<void>> MemoryPushFallbackStore::Append(std::string_view node_id,
                                                   const wire::PushDeliver& deliver) {
  if (node_id.empty()) {
    co_return Error(UV_EINVAL);
  }
  auto& state = nodes_[std::string(node_id)];
  PushFallbackEntry entry;
  entry.entry_id = std::to_string(state.next_id++);
  entry.deliver = deliver;
  state.entries.push_back(std::move(entry));
  while (state.entries.size() > limit_) {
    state.entries.erase(state.entries.begin());
  }
  co_return Result<void>{};
}

Task<Result<std::vector<PushFallbackEntry>>> MemoryPushFallbackStore::Peek(
    std::string_view node_id, std::size_t limit) {
  std::vector<PushFallbackEntry> out;
  const auto it = nodes_.find(std::string(node_id));
  if (it == nodes_.end()) {
    co_return out;
  }
  const std::size_t effective = limit == 0 ? limit_ : std::min(limit, limit_);
  const std::size_t take = std::min(effective, it->second.entries.size());
  out.reserve(take);
  for (std::size_t i = 0; i < take; ++i) {
    out.push_back(it->second.entries[i]);
  }
  co_return out;
}

Task<Result<void>> MemoryPushFallbackStore::Remove(std::string_view node_id,
                                                    const std::vector<std::string>& entry_ids) {
  const auto it = nodes_.find(std::string(node_id));
  if (it == nodes_.end() || entry_ids.empty()) {
    co_return Result<void>{};
  }
  std::unordered_set<std::string> remove_ids(entry_ids.begin(), entry_ids.end());
  auto& entries = it->second.entries;
  entries.erase(std::remove_if(entries.begin(), entries.end(),
                               [&remove_ids](const PushFallbackEntry& entry) {
                                 return remove_ids.count(entry.entry_id) != 0;
                               }),
                entries.end());
  co_return Result<void>{};
}

Task<Result<void>> MemoryPushFallbackStore::Clear(std::string_view node_id) {
  nodes_.erase(std::string(node_id));
  co_return Result<void>{};
}

std::size_t MemoryPushFallbackStore::Size(std::string_view node_id) const {
  const auto it = nodes_.find(std::string(node_id));
  return it == nodes_.end() ? 0 : it->second.entries.size();
}

// ---------------------------------------------------------------------------
// ACK ledger
// ---------------------------------------------------------------------------

PushAckLedger::PushAckLedger(PushAckOptions options) : options_(options) {
  if (options_.timeout.count() <= 0) {
    options_.timeout = kPushAckDefaultTimeout;
  }
  if (options_.max_entries == 0) {
    options_.max_entries = kPushAckDefaultMaxEntries;
  }
}

std::string PushAckLedger::MakeKey(std::string_view peer_id, std::string_view push_id) {
  std::string key;
  key.reserve(peer_id.size() + 1 + push_id.size());
  key.append(peer_id.data(), peer_id.size());
  key.push_back('\x1f');
  key.append(push_id.data(), push_id.size());
  return key;
}

PushAckLedger::EntryList::iterator PushAckLedger::FindIterator(std::string_view peer_id,
                                                              std::string_view push_id) {
  const auto it = index_.find(MakeKey(peer_id, push_id));
  if (it == index_.end()) {
    return entries_.end();
  }
  return it->second;
}

bool PushAckLedger::Track(const wire::PushDeliver& deliver, std::string node_id,
                          std::uint64_t now_ms) {
  if (deliver.target_peer_id.empty() || deliver.push_id.empty()) {
    return false;
  }
  const std::string key = MakeKey(deliver.target_peer_id, deliver.push_id);
  if (index_.find(key) != index_.end()) {
    ++stats_.duplicate_tracks;
    return false;
  }
  while (entries_.size() >= options_.max_entries) {
    auto oldest = entries_.begin();
    index_.erase(MakeKey(oldest->peer_id, oldest->push_id));
    entries_.pop_front();
    ++stats_.evicted;
  }
  PushAckEntry entry;
  entry.push_id = deliver.push_id;
  entry.tenant_id = deliver.tenant_id;
  entry.peer_id = deliver.target_peer_id;
  entry.node_id = std::move(node_id);
  entry.deliver = deliver;
  entry.created_ms = now_ms;
  entry.deadline_ms = ToDeadline(now_ms, options_.timeout);
  entry.attempts = 1;
  entries_.push_back(std::move(entry));
  auto inserted = std::prev(entries_.end());
  index_[key] = inserted;
  ++stats_.tracked;
  return true;
}

bool PushAckLedger::Ack(std::string_view peer_id, std::string_view push_id) {
  const std::string key = MakeKey(peer_id, push_id);
  const auto it = index_.find(key);
  if (it == index_.end()) {
    if (acked_recent_.count(key) != 0) {
      ++stats_.duplicate_acks;
    } else {
      ++stats_.unknown_acks;
    }
    return false;
  }
  entries_.erase(it->second);
  index_.erase(it);
  ++stats_.acked;
  acked_recent_.insert(key);
  acked_order_.push_back(key);
  constexpr std::size_t kRecentAckLimit = 1024;
  while (acked_order_.size() > kRecentAckLimit) {
    acked_recent_.erase(acked_order_.front());
    acked_order_.pop_front();
  }
  return true;
}

bool PushAckLedger::Contains(std::string_view peer_id, std::string_view push_id) const {
  return index_.find(MakeKey(peer_id, push_id)) != index_.end();
}

std::vector<PushAckEntry> PushAckLedger::CollectDue(std::uint64_t now_ms, std::size_t limit) {
  std::vector<PushAckEntry> due;
  if (limit == 0) {
    return due;
  }
  for (auto it = entries_.begin(); it != entries_.end();) {
    if (it->deliver.expire_at_ms != 0 && now_ms >= it->deliver.expire_at_ms) {
      index_.erase(MakeKey(it->peer_id, it->push_id));
      it = entries_.erase(it);
      ++stats_.expired;
      continue;
    }
    if (it->deadline_ms > now_ms) {
      ++it;
      continue;
    }
    if (due.size() >= limit) {
      break;
    }
    ++it->attempts;
    it->last_redelivered_ms = now_ms;
    it->deadline_ms = ToDeadline(now_ms, options_.timeout);
    ++stats_.timeouts;
    due.push_back(*it);
    ++it;
  }
  return due;
}

bool PushAckLedger::Remove(std::string_view peer_id, std::string_view push_id) {
  const std::string key = MakeKey(peer_id, push_id);
  const auto it = index_.find(key);
  if (it == index_.end()) {
    return false;
  }
  entries_.erase(it->second);
  index_.erase(it);
  return true;
}

void PushAckLedger::Clear() {
  entries_.clear();
  index_.clear();
  acked_recent_.clear();
  acked_order_.clear();
}

// ---------------------------------------------------------------------------
// Local Access dispatcher
// ---------------------------------------------------------------------------

LocalPushDispatcher::LocalPushDispatcher(const LocalConnectionTable* connections)
    : connections_(connections) {}

Result<LocalPushBatchResult> LocalPushDispatcher::DeliverBatch(
    const std::vector<wire::PushDeliver>& deliveries) {
  if (connections_ == nullptr) {
    return Error(UV_EINVAL);
  }
  LocalPushBatchResult out;
  out.total = deliveries.size();
  if (draining_) {
    out.draining_rejected = deliveries.size();
    return out;
  }
  for (const auto& deliver : deliveries) {
    if (deliver.target_peer_id.empty() || deliver.push_id.empty()) {
      ++out.malformed;
      continue;
    }
    auto connection = connections_->FindByPeer(deliver.target_peer_id);
    if (!connection || !connection->open()) {
      ++out.not_online;
      continue;
    }
    auto encoded = wire::EncodePushDeliver(deliver);
    if (!encoded) {
      ++out.malformed;
      continue;
    }
    wire::Packet packet;
    packet.header.packet_id = next_packet_id_++;
    packet.header.version = wire::kProtocolVersion;
    packet.header.type = wire::PacketType::kPushDeliver;
    packet.header.tenant_id = deliver.tenant_id;
    packet.header.app_id = deliver.app_id;
    packet.header.request_id = deliver.push_id;
    packet.header.session_id = connection->session_id();
    packet.header.payload_encoding = wire::kPayloadProtobuf;
    const auto wall_ms = UnixMillis();
    packet.header.timestamp_ms = static_cast<std::uint64_t>(std::max<std::int64_t>(0, wall_ms));
    packet.payload = std::move(*encoded);

    const bool droppable = (deliver.flags & wire::kPushFlagDroppable) != 0;
    const auto before = connection->send_queue_stats();
    auto sent = connection->SendPacket(packet, droppable);
    const auto after = connection->send_queue_stats();
    if (after.dropped_oldest > before.dropped_oldest) {
      out.dropped_oldest += static_cast<std::size_t>(after.dropped_oldest - before.dropped_oldest);
    }
    if (sent) {
      ++out.accepted;
      continue;
    }
    if (sent.error() == UV_EAGAIN) {
      ++out.dropped_new;
    } else if (sent.error() == UV_ENOSPC) {
      ++out.rejected;
    } else if (sent.error() == UV_EPIPE) {
      ++out.not_online;
    } else {
      ++out.rejected;
    }
  }
  return out;
}

// ---------------------------------------------------------------------------
// Coordinator
// ---------------------------------------------------------------------------

Result<std::shared_ptr<PushCoordinator>> PushCoordinator::Create(
    PushDeliveryOptions options, std::shared_ptr<PushRouteResolver> routes,
    std::shared_ptr<PushRoomMemberProvider> rooms, std::shared_ptr<PushNodeTransport> transport,
    std::shared_ptr<PushFallbackStore> fallback) {
  if (!routes || !transport) {
    return Error(UV_EINVAL);
  }
  if (options.max_batch_deliveries == 0) {
    options.max_batch_deliveries = kPushBatchDefaultDeliveries;
  }
  if (options.max_batch_bytes == 0) {
    options.max_batch_bytes = kPushBatchDefaultBytes;
  }
  if (options.fallback_limit == 0) {
    options.fallback_limit = kPushFallbackDefaultLimit;
  }
  if (options.fallback_ttl.count() <= 0) {
    options.fallback_ttl = kPushFallbackDefaultTtl;
  }
  if (options.ack_timeout.count() <= 0) {
    options.ack_timeout = kPushAckDefaultTimeout;
  }
  if (options.ack_max_entries == 0) {
    options.ack_max_entries = kPushAckDefaultMaxEntries;
  }
  return std::shared_ptr<PushCoordinator>(new PushCoordinator(
      std::move(options), std::move(routes), std::move(rooms), std::move(transport),
      std::move(fallback)));
}

PushCoordinator::PushCoordinator(PushDeliveryOptions options,
                                 std::shared_ptr<PushRouteResolver> routes,
                                 std::shared_ptr<PushRoomMemberProvider> rooms,
                                 std::shared_ptr<PushNodeTransport> transport,
                                 std::shared_ptr<PushFallbackStore> fallback)
    : options_(std::move(options)),
      routes_(std::move(routes)),
      rooms_(std::move(rooms)),
      transport_(std::move(transport)),
      fallback_(std::move(fallback)),
      ledger_(PushAckOptions{options_.ack_timeout, options_.ack_max_entries}) {}

PushCoordinator::~PushCoordinator() = default;

Task<Result<void>> PushCoordinator::QueueFallback(const std::string& node_id,
                                                   const std::vector<wire::PushDeliver>& batch,
                                                   std::size_t* queued, std::size_t* failed) {
  if (!fallback_) {
    *failed += batch.size();
    co_return Result<void>{};
  }
  for (const auto& deliver : batch) {
    auto appended = co_await fallback_->Append(node_id, deliver);
    if (appended) {
      ++*queued;
    } else {
      ++*failed;
    }
  }
  co_return Result<void>{};
}

Task<Result<PushResponse>> PushCoordinator::Push(PushRequest request, std::uint64_t now_ms) {
  if (now_ms == 0) {
    now_ms = NowMs();
  }
  if (request.push_id.empty() || request.target_id.empty()) {
    co_return Error(UV_EINVAL);
  }
  if (request.target == PushTargetKind::kTag || request.target == PushTargetKind::kBroadcast) {
    co_return Error(UV_ENOTSUP);
  }
  if (request.target != PushTargetKind::kPeer && request.target != PushTargetKind::kRoom) {
    co_return Error(UV_EINVAL);
  }

  const std::unordered_set<std::string> excluded(request.exclude_peers.begin(),
                                                 request.exclude_peers.end());

  std::vector<std::string> peers;
  if (request.target == PushTargetKind::kPeer) {
    if (!excluded.empty() && excluded.count(request.target_id) != 0) {
      PushResponse response;
      response.push_id = request.push_id;
      response.excluded_targets = 1;
      ++stats_.pushes;
      co_return response;
    }
    peers.push_back(request.target_id);
  } else {
    if (!rooms_) {
      co_return Error(UV_ENOTSUP);
    }
    auto members = co_await rooms_->Members(request.target_id);
    if (!members) {
      co_return Error(members.error());
    }
    std::unordered_set<std::string> seen;
    for (const auto& member : members.value()) {
      if (member.empty()) {
        continue;
      }
      if (seen.insert(member).second) {
        peers.push_back(member);
      }
    }
  }

  std::size_t excluded_targets = 0;
  if (!excluded.empty() && !peers.empty()) {
    std::vector<std::string> kept;
    kept.reserve(peers.size());
    for (auto& peer : peers) {
      if (excluded.count(peer) != 0) {
        ++excluded_targets;
        continue;
      }
      kept.push_back(std::move(peer));
    }
    peers.swap(kept);
  }

  PushResponse response;
  response.push_id = request.push_id;
  response.excluded_targets = excluded_targets;
  if (request.max_targets != 0 && peers.size() > request.max_targets) {
    response.over_cap_targets = peers.size() - request.max_targets;
    peers.resize(request.max_targets);
  }
  response.resolved_peers = peers.size();
  if (peers.empty()) {
    ++stats_.pushes;
    co_return response;
  }

  auto resolved = co_await routes_->ResolveBatch(peers);
  if (!resolved) {
    co_return Error(resolved.error());
  }

  std::map<std::string, std::vector<wire::PushDeliver>> by_node;
  for (const auto& peer : peers) {
    const auto route_it = resolved.value().find(peer);
    if (route_it == resolved.value().end() || route_it->second.node_id.empty()) {
      ++response.offline_targets;
      continue;
    }
    ++response.online_targets;
    wire::PushDeliver deliver;
    deliver.push_id = request.push_id;
    deliver.tenant_id = request.tenant_id;
    deliver.app_id = request.app_id;
    deliver.target_peer_id = peer;
    deliver.seq = request.seq;
    deliver.tenant_packet = request.tenant_packet;
    deliver.expire_at_ms = request.expire_at_ms;
    deliver.flags = (request.ack_required ? wire::kPushFlagAckRequired : 0u) |
                    (request.droppable ? wire::kPushFlagDroppable : 0u);
    by_node[route_it->second.node_id].push_back(std::move(deliver));
  }
  response.aggregated_nodes = by_node.size();

  const std::size_t max_count = EffectiveBatchCount(options_.max_batch_deliveries);
  const std::size_t max_bytes = EffectiveBatchBytes(options_.max_batch_bytes);

  for (auto& [node_id, deliveries] : by_node) {
    std::size_t index = 0;
    while (index < deliveries.size()) {
      std::vector<wire::PushDeliver> batch;
      std::size_t batch_bytes = 0;
      while (index < deliveries.size()) {
        auto encoded = wire::EncodePushDeliver(deliveries[index]);
        if (!encoded) {
          co_return Error(encoded.error());
        }
        const std::size_t item_bytes = encoded.value().size();
        if (item_bytes > wire::kMaxFrameBytes) {
          co_return Error(UV_EMSGSIZE);
        }
        if (!batch.empty() &&
            (batch.size() >= max_count || batch_bytes + item_bytes > max_bytes)) {
          break;
        }
        batch.push_back(deliveries[index]);
        batch_bytes += item_bytes;
        ++index;
      }

      bool sent = false;
      if (transport_ && transport_->Connected(node_id)) {
        auto send = co_await transport_->Send(node_id, batch);
        sent = static_cast<bool>(send);
      }
      if (sent) {
        ++response.batches_sent;
        response.deliveries_sent += batch.size();
        ++stats_.batches_sent;
        stats_.deliveries_sent += batch.size();
        for (const auto& deliver : batch) {
          if ((deliver.flags & wire::kPushFlagAckRequired) != 0) {
            if (!ledger_.Track(deliver, node_id, now_ms)) {
              ++response.duplicate_push_ids;
            }
          }
        }
      } else {
        response.fallback_used = true;
        std::size_t queued = 0;
        std::size_t failed = 0;
        auto queued_result = co_await QueueFallback(node_id, batch, &queued, &failed);
        if (!queued_result) {
          co_return Error(queued_result.error());
        }
        response.fallback_queued += queued;
        response.failed += failed;
        stats_.fallback_queued += queued;
        stats_.failed += failed;
      }
    }
  }

  ++stats_.pushes;
  stats_.resolved_peers += response.resolved_peers;
  stats_.online_targets += response.online_targets;
  stats_.offline_targets += response.offline_targets;
  co_return response;
}

Task<Result<PushFlushResult>> PushCoordinator::ReplayFallback(std::string node_id,
                                                               std::uint64_t now_ms) {
  if (now_ms == 0) {
    now_ms = NowMs();
  }
  if (node_id.empty() || !transport_ || !fallback_) {
    co_return Error(UV_EINVAL);
  }
  if (!transport_->Connected(node_id)) {
    co_return Error(UV_ENOTCONN);
  }

  PushFlushResult out;
  auto entries = co_await fallback_->Peek(node_id, options_.fallback_limit);
  if (!entries) {
    co_return Error(entries.error());
  }
  auto& list = entries.value();
  const std::size_t max_count = EffectiveBatchCount(options_.max_batch_deliveries);
  const std::size_t max_bytes = EffectiveBatchBytes(options_.max_batch_bytes);

  std::size_t index = 0;
  while (index < list.size()) {
    std::vector<wire::PushDeliver> batch;
    std::vector<std::string> ids;
    std::size_t batch_bytes = 0;
    while (index < list.size()) {
      auto encoded = wire::EncodePushDeliver(list[index].deliver);
      if (!encoded) {
        co_return Error(encoded.error());
      }
      const std::size_t item_bytes = encoded.value().size();
      if (item_bytes > wire::kMaxFrameBytes) {
        co_return Error(UV_EMSGSIZE);
      }
      if (!batch.empty() &&
          (batch.size() >= max_count || batch_bytes + item_bytes > max_bytes)) {
        break;
      }
      batch.push_back(list[index].deliver);
      ids.push_back(list[index].entry_id);
      batch_bytes += item_bytes;
      ++index;
    }
    auto sent = co_await transport_->Send(node_id, batch);
    if (!sent) {
      co_return Error(sent.error());
    }
    auto removed = co_await fallback_->Remove(node_id, ids);
    if (!removed) {
      co_return Error(removed.error());
    }
    out.replayed += batch.size();
    ++out.batches_sent;
    stats_.fallback_replayed += batch.size();
    for (const auto& deliver : batch) {
      if ((deliver.flags & wire::kPushFlagAckRequired) != 0) {
        if (!ledger_.Track(deliver, node_id, now_ms)) {
          ++out.duplicate_push_ids;
        }
      }
    }
  }
  co_return out;
}

Task<Result<PushRedeliveryReport>> PushCoordinator::RetryUnacked(std::uint64_t now_ms,
                                                                  std::size_t limit) {
  if (now_ms == 0) {
    now_ms = NowMs();
  }
  if (limit == 0) {
    limit = 64;
  }
  auto due = ledger_.CollectDue(now_ms, limit);
  PushRedeliveryReport report;
  report.due = due.size();
  if (due.empty()) {
    co_return report;
  }

  std::map<std::string, std::vector<PushAckEntry>> by_node;
  for (auto& entry : due) {
    by_node[entry.node_id].push_back(std::move(entry));
  }
  const std::size_t max_count = EffectiveBatchCount(options_.max_batch_deliveries);
  const std::size_t max_bytes = EffectiveBatchBytes(options_.max_batch_bytes);

  for (auto& [node_id, entries] : by_node) {
    std::size_t index = 0;
    while (index < entries.size()) {
      std::vector<wire::PushDeliver> batch;
      std::size_t batch_bytes = 0;
      while (index < entries.size()) {
        auto encoded = wire::EncodePushDeliver(entries[index].deliver);
        if (!encoded) {
          ++report.failed;
          ++index;
          continue;
        }
        const std::size_t item_bytes = encoded.value().size();
        if (item_bytes > wire::kMaxFrameBytes) {
          ++report.failed;
          ++index;
          continue;
        }
        if (!batch.empty() &&
            (batch.size() >= max_count || batch_bytes + item_bytes > max_bytes)) {
          break;
        }
        batch.push_back(entries[index].deliver);
        batch_bytes += item_bytes;
        ++index;
      }
      if (batch.empty()) {
        continue;
      }
      bool sent = false;
      if (transport_ && transport_->Connected(node_id)) {
        auto send = co_await transport_->Send(node_id, batch);
        sent = static_cast<bool>(send);
      }
      if (sent) {
        report.redelivered += batch.size();
        stats_.redelivered += batch.size();
        continue;
      }
      for (const auto& deliver : batch) {
        if (!fallback_) {
          ++report.failed;
          continue;
        }
        auto appended = co_await fallback_->Append(node_id, deliver);
        if (appended) {
          ++report.fallback_queued;
          ++stats_.fallback_queued;
        } else {
          ++report.failed;
          ++stats_.failed;
        }
      }
    }
  }
  co_return report;
}

bool PushCoordinator::HandleAck(std::string_view peer_id, std::string_view push_id) {
  return ledger_.Ack(peer_id, push_id);
}

bool PushCoordinator::HandleAckPacket(std::string_view peer_id, const wire::Ack& ack) {
  if (ack.request_id.empty()) {
    return false;
  }
  return ledger_.Ack(peer_id, ack.request_id);
}

// ---------------------------------------------------------------------------
// Redis implementations (UVPP_HAS_REDIS=1 only)
// ---------------------------------------------------------------------------

#if UVPP_HAS_REDIS

RedisPushRouteResolver::RedisPushRouteResolver(std::shared_ptr<RedisCommandExecutor> executor,
                                               PushDeliveryKeys keys)
    : executor_(std::move(executor)), keys_(std::move(keys)) {}

std::shared_ptr<RedisPushRouteResolver> RedisPushRouteResolver::Create(
    std::shared_ptr<RedisCommandExecutor> executor, PushDeliveryKeys keys) {
  if (!executor) {
    return nullptr;
  }
  return std::shared_ptr<RedisPushRouteResolver>(
      new RedisPushRouteResolver(std::move(executor), std::move(keys)));
}

std::shared_ptr<RedisPushRouteResolver> RedisPushRouteResolver::Create(
    std::shared_ptr<store::redis::Client> client, PushDeliveryKeys keys) {
  if (!client) {
    return nullptr;
  }
  return Create(std::make_shared<ClientRedisExecutor>(std::move(client)), std::move(keys));
}

Task<Result<std::map<std::string, PushRoute>>> RedisPushRouteResolver::ResolveBatch(
    const std::vector<std::string>& peer_ids) {
  std::map<std::string, PushRoute> out;
  if (!executor_) {
    co_return Error(UV_EINVAL);
  }
  constexpr std::size_t kChunk = 256;
  for (std::size_t offset = 0; offset < peer_ids.size(); offset += kChunk) {
    const std::size_t count = std::min(kChunk, peer_ids.size() - offset);
    std::vector<std::string> keys;
    keys.reserve(count);
    auto command = store::redis::Command::Of({"MGET"});
    for (std::size_t i = 0; i < count; ++i) {
      keys.push_back(keys_.Route(peer_ids[offset + i]));
      command.Arg(keys.back());
    }
    auto reply = co_await executor_->Execute(command);
    if (!reply) {
      co_return Error(reply.error());
    }
    if (reply->IsError()) {
      co_return Error(UV_EIO);
    }
    if (reply->type() != store::redis::Reply::Type::kArray) {
      co_return Error(UV_EIO);
    }
    const auto items = reply->Items();
    if (items.size() != count) {
      co_return Error(UV_EIO);
    }
    for (std::size_t i = 0; i < count; ++i) {
      const auto& item = items[i];
      if (item.type() == store::redis::Reply::Type::kNil ||
          item.type() == store::redis::Reply::Type::kNilArray) {
        continue;
      }
      if (item.type() != store::redis::Reply::Type::kBulk &&
          item.type() != store::redis::Reply::Type::kStatus) {
        co_return Error(UV_EIO);
      }
      const std::string node_id(item.View());
      if (node_id.empty()) {
        continue;
      }
      PushRoute route;
      route.peer_id = peer_ids[offset + i];
      route.node_id = node_id;
      out[route.peer_id] = std::move(route);
    }
  }
  co_return out;
}

RedisPushFallbackStore::RedisPushFallbackStore(std::shared_ptr<RedisCommandExecutor> executor,
                                               PushDeliveryKeys keys, std::size_t limit,
                                               std::chrono::milliseconds ttl)
    : executor_(std::move(executor)),
      keys_(std::move(keys)),
      limit_(limit == 0 ? kPushFallbackDefaultLimit : limit),
      ttl_(ttl.count() <= 0 ? kPushFallbackDefaultTtl : ttl) {}

std::shared_ptr<RedisPushFallbackStore> RedisPushFallbackStore::Create(
    std::shared_ptr<RedisCommandExecutor> executor, PushDeliveryKeys keys, std::size_t limit,
    std::chrono::milliseconds ttl) {
  if (!executor) {
    return nullptr;
  }
  return std::shared_ptr<RedisPushFallbackStore>(
      new RedisPushFallbackStore(std::move(executor), std::move(keys), limit, ttl));
}

std::shared_ptr<RedisPushFallbackStore> RedisPushFallbackStore::Create(
    std::shared_ptr<store::redis::Client> client, PushDeliveryKeys keys, std::size_t limit,
    std::chrono::milliseconds ttl) {
  if (!client) {
    return nullptr;
  }
  return Create(std::make_shared<ClientRedisExecutor>(std::move(client)), std::move(keys), limit,
                ttl);
}

Task<Result<store::redis::Reply>> RedisPushFallbackStore::Exec(
    const store::redis::Command& command) {
  if (!executor_) {
    co_return Error(UV_EINVAL);
  }
  auto reply = co_await executor_->Execute(command);
  if (!reply) {
    co_return Error(reply.error());
  }
  if (reply.value().IsError()) {
    co_return Error(UV_EIO);
  }
  co_return reply.value();
}

Task<Result<void>> RedisPushFallbackStore::Append(std::string_view node_id,
                                                  const wire::PushDeliver& deliver) {
  if (node_id.empty() || !executor_) {
    co_return Error(UV_EINVAL);
  }
  auto encoded = wire::EncodePushDeliver(deliver);
  if (!encoded) {
    co_return Error(encoded.error());
  }
  const std::string key = keys_.Deliver(node_id);
  const std::string& payload = encoded.value();
  auto added = co_await Exec(store::redis::Command::Of({"XADD"})
                                 .Arg(key)
                                 .Arg("MAXLEN")
                                 .ArgInt(static_cast<std::int64_t>(limit_))
                                 .Arg("*")
                                 .Arg("payload")
                                 .Arg(payload));
  if (!added) {
    co_return Error(added.error());
  }
  if (added.value().type() != store::redis::Reply::Type::kBulk &&
      added.value().type() != store::redis::Reply::Type::kStatus) {
    co_return Error(UV_EIO);
  }
  const std::int64_t ttl_ms = static_cast<std::int64_t>(ttl_.count());
  auto touched = co_await Exec(store::redis::Command::Of({"PEXPIRE"})
                                   .Arg(key)
                                   .ArgInt(ttl_ms));
  if (!touched) {
    co_return Error(touched.error());
  }
  co_return Result<void>{};
}

Task<Result<std::vector<PushFallbackEntry>>> RedisPushFallbackStore::Peek(
    std::string_view node_id, std::size_t limit) {
  if (!executor_) {
    co_return Error(UV_EINVAL);
  }
  const std::size_t effective = limit == 0 ? limit_ : std::min(limit, limit_);
  std::vector<PushFallbackEntry> out;
  if (effective == 0) {
    co_return out;
  }
  const std::string key = keys_.Deliver(node_id);
  auto reply = co_await Exec(store::redis::Command::Of({"XRANGE"})
                                 .Arg(key)
                                 .Arg("-")
                                 .Arg("+")
                                 .Arg("COUNT")
                                 .ArgInt(static_cast<std::int64_t>(effective)));
  if (!reply) {
    co_return Error(reply.error());
  }
  const auto& value = reply.value();
  if (value.type() == store::redis::Reply::Type::kNil ||
      value.type() == store::redis::Reply::Type::kNilArray) {
    co_return out;
  }
  if (value.type() != store::redis::Reply::Type::kArray) {
    co_return Error(UV_EIO);
  }
  for (const auto& item : value.Items()) {
    if (item.type() != store::redis::Reply::Type::kArray) {
      continue;
    }
    const auto fields = item.Items();
    if (fields.size() < 2 || fields[0].type() != store::redis::Reply::Type::kBulk ||
        fields[1].type() != store::redis::Reply::Type::kArray) {
      continue;
    }
    std::string payload;
    const auto kv = fields[1].Items();
    for (std::size_t i = 0; i + 1 < kv.size(); i += 2) {
      if (kv[i].type() == store::redis::Reply::Type::kBulk && kv[i].View() == "payload" &&
          kv[i + 1].type() == store::redis::Reply::Type::kBulk) {
        payload.assign(kv[i + 1].View());
        break;
      }
    }
    if (payload.empty()) {
      continue;
    }
    auto decoded = wire::DecodePushDeliver(payload);
    if (!decoded) {
      continue;  // skip malformed fallback entries so they cannot wedge the stream
    }
    PushFallbackEntry entry;
    entry.entry_id.assign(fields[0].View());
    entry.deliver = std::move(decoded.value());
    out.push_back(std::move(entry));
  }
  co_return out;
}

Task<Result<void>> RedisPushFallbackStore::Remove(std::string_view node_id,
                                                   const std::vector<std::string>& entry_ids) {
  if (!executor_) {
    co_return Error(UV_EINVAL);
  }
  if (entry_ids.empty()) {
    co_return Result<void>{};
  }
  const std::string key = keys_.Deliver(node_id);
  auto command = store::redis::Command::Of({"XDEL"});
  command.Arg(key);
  for (const auto& id : entry_ids) {
    command.Arg(id);
  }
  auto reply = co_await Exec(command);
  if (!reply) {
    co_return Error(reply.error());
  }
  co_return Result<void>{};
}

Task<Result<void>> RedisPushFallbackStore::Clear(std::string_view node_id) {
  if (!executor_) {
    co_return Error(UV_EINVAL);
  }
  const std::string key = keys_.Deliver(node_id);
  auto reply = co_await Exec(store::redis::Command::Of({"DEL"}).Arg(key));
  if (!reply) {
    co_return Error(reply.error());
  }
  co_return Result<void>{};
}

#endif  // UVPP_HAS_REDIS

}  // namespace signaling
}  // namespace uvpp

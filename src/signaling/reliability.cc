// uvpp - 信令可靠性实现：上行幂等与序号窗口（PLAN-SIGNALING §14 L8）。
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/reliability.h>

#include <algorithm>

namespace uvpp {
namespace signaling {

// ---------------------------------------------------------------------------
// 键名
// ---------------------------------------------------------------------------

std::string ReliabilityKeys::Processed(std::string_view client_msg_id) const {
  std::string key = prefix;
  key += ":processed:";
  key.append(client_msg_id.data(), client_msg_id.size());
  return key;
}

std::string ReliabilityKeys::Nonce(std::string_view nonce_hex) const {
  std::string key = prefix;
  key += ":nonce:";
  key.append(nonce_hex.data(), nonce_hex.size());
  return key;
}

// ---------------------------------------------------------------------------
// 上行幂等
// ---------------------------------------------------------------------------

const char* IdempotencyStateName(IdempotencyState state) noexcept {
  switch (state) {
    case IdempotencyState::kNew:
      return "NEW";
    case IdempotencyState::kDuplicate:
      return "DUPLICATE";
    case IdempotencyState::kInFlight:
      return "IN_FLIGHT";
  }
  return "UNKNOWN";
}

MemoryIdempotencyStore::MemoryIdempotencyStore(IdempotencyOptions options)
    : options_(options) {}

IdempotencyDecision MemoryIdempotencyStore::Begin(std::string_view client_msg_id,
                                                  std::uint64_t now_ms) {
  IdempotencyDecision decision;
  ++stats_.begun;

  if (options_.max_entries == 0) {
    decision.state = IdempotencyState::kNew;
    decision.expires_at_ms = now_ms + static_cast<std::uint64_t>(options_.ttl.count());
    return decision;
  }

  auto it = entries_.find(client_msg_id);
  if (it != entries_.end()) {
    if (it->second.expires_at_ms <= now_ms) {
      entries_.erase(it);
      ++stats_.expired;
    } else if (it->second.committed) {
      decision.state = IdempotencyState::kDuplicate;
      decision.result = it->second.result;
      decision.expires_at_ms = it->second.expires_at_ms;
      ++stats_.duplicates;
      return decision;
    } else {
      decision.state = IdempotencyState::kInFlight;
      decision.expires_at_ms = it->second.expires_at_ms;
      const std::uint64_t delta = it->second.expires_at_ms - now_ms;
      decision.retry_after_ms = static_cast<std::uint32_t>(std::min<std::uint64_t>(delta, 1000));
      ++stats_.in_flight;
      return decision;
    }
  }

  Entry entry;
  entry.committed = false;
  entry.expires_at_ms = now_ms + static_cast<std::uint64_t>(options_.in_flight_ttl.count());
  entries_.emplace(std::string(client_msg_id), std::move(entry));
  EvictIfNeeded();

  decision.state = IdempotencyState::kNew;
  decision.expires_at_ms = now_ms + static_cast<std::uint64_t>(options_.ttl.count());
  return decision;
}

void MemoryIdempotencyStore::Commit(std::string_view client_msg_id, std::string result,
                                    std::uint64_t now_ms) {
  ++stats_.committed;
  auto it = entries_.find(client_msg_id);
  if (it == entries_.end()) {
    // 占位已被清理（超时 / 淘汰）：仍然落一条已完成记录，保证后续重复不重放业务。
    Entry entry;
    entry.committed = true;
    entry.result = std::move(result);
    entry.expires_at_ms = now_ms + static_cast<std::uint64_t>(options_.ttl.count());
    entries_.emplace(std::string(client_msg_id), std::move(entry));
    EvictIfNeeded();
    return;
  }
  it->second.committed = true;
  it->second.result = std::move(result);
  it->second.expires_at_ms = now_ms + static_cast<std::uint64_t>(options_.ttl.count());
}

void MemoryIdempotencyStore::Abort(std::string_view client_msg_id) {
  auto it = entries_.find(client_msg_id);
  if (it == entries_.end() || it->second.committed) return;
  entries_.erase(it);
  ++stats_.aborted;
}

bool MemoryIdempotencyStore::Lookup(std::string_view client_msg_id,
                                    IdempotencyDecision* out) const {
  auto it = entries_.find(client_msg_id);
  if (it == entries_.end()) return false;
  if (out == nullptr) return true;
  out->state = it->second.committed ? IdempotencyState::kDuplicate
                                    : IdempotencyState::kInFlight;
  out->result = it->second.result;
  out->expires_at_ms = it->second.expires_at_ms;
  return true;
}

std::size_t MemoryIdempotencyStore::PurgeExpired(std::uint64_t now_ms) {
  std::size_t purged = 0;
  for (auto it = entries_.begin(); it != entries_.end();) {
    if (it->second.expires_at_ms <= now_ms) {
      it = entries_.erase(it);
      ++purged;
      ++stats_.expired;
    } else {
      ++it;
    }
  }
  return purged;
}

std::size_t MemoryIdempotencyStore::size() const noexcept { return entries_.size(); }

void MemoryIdempotencyStore::Clear() { entries_.clear(); }

void MemoryIdempotencyStore::EvictIfNeeded() {
  while (options_.max_entries != 0 && entries_.size() > options_.max_entries) {
    // 淘汰最早过期的一条（map 按 key 排序，这里做一次线性扫描更省心，entries 量级可控）。
    auto victim = entries_.begin();
    for (auto it = entries_.begin(); it != entries_.end(); ++it) {
      if (it->second.expires_at_ms < victim->second.expires_at_ms) victim = it;
    }
    entries_.erase(victim);
    ++stats_.evicted;
  }
}

// ---------------------------------------------------------------------------
// 序号窗口
// ---------------------------------------------------------------------------

const char* SeqEventName(SeqEvent event) noexcept {
  switch (event) {
    case SeqEvent::kInOrder:
      return "IN_ORDER";
    case SeqEvent::kDuplicate:
      return "DUPLICATE";
    case SeqEvent::kGap:
      return "GAP";
    case SeqEvent::kResyncRequired:
      return "RESYNC_REQUIRED";
    case SeqEvent::kInvalid:
      return "INVALID";
  }
  return "UNKNOWN";
}

SeqWindow::SeqWindow(SeqWindowOptions options) : options_(options) {}

std::uint64_t SeqWindow::Floor(const Scope& scope) const {
  const std::uint64_t window = options_.window_frames == 0 ? 1 : options_.window_frames;
  const std::uint64_t expected = scope.expected;
  return expected > window ? expected - window : 0;
}

void SeqWindow::PurgeExpired(std::uint64_t now_ms) {
  const auto ttl = static_cast<std::uint64_t>(std::max<std::int64_t>(options_.ttl.count(), 0));
  for (auto it = scopes_.begin(); it != scopes_.end();) {
    if (now_ms > it->second.last_touch_ms && now_ms - it->second.last_touch_ms > ttl) {
      it = scopes_.erase(it);
    } else {
      ++it;
    }
  }
}

SeqAdvance SeqWindow::Observe(std::string_view scope, std::uint64_t seq,
                              std::uint64_t now_ms) {
  PurgeExpired(now_ms);

  SeqAdvance advance;
  advance.seq = seq;

  auto it = scopes_.find(scope);
  if (it == scopes_.end()) {
    Scope created;
    created.expected = options_.first_seq;
    created.last_touch_ms = now_ms;
    it = scopes_.emplace(std::string(scope), std::move(created)).first;
  }
  Scope& state = it->second;
  state.last_touch_ms = now_ms;
  ++state.stats.received;

  advance.last_delivered = state.last_delivered;
  advance.expected = state.expected;
  advance.resync_required = state.resync;

  if (state.resync) {
    ++state.stats.resync_required;
    advance.event = SeqEvent::kResyncRequired;
    return advance;
  }
  if (seq == 0) {
    advance.event = SeqEvent::kInvalid;
    return advance;
  }
  if (seq < state.expected) {
    const bool in_window =
        state.recent.end() != std::find(state.recent.begin(), state.recent.end(), seq);
    if (in_window) {
      ++state.stats.duplicates;
      advance.event = SeqEvent::kDuplicate;
      return advance;
    }
    // 比窗口下沿还旧：已无法补拉，只能 resync。
    state.resync = true;
    ++state.stats.resync_required;
    advance.resync_required = true;
    advance.event = SeqEvent::kResyncRequired;
    advance.missing_from = state.expected;
    return advance;
  }
  if (seq > state.expected) {
    const std::uint64_t window = options_.window_frames == 0 ? 1 : options_.window_frames;
    const std::uint64_t ahead = seq - state.expected;
    if (ahead > window) {
      state.resync = true;
      ++state.stats.resync_required;
      advance.resync_required = true;
      advance.event = SeqEvent::kResyncRequired;
      advance.missing_from = state.expected;
      advance.missing_count = ahead;
      return advance;
    }
    ++state.stats.gaps;
    advance.event = SeqEvent::kGap;
    advance.missing_from = state.expected;
    advance.missing_count = ahead;
    return advance;
  }

  // seq == expected：正常交付。
  state.last_delivered = seq;
  state.expected = seq + 1;
  state.recent.push_back(seq);
  const std::uint64_t floor = Floor(state);
  while (!state.recent.empty() && state.recent.front() < floor) {
    state.recent.pop_front();
  }
  ++state.stats.in_order;
  state.stats.last_delivered = seq;

  advance.accepted = true;
  advance.event = SeqEvent::kInOrder;
  advance.last_delivered = seq;
  advance.expected = state.expected;
  return advance;
}

bool SeqWindow::LastDelivered(std::string_view scope, std::uint64_t* out) const {
  auto it = scopes_.find(scope);
  if (it == scopes_.end()) return false;
  if (out != nullptr) *out = it->second.last_delivered;
  return true;
}

bool SeqWindow::RequiresResync(std::string_view scope) const {
  auto it = scopes_.find(scope);
  return it != scopes_.end() && it->second.resync;
}

bool SeqWindow::Stats(std::string_view scope, SeqScopeStats* out) const {
  auto it = scopes_.find(scope);
  if (it == scopes_.end()) return false;
  if (out != nullptr) *out = it->second.stats;
  return true;
}

void SeqWindow::ResetScope(std::string_view scope, std::uint64_t next_seq) {
  auto it = scopes_.find(scope);
  if (it == scopes_.end()) {
    Scope created;
    created.expected = next_seq == 0 ? options_.first_seq : next_seq;
    scopes_.emplace(std::string(scope), std::move(created));
    return;
  }
  it->second.resync = false;
  it->second.expected = next_seq == 0 ? options_.first_seq : next_seq;
  it->second.recent.clear();
}

bool SeqWindow::RemoveScope(std::string_view scope) {
  return scopes_.erase(std::string(scope)) != 0;
}

void SeqWindow::Clear() { scopes_.clear(); }

}  // namespace signaling
}  // namespace uvpp

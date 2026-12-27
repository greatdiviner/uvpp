// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn/resource/security.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include <uvpp/core/hash.h>

#include <uvpp/pcdn/resource/resource_protocol.h>

namespace uvpp {
namespace pcdn {
namespace resource {
namespace {

bool AllZero(const Digest& digest) noexcept {
  for (std::uint8_t byte : digest) {
    if (byte != 0) return false;
  }
  return true;
}

/// 删除命令的规范字节：清空 `auth_context` 后走既有编解码器，
/// 保证签名端与验签端对字段顺序、默认值、未知字段的理解完全一致。
Result<std::vector<std::uint8_t>> CanonicalDeleteBytes(
    const DeleteBlockCommandRequest& request) {
  DeleteBlockCommandRequest canonical = request;
  canonical.auth_context.clear();
  return EncodeDeleteBlockCommandRequest(canonical);
}

Result<std::string> DeleteFingerprint(const DeleteBlockCommandRequest& request) {
  auto bytes = CanonicalDeleteBytes(request);
  if (!bytes) return Error(bytes.error());
  const auto span = std::span<const std::byte>(
      reinterpret_cast<const std::byte*>(bytes->data()), bytes->size());
  auto raw = hash::Digest(hash::Algorithm::kSha256, span);
  if (!raw) return Error(raw.error());
  if (raw->size() != kDigestBytes) return Error(UV_EINVAL);
  const auto raw_span = std::span<const std::byte>(
      reinterpret_cast<const std::byte*>(raw->data()), raw->size());
  return hash::ToHex(raw_span);
}

}  // namespace

// ---------------------------------------------------------------------------
// NonceCache
// ---------------------------------------------------------------------------

NonceCache::NonceCache(NonceCacheOptions options) : options_(options) {
  if (options_.max_entries == 0) options_.max_entries = 1;
  if (options_.max_nonce_bytes == 0) options_.max_nonce_bytes = 128;
}

NonceVerdict NonceCache::Check(std::string_view nonce, std::int64_t now_unix,
                               std::int64_t expires_at) {
  if (nonce.empty() || nonce.size() > options_.max_nonce_bytes) return NonceVerdict::kInvalid;
  if (expires_at <= now_unix) return NonceVerdict::kExpired;

  auto it = entries_.find(std::string(nonce));
  if (it != entries_.end()) {
    if (it->second.expires_at > now_unix) return NonceVerdict::kReplay;
    // 旧记录已过期：更新为新窗口，视作首次出现。
    it->second.expires_at = expires_at;
    return NonceVerdict::kFresh;
  }

  if (entries_.size() >= options_.max_entries) {
    // 淘汰 expires_at 最早的一条（容量满时 O(n) 扫描，仅插入路径触发）。
    auto victim = entries_.begin();
    for (auto scan = entries_.begin(); scan != entries_.end(); ++scan) {
      if (scan->second.expires_at < victim->second.expires_at) victim = scan;
    }
    entries_.erase(victim);
  }
  entries_.emplace(std::string(nonce), Entry{expires_at});
  return NonceVerdict::kFresh;
}

void NonceCache::Forget(std::string_view nonce) { entries_.erase(std::string(nonce)); }

std::size_t NonceCache::Prune(std::int64_t now_unix) {
  std::size_t removed = 0;
  for (auto it = entries_.begin(); it != entries_.end();) {
    if (it->second.expires_at <= now_unix) {
      it = entries_.erase(it);
      ++removed;
    } else {
      ++it;
    }
  }
  return removed;
}

std::size_t NonceCache::Size() const noexcept { return entries_.size(); }

void NonceCache::Clear() { entries_.clear(); }

// ---------------------------------------------------------------------------
// RateLimiter
// ---------------------------------------------------------------------------

RateLimiter::RateLimiter(RateLimitOptions options) : options_(options) {
  valid_ = options_.burst > 0.0 && options_.per_second > 0.0 && options_.max_keys > 0 &&
           std::isfinite(options_.burst) && std::isfinite(options_.per_second);
  if (!(options_.max_keys > 0)) options_.max_keys = 1;
}

bool RateLimiter::Allow(std::string_view key, std::int64_t now_ms, double cost) {
  if (cost <= 0.0) return true;
  if (!valid_) return false;

  const std::string key_text(key);
  auto it = buckets_.find(key_text);
  if (it == buckets_.end()) {
    if (buckets_.size() >= options_.max_keys) {
      // 淘汰最久未使用的 key。
      const std::string& victim = order_.back();
      buckets_.erase(victim);
      order_.pop_back();
    }
    Bucket fresh;
    fresh.tokens = options_.burst;
    fresh.updated_ms = now_ms;
    order_.push_front(key_text);
    fresh.lru = order_.begin();
    it = buckets_.emplace(key_text, fresh).first;
  } else {
    Bucket& bucket = it->second;
    if (now_ms > bucket.updated_ms) {
      const double elapsed_ms = static_cast<double>(now_ms - bucket.updated_ms);
      bucket.tokens = std::min(options_.burst,
                               bucket.tokens + elapsed_ms * options_.per_second / 1000.0);
      bucket.updated_ms = now_ms;
    } else if (now_ms < bucket.updated_ms) {
      // 时钟回拨：不补 token，也不让时间倒退累积。
      bucket.updated_ms = now_ms;
    }
    order_.splice(order_.begin(), order_, bucket.lru);
  }

  Bucket& bucket = it->second;
  if (bucket.tokens + 1e-9 < cost) return false;
  bucket.tokens -= cost;
  return true;
}

void RateLimiter::Reset(std::string_view key) {
  auto it = buckets_.find(std::string(key));
  if (it == buckets_.end()) return;
  order_.erase(it->second.lru);
  buckets_.erase(it);
}

std::size_t RateLimiter::KeyCount() const noexcept { return buckets_.size(); }

void RateLimiter::Clear() {
  buckets_.clear();
  order_.clear();
}

// ---------------------------------------------------------------------------
// AdmitTicket
// ---------------------------------------------------------------------------

TicketAdmission AdmitTicket(std::string_view ticket, TicketSignerPort& signer,
                            std::int64_t now_unix, const TicketCheck& check, NonceCache& nonces,
                            RateLimiter* limiter, std::string_view rate_key) {
  TicketAdmission admission;
  if (limiter != nullptr) {
    const std::string_view key = rate_key.empty() ? std::string_view("ticket") : rate_key;
    if (!limiter->Allow(key, now_unix * 1000)) {
      admission.status = Status::kRateLimited;
      admission.reject = TicketReject::kRateLimited;
      return admission;
    }
  }

  auto verified = VerifyTicket(ticket, signer, now_unix, check);
  if (!verified) {
    auto parsed = DecodeTicket(ticket);
    if (!parsed) {
      admission.status = Status::kTicketInvalid;
      admission.reject = TicketReject::kInvalid;
      return admission;
    }
    if (parsed->expires_at <= now_unix || parsed->issued_at > now_unix) {
      admission.status = Status::kTicketExpired;
      admission.reject = TicketReject::kExpired;
      return admission;
    }
    bool permission_mismatch = false;
    if (!AllZero(check.file_id_sha256) && parsed->file_id_sha256 != check.file_id_sha256) {
      permission_mismatch = true;
    }
    if (check.check_block && !TicketCovers(*parsed, check.block_id)) {
      permission_mismatch = true;
    }
    if (!check.client_id.empty() && !parsed->client_id.empty() &&
        parsed->client_id != check.client_id) {
      permission_mismatch = true;
    }
    if (!check.node_id.empty() && !parsed->node_ids.empty() &&
        std::find(parsed->node_ids.begin(), parsed->node_ids.end(), check.node_id) ==
            parsed->node_ids.end()) {
      permission_mismatch = true;
    }
    if ((parsed->perms & check.required_perms) != check.required_perms) {
      permission_mismatch = true;
    }
    if (permission_mismatch) {
      admission.status = Status::kPermissionDenied;
      admission.reject = TicketReject::kPermissionDenied;
    } else {
      // 签名不符（或结构坏在 VerifyTicket 已判 UV_EPROTO）。
      admission.status = Status::kTicketInvalid;
      admission.reject = TicketReject::kInvalid;
    }
    return admission;
  }

  const NonceVerdict verdict = nonces.Check(verified->nonce, now_unix, verified->expires_at);
  switch (verdict) {
    case NonceVerdict::kFresh:
      admission.allowed = true;
      admission.status = Status::kOk;
      admission.reject = TicketReject::kNone;
      admission.grant = std::move(*verified);
      return admission;
    case NonceVerdict::kReplay:
      admission.status = Status::kPermissionDenied;
      admission.reject = TicketReject::kReplayed;
      return admission;
    case NonceVerdict::kExpired:
      admission.status = Status::kTicketExpired;
      admission.reject = TicketReject::kExpired;
      return admission;
    case NonceVerdict::kInvalid:
      admission.status = Status::kTicketInvalid;
      admission.reject = TicketReject::kInvalid;
      return admission;
  }
  return admission;
}

// ---------------------------------------------------------------------------
// 删除命令签名 / 验签
// ---------------------------------------------------------------------------

Result<std::string> SignDeleteCommand(const DeleteBlockCommandRequest& request,
                                      TicketSignerPort& signer) {
  auto canonical = CanonicalDeleteBytes(request);
  if (!canonical) return Error(canonical.error());
  const std::string_view payload(reinterpret_cast<const char*>(canonical->data()),
                                 canonical->size());
  auto signature = signer.Sign(payload);
  if (!signature) return Error(signature.error());
  if (signature->empty()) return Error(UV_EINVAL);
  return signature;
}

Result<bool> VerifyDeleteCommand(const DeleteBlockCommandRequest& request,
                                 TicketSignerPort& signer) {
  if (request.auth_context.empty()) return false;
  auto canonical = CanonicalDeleteBytes(request);
  if (!canonical) return Error(canonical.error());
  const std::string_view payload(reinterpret_cast<const char*>(canonical->data()),
                                 canonical->size());
  auto ok = signer.Verify(payload, request.auth_context);
  if (!ok) return Error(ok.error());
  return *ok;
}

const char* DeleteResultName(DeleteResult result) noexcept {
  switch (result) {
    case DeleteResult::kQuarantined: return "quarantined";
    case DeleteResult::kDeleted: return "deleted";
    case DeleteResult::kNotFound: return "not_found";
    case DeleteResult::kAlreadyCorrect: return "already_correct";
    case DeleteResult::kHashMismatch: return "hash_mismatch";
    case DeleteResult::kAuthError: return "auth_error";
    case DeleteResult::kExpired: return "expired";
    case DeleteResult::kInternalError: return "internal_error";
  }
  return "unknown";
}

// ---------------------------------------------------------------------------
// DeleteCommandLedger / ExecuteDeleteCommand
// ---------------------------------------------------------------------------

DeleteCommandLedger::DeleteCommandLedger(std::size_t max_entries) : max_entries_(max_entries) {
  if (max_entries_ == 0) max_entries_ = 1;
}

const DeleteCommandRecord* DeleteCommandLedger::Find(std::string_view command_id) const {
  auto it = entries_.find(std::string(command_id));
  if (it == entries_.end()) return nullptr;
  return &it->second.record;
}

bool DeleteCommandLedger::Record(const DeleteBlockCommandRequest& request,
                                 const DeleteBlockCommandResponse& response) {
  if (request.command_id.empty()) return false;
  if (response.command_id != request.command_id) return false;
  if (entries_.find(request.command_id) != entries_.end()) return false;
  auto fingerprint = DeleteFingerprint(request);
  if (!fingerprint) return false;

  if (entries_.size() >= max_entries_) {
    auto victim = entries_.begin();
    for (auto scan = entries_.begin(); scan != entries_.end(); ++scan) {
      if (scan->second.seq < victim->second.seq) victim = scan;
    }
    entries_.erase(victim);
  }
  Entry entry;
  entry.record.fingerprint = *fingerprint;
  entry.record.response = response;
  entry.seq = next_seq_++;
  entries_.emplace(request.command_id, std::move(entry));
  return true;
}

std::size_t DeleteCommandLedger::Size() const noexcept { return entries_.size(); }

std::size_t DeleteCommandLedger::Capacity() const noexcept { return max_entries_; }

void DeleteCommandLedger::Clear() { entries_.clear(); }

Result<DeleteCommandOutcome> ExecuteDeleteCommand(
    const DeleteBlockCommandRequest& request, const DeleteLocalView& local, bool auth_ok,
    std::int64_t now_unix, DeleteCommandLedger& ledger,
    const std::function<Result<void>()>& side_effect) {
  if (request.command_id.empty()) return Error(UV_EINVAL);

  auto fingerprint = DeleteFingerprint(request);
  if (!fingerprint) return Error(fingerprint.error());

  if (const DeleteCommandRecord* existing = ledger.Find(request.command_id)) {
    if (existing->fingerprint != *fingerprint) {
      // 同一个 command_id 被复用成内容不同的另一条命令：必须拒绝，不能当重放回放。
      return Error(UV_EEXIST);
    }
    DeleteCommandOutcome outcome;
    outcome.response = existing->response;
    outcome.replayed = true;
    outcome.side_effect_applied = false;
    return outcome;
  }

  const DeleteResult result = DecideDelete(request, local, auth_ok, now_unix);
  DeleteCommandOutcome outcome;
  outcome.response = BuildDeleteResponse(request, result, local, "", now_unix);

  if (result == DeleteResult::kQuarantined || result == DeleteResult::kDeleted) {
    if (side_effect) {
      auto applied = side_effect();
      if (!applied) {
        outcome.response = BuildDeleteResponse(request, DeleteResult::kInternalError, local,
                                               "side effect failed", now_unix);
        return outcome;  // 不写台账：同 ID 重试仍会重新尝试
      }
    }
    outcome.side_effect_applied = true;
  }

  if (DeleteSucceeded(result)) {
    // 写台账失败（例如乱序编解码不可能失败）不改变本次结果；重试最多再走到 kNotFound。
    (void)ledger.Record(request, outcome.response);
  }
  return outcome;
}

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp
// Tests for pcdn::resource's security hardening (T8): nonce replay cache, token-bucket
// rate limiter, ticket admission (rate limit + verify + replay), delete-command signing
// and idempotent execution ledger.
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"

#include <uv.h>

#include <uvpp/pcdn/resource/query.h>
#include <uvpp/pcdn/resource/security.h>

#include <cstdint>
#include <string>
#include <vector>

namespace {

using uvpp::Result;
using uvpp::pcdn::resource::AdmitTicket;
using uvpp::pcdn::resource::DeleteBlockCommandRequest;
using uvpp::pcdn::resource::DeleteCommandLedger;
using uvpp::pcdn::resource::DeleteCommandOutcome;
using uvpp::pcdn::resource::DeleteLocalView;
using uvpp::pcdn::resource::DeleteResult;
using uvpp::pcdn::resource::Digest;
using uvpp::pcdn::resource::ExecuteDeleteCommand;
using uvpp::pcdn::resource::IssueTicket;
using uvpp::pcdn::resource::IssuedTicket;
using uvpp::pcdn::resource::kPermReadBlock;
using uvpp::pcdn::resource::kPermReadPiece;
using uvpp::pcdn::resource::NonceCache;
using uvpp::pcdn::resource::NonceCacheOptions;
using uvpp::pcdn::resource::NonceVerdict;
using uvpp::pcdn::resource::RateLimiter;
using uvpp::pcdn::resource::RateLimitOptions;
using uvpp::pcdn::resource::SignDeleteCommand;
using uvpp::pcdn::resource::Status;
using uvpp::pcdn::resource::TicketAdmission;
using uvpp::pcdn::resource::TicketCheck;
using uvpp::pcdn::resource::TicketGrant;
using uvpp::pcdn::resource::TicketReject;
using uvpp::pcdn::resource::TicketSignerPort;
using uvpp::pcdn::resource::VerifyDeleteCommand;
using uvpp::pcdn::resource::DeleteSucceeded;

Digest MakeDigest(std::uint8_t seed) {
  Digest digest{};
  for (std::size_t i = 0; i < digest.size(); ++i) {
    digest[i] = static_cast<std::uint8_t>(seed + i * 13);
  }
  return digest;
}

class FakeSigner final : public TicketSignerPort {
 public:
  explicit FakeSigner(std::string key) : key_(std::move(key)) {}

  Result<std::string> Sign(std::string_view payload) override {
    return std::string(HexDigest(payload));
  }

  Result<bool> Verify(std::string_view payload, std::string_view signature) override {
    return std::string_view(HexDigest(payload)) == signature;
  }

 private:
  std::string HexDigest(std::string_view payload) const {
    std::uint64_t hash = 1469598103934665603ull;
    for (char c : key_) {
      hash = (hash ^ static_cast<std::uint8_t>(c)) * 1099511628211ull;
    }
    for (char c : payload) {
      hash = (hash ^ static_cast<std::uint8_t>(c)) * 1099511628211ull;
    }
    static const char* kHex = "0123456789abcdef";
    std::string out(16, '0');
    for (int i = 15; i >= 0; --i) {
      out[static_cast<std::size_t>(i)] = kHex[hash & 0xF];
      hash >>= 4;
    }
    return out;
  }

  std::string key_;
};

DeleteBlockCommandRequest MakeDeleteRequest() {
  DeleteBlockCommandRequest request;
  request.file_id_sha256 = *uvpp::pcdn::resource::FileIdSha256("cdn.example.com/media/a.bin");
  request.block_id = 7;
  request.expected_block_sha256 = MakeDigest(11);
  request.target_bad_hash = MakeDigest(29);
  request.command_id = "cmd-0001";
  request.reason = "bad hash reported";
  request.issued_at = 1000;
  request.expire_at = 2000;
  request.force_delete = 0;
  request.source_url = "https://cdn.example.com/media/a.bin";
  return request;
}

DeleteLocalView MakeBadLocalView() {
  DeleteLocalView view;
  view.block_found = true;
  view.local_hash = MakeDigest(29);
  return view;
}

UVPP_TEST(pcdn_security, nonce_cache_accepts_first_and_rejects_replay) {
  NonceCache cache(NonceCacheOptions{2, 16});
  CHECK_EQ(static_cast<int>(cache.Check("n1", 100, 200)), static_cast<int>(NonceVerdict::kFresh));
  CHECK_EQ(static_cast<int>(cache.Check("n1", 101, 200)), static_cast<int>(NonceVerdict::kReplay));
  CHECK_EQ(cache.Size(), std::size_t{1});
  CHECK_EQ(static_cast<int>(cache.Check("", 101, 200)),
           static_cast<int>(NonceVerdict::kInvalid));
  CHECK_EQ(static_cast<int>(cache.Check("0123456789abcdefX", 101, 200)),
           static_cast<int>(NonceVerdict::kInvalid));
  CHECK_EQ(static_cast<int>(cache.Check("n2", 200, 200)),
           static_cast<int>(NonceVerdict::kExpired));
  // 旧记录已过期：同一 nonce 在新窗口可再次登记。
  CHECK_EQ(static_cast<int>(cache.Check("n1", 201, 300)), static_cast<int>(NonceVerdict::kFresh));

  // 容量满时淘汰 expires_at 最早的条目。
  cache.Clear();
  CHECK_EQ(static_cast<int>(cache.Check("a", 0, 100)), static_cast<int>(NonceVerdict::kFresh));
  CHECK_EQ(static_cast<int>(cache.Check("b", 0, 500)), static_cast<int>(NonceVerdict::kFresh));
  CHECK_EQ(static_cast<int>(cache.Check("c", 0, 900)), static_cast<int>(NonceVerdict::kFresh));
  CHECK_EQ(cache.Size(), std::size_t{2});
  // a 被淘汰后再出现当首次（它在台账里本来也只到 100）。
  CHECK_EQ(static_cast<int>(cache.Check("a", 10, 200)), static_cast<int>(NonceVerdict::kFresh));

  cache.Forget("a");
  CHECK_EQ(cache.Size(), std::size_t{1});
  cache.Clear();
  CHECK_EQ(static_cast<int>(cache.Check("x", 0, 50)), static_cast<int>(NonceVerdict::kFresh));
  CHECK_EQ(cache.Prune(50), std::size_t{1});
  CHECK_EQ(cache.Size(), std::size_t{0});
}

UVPP_TEST(pcdn_security, rate_limiter_token_bucket_and_lru_eviction) {
  RateLimiter limiter(RateLimitOptions{2.0, 1.0, 2});
  CHECK_TRUE(limiter.Allow("a", 0));
  CHECK_TRUE(limiter.Allow("a", 0));
  CHECK_TRUE(!limiter.Allow("a", 0));
  // 过 1 秒补 1 个 token。
  CHECK_TRUE(limiter.Allow("a", 1000));
  CHECK_TRUE(!limiter.Allow("a", 1000));
  // cost 大于剩余 token 不消费。
  CHECK_TRUE(!limiter.Allow("a", 1000, 5.0));
  CHECK_TRUE(limiter.Allow("a", 5000, 2.0));
  CHECK_TRUE(!limiter.Allow("a", 5000));

  // 已存在 1 个 key；插 b 到 2 个；再访问 a 让它成为 MRU；插 c 淘汰 b。
  CHECK_TRUE(limiter.Allow("b", 5000));
  CHECK_TRUE(limiter.Allow("a", 6000));
  CHECK_TRUE(limiter.Allow("c", 6000));
  CHECK_EQ(limiter.KeyCount(), std::size_t{2});
  limiter.Reset("c");
  CHECK_EQ(limiter.KeyCount(), std::size_t{1});
  limiter.Clear();
  CHECK_EQ(limiter.KeyCount(), std::size_t{0});

  // 非法配置 fail-closed。
  RateLimiter broken(RateLimitOptions{0.0, 1.0, 4});
  CHECK_TRUE(!broken.Allow("a", 0));
  CHECK_TRUE(broken.Allow("a", 0, 0.0));
}

UVPP_TEST(pcdn_security, admit_ticket_uses_fresh_nonce_and_maps_rejects) {
  FakeSigner signer("secret-key");
  TicketGrant grant;
  grant.file_id_sha256 = MakeDigest(5);
  grant.block_first = 0;
  grant.block_count = 4;
  grant.client_id = "client-1";
  grant.node_ids = {"node-a"};
  grant.perms = kPermReadBlock | kPermReadPiece;
  grant.issued_at = 1000;
  grant.expires_at = 2000;
  grant.nonce = "nonce-1";
  grant.issuer = "index-1";

  auto issued = IssueTicket(grant, signer, 1000);
  CHECK_TRUE(issued.has_value());
  const std::string ticket = issued->ticket;

  TicketCheck check;
  check.file_id_sha256 = grant.file_id_sha256;
  check.block_id = 1;
  check.check_block = true;
  check.client_id = "client-1";
  check.node_id = "node-a";
  check.required_perms = kPermReadBlock;

  NonceCache nonces;
  TicketAdmission first = AdmitTicket(ticket, signer, 1500, check, nonces);
  CHECK_TRUE(first.allowed);
  CHECK_EQ(static_cast<int>(first.status), static_cast<int>(Status::kOk));
  CHECK_EQ(static_cast<int>(first.reject), static_cast<int>(TicketReject::kNone));
  CHECK_TRUE(first.grant.file_id_sha256 == grant.file_id_sha256);

  // 同一张票据（同一 nonce）重放 → 拒绝且标 kReplayed。
  TicketAdmission replay = AdmitTicket(ticket, signer, 1501, check, nonces);
  CHECK_TRUE(!replay.allowed);
  CHECK_EQ(static_cast<int>(replay.status), static_cast<int>(Status::kPermissionDenied));
  CHECK_EQ(static_cast<int>(replay.reject), static_cast<int>(TicketReject::kReplayed));

  // 篡改签名：验签阶段就失败，不污染 nonce 台账。
  TicketGrant grant2 = grant;
  grant2.nonce = "nonce-2";
  auto issued2 = IssueTicket(grant2, signer, 1000);
  CHECK_TRUE(issued2.has_value());
  std::string tampered = issued2->ticket;
  tampered[tampered.size() - 1] = tampered.back() == '0' ? '1' : '0';
  TicketAdmission bad_sig = AdmitTicket(tampered, signer, 1500, check, nonces);
  CHECK_TRUE(!bad_sig.allowed);
  CHECK_EQ(static_cast<int>(bad_sig.status), static_cast<int>(Status::kTicketInvalid));
  CHECK_EQ(static_cast<int>(bad_sig.reject), static_cast<int>(TicketReject::kInvalid));
  TicketAdmission clean = AdmitTicket(issued2->ticket, signer, 1500, check, nonces);
  CHECK_TRUE(clean.allowed);

  // 过期票据 → kTicketExpired（即使 nonce 从未出现过）。
  TicketGrant grant3 = grant;
  grant3.nonce = "nonce-3";
  grant3.expires_at = 1500;
  auto issued3 = IssueTicket(grant3, signer, 1000);
  CHECK_TRUE(issued3.has_value());
  TicketAdmission expired = AdmitTicket(issued3->ticket, signer, 1500, check, nonces);
  CHECK_TRUE(!expired.allowed);
  CHECK_EQ(static_cast<int>(expired.status), static_cast<int>(Status::kTicketExpired));
  CHECK_EQ(static_cast<int>(expired.reject), static_cast<int>(TicketReject::kExpired));

  // 权限不符（block 越权）→ kPermissionDenied / kPermissionDenied。
  TicketGrant grant4 = grant;
  grant4.nonce = "nonce-4";
  grant4.block_count = 1;
  auto issued4 = IssueTicket(grant4, signer, 1000);
  CHECK_TRUE(issued4.has_value());
  TicketAdmission denied = AdmitTicket(issued4->ticket, signer, 1500, check, nonces);
  CHECK_TRUE(!denied.allowed);
  CHECK_EQ(static_cast<int>(denied.status), static_cast<int>(Status::kPermissionDenied));
  CHECK_EQ(static_cast<int>(denied.reject), static_cast<int>(TicketReject::kPermissionDenied));

  // 限流先于验签：同一 key 第二次直接 kRateLimited。
  RateLimiter limiter(RateLimitOptions{1.0, 0.001, 8});
  TicketGrant grant5 = grant;
  grant5.nonce = "nonce-5";
  auto issued5 = IssueTicket(grant5, signer, 1000);
  CHECK_TRUE(issued5.has_value());
  TicketAdmission once = AdmitTicket(issued5->ticket, signer, 1500, check, nonces, &limiter,
                                     "node-a");
  CHECK_TRUE(once.allowed);
  TicketGrant grant6 = grant;
  grant6.nonce = "nonce-6";
  auto issued6 = IssueTicket(grant6, signer, 1000);
  CHECK_TRUE(issued6.has_value());
  TicketAdmission limited = AdmitTicket(issued6->ticket, signer, 1501, check, nonces, &limiter,
                                        "node-a");
  CHECK_TRUE(!limited.allowed);
  CHECK_EQ(static_cast<int>(limited.status), static_cast<int>(Status::kRateLimited));
  CHECK_EQ(static_cast<int>(limited.reject), static_cast<int>(TicketReject::kRateLimited));
}

UVPP_TEST(pcdn_security, delete_command_signature_rejects_field_tampering) {
  FakeSigner signer("delete-key");
  DeleteBlockCommandRequest request = MakeDeleteRequest();
  auto signature = SignDeleteCommand(request, signer);
  CHECK_TRUE(signature.has_value());
  CHECK_TRUE(!signature->empty());
  request.auth_context = *signature;

  auto verified = VerifyDeleteCommand(request, signer);
  CHECK_TRUE(verified.has_value());
  CHECK_TRUE(*verified);

  // 未签名视作验签失败（不是错误码）。
  DeleteBlockCommandRequest unsigned_request = MakeDeleteRequest();
  auto none = VerifyDeleteCommand(unsigned_request, signer);
  CHECK_TRUE(none.has_value());
  CHECK_TRUE(!*none);

  // 逐字段篡改都必须被发现。
  DeleteBlockCommandRequest bad_block = request;
  bad_block.block_id = 8;
  auto r1 = VerifyDeleteCommand(bad_block, signer);
  CHECK_TRUE(r1.has_value());
  CHECK_TRUE(!*r1);

  DeleteBlockCommandRequest bad_target = request;
  bad_target.target_bad_hash = MakeDigest(99);
  auto r2 = VerifyDeleteCommand(bad_target, signer);
  CHECK_TRUE(r2.has_value());
  CHECK_TRUE(!*r2);

  DeleteBlockCommandRequest bad_expire = request;
  bad_expire.expire_at = 999999;
  auto r3 = VerifyDeleteCommand(bad_expire, signer);
  CHECK_TRUE(r3.has_value());
  CHECK_TRUE(!*r3);

  DeleteBlockCommandRequest bad_source = request;
  bad_source.source_url = "https://evil.example.com/x.bin";
  auto r4 = VerifyDeleteCommand(bad_source, signer);
  CHECK_TRUE(r4.has_value());
  CHECK_TRUE(!*r4);

  // 换一把密钥验签也必须失败。
  FakeSigner other("other-key");
  auto r5 = VerifyDeleteCommand(request, other);
  CHECK_TRUE(r5.has_value());
  CHECK_TRUE(!*r5);

  // 改字段后重新签名可通过。
  bad_block.auth_context.clear();
  auto resigned = SignDeleteCommand(bad_block, signer);
  CHECK_TRUE(resigned.has_value());
  bad_block.auth_context = *resigned;
  auto r6 = VerifyDeleteCommand(bad_block, signer);
  CHECK_TRUE(r6.has_value());
  CHECK_TRUE(*r6);
}

UVPP_TEST(pcdn_security, execute_delete_command_is_idempotent_and_rejects_id_reuse) {
  DeleteCommandLedger ledger(8);
  DeleteBlockCommandRequest request = MakeDeleteRequest();
  DeleteLocalView local = MakeBadLocalView();

  int actions = 0;
  auto action = [&actions]() -> Result<void> {
    ++actions;
    return Result<void>();
  };

  // 第一次执行：隔离 + 调用副作用 + 写台账。
  auto first = ExecuteDeleteCommand(request, local, true, 1500, ledger, action);
  CHECK_TRUE(first.has_value());
  CHECK_EQ(static_cast<int>(first->response.result),
           static_cast<int>(DeleteResult::kQuarantined));
  CHECK_EQ(static_cast<int>(first->response.succeeded), 1);
  CHECK_TRUE(!first->replayed);
  CHECK_TRUE(first->side_effect_applied);
  CHECK_EQ(actions, 1);
  CHECK_EQ(ledger.Size(), std::size_t{1});

  // 同 ID 同内容重放：回放上次响应，不再动数据。
  auto second = ExecuteDeleteCommand(request, local, true, 1600, ledger, action);
  CHECK_TRUE(second.has_value());
  CHECK_TRUE(second->replayed);
  CHECK_TRUE(!second->side_effect_applied);
  CHECK_EQ(actions, 1);
  CHECK_EQ(second->response.command_id, first->response.command_id);
  CHECK_EQ(static_cast<int>(second->response.result),
           static_cast<int>(first->response.result));

  // 同 ID 不同内容：拒绝（不能当重放回放）。
  DeleteBlockCommandRequest reused = MakeDeleteRequest();
  reused.block_id = 8;
  auto conflict = ExecuteDeleteCommand(reused, local, true, 1600, ledger, action);
  CHECK_TRUE(!conflict.has_value());
  CHECK_EQ(conflict.error(), UV_EEXIST);
  CHECK_EQ(actions, 1);

  // 空 command_id → UV_EINVAL。
  DeleteBlockCommandRequest empty_id = MakeDeleteRequest();
  empty_id.command_id.clear();
  auto invalid = ExecuteDeleteCommand(empty_id, local, true, 1500, ledger, action);
  CHECK_TRUE(!invalid.has_value());
  CHECK_EQ(invalid.error(), UV_EINVAL);

  // 副作用失败：报 kInternalError 且不写台账，同 ID 重试可以成功。
  DeleteCommandLedger retry_ledger(8);
  int failing_actions = 0;
  int attempt = 0;
  auto flaky = [&failing_actions, &attempt]() -> Result<void> {
    ++failing_actions;
    ++attempt;
    if (attempt == 1) return uvpp::Error(UV_EIO);
    return Result<void>();
  };
  auto failed = ExecuteDeleteCommand(request, local, true, 1500, retry_ledger, flaky);
  CHECK_TRUE(failed.has_value());
  CHECK_EQ(static_cast<int>(failed->response.result),
           static_cast<int>(DeleteResult::kInternalError));
  CHECK_EQ(static_cast<int>(failed->response.succeeded), 0);
  CHECK_EQ(retry_ledger.Size(), std::size_t{0});
  auto retried = ExecuteDeleteCommand(request, local, true, 1501, retry_ledger, flaky);
  CHECK_TRUE(retried.has_value());
  CHECK_EQ(static_cast<int>(retried->response.result),
           static_cast<int>(DeleteResult::kQuarantined));
  CHECK_TRUE(!retried->replayed);
  CHECK_TRUE(retried->side_effect_applied);
  CHECK_EQ(failing_actions, 2);
  CHECK_EQ(retry_ledger.Size(), std::size_t{1});

  // 鉴权失败 / hash 不符 / 过期：都不写台账（不是已执行命令）。
  DeleteCommandLedger reject_ledger(8);
  auto denied = ExecuteDeleteCommand(request, local, false, 1500, reject_ledger, action);
  CHECK_TRUE(denied.has_value());
  CHECK_EQ(static_cast<int>(denied->response.result),
           static_cast<int>(DeleteResult::kAuthError));
  CHECK_EQ(reject_ledger.Size(), std::size_t{0});

  DeleteLocalView mismatch_view;
  mismatch_view.block_found = true;
  mismatch_view.local_hash = MakeDigest(77);
  auto mismatch = ExecuteDeleteCommand(request, mismatch_view, true, 1500, reject_ledger,
                                       action);
  CHECK_TRUE(mismatch.has_value());
  CHECK_EQ(static_cast<int>(mismatch->response.result),
           static_cast<int>(DeleteResult::kHashMismatch));
  CHECK_EQ(reject_ledger.Size(), std::size_t{0});

  DeleteLocalView correct_view;
  correct_view.block_found = true;
  correct_view.local_hash = request.expected_block_sha256;
  auto already = ExecuteDeleteCommand(request, correct_view, true, 1500, reject_ledger,
                                      action);
  CHECK_TRUE(already.has_value());
  CHECK_EQ(static_cast<int>(already->response.result),
           static_cast<int>(DeleteResult::kAlreadyCorrect));
  CHECK_TRUE(!already->side_effect_applied);
  CHECK_EQ(reject_ledger.Size(), std::size_t{1});

  // force_delete=1 时结果为 kDeleted，保留在台账里。
  DeleteCommandLedger force_ledger(8);
  DeleteBlockCommandRequest force = MakeDeleteRequest();
  force.command_id = "cmd-force";
  force.force_delete = 1;
  auto deleted = ExecuteDeleteCommand(force, local, true, 1500, force_ledger, action);
  CHECK_TRUE(deleted.has_value());
  CHECK_EQ(static_cast<int>(deleted->response.result),
           static_cast<int>(DeleteResult::kDeleted));
  CHECK_TRUE(DeleteSucceeded(DeleteResult::kDeleted));
  CHECK_EQ(force_ledger.Size(), std::size_t{1});
}

}  // namespace
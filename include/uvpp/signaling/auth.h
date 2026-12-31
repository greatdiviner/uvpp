// uvpp - signaling: authentication, ticket signing and id allocation.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <uvpp/signaling/protocol.h>

#include <string>

namespace uvpp {
namespace signaling {

/// token -> UserId。实现归业务（JWT、网关签名、票据表）。
///
/// `claimed` 是客户端自称的 ClientId（申领时为空）：实现**必须**校验「token 的
/// user 拥有这个 client_id」，否则拿到别人 token 的人可以接管别人的会话。
class UVPP_API AuthVerifier {
 public:
  virtual ~AuthVerifier() = default;
  virtual Task<Result<UserId>> Verify(std::string_view token, const ClientId* claimed) = 0;
};

/// ClientId 发号器。默认实现是雪花；业务可以换成号段服务（多节点部署时
/// 雪花依赖时钟，号段不依赖）。
class UVPP_API IdGenerator {
 public:
  virtual ~IdGenerator() = default;
  virtual Result<ClientId> Next() = 0;
};

/// 雪花：41 位毫秒 + 10 位节点 + 12 位序列。
///
/// 时钟回拨时**沿用上一毫秒**继续发号（同一毫秒内序列加满就等下一毫秒），
/// 绝不倒退——id 一旦发出去就可能被持久化，倒退等于制造重复主键。
class UVPP_API SnowflakeIds final : public IdGenerator {
 public:
  explicit SnowflakeIds(std::uint16_t node_id);

  Result<ClientId> Next() override;

  std::uint16_t node_id() const noexcept { return node_id_; }

 private:
  std::uint16_t node_id_;
  std::int64_t last_ms_ = -1;
  std::uint32_t sequence_ = 0;
};

/// P2P 票据的声明。服务端签名，双方各自校验，票据一次性。
struct UVPP_API TicketClaims {
  /// 发起方生成的 16 字节，服务端只路由不解释。
  std::string p2p_session_id;
  ClientId issuer;
  ClientId peer;
  std::string file_id;
  std::uint32_t block_id = 0;
  std::int64_t expires_unix = 0;
  std::string extra;
};

class UVPP_API TicketSigner {
 public:
  virtual ~TicketSigner() = default;
  virtual Result<std::string> Sign(const TicketClaims& claims, std::int64_t now_unix) = 0;
  /// `UV_EACCES` = 签名不对 / 过期；`UV_EPROTO` = 票据结构坏了。
  virtual Result<TicketClaims> Verify(std::string_view ticket, std::int64_t now_unix) = 0;
};

#if UVPP_HAS_FILTER_CRYPTO

/// HMAC-SHA256 + base64url 的票据实现，支持一轮密钥轮换（当前 + 上一代）。
///
/// 只在 `UVPP_FILTER_CRYPTO=ON` 时编译：签发票据是密码学操作，没有「凑合能用」
/// 的默认实现——缺它的时候返回 `UV_ENOTSUP`，而不是悄悄用 CRC 签名。
class UVPP_API HmacTicketSigner final : public TicketSigner {
 public:
  static Result<std::shared_ptr<HmacTicketSigner>> Create(std::string_view current_key,
                                                          std::string_view previous_key = {});

  Result<std::string> Sign(const TicketClaims& claims, std::int64_t now_unix) override;
  Result<TicketClaims> Verify(std::string_view ticket, std::int64_t now_unix) override;

 private:
  HmacTicketSigner(std::string current, std::string previous);
  std::string current_;
  std::string previous_;
};

#endif  // UVPP_HAS_FILTER_CRYPTO

}  // namespace signaling
}  // namespace uvpp

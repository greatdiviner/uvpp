// uvpp - store::redis Subscriber: a Connection in RESP2 pub/sub mode (任务书 §12).
//
// SPDX-License-Identifier: MIT
//
// RESP2 push frames are plain arrays (`*3 message foo bar`), not RESP3 `>`
// pushes, so this class reuses the same Reader/Reply as everything else and
// only decodes the first item text. The connection is owned by the Subscriber
// (it never goes through Pool): Subscribe/Unsubscribe/Reattach write commands,
// Next() reads frames. While a connection is in subscriber mode its normal
// Execute/Pipeline paths answer UV_EBUSY so a pooled request and a push can
// never race for the same reply stream.
//
// v1 has no automatic reconnect loop: when Next() returns UV_EOF the caller
// decides whether to dial a replacement and call Reattach().
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/cancel.h>
#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/store/redis/redis_connection.h>

#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <string_view>

namespace uvpp {
namespace store {
namespace redis {

/// 一条订阅帧（任务书 §12.2）。
struct UVPP_API Message {
  enum class Kind { kSubscribe, kUnsubscribe, kMessage, kPong };
  Kind kind = Kind::kMessage;
  std::string channel;
  std::string payload;      ///< 仅 kMessage / kPong 的载荷
  std::int64_t count = 0;   ///< subscribe/unsubscribe 的当前订阅数
};

class UVPP_API Subscriber final : public std::enable_shared_from_this<Subscriber> {
 public:
  /// 独占 |connection|：内部完成 Handshake（已握手则幂等返回）并进入订阅态。
  /// 失败返回握手/订阅态错误码，不接管连接。
  static Task<Result<std::shared_ptr<Subscriber>>> Create(std::shared_ptr<Connection> connection);

  ~Subscriber() = default;
  Subscriber(const Subscriber&) = delete;
  Subscriber& operator=(const Subscriber&) = delete;

  /// 写一条 `SUBSCRIBE channel`（不等待确认帧；确认帧与普通推送一样由 Next() 读出）。
  /// 成功即记入内部订阅表，供 Reattach 重放。
  Task<Result<void>> Subscribe(std::string_view channel, CancelToken token = {});
  /// 写一条 `UNSUBSCRIBE channel`，成功即从订阅表移除。
  Task<Result<void>> Unsubscribe(std::string_view channel, CancelToken token = {});
  /// 写一条 `PING`（订阅态下回复以 kPong 帧从 Next() 读出）。
  Task<Result<void>> Ping(CancelToken token = {});

  /// 取下一条帧。超时/取消按 token 与 command_timeout 返回错误且不破坏连接
  /// （已在 Reader 里的半帧保留，下一次调用继续读完）；断线返回 `UV_EOF`。
  Task<Result<Message>> Next(CancelToken token = {});

  /// 换到新连接并重发内部订阅表里的全部 channel（先 Handshake + 进入订阅态）。
  /// 新连接失败时返回错误且保留旧连接与订阅表不变。
  Task<Result<void>> Reattach(std::shared_ptr<Connection> connection, CancelToken token = {});

  /// 内部订阅表是否包含 |channel|。
  bool IsSubscribed(std::string_view channel) const;
  [[deprecated("use IsSubscribed")]] bool is_subscribed(std::string_view channel) const { return IsSubscribed(channel); }
  std::size_t channel_count() const noexcept { return channels_.size(); }
  Connection* connection() const noexcept { return conn_.get(); }

 private:
  explicit Subscriber(std::shared_ptr<Connection> connection) : conn_(std::move(connection)) {}

  std::shared_ptr<Connection> conn_;
  std::set<std::string, std::less<>> channels_;
};

}  // namespace redis
}  // namespace store
}  // namespace uvpp

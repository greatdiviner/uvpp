// uvpp - signaling: client/session/offline store contracts.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <uvpp/signaling/protocol.h>

#include <chrono>
#include <cstddef>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace uvpp {
namespace signaling {

// ---------------------------------------------------------------------------
// 存储与身份接口（库给契约，实现在业务）
// ---------------------------------------------------------------------------
//
// 全部返回 `Task<Result<T>>`：生产实现是 Redis/MySQL，接口不能假设「马上就有答案」。
// 参考实现是内存版，够跑单机和测试；它们不是线程安全的，按「一个 loop 一个实例」用。

enum class ClientState : std::uint8_t {
  kActive = 0,
  kFrozen = 1,
  kRecycled = 2,
};

struct UVPP_API ClientRecord {
  ClientId id;
  UserId user;
  std::string device_hint;
  ClientState state = ClientState::kActive;
  std::int64_t created_unix = 0;
};

/// 客户端台账：一台设备一个 ClientId（`FindByDevice` 幂等）。
class UVPP_API ClientStore {
 public:
  virtual ~ClientStore() = default;

  virtual Task<Result<ClientRecord>> FindByDevice(const UserId& user, std::string_view device_hint) = 0;
  virtual Task<Result<ClientRecord>> Find(const ClientId& id) = 0;
  virtual Task<Result<void>> Insert(const ClientRecord& record) = 0;
  /// active / frozen / recycled。`recycled` 之后 `Find` 仍然能看到记录（审计），
  /// 但握手会拒绝它。
  virtual Task<Result<void>> SetState(const ClientId& id, ClientState state) = 0;
};

class UVPP_API MemoryClientStore final : public ClientStore {
 public:
  Task<Result<ClientRecord>> FindByDevice(const UserId& user, std::string_view device_hint) override;
  Task<Result<ClientRecord>> Find(const ClientId& id) override;
  Task<Result<void>> Insert(const ClientRecord& record) override;
  Task<Result<void>> SetState(const ClientId& id, ClientState state) override;

  std::size_t size() const noexcept { return records_.size(); }

 private:
  std::map<ClientId, ClientRecord> records_;
};

/// 一条路由记录：`ClientId` 现在挂在哪台节点、哪个会话上。
struct UVPP_API SessionRecord {
  SessionId session;
  ClientId client;
  std::string node;
  std::chrono::milliseconds ttl{0};
};

/// 路由表。TTL 由心跳续（`Touch`），过期即「不在线」——不能靠 Remove，
/// 因为节点可能直接崩掉，没人替你 Remove。
class UVPP_API RoutingStore {
 public:
  virtual ~RoutingStore() = default;

  virtual Task<Result<void>> Upsert(const SessionRecord& record) = 0;
  virtual Task<Result<SessionRecord>> Lookup(const ClientId& id) = 0;
  virtual Task<Result<void>> Touch(const ClientId& id, std::chrono::milliseconds ttl) = 0;
  virtual Task<Result<void>> Remove(const SessionId& session) = 0;
};

/// 共享离线队列（`sig:offline:{client}` LIST）：节点没挂这个客户端时，可靠帧落到这里，
/// 客户端在任一节点重新登录后按 seq 有界重放，再交给会话层原有的 dedupe 去重。
///
/// 它**不是**按节点私有的内存队列的替代：节点自己的离线队列仍然管"本节点会话断线重连"，
/// 只有跨节点/全局离线才走这里。上限 200 条、TTL 15 分钟由实现守住。
class UVPP_API OfflineStore {
 public:
  virtual ~OfflineStore() = default;
  virtual Task<Result<void>> Push(const ClientId& client, const Envelope& frame) = 0;
  virtual Task<Result<std::vector<Envelope>>> Replay(const ClientId& client,
                                                     std::size_t limit) = 0;
  virtual Task<Result<void>> Clear(const ClientId& client) = 0;
};

inline constexpr std::size_t kSharedOfflineLimit = 200;

class UVPP_API MemoryRoutingStore final : public RoutingStore {
 public:
  Task<Result<void>> Upsert(const SessionRecord& record) override;
  Task<Result<SessionRecord>> Lookup(const ClientId& id) override;
  Task<Result<void>> Touch(const ClientId& id, std::chrono::milliseconds ttl) override;
  Task<Result<void>> Remove(const SessionId& session) override;

  std::size_t size() const noexcept { return records_.size(); }

 private:
  struct Entry {
    SessionRecord record;
    std::chrono::steady_clock::time_point expires;
  };
  void Expire();
  std::map<ClientId, Entry> records_;
};

}  // namespace signaling
}  // namespace uvpp

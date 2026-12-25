// uvpp - signaling::PolicyService（实现）。
//
// `policy` 的体是 TLV：迁移用的 `reconnect_to`（tag 0x0A）与这里定义的放行/配额/
// 阻断字段共处一个 map，所以老客户端读到不认识的 tag 也不会坏——`tlv::` 的未知字段
// 原样保留，`ParsePolicy` 只挑自己认识的。

#include <utility>

#include <uvpp/core/clock.h>
#include <uvpp/core/error.h>
#include <uvpp/signaling/signaling_policy.h>
#include <uvpp/core/tlv.h>

namespace uvpp {
namespace signaling {

namespace {

constexpr std::uint32_t kRelayTag = tags::kTurn;  // 中继地址与 TURN 是同一个字段：都是"host:port"

}  // namespace

// ---------------------------------------------------------------------------
// PolicyDocument 编解码
// ---------------------------------------------------------------------------

Result<PolicyDocument> ParsePolicy(std::string_view body) {
  // 阻断名单与中继列表都是 repeated，必须放行重复 tag。
  auto map = tlv::Map::Parse(body, tlv::Limits{}, /*allow_repeated=*/true);
  if (!map) {
    return Error(map.error());
  }
  PolicyDocument policy;
  auto allow = map->GetUint(tags::kAllowP2p);
  if (!allow && !IsError(allow, UV_ENOENT)) {
    return Error(allow.error());
  }
  if (allow) {
    policy.allow_p2p = *allow != 0;
  }
  auto per_minute = map->GetUint(tags::kMaxP2pPerMin);
  if (!per_minute && !IsError(per_minute, UV_ENOENT)) {
    return Error(per_minute.error());
  }
  if (per_minute) {
    policy.max_p2p_per_minute = static_cast<std::uint32_t>(*per_minute);
  }
  auto flags = map->GetUint(tags::kPolicyFlags);
  if (!flags && !IsError(flags, UV_ENOENT)) {
    return Error(flags.error());
  }
  if (flags) {
    policy.flags = static_cast<std::uint32_t>(*flags);
  }
  for (const tlv::Field& field : map->fields()) {
    if (field.tag == kRelayTag) {
      Endpoint endpoint = Endpoint::FromString(std::string(field.value).c_str());
      if (endpoint.valid()) {
        policy.relay.push_back(endpoint);
      }
    } else if (field.tag == tags::kBlockedClient) {
      if (field.value.size() != 8) {
        return Error(UV_EPROTO);
      }
      ClientId blocked;
      std::copy(field.value.begin(), field.value.end(), blocked.bytes.begin());
      policy.blocked.push_back(blocked);
    } else if (field.tag == tags::kPolicy) {
      policy.reconnect_to = std::string(field.value);
    }
  }
  return policy;
}

Result<std::string> PackPolicy(const PolicyDocument& policy) {
  std::string body;
  tlv::Writer writer(&body);
  writer.WriteUint(tags::kAllowP2p, policy.allow_p2p ? 1 : 0);
  if (policy.max_p2p_per_minute != 0) {
    writer.WriteUint(tags::kMaxP2pPerMin, policy.max_p2p_per_minute);
  }
  if (policy.flags != 0) {
    writer.WriteUint(tags::kPolicyFlags, policy.flags);
  }
  for (const Endpoint& relay : policy.relay) {
    if (relay.valid()) {
      writer.WriteString(kRelayTag, relay.ToString());
    }
  }
  for (const ClientId& blocked : policy.blocked) {
    if (!blocked.valid()) {
      continue;
    }
    writer.WriteBytes(tags::kBlockedClient,
                      std::string_view(reinterpret_cast<const char*>(blocked.bytes.data()), 8));
  }
  if (!policy.reconnect_to.empty()) {
    writer.WriteString(tags::kPolicy, policy.reconnect_to);
  }
  if (!writer.ok()) {
    return Error(writer.error());
  }
  return body;
}

// ---------------------------------------------------------------------------
// MemoryPolicyStore
// ---------------------------------------------------------------------------

Task<Result<PolicyDocument>> MemoryPolicyStore::Get(const ClientId& client) {
  auto it = documents_.find(client);
  if (it == documents_.end()) {
    co_return PolicyDocument{};  // 没有记录 = 默认策略
  }
  auto parsed = ParsePolicy(it->second);
  if (!parsed) {
    // 存进去的一定是 `PackPolicy` 的输出，解析不回来只可能是有人手改了内存。
    co_return Error(parsed.error());
  }
  co_return *parsed;
}

Task<Result<void>> MemoryPolicyStore::Set(const ClientId& client, const PolicyDocument& policy) {
  if (!client.valid()) {
    co_return Error(UV_EINVAL);
  }
  auto bytes = PackPolicy(policy);
  if (!bytes) {
    co_return Error(bytes.error());
  }
  documents_[client] = std::move(*bytes);
  co_return Result<void>{};
}

Task<Result<bool>> MemoryPolicyStore::Block(const ClientId& client, std::int64_t until_unix) {
  if (!client.valid()) {
    co_return Error(UV_EINVAL);
  }
  const bool changed = blocked_.find(client) == blocked_.end();
  blocked_[client] = until_unix;
  co_return changed;
}

Task<Result<bool>> MemoryPolicyStore::Unblock(const ClientId& client) {
  auto it = blocked_.find(client);
  if (it == blocked_.end()) {
    co_return false;
  }
  blocked_.erase(it);
  co_return true;
}

Task<Result<bool>> MemoryPolicyStore::IsBlocked(const ClientId& client, std::int64_t now_unix) {
  auto it = blocked_.find(client);
  if (it == blocked_.end()) {
    co_return false;
  }
  // `0` = 永久；其余按时间比较。过期的记录**不删**也行，但删掉能让 `blocked_count()`
  // 反映真实状态，且顺手省内存。
  if (it->second == 0 || it->second > now_unix) {
    co_return true;
  }
  blocked_.erase(it);
  co_return false;
}

// ---------------------------------------------------------------------------
// PolicyService
// ---------------------------------------------------------------------------

PolicyService::PolicyService(std::shared_ptr<PolicyStore> store, PolicyOptions options)
    : store_(std::move(store)), options_(options) {}

PolicyService::~PolicyService() = default;

Result<std::shared_ptr<PolicyService>> PolicyService::Create(std::shared_ptr<PolicyStore> store,
                                                             PolicyOptions options) {
  if (!store) {
    return Error(UV_EINVAL);
  }
  return std::shared_ptr<PolicyService>(new PolicyService(std::move(store), options));
}

void PolicyService::AttachServer(std::shared_ptr<Server> server) {
  server_ = std::move(server);
}

void PolicyService::AttachRouter(std::shared_ptr<Router> router) {
  router_ = std::move(router);
}

Result<Message> PolicyService::MakePolicyMessage(const PolicyDocument& policy) {
  auto body = PackPolicy(policy);
  if (!body) {
    return Error(body.error());
  }
  Unknown message;
  message.type = MessageType::kPolicy;
  message.body = std::move(*body);
  return Message{std::move(message)};
}

Task<Result<ServiceReply>> PolicyService::Handle(std::shared_ptr<Session> session,
                                                const Envelope& request) {
  if (request.type != MessageType::kPolicy) {
    co_return ServiceReply::Ignored();
  }
  // `kResponse` 置位 = 这是别人推下来的策略（例如迁移前那条），不是请求。
  if ((request.flags & flags::kResponse) != 0) {
    co_return ServiceReply::Ignored();
  }
  const ClientId client = session ? session->client_id() : ClientId{};
  if (!client.valid()) {
    co_return ServiceReply::Ignored();
  }
  auto policy = co_await store_->Get(client);
  if (!policy) {
    co_return Error(policy.error());
  }
  if (options_.tell_client_it_is_blocked) {
    // "我自己被封了"必须让本人知道：三个字段，`allow_p2p=false` + 阻断名单里放自己。
    auto blocked = co_await store_->IsBlocked(client, UnixSeconds());
    if (!blocked) {
      co_return Error(blocked.error());
    }
    if (*blocked) {
      policy->allow_p2p = false;
      policy->max_p2p_per_minute = 0;
    }
  }
  ++stats_.served;
  auto message = MakePolicyMessage(*policy);
  if (!message) {
    co_return Error(message.error());
  }
  co_return ServiceReply::Of(std::move(*message));
}

Task<Result<Server::Delivery>> PolicyService::Push(const ClientId& client) {
  auto server = server_.lock();
  auto router = router_.lock();
  if (!server && !router) {
    co_return Error(UV_ENOTCONN);
  }
  auto policy = co_await store_->Get(client);
  if (!policy) {
    co_return Error(policy.error());
  }
  if (options_.tell_client_it_is_blocked) {
    auto blocked = co_await store_->IsBlocked(client, UnixSeconds());
    if (!blocked) {
      co_return Error(blocked.error());
    }
    if (*blocked) {
      policy->allow_p2p = false;
      policy->max_p2p_per_minute = 0;
    }
  }
  auto message = MakePolicyMessage(*policy);
  if (!message) {
    co_return Error(message.error());
  }
  // 有路由器就走路由器：被推的人可能在另一个节点上。
  Result<Server::Delivery> placed = Server::Delivery::kNotOnline;
  if (router) {
    Envelope frame = MakeEnvelope(*message);
    frame.flags = static_cast<std::uint8_t>(flags::kControl | flags::kReliable);
    placed = co_await router->Route(client, std::move(frame));
  } else {
    placed = co_await server->Deliver(client, *message, flags::kControl | flags::kReliable);
  }
  if (!placed) {
    ++stats_.dropped;
    co_return placed;
  }
  if (*placed == Server::Delivery::kNotOnline) {
    ++stats_.dropped;
  } else {
    ++stats_.pushed;
  }
  co_return *placed;
}

Task<Result<bool>> PolicyService::Block(const ClientId& client, std::int64_t until_unix) {
  auto changed = co_await store_->Block(client, until_unix);
  if (!changed) {
    co_return changed;
  }
  ++stats_.blocks;
  // 推给本人（尽力而为）：说不动他，至少让他知道别再来试。
  (void)co_await Push(client);
  co_return *changed;
}

Task<Result<bool>> PolicyService::Unblock(const ClientId& client) {
  auto changed = co_await store_->Unblock(client);
  if (!changed) {
    co_return changed;
  }
  ++stats_.unblocks;
  (void)co_await Push(client);
  co_return *changed;
}

}  // namespace signaling
}  // namespace uvpp

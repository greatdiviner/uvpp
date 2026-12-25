// uvpp - signaling::Router（跨节点投递）的实现。
//
// 设计与边界见 include/uvpp/signaling/signaling_router.h 与 docs/DESIGN.md §17.43。
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/signaling_router.h>

#include <uvpp/transport/endpoint.h>
#include <uvpp/core/task.h>

#include <cstring>
#include <optional>
#include <utility>

namespace uvpp {
namespace signaling {

// ---------------------------------------------------------------------------
// neg_id 的归属编码
// ---------------------------------------------------------------------------

std::string MakeNegId(std::string_view owner, std::string_view token) {
  if (owner.empty() || token.empty()) {
    return {};
  }
  // 归属必须是单段：`/` 是分隔符，出现在 owner 里会让解析变成猜谜。
  if (owner.find('/') != std::string_view::npos) {
    return {};
  }
  std::string out;
  out.reserve(owner.size() + 1 + token.size());
  out.append(owner);
  out.push_back('/');
  out.append(token);
  return out;
}

std::string_view NegIdOwner(std::string_view neg_id) noexcept {
  const auto slash = neg_id.find('/');
  if (slash == std::string_view::npos) {
    // 老格式（v3.34 及以前：16 hex，没有归属）。它只可能属于持有挂起项的那个节点。
    return {};
  }
  return neg_id.substr(0, slash);
}

bool NegIdOwnedBy(std::string_view neg_id, std::string_view owner) noexcept {
  if (owner.empty()) {
    return false;
  }
  const std::string_view parsed = NegIdOwner(neg_id);
  // 精确相等，不做"包含"匹配：`node-a` 与 `node-ab` 必须分得开，
  // 否则一个节点的应答会被另一个节点认领，然后静默丢掉。
  return !parsed.empty() && parsed == owner;
}

// ---------------------------------------------------------------------------
// PeerLink
// ---------------------------------------------------------------------------

LinkQuality PeerLink::quality() const {
  LinkQuality quality;
  quality.node = std::string(node());
  return quality;
}

ClientPeerLink::ClientPeerLink(std::shared_ptr<Client> client, std::string node)
    : client_(std::move(client)), node_(std::move(node)) {}

Result<std::shared_ptr<ClientPeerLink>> ClientPeerLink::Create(std::shared_ptr<Client> client,
                                                              std::string node) {
  if (!client) {
    return Error(UV_EINVAL);
  }
  if (node.empty()) {
    // 还没握手时对端节点名是空的。宁可在构造期失败，也不要登记一条 key 为空的链路：
    // 那条链路永远不会被 `Route` 命中，症状是"转发全都 unroutable"，很难联想到构造顺序。
    node = client->node();
  }
  if (node.empty()) {
    return Error(UV_EINVAL);
  }
  return std::shared_ptr<ClientPeerLink>(new ClientPeerLink(std::move(client), std::move(node)));
}

std::string_view ClientPeerLink::node() const { return node_; }

bool ClientPeerLink::connected() const { return client_ && client_->connected(); }

Task<Result<void>> ClientPeerLink::Send(const Envelope& frame) {
  if (!client_) {
    co_return Error(UV_EINVAL);
  }
  co_return client_->SendFrame(frame);
}

std::size_t ClientPeerLink::max_frame_bytes() const {
  return client_ ? client_->max_message_bytes() : 0;
}

LinkQuality ClientPeerLink::quality() const {
  LinkQuality quality;
  quality.node = node_;
  if (client_) {
    const ClientStats stats = client_->stats();
    quality.rtt_us = stats.rtt_us;
    quality.jitter_us = stats.jitter_us;
  }
  return quality;
}

// ---------------------------------------------------------------------------
// LocalRouter
// ---------------------------------------------------------------------------

namespace {

/// 处理一条 `forward`。`stats` 为空 = 单机（不记账）。
Task<Result<ServiceReply>> HandleForward(LocalRouter& local, const Envelope& request,
                                         RouterStats* stats) {
  if (request.type != MessageType::kForward) {
    co_return ServiceReply::Ignored();
  }
  auto parsed = ParseMessage(request);
  if (!parsed) {
    if (stats != nullptr) {
      ++stats->malformed;
    }
    co_return Error(parsed.error());
  }
  auto* forward = std::get_if<Forward>(&*parsed);
  if (forward == nullptr) {
    if (stats != nullptr) {
      ++stats->malformed;
    }
    co_return Error(UV_EPROTO);
  }
  if (forward->target.valid()) {
    (void)co_await local.Route(forward->target, std::move(forward->inner));
  } else {
    if (stats != nullptr) {
      ++stats->node_frames;
    }
    (void)co_await local.DispatchNodeFrame(forward->origin, forward->inner);
  }
  // 转发是单向的：没有"被转发的帧"的应答这一说。`Deferred()` 而不是 `Ignored()`，
  // 否则核心会给兄弟节点补一条 `error{kUnsupported}`——它会把它当成链路异常。
  co_return ServiceReply::Deferred();
}

}  // namespace

LocalRouter::LocalRouter(std::shared_ptr<Server> server)
    : server_(server), node_(server->node()) {}

LocalRouter::~LocalRouter() = default;

Result<std::shared_ptr<LocalRouter>> LocalRouter::Create(std::shared_ptr<Server> server) {
  if (!server) {
    return Error(UV_EINVAL);
  }
  return std::shared_ptr<LocalRouter>(new LocalRouter(std::move(server)));
}

std::string_view LocalRouter::node() const { return node_; }

Task<Result<Server::Delivery>> LocalRouter::Route(const ClientId& target, Envelope frame) {
  auto server = server_.lock();
  if (!server) {
    // Server 已经不在了（装配错误：路由器挂在别人的链上，或 Server 先于路由器销毁）。
    // 对调用方来说这与"这个人不在线"同形：投不出去，别把可靠帧塞进一个不存在的地方。
    co_return Server::Delivery::kNotOnline;
  }
  co_return co_await server->DeliverFrame(target, std::move(frame));
}

Task<Result<Server::Delivery>> LocalRouter::RouteToNode(std::string_view node, Envelope frame) {
  auto server = server_.lock();
  if (!server) {
    co_return Error(UV_EINVAL);
  }
  // 单机：只有"我自己"是可达的节点。别的名字不是"暂时不在线"，是"这个部署里没有它"，
  // 所以是 `UV_ENOENT` 而不是 `kNotOnline`——这两种失败要被区分开。
  if (!node.empty() && node != node_) {
    co_return Error(UV_ENOENT);
  }
  auto claimed = co_await DispatchNodeFrame(node_, frame);
  if (!claimed) {
    co_return Error(claimed.error());
  }
  co_return *claimed ? Server::Delivery::kSent : Server::Delivery::kNotOnline;
}

Task<Result<ServiceReply>> LocalRouter::Handle(std::shared_ptr<Session> session,
                                               const Envelope& request) {
  (void)session;
  co_return co_await HandleForward(*this, request, nullptr);
}

void LocalRouter::AddNodeHandler(std::shared_ptr<NodeFrameHandler> handler) {
  if (handler) {
    handlers_.push_back(std::move(handler));
  }
}

Task<Result<bool>> LocalRouter::DispatchNodeFrame(std::string_view from_node,
                                                  const Envelope& frame) {
  for (const auto& handler : handlers_) {
    auto claimed = co_await handler->HandleNodeFrame(from_node, frame);
    if (!claimed) {
      co_return Error(claimed.error());
    }
    if (*claimed) {
      co_return true;
    }
  }
  co_return false;
}

// ---------------------------------------------------------------------------
// ClusterRouter
// ---------------------------------------------------------------------------

ClusterRouter::ClusterRouter(ClusterOptions options, std::shared_ptr<LocalRouter> local)
    : options_(std::move(options)), local_(std::move(local)) {}

ClusterRouter::~ClusterRouter() = default;

Result<std::shared_ptr<ClusterRouter>> ClusterRouter::Create(ClusterOptions options,
                                                            std::shared_ptr<Server> local) {
  if (!local) {
    return Error(UV_EINVAL);
  }
  if (options.node.empty()) {
    options.node = local->node();
  } else if (options.node != local->node()) {
    // 名字对不上等于把归属判断做反：我们会用 A 的名字去认领 B 的挂起项。
    return Error(UV_EINVAL);
  }
  if (options.node.empty()) {
    return Error(UV_EINVAL);
  }
  auto router = LocalRouter::Create(local);
  if (!router) {
    return Error(router.error());
  }
  return std::shared_ptr<ClusterRouter>(new ClusterRouter(std::move(options), *router));
}

void ClusterRouter::AttachPeer(std::shared_ptr<PeerLink> link) {
  if (!link || link->node().empty()) {
    return;
  }
  // 重复登记以新链路为准：重连时新 `Client` 换掉旧的，两条链路同时存在会让
  // "谁在发"变得不确定，而那种不确定性只在链路抖动时出现。
  PeerState state;
  state.link = std::move(link);
  peers_[std::string(state.link->node())] = std::move(state);
}

void ClusterRouter::DetachPeer(std::string_view node) { peers_.erase(std::string(node)); }

std::size_t ClusterRouter::peer_count() const { return peers_.size(); }

std::string_view ClusterRouter::node() const { return options_.node; }

std::shared_ptr<PeerLink> ClusterRouter::Peer(std::string_view node) const {
  auto it = peers_.find(node);
  return it == peers_.end() ? nullptr : it->second.link;
}

Task<Result<Server::Delivery>> ClusterRouter::SendToPeer(std::string_view node, Envelope frame,
                                                         std::optional<ClientId> target) {
  auto peer = Peer(node);
  if (!peer || !peer->connected()) {
    // 台账说他在对端，但对端链路不在：这条投递就是投不出去。
    // 不落本节点离线队列——那条队列只对挂在本节点的客户端有意义。
    ++stats_.unroutable;
    co_return Server::Delivery::kNotOnline;
  }

  Forward forward;
  if (target) {
    forward.target = *target;
  }
  forward.origin = options_.node;
  forward.inner = std::move(frame);
  Envelope outer = MakeEnvelope(Message{std::move(forward)});
  // 转发本身**不可靠**：可靠性在内层帧自己的标志位里。见头文件的边界第 3 条。
  outer.flags = 0;

  std::string encoded;
  EncodeFrame(outer, &encoded);
  if (encoded.size() > peer->max_frame_bytes()) {
    // 包一层就超了链路单帧上限。提前拒绝比"发出去被对端当超限帧断开"好——
    // 后者会把一个头字段问题变成一条链路断开。
    ++stats_.oversize;
    co_return Error(UV_EMSGSIZE);
  }

  const std::string key(node);
  auto sent = co_await peer->Send(outer);
  // 协程挂起期间 `peers_` 可能被改写（重连、摘链路），所以重新查一次而不是留迭代器。
  auto it = peers_.find(key);
  if (!sent) {
    if (it != peers_.end()) {
      ++it->second.failed;
    }
    ++stats_.unroutable;
    co_return Error(sent.error());
  }
  if (it != peers_.end()) {
    ++it->second.sent;
  }
  ++stats_.remote;
  co_return Server::Delivery::kSent;
}

Task<Result<Server::Delivery>> ClusterRouter::Route(const ClientId& target, Envelope frame) {
  if (options_.routing) {
    auto record = co_await options_.routing->Lookup(target);
    if (!record && !IsError(record, UV_ENOENT)) {
      co_return Error(record.error());
    }
    if (record && !record->node.empty() && record->node != options_.node) {
      co_return co_await SendToPeer(record->node, std::move(frame), target);
    }
    // 台账说"在本节点"（或压根没有记录）→ 落到本节点：可能刚好有一条台账还没更新的
    // 新会话，也可能它确实离线了（那时进离线队列是对的）。
  }
  ++stats_.local;
  co_return co_await local_->Route(target, std::move(frame));
}

Task<Result<Server::Delivery>> ClusterRouter::RouteToNode(std::string_view node, Envelope frame) {
  if (node.empty() || node == options_.node) {
    co_return co_await local_->RouteToNode(options_.node, std::move(frame));
  }
  co_return co_await SendToPeer(node, std::move(frame), std::nullopt);
}

Task<Result<ServiceReply>> ClusterRouter::Handle(std::shared_ptr<Session> session,
                                                 const Envelope& request) {
  (void)session;
  if (request.type != MessageType::kForward) {
    co_return ServiceReply::Ignored();
  }
  ++stats_.inbound;
  co_return co_await HandleForward(*local_, request, &stats_);
}

void ClusterRouter::AddNodeHandler(std::shared_ptr<NodeFrameHandler> handler) {
  local_->AddNodeHandler(std::move(handler));
}

std::vector<LinkQuality> ClusterRouter::links() const {
  std::vector<LinkQuality> out;
  out.reserve(peers_.size());
  for (const auto& [name, state] : peers_) {
    LinkQuality quality = state.link ? state.link->quality() : LinkQuality{};
    quality.node = options_.node;
    quality.peer = name;
    quality.frames = state.sent;
    quality.failures = state.failed;
    const std::uint64_t total = state.sent + state.failed;
    quality.loss_ppm =
        total == 0 ? 0 : static_cast<std::uint32_t>((state.failed * 1'000'000ull) / total);
    out.push_back(std::move(quality));
  }
  return out;
}

}  // namespace signaling
}  // namespace uvpp

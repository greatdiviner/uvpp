// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/p2p/turn.h>

#include <uvpp/core/cancel.h>
#include <uvpp/core/coro_io.h>
#include <uvpp/core/error.h>
#include <uvpp/core/go.h>
#include <uvpp/core/task.h>
#include <uvpp/transport/udp.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <map>
#include <utility>

namespace uvpp {
namespace turn {
namespace {

/// 事务 id：单调计数 + 墙钟纳秒。要求唯一，不要求保密。
stun::TransactionId NewTransaction() {
  static std::atomic<std::uint32_t> counter{0};
  stun::TransactionId id{};
  const std::uint64_t stamp =
      static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
  std::memcpy(id.data(), &stamp, sizeof(stamp));
  const std::uint32_t seq = ++counter;
  std::memcpy(id.data() + sizeof(stamp), &seq, sizeof(seq));
  return id;
}

stun::Message NewMessage(Method method, Class cls) {
  return stun::Message{static_cast<stun::MessageType>(TypeOf(method, cls)), NewTransaction()};
}

std::string U32(std::uint32_t value) {
  std::string bytes(4, '\0');
  bytes[0] = static_cast<char>((value >> 24) & 0xFF);
  bytes[1] = static_cast<char>((value >> 16) & 0xFF);
  bytes[2] = static_cast<char>((value >> 8) & 0xFF);
  bytes[3] = static_cast<char>(value & 0xFF);
  return bytes;
}

std::uint32_t ReadU32(std::string_view bytes) {
  return (static_cast<std::uint32_t>(static_cast<std::uint8_t>(bytes[0])) << 24) |
         (static_cast<std::uint32_t>(static_cast<std::uint8_t>(bytes[1])) << 16) |
         (static_cast<std::uint32_t>(static_cast<std::uint8_t>(bytes[2])) << 8) |
         static_cast<std::uint32_t>(static_cast<std::uint8_t>(bytes[3]));
}

std::string TransportUdp() {
  // REQUESTED-TRANSPORT：协议号(17=UDP) + 3 字节保留。
  return std::string{17, '\0', '\0', '\0'};
}

std::string ChannelNumberValue(std::uint16_t channel) {
  std::string value(4, '\0');
  value[0] = static_cast<char>((channel >> 8) & 0xFF);
  value[1] = static_cast<char>(channel & 0xFF);
  return value;
}

/// ERROR-CODE 的数值：`[0]=0 [1]=0 [2]=class(3 位) [3]=number`。
std::optional<int> ErrorCodeOf(const stun::Message& message) {
  const std::optional<std::string_view> raw = message.raw(stun::Attribute::kErrorCode);
  if (!raw || raw->size() < 4) {
    return std::nullopt;
  }
  const int klass = static_cast<std::uint8_t>((*raw)[2]) & 0x07;
  const int number = static_cast<std::uint8_t>((*raw)[3]);
  return klass * 100 + number;
}

/// TURN 的 4xx/5xx → uv 错误码。分不清的都归到 `UV_EACCES`（认证/授权类），
/// 只有明确"容量不够"的才报 `UV_ENOSPC`，别让调用方去猜。
int MapTurnError(int code) noexcept {
  if (code == 486 || code == 508) {
    return UV_ENOSPC;  // allocation quota / insufficient capacity
  }
  if (code >= 500) {
    return UV_EIO;
  }
  return UV_EACCES;
}

}  // namespace

std::uint16_t TypeOf(Method method, Class cls) noexcept {
  // TURN 的方法号只占低 4 位（Allocate 0x003 … ChannelBind 0x009）；
  // 类位 C0/C1 分别落在 bit4 和 bit8，绝不能混进方法号里。
  const std::uint16_t base = static_cast<std::uint16_t>(method) & 0x000FU;
  switch (cls) {
    case Class::kRequest:
      return base;
    case Class::kIndication:
      return static_cast<std::uint16_t>(base | 0x0010U);
    case Class::kSuccess:
      return static_cast<std::uint16_t>(base | 0x0100U);
    case Class::kError:
      return static_cast<std::uint16_t>(base | 0x0110U);
  }
  return base;
}

Method MethodOf(std::uint16_t type) noexcept {
  return static_cast<Method>(type & 0x000FU);
}

Class ClassOf(std::uint16_t type) noexcept {
  const std::uint16_t c1 = static_cast<std::uint16_t>((type >> 8) & 0x01U);
  const std::uint16_t c0 = static_cast<std::uint16_t>((type >> 4) & 0x01U);
  return static_cast<Class>(c1 * 2 + c0);
}

bool IsChannelNumber(std::uint16_t channel) noexcept {
  return channel >= kMinChannel && channel <= kMaxChannel;
}

std::string EncodeChannelData(std::uint16_t channel, std::string_view payload) {
  std::string out;
  out.reserve(kChannelDataHeaderSize + payload.size());
  out.push_back(static_cast<char>((channel >> 8) & 0xFF));
  out.push_back(static_cast<char>(channel & 0xFF));
  out.push_back(static_cast<char>((payload.size() >> 8) & 0xFF));
  out.push_back(static_cast<char>(payload.size() & 0xFF));
  out.append(payload.data(), payload.size());
  return out;
}

Result<ChannelData> ParseChannelData(std::string_view datagram) {
  if (datagram.size() < kChannelDataHeaderSize) {
    return Error(UV_EPROTO);
  }
  const std::uint16_t channel = static_cast<std::uint16_t>(
      (static_cast<std::uint8_t>(datagram[0]) << 8) | static_cast<std::uint8_t>(datagram[1]));
  if (!IsChannelNumber(channel)) {
    return Error(UV_EPROTO);
  }
  const std::size_t length = (static_cast<std::uint8_t>(datagram[2]) << 8) |
                             static_cast<std::uint8_t>(datagram[3]);
  if (kChannelDataHeaderSize + length > datagram.size()) {
    return Error(UV_EPROTO);
  }
  ChannelData out;
  out.channel = channel;
  out.payload = datagram.substr(kChannelDataHeaderSize, length);
  return out;
}

// ---------------------------------------------------------------------------
// Client
// ---------------------------------------------------------------------------

struct Client::Impl : std::enable_shared_from_this<Impl> {
  Loop* loop = nullptr;
  Endpoint server;
  Options options;
  std::shared_ptr<stun::Client> probe;
  std::optional<Allocation> allocation;
  std::vector<std::pair<Endpoint, std::uint16_t>> channels;
  Stats stats;

  /// 数据面收件箱：ChannelData 与 Data indication 解出来的应用数据。
  std::shared_ptr<Channel<stun::RawDatagram>> inbox;
  /// 等应答的控制面事务。泵按事务 id 投递，`Request` 自己负责登记/摘除。
  std::map<stun::TransactionId, std::shared_ptr<Channel<stun::Message>>> waiting;

  /// "泵"：唯一往 socket 上读原始报文的协程。有人等报文（控制面请求或数据面
  /// `Receive`）时它才活着——没人等就不必占着 socket 读，也不会在客户端销毁后
  /// 还留一个谁也不管的协程。`waiters` 只在 loop 线程上增减。
  int waiters = 0;
  bool pumping = false;
  CancelSource pump_source;

  void EnsurePump() {
    ++waiters;
    if (pumping) {
      return;
    }
    pumping = true;
    pump_source = CancelSource(loop);
    UVPP_GO(loop, Pump(shared_from_this(), pump_source.Token()));
  }

  /// 最后一个等待者走了以后**不要立刻停泵**：连续的 `Receive`（中继读协程就是
  /// 这样用的）否则每个报文都要重启一次协程。把停泵推到本 tick 末尾，这期间
  /// 又有人来等就继续用同一个泵。
  void DropPump() {
    if (--waiters > 0) {
      return;
    }
    std::shared_ptr<Impl> self = shared_from_this();
    (void)loop->Post([self]() {
      if (self->waiters == 0 && self->pumping) {
        self->pumping = false;
        self->pump_source.Cancel();
      }
    });
  }

  static Task<void> Pump(std::shared_ptr<Impl> impl, CancelToken token);

  /// 一条入站报文按形状分派：控制面响应 → 对应事务；通道数据 / 数据指示 → 数据面。
  /// 这就是"一边挂 Receive 一边发 Control 请求"不会互相抢包的原因。
  void Dispatch(const stun::RawDatagram& datagram) {
    const std::string_view bytes = datagram.payload;
    if (bytes.size() >= kChannelDataHeaderSize) {
      const std::uint16_t first = static_cast<std::uint16_t>(
          (static_cast<std::uint8_t>(bytes[0]) << 8) | static_cast<std::uint8_t>(bytes[1]));
      if (IsChannelNumber(first)) {
        Result<ChannelData> parsed = ParseChannelData(bytes);
        if (parsed) {
          stun::RawDatagram out;
          out.from = PeerFor(parsed->channel);
          out.payload.assign(parsed->payload.data(), parsed->payload.size());
          if (inbox) {
            (void)inbox->TrySend(std::move(out));
          }
          return;
        }
      }
    }
    Result<stun::Message> message = stun::Message::Decode(bytes);
    if (!message) {
      return;  // 不是 STUN，也不是通道数据：扔掉
    }
    const std::uint16_t type = static_cast<std::uint16_t>(message->type());
    const Class cls = ClassOf(type);
    if (cls == Class::kSuccess || cls == Class::kError) {
      // 先取一份 `shared_ptr` 再投递：`TrySend` 会就地唤醒等它的协程，那个协程
      // 返回时会把本事务从 `waiting` 里摘掉——直接拿 map 里的对象投递等于在它
      // 自己的成员函数里把它析构掉（use-after-free）。
      std::shared_ptr<Channel<stun::Message>> target;
      const auto entry = waiting.find(message->transaction());
      if (entry != waiting.end()) {
        target = entry->second;
      }
      if (target) {
        (void)target->TrySend(std::move(*message));
      }
      return;  // 迟到的响应：没有事务在等它
    }
    if (cls != Class::kIndication || MethodOf(type) != Method::kData) {
      return;
    }
    Result<Endpoint> peer = message->xor_address(stun::Attribute::kXorPeerAddress);
    const std::optional<std::string_view> data = message->raw(stun::Attribute::kData);
    if (!peer || !data) {
      return;
    }
    stun::RawDatagram out;
    out.from = *peer;
    out.payload.assign(data->data(), data->size());
    if (inbox) {
      (void)inbox->TrySend(std::move(out));
    }
  }

  Result<std::string> Secret() const {
    if (options.username.empty()) {
      return Error(UV_EACCES);
    }
    return stun::LongTermSecret(options.username, options.realm, options.password);
  }

  /// 把 USERNAME / REALM / NONCE 与 MESSAGE-INTEGRITY 挂上（重复调用不会叠加）。
  Result<void> Sign(stun::Message& request) const {
    Result<std::string> secret = Secret();
    if (!secret) {
      return Error(secret.error());
    }
    request.Remove(stun::Attribute::kUsername);
    request.Remove(stun::Attribute::kRealm);
    request.Remove(stun::Attribute::kNonce);
    request.Remove(stun::Attribute::kMessageIntegrity);
    request.Remove(stun::Attribute::kMessageIntegritySha256);
    request.SetRawAttribute(static_cast<std::uint16_t>(stun::Attribute::kUsername),
                            options.username);
    request.SetRawAttribute(static_cast<std::uint16_t>(stun::Attribute::kRealm), options.realm);
    request.SetRawAttribute(static_cast<std::uint16_t>(stun::Attribute::kNonce), options.nonce);
    return request.SetMessageIntegrity(stun::IntegrityKey{*secret, options.algorithm});
  }

  /// 发一个请求并吃掉应答；`authenticated` 的请求先签名，遇到 401/438 学一次挑战再重试。
  Task<Result<stun::Message>> Request(stun::Message request, bool authenticated,
                                      CancelToken token) {
    // 事务登记在读协程的待办表里：响应由读协程按事务 id 投递，不再由请求自己去
    // 抢原始报文——否则挂着的数据面读协程会把控制面响应吃掉。
    auto self = shared_from_this();
    EnsurePump();
    auto pump_guard = MakeDefer([self]() { self->DropPump(); });
    const stun::TransactionId transaction = request.transaction();
    auto channel = std::make_shared<Channel<stun::Message>>(1);
    waiting[transaction] = channel;
    auto cleanup = MakeDefer([self, transaction]() { self->waiting.erase(transaction); });

    const bool can_authenticate = !options.username.empty();
    const int family = server.family() == AF_INET6 ? AF_INET6 : AF_INET;
    std::chrono::milliseconds wait = options.timeout;
    stun::Message request_reply(static_cast<stun::MessageType>(0));
    bool answered = false;
    for (int round = 0; round < 2; ++round) {
      answered = false;
      // 没有 realm/nonce 时**不要**签名：第一轮就该匿名发出去，靠 401 把挑战学回来。
      // 这样调用方只需要给用户名和口令，不必预先知道服务器的 realm。
      const bool signable =
          can_authenticate && !options.realm.empty() && !options.nonce.empty();
      if (authenticated && signable) {
        Result<void> signed_rc = Sign(request);
        if (!signed_rc) {
          co_return Error(signed_rc.error());
        }
      } else if (authenticated && round > 0) {
        co_return Error(UV_EACCES);  // 挑战回来了却拼不出凭证：别再重试
      }
      Result<Udp*> ensured = probe->EnsureSocket(family);
      if (!ensured) {
        co_return Error(ensured.error());
      }
      const int sent = (*ensured)->TrySend(server, request.Encode());
      if (sent < 0) {
        co_return Error(sent);
      }
      ++stats.requests;
      Deadline deadline(loop, wait, token);
      Result<stun::Message> message = co_await channel->Recv(deadline.Token());
      if (message) {
        request_reply = std::move(*message);
        answered = true;
      } else if (token.cancelled()) {
        co_return Error(UV_ECANCELED);
      } else if (!deadline.expired() && !IsError(message, UV_ECANCELED)) {
        co_return Error(message.error());
      }
      if (!answered) {
        wait = std::min<std::chrono::milliseconds>(wait * 2, std::chrono::milliseconds(3000));
        continue;  // 这一轮等满了：重发
      }
      ++stats.responses;

      const std::uint16_t type = static_cast<std::uint16_t>(request_reply.type());
      const Class cls = ClassOf(type);
      if (cls == Class::kSuccess) {
        co_return std::move(request_reply);
      }
      if (cls != Class::kError) {
        co_return Error(UV_EPROTO);
      }

      ++stats.errors;
      const std::optional<int> code = ErrorCodeOf(request_reply);
      stats.last_error_code = code.value_or(0);
      const bool challenge = code && (*code == 401 || *code == 438);
      if (challenge) {
        ++stats.challenges;
        const std::optional<std::string_view> realm =
            request_reply.raw(stun::Attribute::kRealm);
        const std::optional<std::string_view> nonce =
            request_reply.raw(stun::Attribute::kNonce);
        if (realm) {
          options.realm.assign(realm->data(), realm->size());
        }
        if (nonce) {
          options.nonce.assign(nonce->data(), nonce->size());
        }
        if (round == 0 && can_authenticate && !options.realm.empty() &&
            !options.nonce.empty()) {
          // 同一条事务重发：凭证换上去了，其它属性不动。
          request.Remove(stun::Attribute::kUsername);
          request.Remove(stun::Attribute::kRealm);
          request.Remove(stun::Attribute::kNonce);
          request.Remove(stun::Attribute::kMessageIntegrity);
          request.Remove(stun::Attribute::kMessageIntegritySha256);
          continue;
        }
      }
      co_return Error(MapTurnError(code.value_or(400)));
    }
    co_return Error(UV_EACCES);
  }

  std::optional<std::uint16_t> ChannelFor(const Endpoint& peer) const {
    for (const auto& entry : channels) {
      if (entry.first == peer) {
        return entry.second;
      }
    }
    return std::nullopt;
  }

  Endpoint PeerFor(std::uint16_t channel) const {
    for (const auto& entry : channels) {
      if (entry.second == channel) {
        return entry.first;
      }
    }
    return Endpoint{};
  }

  void Remember(Allocation value) { allocation = std::move(value); }
};

Client::Client(std::shared_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

Client::~Client() = default;

Result<std::shared_ptr<Client>> Client::Create(Loop* loop, Endpoint server, Options options) {
  if (loop == nullptr || !server.valid()) {
    return Error(UV_EINVAL);
  }
  if (options.lifetime <= std::chrono::seconds::zero() || options.lifetime > kMaxLifetime) {
    return Error(UV_EINVAL);
  }
  if (options.timeout <= std::chrono::milliseconds::zero() || options.attempts <= 0) {
    return Error(UV_EINVAL);
  }
  stun::ClientOptions probe_options;
  probe_options.timeout = options.timeout;
  probe_options.attempts = options.attempts;
  Result<std::shared_ptr<stun::Client>> probe = stun::Client::Create(loop, probe_options);
  if (!probe) {
    return Error(probe.error());
  }
  auto impl = std::make_shared<Impl>();
  impl->loop = loop;
  impl->server = server;
  impl->options = std::move(options);
  impl->probe = std::move(*probe);
  // 数据面收件箱容量：够一段突发，又不至于把应用不读的报文堆到 OOM。
  constexpr std::size_t kInboxCapacity = 64;
  impl->inbox = std::make_shared<Channel<stun::RawDatagram>>(kInboxCapacity);
  return std::shared_ptr<Client>(new Client(std::move(impl)));
}

Task<Result<Allocation>> Client::Allocate(std::vector<Endpoint> permissions,
                                         CancelToken token) {
  stun::Message request = NewMessage(Method::kAllocate, Class::kRequest);
  request.SetRawAttribute(static_cast<std::uint16_t>(stun::Attribute::kRequestedTransport),
                          TransportUdp());
  request.SetRawAttribute(static_cast<std::uint16_t>(stun::Attribute::kLifetime),
                          U32(static_cast<std::uint32_t>(impl_->options.lifetime.count())));

  Result<stun::Message> reply = co_await impl_->Request(std::move(request), true, token);
  if (!reply) {
    co_return Error(reply.error());
  }

  Result<Endpoint> relayed =
      reply->xor_address(stun::Attribute::kXorRelayedAddress);
  if (!relayed) {
    co_return Error(relayed.error());
  }
  Allocation allocation;
  allocation.relayed = *relayed;
  Result<Endpoint> mapped = reply->xor_address(stun::Attribute::kXorMappedAddress);
  if (mapped) {
    allocation.mapped = *mapped;
  }
  const std::optional<std::string_view> lifetime =
      reply->raw(stun::Attribute::kLifetime);
  allocation.lifetime = lifetime && lifetime->size() == 4
                            ? std::chrono::seconds{ReadU32(*lifetime)}
                            : impl_->options.lifetime;
  impl_->Remember(allocation);

  if (!permissions.empty()) {
    Result<void> granted = co_await CreatePermission(permissions, token);
    if (!granted) {
      co_return Error(granted.error());
    }
  }
  co_return allocation;
}

Task<Result<std::chrono::seconds>> Client::Refresh(
    std::optional<std::chrono::seconds> lifetime, CancelToken token) {
  const std::chrono::seconds wanted = lifetime.value_or(impl_->options.lifetime);
  if (wanted < std::chrono::seconds::zero() || wanted > kMaxLifetime) {
    co_return Error(UV_EINVAL);
  }
  stun::Message request = NewMessage(Method::kRefresh, Class::kRequest);
  request.SetRawAttribute(static_cast<std::uint16_t>(stun::Attribute::kLifetime),
                          U32(static_cast<std::uint32_t>(wanted.count())));
  Result<stun::Message> reply = co_await impl_->Request(std::move(request), true, token);
  if (!reply) {
    co_return Error(reply.error());
  }
  ++impl_->stats.refreshes;

  std::chrono::seconds granted_value = wanted;
  const std::optional<std::string_view> granted = reply->raw(stun::Attribute::kLifetime);
  if (granted && granted->size() == 4) {
    granted_value = std::chrono::seconds{ReadU32(*granted)};
  }
  if (impl_->allocation) {
    impl_->allocation->lifetime = granted_value;
    if (granted_value == std::chrono::seconds::zero()) {
      impl_->allocation.reset();
      impl_->channels.clear();
    }
  }
  co_return granted_value;
}

Task<Result<void>> Client::Deallocate(CancelToken token) {
  Result<std::chrono::seconds> refreshed = co_await Refresh(std::chrono::seconds{0}, token);
  if (!refreshed) {
    co_return Error(refreshed.error());
  }
  co_return Result<void>{};
}

Task<Result<void>> Client::CreatePermission(const std::vector<Endpoint>& peers,
                                            CancelToken token) {
  if (peers.empty()) {
    co_return Error(UV_EINVAL);
  }
  // 一个报文里塞 4 个是保守值（IPv6 的 XOR-PEER-ADDRESS 是 20 字节，4 个也就 80 字节）。
  constexpr std::size_t kPerRequest = 4;
  for (std::size_t offset = 0; offset < peers.size(); offset += kPerRequest) {
    stun::Message request = NewMessage(Method::kCreatePermission, Class::kRequest);
    const std::size_t end = std::min(offset + kPerRequest, peers.size());
    for (std::size_t i = offset; i < end; ++i) {
      if (!peers[i].valid()) {
        co_return Error(UV_EINVAL);
      }
      Result<std::string> value = stun::EncodeXorAddress(peers[i], request.transaction());
      if (!value) {
        co_return Error(value.error());
      }
      request.SetRawAttribute(static_cast<std::uint16_t>(stun::Attribute::kXorPeerAddress),
                              std::move(*value));
    }
    Result<stun::Message> reply = co_await impl_->Request(std::move(request), true, token);
    if (!reply) {
      co_return Error(reply.error());
    }
    ++impl_->stats.permissions;
  }
  co_return Result<void>{};
}

Task<Result<void>> Client::BindChannel(std::uint16_t channel, const Endpoint& peer,
                                       CancelToken token) {
  if (!IsChannelNumber(channel) || !peer.valid()) {
    co_return Error(UV_EINVAL);
  }
  stun::Message request = NewMessage(Method::kChannelBind, Class::kRequest);
  Result<std::string> value = stun::EncodeXorAddress(peer, request.transaction());
  if (!value) {
    co_return Error(value.error());
  }
  request.SetRawAttribute(static_cast<std::uint16_t>(stun::Attribute::kChannelNumber),
                          ChannelNumberValue(channel));
  request.SetRawAttribute(static_cast<std::uint16_t>(stun::Attribute::kXorPeerAddress),
                          std::move(*value));
  Result<stun::Message> reply = co_await impl_->Request(std::move(request), true, token);
  if (!reply) {
    co_return Error(reply.error());
  }
  ++impl_->stats.channel_binds;

  // 一个通道只能钉一个对端，一个对端也只该有一个通道：两个方向都先清掉旧的。
  Impl& impl = *impl_;
  impl.channels.erase(std::remove_if(impl.channels.begin(), impl.channels.end(),
                                     [&](const std::pair<Endpoint, std::uint16_t>& entry) {
                                       return entry.first == peer || entry.second == channel;
                                     }),
                      impl.channels.end());
  impl.channels.emplace_back(peer, channel);
  co_return Result<void>{};
}

int Client::SendNow(const Endpoint& peer, std::string_view payload) {
  if (!peer.valid()) {
    return UV_EINVAL;
  }
  Udp* socket = impl_->probe->socket(peer.family() == AF_INET6 ? AF_INET6 : AF_INET);
  if (socket == nullptr) {
    return UV_ENOTCONN;  // 还没分配过：连 socket 都没有
  }

  const std::optional<std::uint16_t> channel = impl_->ChannelFor(peer);
  if (channel) {
    const int sent = socket->TrySend(impl_->server, EncodeChannelData(*channel, payload));
    if (sent < 0) {
      return sent;
    }
    ++impl_->stats.channel_data;
    return 0;
  }

  stun::Message indication = NewMessage(Method::kSend, Class::kIndication);
  Result<std::string> value = stun::EncodeXorAddress(peer, indication.transaction());
  if (!value) {
    return value.error();
  }
  indication.SetRawAttribute(static_cast<std::uint16_t>(stun::Attribute::kXorPeerAddress),
                             std::move(*value));
  indication.SetRawAttribute(static_cast<std::uint16_t>(stun::Attribute::kData),
                             std::string(payload));
  const int sent = socket->TrySend(impl_->server, indication.Encode());
  if (sent < 0) {
    return sent;
  }
  ++impl_->stats.indications;
  return 0;
}

Task<Result<void>> Client::Send(const Endpoint& peer, std::string_view payload,
                                CancelToken token) {
  if (token.cancelled()) {
    co_return Error(UV_ECANCELED);
  }
  const int rc = SendNow(peer, payload);
  if (rc != 0) {
    co_return Error(rc);
  }
  co_return Result<void>{};
}

Task<Result<stun::RawDatagram>> Client::Receive(CancelToken token) {
  std::shared_ptr<Impl> impl = impl_;
  impl->EnsurePump();
  auto pump_guard = MakeDefer([impl]() { impl->DropPump(); });
  // 收件箱里可能已经有泵解好的数据；没有就等泵投递。
  Result<stun::RawDatagram> ready = impl->inbox->TryRecv();
  if (ready) {
    co_return std::move(*ready);
  }
  if (!IsError(ready, UV_EAGAIN)) {
    co_return Error(ready.error());
  }
  Result<stun::RawDatagram> datagram = co_await impl->inbox->Recv(token);
  if (!datagram) {
    co_return Error(datagram.error());
  }
  co_return std::move(*datagram);
}

Task<void> Client::Impl::Pump(std::shared_ptr<Impl> impl, CancelToken token) {
  const int family = impl->server.family() == AF_INET6 ? AF_INET6 : AF_INET;
  Result<Udp*> ensured = impl->probe->EnsureSocket(family);
  if (!ensured) {
    impl->pumping = false;
    co_return;
  }
  for (;;) {
    Result<stun::RawDatagram> datagram = co_await impl->probe->ReceiveRaw(family, token);
    if (!datagram) {
      // 取消是 `DropPump` 干的（它已经把 `pumping` 置假并停掉了本泵），这里不能
      // 再动状态——可能已经有新泵接上了。其余错误（socket 没了）才需要复位，
      // 让下一个等待者重新起泵。
      if (!token.cancelled()) {
        impl->pumping = false;
      }
      co_return;
    }
    impl->Dispatch(*datagram);
  }
}

const std::optional<Allocation>& Client::allocation() const noexcept {
  return impl_->allocation;
}

std::optional<std::uint16_t> Client::channel_for(const Endpoint& peer) const noexcept {
  return impl_->ChannelFor(peer);
}

std::chrono::seconds Client::RenewalInterval() const noexcept {
  if (!impl_->allocation || impl_->allocation->lifetime <= std::chrono::seconds::zero()) {
    return std::chrono::seconds::zero();
  }
  return impl_->allocation->lifetime / 2;
}

Endpoint Client::server() const noexcept { return impl_->server; }

Endpoint Client::local_endpoint() const { return impl_->probe->local_endpoint(); }

Loop* Client::loop() const noexcept { return impl_->loop; }

const Options& Client::options() const noexcept { return impl_->options; }

const Stats& Client::stats() const noexcept { return impl_->stats; }

void Client::set_credentials(std::string username, std::string password) {
  impl_->options.username = std::move(username);
  impl_->options.password = std::move(password);
  // realm/nonce 保留：它们属于服务器，不属于这一对凭证。
}

// ---------------------------------------------------------------------------
// Allocator：turn::Client 的 ICE 面孔
// ---------------------------------------------------------------------------

Allocator::Allocator(std::shared_ptr<Client> client) : client_(std::move(client)) {}

Task<Result<ice::Candidate>> Allocator::AllocateRelay(CancelToken token) {
  if (!client_) {
    co_return Error(UV_EINVAL);
  }
  if (!client_->allocation()) {
    Result<Allocation> allocation = co_await client_->Allocate({}, token);
    if (!allocation) {
      co_return Error(allocation.error());
    }
  }
  const Allocation& allocation = *client_->allocation();
  ice::Candidate candidate;
  candidate.type = ice::CandidateType::kRelay;
  candidate.address = allocation.relayed;
  candidate.base = client_->local_endpoint();
  candidate.related = client_->server();
  candidate.component = 1;
  candidate.priority = ice::CandidatePriority(ice::CandidateType::kRelay, 0, 1);
  candidate.foundation = ice::Foundation(candidate);
  co_return candidate;
}

// ---------------------------------------------------------------------------
// Allocator 的数据面：permission 是 TURN 的前置条件，不是可选优化
// ---------------------------------------------------------------------------

bool Allocator::IsPermitted(const Endpoint& peer) const {
  for (const Endpoint& entry : permitted_) {
    if (entry == peer) {
      return true;
    }
  }
  return false;
}

Task<Result<void>> Allocator::SendViaRelay(const Endpoint& peer, std::string_view data,
                                           CancelToken token) {
  if (!client_) {
    co_return Error(UV_EINVAL);
  }
  if (!client_->allocation()) {
    co_return Error(UV_ENOTCONN);
  }
  if (!IsPermitted(peer)) {
    auto permission = co_await client_->CreatePermission({peer}, token);
    if (!permission) {
      co_return Error(permission.error());
    }
    permitted_.push_back(peer);
  }
  const int rc = client_->SendNow(peer, data);
  if (rc != 0) {
    co_return Error(rc);
  }
  co_return Result<void>{};
}

int Allocator::TrySendViaRelay(const Endpoint& peer, std::string_view data) {
  if (!client_ || !client_->allocation()) {
    return UV_ENOTCONN;
  }
  if (!IsPermitted(peer)) {
    // 同步路径不能等 CreatePermission：调用方（`Agent::Send()`）没有协程上下文。
    // 正常流程里检查阶段已经建过 permission，走到这里说明调用方跳过了一次检查。
    return UV_ENOTSUP;
  }
  return client_->SendNow(peer, data);
}

Task<Result<ice::Packet>> Allocator::ReceiveViaRelay(CancelToken token) {
  if (!client_) {
    co_return Error(UV_EINVAL);
  }
  auto datagram = co_await client_->Receive(token);
  if (!datagram) {
    co_return Error(datagram.error());
  }
  ice::Packet packet;
  packet.from = datagram->from;
  packet.data = std::move(datagram->payload);
  co_return packet;
}

}  // namespace turn
}  // namespace uvpp

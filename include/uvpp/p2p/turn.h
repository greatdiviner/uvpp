// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#ifndef UVPP_TURN_H
#define UVPP_TURN_H

#include <uvpp/p2p/ice.h>
#include <uvpp/p2p/stun.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp {

class Loop;

/// TURN 客户端（RFC 5766 / RFC 8656）：把"分配一个中继地址"这件事写成四个请求。
///
///     auto client = turn::Client::Create(loop, Endpoint::Parse("203.0.113.1:3478"));
///     (*client)->set_credentials("user", "pass");
///     auto allocation = co_await (*client)->Allocate();
///     co_await (*client)->CreatePermission({peer});
///     co_await (*client)->BindChannel(0x4001, peer);
///     co_await (*client)->Send(peer, "hello");     // 走 ChannelData
///
/// 这里只做**客户端**：TURN 服务端不在本库范围内（DESIGN §18）。
namespace turn {

/// TURN 方法号（低 12 位）。
enum class Method : std::uint16_t {
  kAllocate = 0x003,
  kRefresh = 0x004,
  kSend = 0x006,
  kData = 0x007,
  kCreatePermission = 0x008,
  kChannelBind = 0x009,
};

/// STUN 的四类消息。类型字段的编码是 `method | C1C0`，不是简单的四段枚举。
enum class Class : std::uint8_t {
  kRequest = 0,
  kIndication = 1,
  kSuccess = 2,
  kError = 3,
};

/// 通道号区间（RFC 5766 §11）：0x4000–0x7FFF，落在 STUN 类型字段之外。
constexpr std::uint16_t kMinChannel = 0x4000;
constexpr std::uint16_t kMaxChannel = 0x7FFF;
/// ChannelData 的固定头：2 字节通道号 + 2 字节长度。
constexpr std::size_t kChannelDataHeaderSize = 4;

/// 默认与上限寿命（RFC 5766 §2.2：默认 600 秒、最长 3600 秒）。
constexpr std::chrono::seconds kDefaultLifetime{600};
constexpr std::chrono::seconds kMaxLifetime{3600};

/// `method` 与 `class` 拼成 16 位消息类型（C1 在 bit8、C0 在 bit4）。
UVPP_API std::uint16_t TypeOf(Method method, Class cls) noexcept;
/// 从 16 位类型里取方法号（低 4 位；类位在 bit4 / bit8）。
UVPP_API Method MethodOf(std::uint16_t type) noexcept;
/// 从 16 位类型里取类别。
UVPP_API Class ClassOf(std::uint16_t type) noexcept;

/// 通道号是否落在 0x4000–0x7FFF。
UVPP_API bool IsChannelNumber(std::uint16_t channel) noexcept;

/// 一条 ChannelData 报文（解析结果指向调用方给的缓冲，不复制）。
struct ChannelData {
  std::uint16_t channel = 0;
  std::string_view payload;
};

/// 打包 ChannelData：4 字节头 + 载荷（UDP 上不补齐；TCP 上要补到 4 字节，见 `Pad`）。
UVPP_API std::string EncodeChannelData(std::uint16_t channel, std::string_view payload);

/// 解一条 ChannelData。通道号越界或长度与实体不符 → `UV_EPROTO`。
UVPP_API Result<ChannelData> ParseChannelData(std::string_view datagram);

/// TURN 客户端的旋钮。`realm`/`nonce` 留空时会先发一次匿名请求去拿 401 挑战。
struct Options {
  std::string username;
  std::string password;
  /// 长期凭证的 realm；空 = 由 401 挑战学到。
  std::string realm;
  /// nonce；空 = 由挑战学到，438（stale nonce）之后自动更新。
  std::string nonce;
  std::chrono::seconds lifetime{kDefaultLifetime};
  std::chrono::milliseconds timeout{1000};
  int attempts{2};
  /// TURN 的凭证是**长期**凭证，key 由 `stun::LongTermSecret` 派生（MD5 三元组）。
  stun::IntegrityAlgorithm algorithm{stun::IntegrityAlgorithm::kSha1};
};

/// 一次成功分配的结果。
struct Allocation {
  Endpoint relayed;  ///< XOR-RELAYED-ADDRESS：别人能往这儿发
  Endpoint mapped;   ///< XOR-MAPPED-ADDRESS：服务器看到的我们
  std::chrono::seconds lifetime{0};
  bool valid() const noexcept { return relayed.valid(); }
};

/// 记账。`last_error_code` 是**TURN 的**数字（401/438/486…），不是 uv 错误码。
struct Stats {
  std::uint64_t requests = 0;
  std::uint64_t responses = 0;
  std::uint64_t challenges = 0;
  std::uint64_t errors = 0;
  std::uint64_t permissions = 0;
  std::uint64_t channel_binds = 0;
  std::uint64_t refreshes = 0;
  std::uint64_t indications = 0;
  std::uint64_t channel_data = 0;
  int last_error_code = 0;
};

/// 一个 TURN 客户端：一个服务器、一个五元组、一条分配。
///
/// 所有方法都要在创建它的 loop 线程上调用。
class UVPP_API Client {
 public:
  static Result<std::shared_ptr<Client>> Create(Loop* loop, Endpoint server, Options options = {});

  Client(const Client&) = delete;
  Client& operator=(const Client&) = delete;
  ~Client();

  /// Allocate（可选地顺手建一批 permission）。401/438 会自动用学到的 realm/nonce 重试**一次**。
  /// 重复调用会再申请一次分配——TURN 不允许同一五元组有两条，服务器会回 437。
  Task<Result<Allocation>> Allocate(std::vector<Endpoint> permissions = {}, CancelToken token = {});

  /// Refresh。`lifetime` 空 = 用 `Options::lifetime`；0 等于 Deallocate。
  Task<Result<std::chrono::seconds>> Refresh(std::optional<std::chrono::seconds> lifetime = {},
                                             CancelToken token = {});

  /// 撤销分配（就是 lifetime = 0 的 Refresh，但语义上是"还回去"）。
  Task<Result<void>> Deallocate(CancelToken token = {});

  /// CreatePermission：允许这些对端往我们的 relayed 地址发。一次最多 4 个（RFC 的上限是
  /// 报文大小，这里按 4 切批，多的自动分多次请求）。
  Task<Result<void>> CreatePermission(const std::vector<Endpoint>& peers, CancelToken token = {});

  /// ChannelBind：把 `channel` 钉到 `peer`，之后该对端的数据走 4 字节头的 ChannelData
  /// （比 Send indication 省 32+ 字节/包）。通道号必须在 0x4000–0x7FFF。
  Task<Result<void>> BindChannel(std::uint16_t channel, const Endpoint& peer,
                                 CancelToken token = {});

  /// 发一条应用数据：这个对端绑过通道就走 ChannelData，否则走 Send indication。
  /// indication 没有应答，所以这里只报告"交给内核"的结果，不代表对端收到了。
  Task<Result<void>> Send(const Endpoint& peer, std::string_view payload, CancelToken token = {});

  /// 同步发送：通路已经就绪时用它（`ice::RelayAllocator::TrySendViaRelay` 就在这个
  /// 形状上）。有通道走 ChannelData，否则发 Send indication——两者都不确认送达。
  int SendNow(const Endpoint& peer, std::string_view payload);

  /// 收一条应用数据：ChannelData 与 Data indication 都会被解出来，`from` 是**对端**地址。
  ///
  /// **控制面与数据面互不干扰**：入站报文由"谁在等谁读"——`Receive` 和请求方都
  /// 会把原始报文读出来，按形状分派（事务响应交给登记的事务，通道数据/数据指示进
  /// 数据队列），所以一边挂着 `Receive` 一边发 `CreatePermission` 不会互相抢包。
  Task<Result<stun::RawDatagram>> Receive(CancelToken token = {});

  const std::optional<Allocation>& allocation() const noexcept;
  /// 这个对端绑的通道号（没绑过返回空）。
  std::optional<std::uint16_t> channel_for(const Endpoint& peer) const noexcept;

  /// 续约间隔：寿命的一半（RFC 5766 的建议做法）。没有分配时返回 0。
  std::chrono::seconds RenewalInterval() const noexcept;

  Endpoint server() const noexcept;
  Endpoint local_endpoint() const;
  Loop* loop() const noexcept;
  const Options& options() const noexcept;
  const Stats& stats() const noexcept;

  /// 换凭证（比如票据刷新后）。已经建立的分配不受影响，下一次请求用新的。
  void set_credentials(std::string username, std::string password);

 private:
  struct Impl;
  explicit Client(std::shared_ptr<Impl> impl) noexcept;

  std::shared_ptr<Impl> impl_;
};

/// 把 `Client` 接成 ICE 的中继候选来源：`ice::Agent::GatherRelay(*allocator)`。
///
/// 候选的 `base` 是这个客户端的本地地址、`related` 是 TURN 服务器地址——
/// 也就是 SDP 里 `raddr`/`rport` 该填的东西。类型偏好按 RFC 8445 是 0（最低）。
class UVPP_API Allocator : public ice::RelayAllocator {
 public:
  explicit Allocator(std::shared_ptr<Client> client);

  /// 第一次调用会真去 `Allocate`（带默认的 lifetime）；之后的调用直接复用同一条分配，
  /// 不会给同一个五元组申请第二条（TURN 会以 437 拒绝）。
  Task<Result<ice::Candidate>> AllocateRelay(CancelToken token = {}) override;

  /// 数据面。`SendViaRelay` 会先补 CreatePermission（TURN 没有 permission 就丢包），
  /// 再发；`TrySendViaRelay` 只走已经 permitted 的对端（同步路径不能去等一个请求）。
  Task<Result<void>> SendViaRelay(const Endpoint& peer, std::string_view data,
                                  CancelToken token) override;
  int TrySendViaRelay(const Endpoint& peer, std::string_view data) override;
  Task<Result<ice::Packet>> ReceiveViaRelay(CancelToken token) override;

  const std::shared_ptr<Client>& client() const noexcept { return client_; }
  /// 已经建立过 permission 的对端（TURN 的 permission 是有寿命的，这里只做缓存，
  /// 过期后服务器回 403、下一次检查会重新申请）。
  const std::vector<Endpoint>& permitted() const noexcept { return permitted_; }

 private:
  bool IsPermitted(const Endpoint& peer) const;

  std::shared_ptr<Client> client_;
  std::vector<Endpoint> permitted_;
};

}  // namespace turn
}  // namespace uvpp

#endif  // UVPP_TURN_H

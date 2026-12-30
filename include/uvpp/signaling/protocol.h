// uvpp - signaling: wire format v1 (protocol messages, envelopes, IDs).
//
// SPDX-License-Identifier: MIT
#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/core/stream.h>
#include <uvpp/core/tlv.h>
#include <uvpp/core/endpoint.h>
#include <uvpp/p2p/stun.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace uvpp {

namespace signaling {

// ---------------------------------------------------------------------------
// 版本与上限
// ---------------------------------------------------------------------------

/// 线格式版本。收到别的版本一律回 `error{kVersionUnsupported}` 并关连接：
/// 版本不同的两端对「头有几个字节」的理解都不一样，继续读只会读出垃圾。
inline constexpr std::uint8_t kProtocolVersion = 1;

/// 帧头长度：ver(1) type(1) flags(1) reserved(1) seq(4) ack(4) request_id(4) body_len(4)。
///
/// `body_len` 和前面的 varint 总长是冗余的，这是故意的：varint 是便宜的
/// 长度前缀，`body_len` 是它的校验和。两者必须自洽（`varint == 20 + body_len`），
/// 不自洽就是 `UV_EPROTO`——比「信了 varint 然后按它去读」安全得多。
inline constexpr std::size_t kHeaderBytes = 20;

/// 一条消息（含头）的默认上限。超过就 `UV_EMSGSIZE` 并关连接，不是「跳过这条
/// 继续读」：长度已经不可信了，跳过等于让攻击者用 4 字节决定我们读多少。
inline constexpr std::size_t kDefaultMaxMessageBytes = 64 * 1024;

// ---------------------------------------------------------------------------
// 标识
// ---------------------------------------------------------------------------

/// 客户端身份：8 字节，由**服务端**发号（雪花 ID），线上按大端 8 字节传。
///
/// 客户端自报的 ID 永远只是「我上次拿到的那个」，服务端必须能在
/// `ClientStore` 里查到它、且它的 user 与本次 token 解出来的 user 一致，
/// 否则就是 `kClientUnknown` / `kTokenRejected`。
struct UVPP_API ClientId {
  std::array<std::uint8_t, 8> bytes{};

  bool valid() const noexcept {
    for (std::uint8_t b : bytes) {
      if (b != 0) {
        return true;
      }
    }
    return false;
  }
  std::uint64_t value() const noexcept;
  static ClientId FromUint64(std::uint64_t value) noexcept;

  /// 16 位小写 hex，用于日志和 `ClientStore` 的 key。
  std::string ToString() const;
  static Result<ClientId> FromString(std::string_view text);

  friend bool operator==(const ClientId& a, const ClientId& b) noexcept { return a.bytes == b.bytes; }
  friend bool operator!=(const ClientId& a, const ClientId& b) noexcept { return a.bytes != b.bytes; }
  friend bool operator<(const ClientId& a, const ClientId& b) noexcept { return a.bytes < b.bytes; }
};

/// 会话标识：16 字节随机，每次接入重新生成（`RandomFill`）。
///
/// 它标识「这一次连接」，不标识「这个客户端」——所以断线重连必然换一个。
/// 路由表用 `ClientId` 找「人」，用 `SessionId` 找「路」。
struct UVPP_API SessionId {
  std::array<std::uint8_t, 16> bytes{};

  bool valid() const noexcept {
    for (std::uint8_t b : bytes) {
      if (b != 0) {
        return true;
      }
    }
    return false;
  }
  std::string ToString() const;
  static Result<SessionId> FromString(std::string_view text);

  friend bool operator==(const SessionId& a, const SessionId& b) noexcept { return a.bytes == b.bytes; }
  friend bool operator!=(const SessionId& a, const SessionId& b) noexcept { return a.bytes != b.bytes; }
};

/// 业务侧的用户标识。库不解释它，只负责让 `AuthVerifier` 产出、让会话带着它。
/// 应用层用户标识（强类型，避免与 ClientId/其他字符串混用）。
struct UserId {
  UserId() = default;
  explicit UserId(std::string value) : value_(std::move(value)) {}

  bool empty() const noexcept { return value_.empty(); }
  std::string_view View() const noexcept { return value_; }
  const std::string& Str() const noexcept { return value_; }

  friend bool operator==(const UserId&, const UserId&) = default;

 private:
  std::string value_;
};

// ---------------------------------------------------------------------------
// 业务状态码 / 关闭原因 / 消息类型
// ---------------------------------------------------------------------------

/// 业务状态码（u16）。**与 libuv 的负 errno 不混用**：这个值出现在
/// `error{status}` 和 `bye{reason}` 里，链路是好的；负 errno 出现在
/// `Result` 里，链路已经不可用。
enum class Status : std::uint16_t {
  kOk = 0,
  /// 这个 ClientId 服务端不认识（被回收、或者客户端编了一个）。
  kClientUnknown = 1001,
  /// token 不通过（过期、签名不对、和 client_id 不匹配）。
  kTokenRejected = 1002,
  kResourceNotFound = 2001,
  kNoReplica = 2002,
  /// 资源存在、副本也在，但**全部**处于 `kBusy`（正在写/正在被别的任务占用）。
  /// 与 `kNoReplica` 的区别是"再等等就有"而不是"得回源"。
  kSyncing = 2003,
  kP2pDenied = 3001,
  kPeerOffline = 3002,
  kCancelled = 3003,
  /// 同一个 `request_id` 又来了一次：副作用已经做过，这次不重做。
  kDuplicate = 4001,
  kTimeout = 4002,
  /// 还没握手就发了业务消息（状态机不允许）。
  kNotReady = 4003,
  /// catalog 增量的基线已经不在窗口里，请改走 snapshot。
  kResyncRequired = 4004,
  kVersionUnsupported = 4005,
  kQuotaExceeded = 4006,
  /// 消息类型认识但不支持（老节点收到新消息），客户端应降级而不是重连。
  kUnsupported = 4007,
  /// 消息体形状不合法（例如 `kNatted` 的可达性里没有 `local`）。
  kBadRequest = 4008,
  /// 路由表是提示不是权威：目标客户端已经不在被转发到的节点上（节点重启/会话迁走）。
  /// 收到它的一侧按 registry 重连/重查路由，而不是把这条消息当成彻底投不出去。
  kSessionMoved = 4009,
};

UVPP_API const char* ToString(Status status) noexcept;

/// `bye` 的原因。和 `Status` 分开：一类是「你做错了」，一类是「我要走了」，
/// 混在一起会让客户端把正常关停当成错误去重试。
enum class ByeReason : std::uint16_t {
  kNormal = 0,
  kShutdown = 1,
  /// 迁移：服务端已经给过 `policy{reconnect_to}`，去新节点用同一个 ClientId 重连。
  kMigrate = 2,
  kKicked = 3,
  kProtocolError = 4,
  kIdleTimeout = 5,
};

UVPP_API const char* ToString(ByeReason reason) noexcept;

/// 消息类型。协议自己用 0..17 和 0xFF，业务扩展从 0x80 起（见 `docs/PLAN-SIGNALING.md`）。
enum class MessageType : std::uint8_t {
  kHello = 0,
  kHelloOk = 1,
  kAllocateClientId = 2,
  kHeartbeat = 3,
  kAck = 4,
  kResume = 5,
  kCatalogDelta = 6,
  kCatalogSnapshot = 7,
  kCatalogStatus = 8,
  kQuery = 9,
  kOffers = 10,
  kNegotiate = 11,
  kNegotiateAnswer = 12,
  kNegotiateCancel = 13,
  kPolicy = 14,
  kStats = 15,
  kNotify = 16,
  kBye = 17,
  /// 12.31：我这儿怎么才能连上我（见 `Reachability`）。握手之后的第一件事。
  kReachability = 18,
  kReachabilityOk = 19,
  /// 订阅/退订资源块（3.32）。`notify` 是它的推送方向。
  kSubscribe = 20,
  kSubscribeOk = 21,
  /// 节点间转发（3.35，见 `uvpp/signaling/signaling_router.h`）：把一帧原样交给另一个节点的
  /// 会话表，或者交给那个节点上的节点级处理器（`target` 为空）。
  kForward = 22,
  /// 应用层密钥轮转（3.56）：服务端下发新 key，客户端切换后回 ack。
  kRekey = 23,
  kError = 0xFF,
};

UVPP_API const char* ToString(MessageType type) noexcept;
UVPP_API bool IsKnownMessageType(MessageType type) noexcept;

/// 帧标志位。
namespace flags {

/// 进离线队列：对方不在线时留着，重连补发。实时类消息（ICE 候选、邀请）
/// 不要置这一位——补发一个过期的候选只会让对端做无用功。
inline constexpr std::uint8_t kReliable = 0x01;
/// 请对方回一条（心跳用；业务请求用 `Client::Request` 自动置位）。
inline constexpr std::uint8_t kAckRequested = 0x02;
/// 这是对 `request_id` 的应答。
inline constexpr std::uint8_t kResponse = 0x04;
/// 控制帧：不占离线队列配额（`bye`、`policy` 这类必须能塞进去）。
inline constexpr std::uint8_t kControl = 0x08;
/// 体已用会话密钥 AEAD 加密（3.56）。
inline constexpr std::uint8_t kEncrypted = 0x10;

}  // namespace flags

// ---------------------------------------------------------------------------
// 帧
// ---------------------------------------------------------------------------

/// 一帧：头 + 原始 TLV 体。
///
/// 转发、审计、以及「业务不认识的 type」都靠这个类型——它不做任何语义解释，
/// 所以 `MakeEnvelope(ParseMessage(e))` 等价于原帧（未知 tag 也在 `body` 里）。
struct UVPP_API Envelope {
  std::uint8_t version = kProtocolVersion;
  MessageType type = MessageType::kError;
  std::uint8_t flags = 0;
  std::uint32_t seq = 0;
  std::uint32_t ack = 0;
  std::uint32_t request_id = 0;
  std::string body;

  bool reliable() const noexcept { return (flags & flags::kReliable) != 0; }
  bool ack_requested() const noexcept { return (flags & flags::kAckRequested) != 0; }
  bool response() const noexcept { return (flags & flags::kResponse) != 0; }
  bool control() const noexcept { return (flags & flags::kControl) != 0; }
  bool encrypted() const noexcept { return (flags & 0x10) != 0; }  // flags::kEncrypted

  /// 把 `body` 解析成 TLV map。`body` 必须比返回值活得久（`Map` 里是 view）。
  Result<tlv::Map> Fields(tlv::Limits limits = {}) const;
};

/// 把 |envelope| 追加编码到 |out|。不检查上限（编码方自己知道发了什么），
/// 解码方负责拒绝超限帧。
UVPP_API void EncodeFrame(const Envelope& envelope, std::string* out);

/// 从 |in| 解一帧，返回吃掉的字节数。
///
/// `UV_EAGAIN` = 还没收全，请再读一些（调用方保留缓冲重试）；
/// `UV_EPROTO` = 头自相矛盾或长度前缀非法；
/// `UV_EMSGSIZE` = 帧超过 `options.max_message_bytes`（调用方应当回
/// `error{kVersionUnsupported}`? 不，回不了：长度不可信，直接关）。
UVPP_API Result<std::size_t> DecodeFrame(std::string_view in, Envelope* out,
                                         std::size_t max_message_bytes = kDefaultMaxMessageBytes);

/// 有状态的帧读取器：把「读一点、试着解、不够再读」这件事收在一处。
///
///     FrameReader reader;
///     while (true) {
///       auto frame = co_await reader.Read(*stream);
///       if (!frame) break;                 // UV_EOF = 对端关了
///       co_await handle(*frame);
///     }
///
/// 每个连接一个实例。它不是线程安全的，也不需要是：它只在自己的 loop 上用。
class UVPP_API FrameReader {
 public:
  explicit FrameReader(std::size_t max_message_bytes = kDefaultMaxMessageBytes) noexcept
      : max_message_bytes_(max_message_bytes) {}

  Task<Result<Envelope>> Read(Stream& stream, CancelToken token = {});

  std::size_t max_message_bytes() const noexcept { return max_message_bytes_; }
  void SetMaxMessageBytes(std::size_t bytes) noexcept { max_message_bytes_ = bytes; }
  /// 丢掉半帧缓冲（连接要重用时调用；换连接必然要清）。
  void Reset();

 private:
  std::size_t max_message_bytes_;
  std::string pending_;
};

// ---------------------------------------------------------------------------
// 消息
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// 可达性：一个节点怎么才能被别人连上
// ---------------------------------------------------------------------------
//
// 这不是「我的地址是什么」的自述，而是「请把这个地址发给别人」的注册。三种情形
// 互斥且按优先级排列，因为它们是同一个端口在不同 NAT 环境下的三种答案：
//
//   * `kDirect`  本机就有公网地址 —— 报公网 IP + **TCP** 监听端口；
//   * `kNatted`  没有公网地址 —— 报 NAT 行为 + 本地 IP + **KCP** 端口，
//                并**由服务端**记录这条连接观察到的出口 IP:port（客户端自述不可信，
//                而 NAT 的真实映射只有对端看得见）；
//   * `kMapped`  有端口映射（NAT-PMP/PCP/UPnP）—— 外加映射出的公网 IP:port，
//                它比 `kNatted` 更有用（打洞前就能直连），所以优先级最高。
//
// 三种情形的共同前提是「一个端口」：KCP、STUN、NAT-PMP 必须共用同一个 UDP socket，
// 否则探测出来的 NAT 类型和映射端口都不是数据面的那个（`p2p::Socket` 就是为此而生）。
enum class ReachabilityKind : std::uint8_t {
  kDirect = 0,
  kNatted = 1,
  kMapped = 2,
};

struct UVPP_API Reachability {
  ReachabilityKind kind = ReachabilityKind::kNatted;
  /// 本地 IP + 监听端口（KCP 端口）。
  Endpoint local;
  /// `kDirect`：公网 IP + TCP 端口；`kMapped`：映射出的公网 IP:port；`kNatted`：不用。
  Endpoint address;
  /// 仅 `kNatted` 有意义：STUN 测出的映射/过滤行为（同一端口上测的）。
  stun::Behavior behavior;
  /// **服务端填**：这条连接观察到的出口 `IP:port`。客户端上报时留空——
  /// 它自己看不见这个地址，而服务端口径的记录比任何自述都可信。
  Endpoint observed;
};

/// `reachability_ok`：服务端确认，并把它**观察到**的出口地址回给客户端。
///
/// 这是客户端在**没有任何 STUN 服务器**时也能知道自己公网地址的唯一途径——
/// 信令连接本身就是一个"看见了你"的观察点，白扔了太可惜。
struct UVPP_API ReachabilityOk {
  Endpoint observed;
};

/// `hello` / `hello_ok` 里交换的能力位。业务只应把它当**提示**：对端说支持
/// FEC 不等于这条链路上 FEC 有意义，真正的开关是协商结果。
struct UVPP_API Caps {
  bool fec = false;
  bool push = false;
  /// 3.55 起的 TLV 扩展能力：老端只读 legacy 位图，会忽略 `kCapsTlv` 并自然降级。
  bool quic = false;
  bool metrics = false;
  std::uint32_t max_p2p = 0;
  /// 块大小（字节）。`block_id` 是块索引，没有块大小就没法换算成偏移，
  /// 所以它随 `hello_ok` 下发、随 `catalog_snapshot.epoch` 一起版本化。
  std::uint32_t block_bytes = 0;
  /// 不认识的 caps 子字段原样字节（合法的 TLV 字段拼接），解码再编码时逐字节透传。
  std::string extra;
};

/// `kCapsTlv` 内层子字段编号（`tlv` 编码，未知子字段保存在 `Caps::extra`）。
namespace caps_tags {
inline constexpr std::uint32_t kFec = 1;      // uint 0/1
inline constexpr std::uint32_t kPush = 2;     // uint 0/1
inline constexpr std::uint32_t kQuic = 3;     // uint 0/1
inline constexpr std::uint32_t kMetrics = 4;  // uint 0/1
}  // namespace caps_tags

/// 客户端的网络自述（只用于选路打分，不作为任何凭据）。
struct UVPP_API NetInfo {
  /// 0 未知 / 1 wifi / 2 有线 / 3 蜂窝 / 4 其他。
  std::uint32_t type = 0;
  std::uint32_t rtt_us = 0;
  std::uint32_t jitter_us = 0;
};

/// 0：申领一个 ClientId（首次安装、或者本地 ID 被回收了）。
///
/// 请求方向只带 token/device_hint/labels；应答方向把发下来的 `client_id` 带回来
/// （同类型、`kResponse` 置位），所以它是唯一一种「同一个 type 两个方向字段不同」的消息。
struct UVPP_API AllocateClientId {
  ClientId client_id;
  std::string token;
  std::string device_hint;
  std::vector<std::string> labels;
};

/// 0/1：握手。`client_id` 有效 = 「我回来了」，无效 = 「顺手发我一个」。
struct UVPP_API Hello {
  ClientId client_id;
  SessionId session_hint;
  std::string token;
  std::string device_hint;
  std::vector<std::string> labels;
  Caps caps;
  /// 我收到的最后一条服务端 seq（0 = 没有）。服务端据此补发离线队列。
  std::uint32_t last_server_seq = 0;
  NetInfo net;
  /// 我上次连的节点名（上一次 `hello_ok.node`）。换节点时 seq 不连续，服务端
  /// 看到 |node| 与自己的名字不同就忽略 `last_server_seq`，从队列头开始补。
  std::string node;
};

struct UVPP_API HelloOk {
  SessionId session_id;
  ClientId client_id;
  std::uint32_t heartbeat_ms = 0;
  std::uint32_t max_message_bytes = 0;
  std::vector<Endpoint> stun;
  std::vector<Endpoint> turn;
  /// 业务策略（不透明字节，业务自己解释；ICE 的 STUN 列表也在这里面走）。
  std::string policy;
  Caps caps;
  /// 本节点名。客户端发现它变了 = 换了节点，`last_server_seq` 要归零。
  std::string node;
  /// 本节点下一条要用的 seq（客户端可据此判断自己落后多少）。
  std::uint32_t server_seq = 0;
};

/// 心跳。请求方向带 `ts`（单调毫秒），应答方向原样带回，客户端据此算 RTT。
struct UVPP_API Heartbeat {
  std::uint32_t rtt_us = 0;
  std::uint32_t jitter_us = 0;
  std::uint32_t load_up_bps = 0;
  std::uint32_t p2p_count = 0;
  std::uint64_t ts = 0;
};

/// `ack`：报「我已经连续收到 seq 及以前的所有帧」。值在头里，体为空。
struct UVPP_API Ack {
  std::uint32_t seq = 0;
};

/// `resume`：不重新握手，只请服务端把 `last_server_seq` 之后的补一遍。
/// （正常重连走 `hello{last_server_seq}`；`resume` 是连接还活着但客户端怀疑
/// 自己漏了帧时的显式对齐手段。）
struct UVPP_API Resume {
  std::uint32_t last_server_seq = 0;
};

/// `rekey`：长连接应用层帧加密密钥轮转。
struct UVPP_API Rekey {
  std::uint32_t key_id = 0;
  /// 32 字节新密钥；ack 帧为空。
  std::string key;
  bool ack = false;
};

struct UVPP_API Bye {
  ByeReason reason = ByeReason::kNormal;
  std::string detail;
};

struct UVPP_API ErrorReply {
  Status status = Status::kOk;
  std::string detail;
};

// ---------------------------------------------------------------------------
// 目录（catalog）：谁有哪一块
// ---------------------------------------------------------------------------
//
// 这两个标识的语义是整套目录的地基，写错一个字段，目录/查询/协商/缓存四处会一起歪，
// 所以在进入任何结构体之前先说清楚（详见 docs/PLAN-SIGNALING.md §3）：
//
//   ・`file_id` 是**资源的唯一标识**，不是长整型 id，而是从 URL 去掉前缀/query/fragment
//     之后得到的唯一资源字符串（业务定义规范化规则，库只搬字节，按字节比较相等）。
//     用 u64 要么多一张外部映射表（每次查目录多一跳），要么走哈希（引入碰撞语义，
//     而且 URL 一改历史缓存全废）——直接拿规范化 URL 当 ID 是零映射的做法。
//   ・`block_id` 是**块索引**（第 0 块、第 1 块…），不是字节偏移。按 8 MiB 一块算，
//     2^32 块 = 32 PiB 的单文件上限；换块大小只是乘法变了，不用重编号，
//     "我有哪些块"用位图按 index 直接建，目录增量也天然对齐。
//     `(file_id, block_id)` 唯一确定一块，`size` 是**这一块**的字节数（尾块可以更小）。

/// 一条目录变更的种类。
enum class CatalogChange : std::uint8_t {
  kAdd = 0,
  kDel = 1,
  kMod = 2,
};

/// 副本的可用性。`kCorrupt` 之后服务端不再调度它，等下一次 `kMod` 说它修好了。
enum class ReplicaState : std::uint8_t {
  kAvailable = 0,
  kBusy = 1,
  kCorrupt = 2,
};

/// 一块副本的元数据（客户端声明"我这儿有这一块"）。
struct UVPP_API Replica {
  std::string file_id;
  std::uint32_t block_id = 0;
  /// 业务算好的块摘要（≤ 64 字节）。库不解释算法，只做相等比较与透传。
  std::string hash;
  std::uint64_t size = 0;
  /// 从服务端收到起算的租期（秒）。`0` = 不过期（不推荐：客户端崩了副本永远在）。
  std::uint32_t lease_s = 0;
  ReplicaState state = ReplicaState::kAvailable;
  /// 业务标签位（运营商、是否内网、带宽档…）。库只透传，3.30 的打分器才解释它。
  std::uint32_t quality = 0;
};

struct UVPP_API CatalogOp {
  CatalogChange change = CatalogChange::kAdd;
  /// `kDel` 只用 `file_id` + `block_id`，其余字段忽略。
  Replica replica;
};

/// 增量同步：`base_seq` 是"我做这批变更时，服务端已经确认到哪一条"。
///
/// 服务端拿它判断三种情况——正好接上（应用）、已经应用过（去重，回同一个位点）、
/// 已经滑出重放窗口（回 `error{kResyncRequired}`，让客户端改发全量）。
/// `seq` 是客户端自己的变更序号（每发一批 +1），服务端据此记位点。
struct UVPP_API CatalogDelta {
  std::uint32_t base_seq = 0;
  std::uint32_t seq = 0;
  /// 客户端看到的目录纪元（块大小一变就换纪元）。`0` = 老客户端，不校验。
  std::uint32_t epoch = 0;
  std::vector<CatalogOp> ops;
};

/// 全量同步：这一批就是这个客户端的全部副本，服务端先清空他的旧条目再整体替换。
/// 只在"位点对不上"或"长期没同步"时用——它的大小是 O(本地副本数)。
struct UVPP_API CatalogSnapshot {
  std::uint32_t epoch = 0;
  std::vector<Replica> entries;
};

/// 轻量状态：客户端→服务端是"只改可用性/续租/标损坏，资源本身不变"；
/// 服务端→客户端是"你这批变更我确认到位点 `applied_seq`"（`entries` 通常为空）。
struct UVPP_API CatalogStatus {
  std::uint32_t applied_seq = 0;
  std::uint32_t epoch = 0;
  std::vector<Replica> entries;
};

// ---------------------------------------------------------------------------
// 查询与订阅：我能从谁那儿拉这一块
// ---------------------------------------------------------------------------
//
// 查询是整套信令里**唯一**会把"某个资源"与"某个节点"关联起来的入口，所以它的形状
// 决定了三件事：调度质量、票据是否可信、以及客户端会不会去轮询。
//
//   * 偏好是**位**，不是一个枚举：`优先内网 + 同运营商 + 避开计费` 可以同时成立，
//     枚举会逼调用方把它们排成不存在的优先级。
//   * 报价里带**打分**和**票据**。打分让调度可解释（同一个请求在不同偏好下的顺序不同），
//     票据让"我能连你"这件事可以被对方校验——而不是谁都能拉。
//   * 列表与状态码**正交**：`status` 是诊断（不存在 / 没有副本 / 都在忙），列表是候选。
//     只有"不存在"和"没有副本"时列表才必然为空。

/// 调度偏好位。库里只定义语义，不定义权重（权重在 `Ranker` 里，业务可换）。
namespace query_preference {

inline constexpr std::uint32_t kPreferLan = 1u << 0;
inline constexpr std::uint32_t kPreferSameOperator = 1u << 1;
inline constexpr std::uint32_t kPreferLowRtt = 1u << 2;
inline constexpr std::uint32_t kAvoidMetered = 1u << 3;

/// 全部位都被本版本理解（用来拒绝"你不认识我这条偏好"的静默降级）。
inline constexpr std::uint32_t kKnownMask = kPreferLan | kPreferSameOperator | kPreferLowRtt | kAvoidMetered;

}  // namespace query_preference

/// `Replica::quality` 的**参考**位约定（`DefaultRanker` 按它解释；换 `Ranker` 就作废）。
///
/// 为什么库要定这份约定：`quality` 是"业务标签位"，可如果库里连"哪个位是内网"都不知道，
/// 内置打分器就只能是个空壳，调用方要么自己写一遍、要么拿到随机顺序。定一份**参考**约定，
/// 自定义打分器读取同样这几个位、给出不同权重，是成本最低的协作方式。
namespace quality_bits {

/// 内网 / 同机房。
inline constexpr std::uint32_t kLan = 1u << 0;
/// 计费/流量付费出口（调度不希望把大流量派给它）。
inline constexpr std::uint32_t kMetered = 1u << 1;
/// 节点自报"我现在很忙"（与 `ReplicaState::kBusy` 并存：那个是"这块正在写"，
/// 这个是"这个节点整体吃紧"，粒度不同）。
inline constexpr std::uint32_t kBusy = 1u << 2;

inline constexpr std::uint32_t kOperatorShift = 8;
inline constexpr std::uint32_t kOperatorMask = 0x7u << kOperatorShift;

inline std::uint32_t Operator(std::uint32_t quality) noexcept {
  return (quality & kOperatorMask) >> kOperatorShift;
}
inline bool Lan(std::uint32_t quality) noexcept { return (quality & kLan) != 0; }
inline bool Metered(std::uint32_t quality) noexcept { return (quality & kMetered) != 0; }
inline bool Busy(std::uint32_t quality) noexcept { return (quality & kBusy) != 0; }

}  // namespace quality_bits

/// `query`：我要这一块，按这些偏好给我候选。
struct UVPP_API Query {
  std::string file_id;
  std::uint32_t block_id = 0;
  /// `query_preference::` 位。本版本不认识的位是 `kBadRequest`，而不是"当没看见"：
  /// 悄悄忽略了 `kAvoidMetered`，调用方会以为自己在省钱。
  std::uint32_t preference = 0;
  /// 0 = 用服务端默认（`QueryOptions::max_offers`）。超过上限按上限截断。
  std::uint32_t max_offers = 0;
  /// 请求方自称的运营商 id（0 = 未知）。只是打分提示，从不作为凭据。
  std::uint32_t operator_id = 0;
  /// 顺手订阅这一块（省一个往返）。`lease_s` 只在这里被使用。
  bool subscribe = false;
  std::uint32_t lease_s = 0;
  /// 发起方生成的 16 字节（hex）。空 = 服务端生成，并在 `offers` 里带回来。
  std::string p2p_session_id;
};

/// `offers` 里的一条候选。
struct UVPP_API Offer {
  /// 对端 `ClientId`。
  ClientId peer;
  /// 服务端打分，`0..1'000'000`，越大越优先。同分时按 `ClientId` 升序（结果可复现）。
  std::uint32_t score = 0;
  /// 到对端的预估 RTT（微秒）。`0` = 未知（打分时按保守值处理，不当作 0 延迟）。
  std::uint32_t rtt_us = 0;
  /// 对端自报内网（`quality_bits::kLan` 的展开，方便调用方不必自己位运算）。
  bool lan = false;
  /// 报价这一刻它在线。**不是承诺**：报价发出去的下一秒它就可能掉线，
  /// 所以协商层拿到"不在线"时仍然是正常流程，不是协议错误。
  bool online = true;
  /// 对端业务标签位（原样转发，`quality_bits::` 是参考约定）。
  std::uint32_t quality = 0;
  /// 对端这一块的 `ReplicaState`（原样转发：`kBusy` 的候选排在后面，但不会被藏起来）。
  std::uint32_t state = 0;
  /// 服务端签的一次性票据。空 = 服务端没配 `TicketSigner`（协商层会因此拒绝）。
  std::string ticket;
  std::string p2p_session_id;
};

/// `offers`：候选列表 + 诊断码。
struct UVPP_API Offers {
  /// `kOk` / `kResourceNotFound` / `kNoReplica` / `kSyncing`。
  Status status = Status::kOk;
  std::string file_id;
  std::uint32_t block_id = 0;
  /// 截断之前的候选数：客户端据此知道"还有人，只是服务端没给"。
  std::uint32_t total = 0;
  std::string p2p_session_id;
  std::vector<Offer> offers;
};

enum class SubscribeAction : std::uint8_t {
  kAdd = 0,
  kRemove = 1,
};

struct UVPP_API SubscribeOp {
  std::string file_id;
  std::uint32_t block_id = 0;
  SubscribeAction action = SubscribeAction::kAdd;
};

/// `subscribe`：订阅/退订若干个块。一条消息里放多个操作是有意的——客户端重连后
/// 恢复 N 条订阅不该产生 N 个往返（也正是 N 次限流扣减）。
struct UVPP_API Subscribe {
  std::uint32_t lease_s = 0;
  std::vector<SubscribeOp> ops;
};

/// `subscribe_ok`：当前订阅条数（幂等：重复订阅不涨）。
struct UVPP_API SubscribeOk {
  std::uint32_t active = 0;
  std::uint32_t lease_s = 0;
};

/// 推送事件。刻意只有四种：`kAdded`/`kRemoved`/`kCorrupt`/`kUpdated`。
/// "正在同步中"不是事件，是状态（它在 `Offer::state` 与 `Offers::status` 里）。
enum class NotifyEvent : std::uint8_t {
  kAdded = 0,
  kRemoved = 1,
  kCorrupt = 2,
  kUpdated = 3,
};

/// `notify`：服务端主动推送的副本变更。
///
/// 它是**可靠**消息（`flags::kReliable`）：客户端不在线就进离线队列。这与"实时类消息
/// 不进队列"的规则不冲突——一条订阅变更在十分钟后仍然有意义（它说的是目录事实），
/// 而过期的 ICE 候选没有意义。
struct UVPP_API Notify {
  std::string file_id;
  std::uint32_t block_id = 0;
  NotifyEvent event = NotifyEvent::kAdded;
  /// 变更的持有者（谁上/下线了这一块）。与订阅者相同也是合法的（自己看自己的变更）。
  ClientId owner;
  /// 每个 `(订阅者, 块)` 单调 +1。断线重连后重复推送是必然的，客户端按它去重
  /// （`NotifyFilter`）。用同一个 `seq` 重发同一条事件是幂等的。
  std::uint32_t seq = 0;
  /// 变更后的副本状态。
  std::uint32_t state = 0;
};

/// 本版本不解释、但要原样带过的消息（query/negotiate... 以及业务扩展）。
struct UVPP_API Unknown {
  MessageType type = MessageType::kError;
  std::string body;
};

/// `negotiate` 的标志位。协商层的职责是**把两个人拉到一个房间里**，不是替他们谈。
/// 所以载荷是 `body`（`ice::` 的候选、SDP 片段、私有握手都行），库只保证"对面收到了"。
namespace negotiate_flags {
/// 希望服务端在对端失败/超时后给一个兜底地址（中继或回源）。
inline constexpr std::uint32_t kWantFallback = 1u;
/// 只做"告诉对面我在"（心跳式保活），不期待一份 `negotiate_answer`。
inline constexpr std::uint32_t kFireAndForget = 2u;
}  // namespace negotiate_flags

/// 兜底通道。打洞失败总要有下一步，而"下一步"只有服务端知道（中继在哪、回源去哪）。
enum class FallbackKind : std::uint8_t {
  kNone = 0,
  /// 中继：把数据交给这个地址转发（TURN 或自建中继）。
  kRelay = 1,
  /// 回源：连这个地址直接取（PCDN 的源站）。
  kOrigin = 2,
};

UVPP_API const char* ToString(FallbackKind kind) noexcept;

/// `negotiate`：请求与某个副本持有者建 P2P。
///
/// 同时它也是服务端**转发**给对端的那条消息（同类型、不是应答），区别只有两个字段：
/// `neg_id` 由服务端填（相关性 id），`ticket` 在转发方向被清掉（票据是发起方与
/// 服务端之间的事，对端不需要、也**不该**看到一张能被人拿去重放的串）。
struct UVPP_API Negotiate {
  /// 查询给出的一轮 P2P 尝试 id（`Offers::p2p_session_id`）。
  std::string p2p_session_id;
  /// 想连谁（应答/转发方向 = 发起方）。
  ClientId peer;
  std::string file_id;
  std::uint32_t block_id = 0;
  /// 发起方带：`Offer::ticket`。转发与应答方向为空。
  std::string ticket;
  /// 协商层不解释的载荷（ICE 候选等）。
  std::string body;
  /// `negotiate_flags::`
  std::uint32_t flags = 0;
  /// 服务端注入的相关性 id（客户端请求方向为空）。
  std::string neg_id;
};

/// `negotiate_answer`：对端的回答，或服务端代答（预校验失败/超时/兜底）。
///
/// 服务端代答时 `neg_id` 有值、`status` 是失败原因；它回给发起方时**带 `kResponse`
/// 与发起方的 `request_id`**，所以发起方的 `Request()` 是直接拿到结论，而不是自己
/// 在收件箱里配对。
struct UVPP_API NegotiateAnswer {
  std::string p2p_session_id;
  std::string neg_id;
  Status status = Status::kOk;
  /// 对端的回答载荷（`kOk` 才有意义）。
  std::string body;
  FallbackKind fallback_kind = FallbackKind::kNone;
  /// `fallback_kind != kNone` 时有效。
  Endpoint fallback;
  /// 人类可读的原因（日志与报表用；不要拿它做分支）。
  std::string detail;
};

/// `negotiate_cancel`：任一方撤回。服务端据此清掉挂起项，并告诉另一方别等了。
struct UVPP_API NegotiateCancel {
  std::string p2p_session_id;
  std::string neg_id;
  Status reason = Status::kCancelled;
};

/// `forward`：节点间转发的一帧（3.35）。
///
/// 它就是"把一帧套起来寄给另一个节点"。`inner` 是**整帧**（头 + 体，含 `request_id`
/// 与标志位），因为转发必须保留发起方那条请求的全部头字段——重新编码会丢掉它，
/// 而丢掉 `request_id` 的应答在发起方看来只是一条无处配对的推送。
///
/// `target` 为空 = 节点级帧（收件人是节点，不是某个客户端）。
struct UVPP_API Forward {
  ClientId target;
  /// 发出方节点名（回程诊断用；路由仍以共享台账为准，不靠它）。
  std::string origin;
  Envelope inner;
};

using Message = std::variant<Hello, HelloOk, AllocateClientId, Heartbeat, Ack, Resume, Reachability,
                             ReachabilityOk, CatalogDelta, CatalogSnapshot, CatalogStatus, Query,
                             Offers, Subscribe, SubscribeOk, Notify, Negotiate, NegotiateAnswer,
                             NegotiateCancel, Forward, Rekey, Bye, ErrorReply, Unknown>;

/// 从帧解析出强类型消息。`UV_EPROTO` = 体不合法。
UVPP_API Result<Message> ParseMessage(const Envelope& envelope);

/// 反过来：把消息编成帧（头字段留默认，由 Session/Client 盖 seq/ack/request_id）。
UVPP_API Envelope MakeEnvelope(const Message& message);

/// 消息类型的默认标志位（`bye`/`policy` 是 control，`notify`/`offers` 可可靠）。
UVPP_API std::uint8_t DefaultFlags(MessageType type) noexcept;

// ---------------------------------------------------------------------------
// 体里的 tag（协议保留 < 0x100，业务从 0x100 起）
// ---------------------------------------------------------------------------
//
// 公开出来是因为业务要能自己读写扩展 tag，也要能在转发时不踩协议字段。
namespace tags {

inline constexpr std::uint32_t kClientId = 0x01;         // bytes(8)
inline constexpr std::uint32_t kSessionId = 0x02;        // bytes(16)
inline constexpr std::uint32_t kToken = 0x03;            // string
inline constexpr std::uint32_t kDeviceHint = 0x04;       // string
inline constexpr std::uint32_t kLabel = 0x05;            // string, repeated
inline constexpr std::uint32_t kHeartbeatMs = 0x06;      // uint
inline constexpr std::uint32_t kMaxMessageBytes = 0x07;  // uint
inline constexpr std::uint32_t kStun = 0x08;             // string "host:port", repeated
inline constexpr std::uint32_t kTurn = 0x09;             // string "host:port", repeated
inline constexpr std::uint32_t kPolicy = 0x0A;           // bytes (opaque)
inline constexpr std::uint32_t kCaps = 0x0B;             // uint bitmask: 1 fec, 2 push
inline constexpr std::uint32_t kMaxP2p = 0x0C;           // uint
inline constexpr std::uint32_t kBlockBytes = 0x0D;       // uint
inline constexpr std::uint32_t kLastServerSeq = 0x0E;    // uint
inline constexpr std::uint32_t kNetType = 0x0F;          // uint
inline constexpr std::uint32_t kRttUs = 0x10;            // uint
inline constexpr std::uint32_t kJitterUs = 0x11;         // uint
inline constexpr std::uint32_t kLoadUpBps = 0x12;        // uint
inline constexpr std::uint32_t kP2pCount = 0x13;         // uint
inline constexpr std::uint32_t kTs = 0x14;               // uint (毫秒)
inline constexpr std::uint32_t kReason = 0x15;           // uint (ByeReason)
inline constexpr std::uint32_t kDetail = 0x16;           // string
inline constexpr std::uint32_t kStatus = 0x17;           // uint (Status)
inline constexpr std::uint32_t kNode = 0x18;             // string
inline constexpr std::uint32_t kServerSeq = 0x19;        // uint
inline constexpr std::uint32_t kBaseSeq = 0x1A;           // uint（目录增量位点）
inline constexpr std::uint32_t kSeq = 0x1B;               // uint（目录变更序号）
inline constexpr std::uint32_t kEpoch = 0x1C;             // uint（目录纪元）
inline constexpr std::uint32_t kAppliedSeq = 0x1D;        // uint（服务端已确认的位点）
inline constexpr std::uint32_t kOp = 0x1E;                // bytes（一条变更的嵌套 TLV），repeated
inline constexpr std::uint32_t kEntry = 0x1F;             // bytes（一条副本的嵌套 TLV），repeated
inline constexpr std::uint32_t kFileId = 0x20;            // bytes（规范化 URL，非空）
inline constexpr std::uint32_t kBlockId = 0x21;           // uint（块索引，0 起）
inline constexpr std::uint32_t kHash = 0x22;              // bytes（≤ 64）
inline constexpr std::uint32_t kSize = 0x23;              // uint（块的字节数）
inline constexpr std::uint32_t kLeaseS = 0x24;            // uint（租期秒，0 = 不过期）
inline constexpr std::uint32_t kState = 0x25;             // uint（ReplicaState）
inline constexpr std::uint32_t kQuality = 0x26;           // uint（业务标签位）
inline constexpr std::uint32_t kChange = 0x27;            // uint（CatalogChange）
inline constexpr std::uint32_t kReachKind = 0x28;         // uint（ReachabilityKind）
inline constexpr std::uint32_t kLocalAddr = 0x29;         // string "ip:port"（本地监听地址）
inline constexpr std::uint32_t kMappedAddr = 0x2A;        // string "ip:port"（公网/映射地址）
inline constexpr std::uint32_t kNatMapping = 0x2B;        // uint（stun::Mapping）
inline constexpr std::uint32_t kNatFiltering = 0x2C;      // uint（stun::Filtering）
inline constexpr std::uint32_t kObservedAddr = 0x2D;      // string "ip:port"（服务端观察）
inline constexpr std::uint32_t kPref = 0x2E;              // uint（调度偏好位）
inline constexpr std::uint32_t kMaxOffers = 0x2F;         // uint（最多返回几条候选）
inline constexpr std::uint32_t kOperator = 0x30;          // uint（运营商 id，0 = 未知）
inline constexpr std::uint32_t kOffer = 0x31;             // bytes（一条候选的嵌套 TLV），repeated
inline constexpr std::uint32_t kScore = 0x32;             // uint（打分，0..1e6）
inline constexpr std::uint32_t kLan = 0x33;               // uint（0/1）
inline constexpr std::uint32_t kOnline = 0x34;            // uint（0/1）
inline constexpr std::uint32_t kTicket = 0x35;            // bytes（一次性票据）
inline constexpr std::uint32_t kP2pSessionId = 0x36;      // bytes（16 字节，发起方生成）
inline constexpr std::uint32_t kTotal = 0x37;             // uint（截断前的候选总数）
inline constexpr std::uint32_t kSubOp = 0x38;             // bytes（一条订阅操作的嵌套 TLV），repeated
inline constexpr std::uint32_t kAction = 0x39;            // uint（SubscribeAction）
inline constexpr std::uint32_t kEvent = 0x3A;             // uint（NotifyEvent）
inline constexpr std::uint32_t kNotifySeq = 0x3B;         // uint（每个订阅块的推送序号）
inline constexpr std::uint32_t kActive = 0x3C;            // uint（当前订阅条数）
inline constexpr std::uint32_t kWantSubscribe = 0x3D;     // uint（0/1，查询顺手订阅）
inline constexpr std::uint32_t kNegId = 0x3E;             // string（服务端相关性 id，16 hex）
inline constexpr std::uint32_t kPeer = 0x3F;              // bytes(8)（对端 ClientId）
inline constexpr std::uint32_t kBody = 0x40;              // bytes（协商层不解释的载荷）
inline constexpr std::uint32_t kFallbackKind = 0x41;      // uint（FallbackKind）
inline constexpr std::uint32_t kFallbackAddr = 0x42;      // string "host:port"
inline constexpr std::uint32_t kNegFlags = 0x43;          // uint（negotiate_flags）
inline constexpr std::uint32_t kAllowP2p = 0x44;          // uint（0/1，业务策略）
inline constexpr std::uint32_t kMaxP2pPerMin = 0x45;      // uint（每分钟协商次数上限）
inline constexpr std::uint32_t kBlockedClient = 0x46;     // bytes(8), repeated（阻断名单）
inline constexpr std::uint32_t kPolicyFlags = 0x47;       // uint（业务自定义策略位）
// 3.35：节点间转发与链路质量。
inline constexpr std::uint32_t kTarget = 0x62;           // bytes(8)（转发：最终收件人，空 = 节点级帧）
inline constexpr std::uint32_t kOrigin = 0x63;           // string（转发：发出方的节点名）
inline constexpr std::uint32_t kInner = 0x64;            // bytes（转发：内层整帧，含头）
inline constexpr std::uint32_t kLink = 0x65;             // bytes（一条链路质量的嵌套 TLV），repeated
inline constexpr std::uint32_t kLossPpm = 0x66;          // uint（应用层失败率，百万分比）
inline constexpr std::uint32_t kLinkFrames = 0x67;       // uint（链路上交出去的帧数）
inline constexpr std::uint32_t kFailures = 0x68;         // uint（链路失败数）
// 3.55：caps 的 TLV 子字段（bytes，内层 tag 见 caps_tags）。
inline constexpr std::uint32_t kCapsTlv = 0x69;
// 3.56：rekey 字段。
inline constexpr std::uint32_t kKeyId = 0x6A;       // uint
inline constexpr std::uint32_t kSessionKey = 0x6B;  // bytes(32)
inline constexpr std::uint32_t kKeyAck = 0x6C;      // uint（0/1）

}  // namespace tags
// ---------------------------------------------------------------------------
// 传输：信令跑在哪种 stream 上
// ---------------------------------------------------------------------------
//
// 会话层（seq/ack/去重/续传/离线队列）与底下是 TCP 还是 KCP **无关**：两者都满足
// `Stream` 契约。所以这里只是"拨号/accept 从哪来"的一个开关，不是两套协议。
//
// 为什么信令值得走 KCP：节点控制面要的是"小包 + 弱网 + 低延迟"，而 TCP 在丢包链路上
// 会被重传串行化（一个包丢了后面全等），心跳/邀请/候选这类几十字节的消息受害最大。
// 反过来说，**长肥管道**（分片分发）不要走 KCP——ARQ 不分片感知拥塞，会把链路压垮。
enum class Transport : std::uint8_t {
  kTcp = 0,
  kKcp = 1,
};

}  // namespace signaling
}  // namespace uvpp

// uvpp - signaling: the session layer above a stream (wire format v1).
//
// SPDX-License-Identifier: MIT
#pragma once

#include <uvpp/core/export.h>
#include <uvpp/transport/endpoint.h>
#include <uvpp/core/result.h>
#include <uvpp/transport/service.h>
#include <uvpp/core/stream.h>
#include <uvpp/p2p/stun.h>
#include <uvpp/core/task.h>
#include <uvpp/core/tlv.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#if defined(UVPP_HAS_KCP)
#include <uvpp/transport/kcp.h>
#include <uvpp/p2p/p2p.h>
#endif

#include <uvpp/transport/tls.h>

namespace uvpp {

class Loop;

// ---------------------------------------------------------------------------
// signaling: 一个长连接上的会话层（客户端 <-> 信令节点）
// ---------------------------------------------------------------------------
//
// 这一层解决的问题是「一条 TCP/TLS 长连接上，两个进程怎么认人、怎么续传、
// 怎么不让重复请求把副作用做两遍」，而不是「怎么把字节发出去」——后者是
// `Stream` 已经做完的事。所以这里只有五样东西：
//
//   * `Envelope`  线格式的帧（20 字节头 + TLV 体），业务不认识的字段原样带过；
//   * `Message`   协议消息的强类型视图（`hello`/`heartbeat`/`bye`/...）；
//   * `Session`   服务端一条连接的会话对象，业务通过它回话；
//   * `Server`    监听 + 握手 + 路由表 + 离线队列 + 优雅关停；
//   * `Client`    拨号 + 握手 + 心跳 + 请求/应答配对 + 断线续传。
//
// 三个必须先讲清楚的设计决定（后面写代码时会反复用到）：
//
//   1. **seq/ack 不是重传。** 底下是 TCP，TCP 已经保证「不丢、不重、有序」；
//      在这一层再做重传只会把延迟做坏。seq/ack 干三件事：断线后告诉服务端
//      「我收到第几条了」（续传）、给客户端一个去重窗口的锚点（同一条业务
//      请求不执行两遍）、让 catalog 增量能判断「基线还在不在窗口里」。
//      所以 `ack` 只前进不后退，且从不触发发送方重发——除了重连那一刻把
//      「已经发过但没被确认」的消息补一遍。
//   2. **服务端方向的 seq 是「每个 ClientId 一条流」，不是「每条连接一条流」。**
//      否则重连之后 seq 从 1 开始，客户端存的 `last_server_seq` 就永远对不上，
//      续传也就无从谈起。换节点（迁移）时 seq 不连续，所以 `hello_ok` 带
//      `node`：客户端发现 `node` 变了就把 `last_server_seq` 归零重新对齐。
//   3. **业务错误不是传输错误。** `error{status}` 是一次成功的协议交互
//      （连接还好着，`Status != kOk`）；`Result` 里的负 errno 才表示链路已经
//      不可用。把两者混在一个返回值里，业务就没法区分「重试」和「重连」。
//
// 边界（和非目标）写在 `docs/PLAN-SIGNALING.md`：传输层只管传输，业务缓存、
// 分片路由、调度算法都在上层；本头文件不引入任何业务概念（没有 PCDN、没有
// 文件系统、没有计费）。

namespace signaling {

namespace detail {
// 实现体（定义在 src/signaling.cc）。头文件只放不透明句柄，避免把 Channel、
// 协程、帧读取器这些内部成员搬进公共 ABI。
struct ServerImpl;
struct SessionImpl;
struct ClientImpl;
/// 只会被 `src/signaling.cc` 用到的构造入口（头文件里不给业务用）。
struct SessionFactory;
}  // namespace detail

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
using UserId = std::string;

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

#if defined(UVPP_HAS_CRYPTO)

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

#endif  // UVPP_HAS_CRYPTO

// ---------------------------------------------------------------------------
// 统计
// ---------------------------------------------------------------------------

struct UVPP_API ClientStats {
  std::uint64_t frames_in = 0;
  std::uint64_t frames_out = 0;
  std::uint64_t bytes_in = 0;
  std::uint64_t bytes_out = 0;
  std::uint64_t requests = 0;
  std::uint64_t responses = 0;
  /// 主动推给 `Receive()` 的帧数（`notify`/`policy`/重连补发）。
  std::uint64_t pushes = 0;
  std::uint64_t timeouts = 0;
  std::uint64_t errors = 0;
  std::uint64_t duplicates = 0;
  std::uint64_t reconnects = 0;
  std::uint64_t bytes_replayed = 0;
  std::uint32_t rtt_us = 0;
  std::uint32_t jitter_us = 0;
};

struct UVPP_API ServerStats {
  std::uint64_t accepted = 0;
  std::uint64_t handshakes = 0;
  std::uint64_t frames_in = 0;
  std::uint64_t frames_out = 0;
  std::uint64_t bytes_in = 0;
  std::uint64_t bytes_out = 0;
  std::uint64_t rejected = 0;
  std::uint64_t duplicates = 0;
  std::uint64_t malformed = 0;
  std::uint64_t offline_queued = 0;
  std::uint64_t offline_replayed = 0;
  std::uint64_t offline_dropped = 0;
  std::uint64_t delivered = 0;
  std::uint64_t not_online = 0;
  std::uint64_t sessions_closed = 0;
  /// 收到过多少次可达性上报（重复上报也计：它是一次成功的心跳级交互）。
  std::uint64_t reachability_reports = 0;
};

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

// ---------------------------------------------------------------------------
// Server
// ---------------------------------------------------------------------------

class Server;
class Session;

/// 业务线对一条请求的**三种**结论。三态是必须的，不是风格问题：
///
///   * `Ignored()` —— 这个类型不是我的（`ServiceChain` 继续问下一条业务线）。
///   * `Of(reply)` —— 这是我的答复，现在就发。
///   * `Deferred()` —— 我收下了，答复稍后由我自己用 `Session::Reply` /
///     `Server::DeliverReply` 送（带上**原请求的** `request_id`）。
///
/// v3.33 及以前只有两态（`optional<Message>`），于是"已接手、稍后回"只能借用
/// "不是我的"来表达。后果是核心会给那条请求补发一个 `error{kUnsupported}`：协商
/// 这类异步业务线明明成功了，客户端却先收到一个失败（v3.34 修的就是这个 bug——
/// 它同时也让 `error{kUnsupported}` 拿不到 `kResponse`，于是"没装这个服务"被报成
/// 十秒超时）。
struct UVPP_API ServiceReply {
  /// 有值 = 现在就回这条。
  std::optional<Message> message;
  /// `true` = 已接手，答复稍后到；`message` 必须为空。
  bool deferred = false;

  static ServiceReply Ignored() { return ServiceReply{}; }
  static ServiceReply Of(Message reply) {
    ServiceReply out;
    out.message.emplace(std::move(reply));
    return out;
  }
  static ServiceReply Deferred() {
    ServiceReply out;
    out.deferred = true;
    return out;
  }

  bool ignored() const noexcept { return !message.has_value() && !deferred; }
};

/// 业务侧的分派器：核心处理完握手/心跳/续传/关停之后，剩下的类型（catalog、
/// query、negotiate...）交到这里。
///
///     class MyService : public signaling::Service {
///       Task<Result<signaling::ServiceReply>> Handle(
///           std::shared_ptr<signaling::Session> session,
///           const signaling::Envelope& request) override;
///     };
///
/// `ServiceReply::Ignored()` = 「这个类型我不认识」：核心回 `error{kUnsupported}`
/// 并置 `kResponse`，客户端据此**当场**降级（老节点 + 新消息），不会误当成断线
/// 去重连，也不必等满一个 `request_timeout`。
/// 返回 `Result` 的错误 = handler 自己失败了：核心同样回 `kUnsupported` 并把
/// 错误计入 `malformed`——对客户端来说「这条消息处理不了」是一样的意思，
/// 而内部细节不应该泄漏到线上。
class UVPP_API Service {
 public:
  virtual ~Service() = default;
  virtual Task<Result<ServiceReply>> Handle(std::shared_ptr<Session> session,
                                            const Envelope& request) = 0;
};

/// 把多条业务线挂到同一个 `Server` 上（catalog + query + negotiate…）。
///
/// 为什么需要它而不是"一个大 Service 里 switch"：每条业务线有自己的存储、自己的限流、
/// 自己的测试；`ServerDependencies::service` 只有一个槽位，是**部署形状**的限制，不该
/// 反过来决定代码形状。按注册顺序问，第一个返回非 `nullopt` 的赢——顺序即优先级，
/// 且完全确定（不依赖 map 遍历顺序）。
class UVPP_API ServiceChain final : public Service, public std::enable_shared_from_this<ServiceChain> {
 public:
  static Result<std::shared_ptr<ServiceChain>> Create(std::vector<std::shared_ptr<Service>> services = {});

  /// 追加一条业务线。空指针忽略（`UVPP_TRY` 风格的部署代码里"这项没开"很常见）。
  void Add(std::shared_ptr<Service> service);

  std::size_t size() const noexcept { return services_.size(); }

  Task<Result<ServiceReply>> Handle(std::shared_ptr<Session> session,
                                    const Envelope& request) override;

 private:
  ServiceChain() = default;
  std::vector<std::shared_ptr<Service>> services_;
};

struct UVPP_API ServerDependencies {
  std::shared_ptr<ClientStore> clients;
  std::shared_ptr<RoutingStore> routing;
  /// 空 = 只用节点内离线队列（旧行为）。非空 = 无活会话时可靠帧也落共享队列，
  /// 握手成功后按 seq 有界重放并清空。
  std::shared_ptr<OfflineStore> offline;
  std::shared_ptr<IdGenerator> ids;
  /// 空 = 拒绝一切握手（`UV_ENOTSUP` 在建 Server 时就报，不等到线上）。
  std::shared_ptr<AuthVerifier> auth;
  /// 空 = 服务端不签 P2P 票据（协商类服务返回 `UV_ENOTSUP`）。
  std::shared_ptr<TicketSigner> tickets;
  std::shared_ptr<Service> service;
};

/// 一条会话结束时的摘要（`on_session_closed` 的参数）。
///
/// `ready == false` 的会话没有身份（`client`/`user` 为空）：它在握手完成前就断了。
struct UVPP_API ClosedSession {
  ClientId client;
  SessionId session;
  UserId user;
  bool ready = false;
};

struct UVPP_API ServerOptions {
  Endpoint bind = Endpoint::AnyIpv4(0);
#if defined(UVPP_HAS_KCP)
  /// `kKcp` = 用 KCP 收信令（同一个 UDP 端口上多会话，按 conv 分流）。
  Transport transport = Transport::kTcp;
  /// `transport == kKcp` 时的 ARQ 参数（信令用小包低延迟档：`nodelay` + 快速重传）。
  KcpOptions kcp;
  /// `transport == kKcp` 时的 socket 选项（`reuse_port` 在多进程收包时有意义）。
  SocketOptions socket;
#endif
  /// 节点名，进 `hello_ok.node` 和路由记录。空 = 用 `bind.ToString()`。
  std::string node;
  /// 空 = 明文（测试、内网私有链路上有意义）。
#if defined(UVPP_HAS_TLS)
  std::shared_ptr<TlsContext> tls;
#endif
  std::size_t max_message_bytes = kDefaultMaxMessageBytes;
  /// 32 字节应用层帧加密密钥（空 = 明文）。与客户端相同；支持 `Rekey()` 轮转。
  std::string cipher_key;
  /// 下发给客户端的建议心跳间隔。
  std::chrono::milliseconds heartbeat{15'000};
  /// 这么久没收到任何帧就断（默认 3 个心跳）。`0` = 不断。
  std::chrono::milliseconds idle_timeout{45'000};
  /// 离线队列容量（条）。满了丢**最旧的可靠非 control 消息**并计数，不静默。
  std::size_t offline_queue = 1024;
  /// 离线队列 TTL：超过这个时间的旧消息不再补发。
  std::chrono::seconds offline_ttl{600};
  /// 每个客户端的 `request_id` 去重窗口。
  std::size_t dedupe_window = 256;
  /// `hello_ok` 里下发的 STUN / TURN 列表。
  std::vector<Endpoint> stun_servers;
  std::vector<Endpoint> turn_servers;
  /// 不透明策略字节（业务自己解释）。
  std::string policy;
  Caps caps;
  std::chrono::milliseconds shutdown_grace{5'000};
  /// 连接上限，透传给 `StreamServer`。
  std::size_t max_connections = 1024;
  /// 会话结束（连接已关、`bye` 已尽力刷出）时回调，在 loop 线程上**同步**执行。
  ///
  /// 业务用它做"人走了就摘掉他的副本 / 订阅 / 在线状态"这类清理：`CatalogService`
  /// 就是挂在这里做 `DropOwner` 的，否则只能等租期到期。回调里不要长时间阻塞
  /// （要 I/O 就 `UVPP_GO` 出去），也不要再调 `Server` 的阻塞式接口。
  std::function<void(const ClosedSession&)> on_session_closed;
};

/// 服务端一条连接的会话对象。
///
/// 它只暴露业务需要的东西（我是谁、对面是谁、怎么回话），其余都在 `Server` 里。
/// 生命周期：连接建立时创建，handler 返回时销毁；`Service` 拿到的 `shared_ptr`
/// 可以安全地跨一次挂起持有（断线后 `Send` 返回 `UV_EPIPE`，不会崩）。
class UVPP_API Session final : public std::enable_shared_from_this<Session> {
 public:
  ClientId client_id() const noexcept;
  SessionId session_id() const noexcept;
  const UserId& user_id() const noexcept;
  /// 对端地址（日志用）。
  std::string peer_name() const;
  /// 对端地址的**结构化**形式：KCP 下就是这条连接观察到的出口 `IP:port`，
  /// 而这正是 `kNatted` 客户端自述不了、只有服务端知道的那一半信息。
  Endpoint peer_endpoint() const;
  /// 这个客户端上报的可达性（没报过 = `nullopt`；`observed` 字段由服务端填）。
  std::optional<Reachability> reachability() const;
  /// 协商后的能力：客户端 hello.caps 与服务端 options.caps 的交集。
  const Caps& capabilities() const noexcept;
  /// 当前生效的应用层帧密钥编号（0 = 未启用加密）。
  std::uint32_t key_id() const noexcept;
  bool ready() const noexcept;
  /// 客户端最后一条已确认收到的服务端 seq（用于观测落后多少）。
  std::uint32_t last_ack() const noexcept;
  std::uint32_t next_seq() const noexcept;
  /// 已经补发过的离线消息条数（本会话）。
  std::size_t replayed() const noexcept;

  /// 回一条消息。`UV_EPIPE` = 连接已断；`UV_EAGAIN` = 发送队列满（对端不读）。
  Result<void> Send(const Message& message);
  Result<void> Send(const Message& message, std::uint8_t flags);
  /// 直接发一帧（转发场景：业务不想解码再编码）。
  Result<void> SendFrame(Envelope envelope);

  /// 回一条**异步到达**的应答：`request_id` 是请求方那条请求的 `Envelope::request_id`。
  ///
  /// `Service::Handle` 返回 `nullopt` 之后，结论可能是几秒后才有的（协商要等对端回答、
  /// 定时器要到期）。那时必须走这里：`Request()` 是按 `request_id` + `kResponse` 配对的，
  /// 少一位，调用方就只会看到"超时"——而真正的原因（对端拒绝/打洞失败）丢在了半路上。
  Result<void> Reply(std::uint32_t request_id, const Message& message,
                     std::uint8_t flags = flags::kReliable);

  /// 发 `bye`（如果是协议原因还要带 `error`）然后关连接。幂等。
  void Close(ByeReason reason, std::string detail = {});

  ~Session();

 private:
  friend struct detail::SessionFactory;
  friend struct detail::ServerImpl;
  friend class Server;
  Session();
  std::shared_ptr<detail::SessionImpl> impl_;
};

class UVPP_API Server final : public std::enable_shared_from_this<Server> {
 public:
  /// 建监听并准备好一切，但还不 accept——`Serve()` 才 accept。
  /// `UV_ENOTSUP`：没有 `auth`；`UV_EINVAL`：`bind` 不合法 / `max_message_bytes` 太小。
  static Result<std::shared_ptr<Server>> Create(Loop* loop, ServerOptions options,
                                                ServerDependencies dependencies);

  /// accept 循环，直到 `Shutdown()` 或 |token| 被取消。
  Task<Result<void>> Serve(CancelToken token = {});

  /// 优雅关停：停止 accept → 广播 `bye{kShutdown}` → 等 handler 退出（|grace| 后强关）。
  Task<Result<StopReport>> Shutdown(std::chrono::milliseconds grace = std::chrono::milliseconds{-1});

  /// 立即关掉监听和所有会话：不发 `bye`、不等 handler。进程退出或测试收尾用；
  /// 想要「客户端知道我要走了」请用 `Shutdown()`。
  void Close();

  /// 接管一条**已经完成传输**的字节流，按普通信令会话跑完它的整个生命周期
  /// （握手、去重、离线队列、`on_session_closed` 等全部照旧），会话结束时返回。
  ///
  /// 用于把非原生客户端接进同一个 `Server`：浏览器经 `http::Server` 升级的
  /// WebSocket 由 `signaling::WssGateway` 包成 `WsStreamAdapter` 后交给这里。
  /// 这条流不会再套 `ServerOptions::tls`（TLS 由调用方终结）；它计入
  /// `stats().accepted`，`Shutdown()` 时随其他会话一起发 `bye`，宽限期到后被强关。
  /// 必须在 `Server` 自己的 loop 线程上调用。
  Task<Result<void>> ServeStream(std::shared_ptr<Stream> stream);

  /// 投递一条消息给某个客户端。
  ///
  /// `kSent`   有活会话，已经进发送队列；
  /// `kQueued` 不在线但消息带 `kReliable`，进离线队列（等它重连补发）；
  /// `kNotOnline` 不在线且不可靠 —— 实时消息不等人。
  enum class Delivery { kSent, kQueued, kNotOnline };
  Task<Result<Delivery>> Deliver(const ClientId& client, const Message& message,
                                 std::uint8_t flags = flags::kReliable);

  /// 投递一条**已经成帧**的消息（转发场景：帧从另一个节点来，重新编码等于丢掉头字段）。
  ///
  /// 可靠性由 `envelope.flags` 里的 `kReliable` 决定，与其他投递入口一致。
  Task<Result<Delivery>> DeliverFrame(const ClientId& client, Envelope envelope);

  /// 给某个客户端的**已发出请求**回一条应答（异步代答）。语义同 `Deliver`，
  /// 只是信封带上 `request_id` 与 `kResponse`，请求方的 `Request()` 才能配对。
  Task<Result<Delivery>> DeliverReply(const ClientId& client, std::uint32_t request_id,
                                      const Message& message,
                                      std::uint8_t flags = flags::kReliable);

  /// 让某个客户端迁移到另一台节点：发 `policy{reconnect_to}` + `bye{kMigrate}`。
  Task<Result<void>> Migrate(const ClientId& client, std::string reconnect_to);

  Endpoint local_endpoint() const;
  /// 本节点名（`ServerOptions::node`；为空时构造期就填成 `bind.ToString()`）。
  const std::string& node() const noexcept;
  std::size_t session_count() const;
  /// 当前在线且已完成握手的客户端（排空/运维枚举用；顺序不保证）。
  std::vector<ClientId> Clients() const;
  /// 为所有在线会话下发新的应用层帧密钥（需双方配置相同初始 cipher_key）。
  /// 返回成功排入队列的会话数。
  Task<Result<std::size_t>> Rekey();
  bool serving() const noexcept;
  const ServerOptions& options() const noexcept;
  ServerStats stats() const;
  Loop* loop() const noexcept;

  ~Server();

 private:
  Server();
  std::shared_ptr<detail::ServerImpl> impl_;
};

// ---------------------------------------------------------------------------
// Client
// ---------------------------------------------------------------------------

struct UVPP_API ClientOptions {
  Endpoint server;
#if defined(UVPP_HAS_KCP)
  /// `kKcp` = 走 KCP 建连。与 TCP 的差别只在"怎么建立这条 `Stream`"。
  Transport transport = Transport::kTcp;
  /// `transport == kKcp` 时的 ARQ 参数。
  KcpOptions kcp;
  /// `transport == kKcp` 且没有 `shared_socket` 时，自建 socket 的选项。
  SocketOptions socket;
  /// 已经有 `p2p::Socket` 的节点**必须**把它传进来：NAT 类型、映射端口、KCP 数据面
  /// 只有共用同一个 UDP 端口才互相成立。传了它，`kcp`/`socket` 就不再用于建连。
  std::shared_ptr<p2p::Socket> shared_socket;
#endif
  /// 首次安装时无效：先 `allocate_client_id` 再 `hello`（`Connect()` 自动做）。
  ClientId client_id;
  std::string token;
  std::string device_hint;
  std::vector<std::string> labels;
  std::string policy;
  Caps caps;
  /// 空 = 明文。
#if defined(UVPP_HAS_TLS)
  std::shared_ptr<TlsContext> tls;
#endif
  std::size_t max_message_bytes = kDefaultMaxMessageBytes;
  /// 32 字节应用层帧加密密钥（空 = 明文）。
  std::string cipher_key;
  std::chrono::milliseconds connect_timeout{5'000};
  /// `Request()` 的默认超时（0 = 不超时，不推荐）。
  std::chrono::milliseconds request_timeout{10'000};
  /// 主动推送的收件箱容量。满了 `Receive()` 还没被调用就是业务的问题，
  /// 但库不能因此丢帧：满了会让读循环等在那里（背压往 TCP 传）。
  std::size_t inbox = 256;
};

class UVPP_API Client final : public std::enable_shared_from_this<Client> {
 public:
  static Result<std::shared_ptr<Client>> Create(Loop* loop, ClientOptions options);

  /// 拨号 + 握手（必要时先申领 ClientId）+ 启动读循环和心跳。
  ///
  /// 重连时它会带上 `last_server_seq`；`node` 变了就自动归零。
  Task<Result<HelloOk>> Connect(CancelToken token = {});

  /// 发一条（不等应答）。
  Result<void> Send(const Message& message, std::uint8_t flags = 0);

  /// 直接发一帧：`request_id`、标志位、体都由调用方决定（转发、以及需要
  /// 「同一个 request_id 发两次」这种测试/重放场景）。
  Result<void> SendFrame(Envelope envelope);

  /// 上报"别人怎么连到我"，并拿回服务端观察到的出口地址。
  ///
  /// 服务端会校验形状：`kDirect`/`kMapped` 必须带 `address`，`kNatted` 必须带
  /// `local`；不合法回 `error{kBadRequest}`，不会静默存一条用不了的记录。
  Task<Result<ReachabilityOk>> ReportReachability(Reachability reachability, CancelToken token = {});

  /// 发一条并等应答（按 `request_id` 配对）。等不到 = `UV_ETIMEDOUT`。
  Task<Result<Message>> Request(const Message& message, CancelToken token = {});
  Task<Result<Message>> Request(const Message& message, std::chrono::milliseconds timeout);

  /// 收主动推送（`notify`/`policy`/重连补发）。`UV_EOF` = 连接关了。
  Task<Result<Envelope>> Receive(CancelToken token = {});

  /// 发 `bye{kNormal}` 并关连接。幂等，可重复调用。
  Task<Result<void>> Close();

  ClientId client_id() const noexcept;
  /// 当前生效的应用层帧密钥编号（0 = 未启用加密）。
  std::uint32_t key_id() const noexcept;
  SessionId session_id() const noexcept;
  /// 服务端节点名（`hello_ok.node`）。
  const std::string& node() const noexcept;
  bool connected() const noexcept;
  /// 最近一次 `bye{kMigrate}` 带来的目标（空 = 没被迁移）。
  const std::string& migration_target() const noexcept;
  ClientStats stats() const;
  /// 收帧上限（节点间链路拿它算"包一层还能不能塞下"）。
  std::size_t max_message_bytes() const noexcept;
  Loop* loop() const noexcept;

  ~Client();

 private:
  Client();
  std::shared_ptr<detail::ClientImpl> impl_;
};

}  // namespace signaling
}  // namespace uvpp

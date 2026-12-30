// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT
//
// ICE (RFC 8445): the part that turns "I have some candidates" into "here is a
// validated, nominated path, and here is the socket it lives on".
//
// Why a library owns this and not the application:
//
//   * A candidate list is not a path. Turning N local x M remote candidates into
//     one working pair means connectivity checks, pacing, retransmission, role
//     negotiation and nomination - a state machine with exactly one correct shape.
//   * STUN and data share one UDP port (that is what makes a candidate a
//     candidate), so demultiplexing, integrity checking and the data path are one
//     object, not two that call each other.
//
// What is here:
//
//   * `Agent`: one UDP socket, host + server-reflexive gathering, connectivity
//     checks with MESSAGE-INTEGRITY (HMAC-SHA1) and FINGERPRINT (CRC32), pair
//     priority ordering, Ta pacing, RTO backoff, role conflict resolution,
//     nomination, peer-reflexive discovery, consent freshness, and the data path
//     on the selected pair.
//   * `Candidate`, `CandidatePriority`, `Foundation`, `PairPriority`: the
//     arithmetic RFC 8445 defines, as free functions, so it is testable without
//     a socket.
//
// What is deliberately not here (see docs/DESIGN.md §17.35):
//
//   * No signaling: telling the peer your ufrag/password/candidates is
//     `signaling::`'s job (§3 of docs/PLAN-SIGNALING.md). `Agent` gives you the
//     candidate list and accepts theirs.
//   * No TURN *server*, and no TURN codec here: a relay candidate comes from a
//     `RelayAllocator` (`turn::Allocator` is one). The agent owns the checks and
//     the data path; the allocation owns the five-tuple they run on.
//   * No dual-stack in one agent: one `Agent` is one family, one component (the
//     socket it owns). `Restart()` is a full restart (new credentials, re-gather),
//     not an incremental one.
//   * Trickle is transport-agnostic: `on_local_candidate` announces gathered
//     candidates, `AddRemoteCandidate()` wakes a waiting `Connect()`, and
//     `SignalEndOfRemoteCandidates()` ends the wait. No SDP: `signaling::` carries
//     candidate fields as opaque bytes and the application decides the encoding.
//
// Two things a caller must know:
//
//   * `Connect()` is meant to be called once per agent. Two concurrent calls would
//     both nominate; nothing corrupts, but which one wins is not defined.
//   * Gathering replies (`GatherReflexive`) cannot be authenticated: a public STUN
//     server shares no secret with us, so only FINGERPRINT and a 96-bit random
//     transaction id stand behind them. That is exactly the same trust level every
//     STUN client in the world has; authenticated checks are the ICE path.
//
// SPDX-License-Identifier: MIT
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/cancel.h>
#include <uvpp/core/endpoint.h>
#include <uvpp/core/export.h>
#include <uvpp/observability/metrics.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp {

class Loop;

namespace ice {

/// RFC 8445 candidate types, in the order the RFC's preference values use.
enum class CandidateType : std::uint8_t {
  kHost = 0,             ///< a local interface address
  kServerReflexive = 1,  ///< what a STUN server sees (NAT mapping)
  kPeerReflexive = 2,    ///< learned from an inbound check's source address
  kRelay = 3,            ///< reserved for a TURN allocation; nothing produces one yet
};

/// "host" / "srflx" / "prflx" / "relay" - the SDP spelling.
UVPP_API const char* ToString(CandidateType type) noexcept;

/// Which side of the check runs the nomination. RFC 8445: the controlling agent
/// orders pairs and nominates; the controlled agent answers.
///
/// `kLite`（RFC 8445 §2.5）是"只应答"的从属角色：永远不发检查、不做提名、
/// 也不做角色冲突判定。它是给有公网地址的服务器用的——服务器不需要为自己探测通路，
/// 只要能被客户端打到、并把 USE-CANDIDATE 认下来。`Connect()` 在 Lite 上等价于
/// "等对端提名"。
enum class Role : std::uint8_t { kControlling = 0, kControlled = 1, kLite = 2 };

/// One candidate: an address, the base it came from, and its priority.
///
/// |base| is the local host address the candidate was gathered from (for a host
/// candidate, itself). |related| is what SDP calls `raddr`/`rport` - the base of a
/// reflexive candidate - and is empty for host candidates.
struct Candidate {
  CandidateType type = CandidateType::kHost;
  Endpoint address;
  Endpoint base;
  Endpoint related;
  std::uint32_t component = 1;
  /// RFC 8445 §5.1.2.1 priority; `CandidatePriority()` computes it.
  std::uint32_t priority = 0;
  /// RFC 8445 §5.1.1.3 foundation - same string for candidates that would produce
  /// the same check. `Foundation()` computes it deterministically.
  std::string foundation;

  bool valid() const noexcept { return address.valid(); }
};

/// `(2^24)*type_preference + (2^8)*local_preference + (256 - component)`.
///
/// Type preference: host 126, peer-reflexive 110, server-reflexive 100, relay 0.
/// The RFC's numbers matter: they are what makes a direct LAN path win over a
/// NAT-mapped one, which is the entire point of gathering both.
UVPP_API std::uint32_t CandidatePriority(CandidateType type, std::uint32_t local_preference,
                                         std::uint32_t component = 1) noexcept;

/// The default type preference for |type| (126 / 110 / 100 / 0).
UVPP_API std::uint32_t TypePreference(CandidateType type) noexcept;

/// Deterministic foundation: a 32-bit FNV-1a over type + base + related + component,
/// as 8 lowercase hex characters. Two candidates that would generate the same
/// check share it; nothing else does.
UVPP_API std::string Foundation(const Candidate& candidate);

/// RFC 8445 §6.1.2.3 pair priority. The controlling agent's own priority is |g|,
/// the controlled agent's is |d| - swapping the two changes the ordering, which is
/// how both sides agree on the same list.
UVPP_API std::uint64_t PairPriority(Role local_role, std::uint32_t local_priority,
                                    std::uint32_t remote_priority) noexcept;

/// One datagram that arrived on the selected pair.
struct Packet {
  Endpoint from;
  std::string data;
};


/// 中继分配器：ICE 只需要"给我一个别人能连的地址"，不关心它是不是 TURN。
///
/// 存在的理由是把 `ice.h` 与 `turn.h` 解耦：TURN 是实现，ICE 只认这四个虚函数。
/// `turn::Allocator` 是最直接的那个实现。
///
/// 后三个是**数据面**：relay 候选的连通性检查必须从分配自己的五元组上发出，
/// 否则服务器看到的源地址与它分配的映射不一致，检查必然失败。只做"收集候选"的实现
/// 可以沿用默认实现（一律 `UV_ENOTSUP`），此时 `Agent` 会把这些对明确跳过并计入
/// `Stats::relay_pairs_skipped`，而不是让它们白等一轮超时。
///
/// 生命周期：分配器必须比 `Agent` 活得久（`Agent` 只存裸指针）。
class UVPP_API RelayAllocator {
 public:
  virtual ~RelayAllocator();
  /// 申请一个中继地址。失败就把错误码往回传，ICE 不会伪造一个候选。
  virtual Task<Result<Candidate>> AllocateRelay(CancelToken token) = 0;

  /// 从这条分配上发给 |peer|。实现负责按需建立 permission（TURN 的
  /// CreatePermission / ChannelBind），否则服务器会直接丢掉这个包。
  virtual Task<Result<void>> SendViaRelay(const Endpoint& peer, std::string_view data,
                                          CancelToken token);

  /// 同步版本：通路已经选定之后 `Agent::Send()` 走它（那里没有协程上下文）。
  /// 只允许在 permission 已经建立好之后调用，否则实现应返回 `UV_ENOTSUP`。
  virtual int TrySendViaRelay(const Endpoint& peer, std::string_view data);

  /// 收一个数据报（来源地址 + 载荷）。`Agent` 起一个读取协程把结果喂回自己的
  /// 分派逻辑，所以 STUN 应答与业务数据都从这里进来。
  virtual Task<Result<Packet>> ReceiveViaRelay(CancelToken token);
};

/// 路径质量提示（Trickle / 选路策略用）：RTT、丢包率由上层测量或策略注入。
struct PathQuality {
  bool known = false;       ///< false 时其余字段忽略（未知不等于 0 延迟）
  double rtt_ms = 0.0;      ///< 往返时延（毫秒，>= 0）
  double loss_rate = 0.0;   ///< 丢包率（0..1）
};

/// 候选对选择策略：直连优先、中继兜底、RTT/丢包/成本权重、优先级与 foundation 可配置。
///
/// 默认行为保持 RFC 8445 的 type-preference 直觉：host > srflx > prflx > relay，
/// 直连对先打、全部失败后再尝试中继（`relay_fallback`）；`allow_relay=false` 时
/// 中继对不参与检查，若只剩中继可达则 `Connect()` 返回 `UV_EHOSTUNREACH`。
struct UVPP_API SelectionPolicy {
  /// 直连（非 relay）对优先于中继对。
  bool prefer_direct = true;
  /// 是否允许检查中继对；false 时中继候选被策略排除。
  bool allow_relay = true;
  /// 直连对全部失败后才尝试中继（仅在 `prefer_direct` 为真时生效）。
  bool relay_fallback = true;

  /// 候选类型代价权重：host=0, srflx=1, prflx=2, relay=10（越低越好）。
  double cost_weight = 100.0;
  /// RTT 权重（毫秒 * 权重）。
  double rtt_weight = 1.0;
  /// 丢包权重（loss_rate * 1000 * 权重）。
  double loss_weight = 1000.0;

  /// 可选的路径质量查询；`known=false` 表示暂无数据，不参与评分。
  using QualityLookup = std::function<PathQuality(const Candidate& local, const Candidate& remote)>;
  /// 自定义候选优先级：`(type, local_preference, component)`；返回 0 回落默认算法。
  using PriorityFn =
      std::function<std::uint32_t(CandidateType, std::uint32_t local_preference, std::uint32_t component)>;
  /// 自定义 foundation：返回空串回落默认 `Foundation()`。
  using FoundationFn = std::function<std::string(const Candidate&)>;

  QualityLookup quality;
  PriorityFn priority;
  FoundationFn foundation;

  static SelectionPolicy Default() noexcept { return SelectionPolicy{}; }
};


/// 该候选对是否包含中继候选（本地或远端为 relay）。
UVPP_API bool IsRelayPair(const Candidate& local, const Candidate& remote) noexcept;

/// 候选对评分，越低越优先；包含类型代价与可选 RTT/丢包权重。
UVPP_API double PairScore(const SelectionPolicy& policy, const Candidate& local,
                          const Candidate& remote) noexcept;

/// 当前候选对计划（按策略排序）：Trickle 增量添加远端候选后可随时查看。
struct CandidatePair {
  Candidate local;
  Candidate remote;
  std::uint64_t priority = 0;
  double score = 0.0;
  bool relay = false;
};

/// The path that won: which local candidate, which remote address, and the role.
struct SelectedPair {
  Candidate local;
  Candidate remote;
  Role role = Role::kControlling;
  std::uint64_t priority = 0;
  /// Consent freshness: true while the peer keeps answering (RFC 8445 §11).
  bool consented = false;
};

struct AgentOptions {
  /// The socket to own. Its port becomes the port of every host candidate, and
  /// its family decides which family is gathered (one family per agent).
  Endpoint bind = Endpoint::AnyIpv4(0);

  /// Short-term credentials. Empty means "generate": an 8 character ufrag and a
  /// 24 character password from the CSPRNG. The peer's values come from signaling
  /// and are set with `SetRemoteCredentials()`.
  std::string local_ufrag;
  std::string local_password;
  std::string remote_ufrag;
  std::string remote_password;

  Role role = Role::kControlling;

  /// Gather 127.0.0.1 / ::1 as host candidates too. Off by default: they are
  /// useless across hosts and they win the priority sort on the same host, which
  /// is exactly the wrong path to prefer on a real deployment.
  bool include_loopback = false;

  /// RFC 8445 §6.1.4 Ta: the pause between two checks, so a candidate list does
  /// not turn into a burst.
  std::chrono::milliseconds ta{20};
  /// Per-check retransmission timer (RFC 8445 §14 RTO), doubled per attempt.
  std::chrono::milliseconds rto{250};
  /// Attempts per check before the pair is declared failed.
  int attempts = 6;

  /// Consent freshness interval (RFC 8445 §11 says 5s). Zero disables the loop.
  std::chrono::milliseconds consent_interval{5000};

  /// 同一个 pair 最多被检查几轮。超过就记成"这条对已经被判死"，后续 `Connect()`
  /// 不再为它花时间（RFC 8445 §6.1.4 的"失败的对不再重试"）。0 表示不限。
  int max_pair_failures = 2;

  /// 全局检查速率上限（每秒）。`ta` 只管相邻两包的间隔，管不住"一次 Connect 里
  /// 几百个对"这种量；两者同时生效。0 表示不限。
  int max_checks_per_second = 50;

  /// Depth of the data queue, in datagrams. A full queue drops the newest packet
  /// and counts it: blocking the read loop would stall the STUN checks that share
  /// the same socket.
  std::size_t data_queue = 64;

  /// 可选核心指标句柄（传 `&registry.core()`）；Registry 须比 Agent 活得久。
  /// 直接对预注册的 atomic 句柄累加，不做 map 查找/不加锁；默认 nullptr 无额外开销。
  const metrics::CoreMetrics* metrics = nullptr;

  /// 可选带标签指标接收器（例如 `transport::ScenarioMetrics`）；打洞事件会以
  /// `tag=p2p_peer,transport=p2p` 标签上报。默认 nullptr 不产生额外事件。
  std::shared_ptr<metrics::MetricSink> metric_sink;

  /// 候选对选择策略（直连优先、中继兜底、RTT/丢包权重、优先级/foundation 钩子）。
  SelectionPolicy selection{};

  /// Trickle ICE：为 true 时，Controlling `Connect()` 可在远端候选尚未到达时等待，
  /// 并在 `AddRemoteCandidate()` 增量到达后继续检查；默认 false 保持一次性交换语义。
  bool trickle = false;

  /// 每新增一个本地候选（host/srflx/relay/restart 后新收集）在 loop 线程回调一次。
  std::function<void(const Candidate&)> on_local_candidate;
  /// `SignalEndOfLocalCandidates()` 后回调一次（Restart 后重新允许触发）。
  std::function<void()> on_local_candidates_complete;
};

/// Counters. Every drop has a counter, because "the path works but some packets
/// vanish" is otherwise indistinguishable from "the path does not work".
struct Stats {
  std::uint64_t checks_sent = 0;
  std::uint64_t checks_received = 0;
  std::uint64_t checks_succeeded = 0;
  std::uint64_t checks_failed = 0;
  std::uint64_t requests_answered = 0;
  std::uint64_t rejected = 0;    ///< integrity / username failures
  std::uint64_t malformed = 0;   ///< not a STUN message, bad fingerprint, truncated
  std::uint64_t role_conflicts = 0;
  std::uint64_t peer_reflexive = 0;
  std::uint64_t data_sent = 0;
  std::uint64_t data_received = 0;
  std::uint64_t data_dropped = 0;
  std::uint64_t consent_checks = 0;
  std::uint64_t consent_failures = 0;
  /// 本地是 relay 候选、但分配器没有数据面能力而被跳过的对数。
  /// 走通了中继的对不再计入这里，而是计入 `relay_checks` / `relay_data_sent`。
  std::uint64_t relay_pairs_skipped = 0;
  std::uint64_t relay_checks = 0;      ///< 从分配上发出的检查报文
  std::uint64_t relay_data_sent = 0;   ///< 从分配上发出的业务数据报
  std::uint64_t relay_data_received = 0;
};

/// One ICE agent: a UDP socket, its candidates, and the session on top of them.
///
///     auto agent = ice::Agent::Create(loop);
///     (*agent)->GatherHostCandidates();
///     // ... exchange local_candidates() and credentials through signaling ...
///     (*agent)->SetRemoteCredentials(peer_ufrag, peer_pwd);
///     (*agent)->SetRemoteCandidates(peer_candidates);
///     auto pair = co_await (*agent)->Connect();
///     (*agent)->Send("hello");                          // to the selected peer
///     auto packet = co_await (*agent)->Receive();        // from the selected peer
///
/// All methods run on the loop thread that created the agent. `Send()` is the one
/// exception in spirit: it is non-blocking and returns a status code, like every
/// other `Udp::Send()` in the library.
class UVPP_API Agent {
 public:
  static Result<std::shared_ptr<Agent>> Create(Loop* loop, AgentOptions options = {});

  Agent(const Agent&) = delete;
  Agent& operator=(const Agent&) = delete;
  ~Agent();

  Loop* loop() const noexcept;
  const AgentOptions& options() const noexcept;

  // --- local side -----------------------------------------------------------

  const std::string& local_ufrag() const noexcept;
  const std::string& local_password() const noexcept;

  /// Enumerates the interfaces of the socket's family and adds one host candidate
  /// per address, sharing the socket's port. Idempotent per address: calling it
  /// again after a network change adds what is new (`Refresh` semantics).
  Result<std::size_t> GatherHostCandidates();

  /// One STUN binding request per server, on the same socket, so the reflexive
  /// address belongs to the port that will carry the data. Candidates are added
  /// as `kServerReflexive` with `base` = the host candidate that reaches |server|.
  Task<Result<std::size_t>> GatherReflexive(const std::vector<Endpoint>& servers,
                                            CancelToken token = {});

  /// 通过一个中继分配器收一个 relay 候选（类型偏好 0，最低），并把它的数据面接上：
  /// 之后凡是"本地是 relay 候选"的对，检查报文都从分配上发出、应答也从分配上收回来，
  /// 选定通路后的业务数据同样走它（`Send()` 同步、`Receive()` 照旧）。
  ///
  /// 分配器只实现了 `AllocateRelay`（数据面一律 `UV_ENOTSUP`）时，这些对会被跳过并
  /// 计入 `Stats::relay_pairs_skipped`——不是让它们悄悄失败。分配器必须比 agent 活得久。
  Task<Result<Candidate>> GatherRelay(RelayAllocator& allocator, CancelToken token = {});

  /// 中继数据面是否可用（`GatherRelay` 之后、第一次真正收发之后才确定）。
  bool relay_ready() const noexcept;

  const std::vector<Candidate>& local_candidates() const noexcept;
  Endpoint local_endpoint() const;

  /// Trickle：宣告本地候选已收集完毕，触发 `on_local_candidates_complete`（幂等）。
  void SignalEndOfLocalCandidates();
  /// Trickle：告知对端候选已收集完毕；等待中的 `Connect()` 不再等新候选。
  void SignalEndOfRemoteCandidates();
  /// 远端候选是否已通过 `SignalEndOfRemoteCandidates()` 结束。
  bool remote_candidates_complete() const noexcept;

  // --- remote side ----------------------------------------------------------

  void SetRemoteCredentials(std::string ufrag, std::string password);
  /// Rejects a candidate of another family or component (`UV_EINVAL`), a missing
  /// address, and a duplicate. Priority/foundation are filled in when zero/empty.
  Result<void> AddRemoteCandidate(Candidate candidate);
  void SetRemoteCandidates(std::vector<Candidate> candidates);
  const std::vector<Candidate>& remote_candidates() const noexcept;

  /// 当前候选对计划（已按 SelectionPolicy 过滤与排序；relay 数据面不可用的对不列出）。
  std::vector<CandidatePair> candidate_pairs() const;

  // --- connectivity ---------------------------------------------------------

  /// Runs the checks in pair-priority order. The controlling agent nominates the
  /// first pair that works; the controlled agent answers and returns once the peer
  /// nominates. `UV_ECANCELED` when |token| fires, `UV_ETIMEDOUT` when every pair
  /// failed, `UV_ENOENT` when there is nothing to check.
  Task<Result<SelectedPair>> Connect(CancelToken token = {});

  /// ICE restart（RFC 8445 §9）：换一套本地凭证、重新收集本地候选，丢掉已选通路与
  /// 失败计数；**对端候选保留**（对端的地址没变，变的只是我们这一侧的 ufrag/password
  /// 与端口）。调用方必须把新的 `local_ufrag()`/`local_password()`/候选重新发出去。
  /// 中继分配与它的候选保留（重新分配只会浪费一个配额）。Lite agent 也可以重启，
  /// 意义只是换凭证。
  Result<void> Restart();

  std::optional<SelectedPair> selected_pair() const;
  bool connected() const noexcept;
  Role role() const noexcept;

  // --- data -----------------------------------------------------------------

  /// Sends on the selected pair. `UV_ENOTCONN` before `Connect()` succeeded.
  int Send(std::string_view data);

  /// The next datagram from the selected pair. Datagrams from other sources are
  /// dropped and counted (an ICE agent only forwards what it validated).
  Task<Result<Packet>> Receive(CancelToken token = {});

  // --- lifecycle ------------------------------------------------------------

  /// Stops the socket, cancels consent checks, and closes the data queue: a parked
  /// `Receive()` gets `UV_EOF`. Idempotent.
  void Close();

  const Stats& stats() const noexcept;

 private:
  struct Impl;
  explicit Agent(std::shared_ptr<Impl> impl) noexcept;

  std::shared_ptr<Impl> impl_;
};

}  // namespace ice
}  // namespace uvpp

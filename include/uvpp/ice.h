// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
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
//   * No TURN. A relay candidate needs a TURN allocation (`kRelay` exists so a
//     future `turn::` can slot in, but nothing produces one).
//   * No trickle-ICE state export, no ICE restart, no dual-stack in one agent:
//     one `Agent` is one family, one component (the socket it owns).
//   * No SDP. Candidate attributes in SDP are a text format; `signaling::` carries
//     them as opaque bytes and the application decides.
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
#pragma once

#include <uvpp/cancel.h>
#include <uvpp/endpoint.h>
#include <uvpp/export.h>
#include <uvpp/result.h>
#include <uvpp/task.h>

#include <chrono>
#include <cstdint>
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
enum class Role : std::uint8_t { kControlling = 0, kControlled = 1 };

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

/// 中继分配器：ICE 只需要"给我一个别人能连的地址"，不关心它是不是 TURN。
///
/// 存在的理由是把 `ice.h` 与 `turn.h` 解耦：TURN 是实现，ICE 只认这一个虚函数。
/// `turn::Allocator` 是最直接的那个实现。
class UVPP_API RelayAllocator {
 public:
  virtual ~RelayAllocator();
  /// 申请一个中继地址。失败就把错误码往回传，ICE 不会伪造一个候选。
  virtual Task<Result<Candidate>> AllocateRelay(CancelToken token) = 0;
};

/// One datagram that arrived on the selected pair.
struct Packet {
  Endpoint from;
  std::string data;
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

  /// Depth of the data queue, in datagrams. A full queue drops the newest packet
  /// and counts it: blocking the read loop would stall the STUN checks that share
  /// the same socket.
  std::size_t data_queue = 64;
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
  /// 本地是 relay 候选、本版还打不了的对数（收集可以，接线在下一版）。
  std::uint64_t relay_pairs_skipped = 0;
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

  /// 通过一个中继分配器收一个 relay 候选（类型偏好 0，最低）。
  ///
  /// 本版只做到**收集**：候选会被加进 `local_candidates()`，可以随信令/SDP 发出去。
  /// 经过中继的连通性检查要走在分配器自己的五元组上，接线在下一版；
  /// 在那之前 `BuildPairs` 会把"本地是 relay 候选"的对跳过并记
  /// `Stats::relay_pairs_skipped`——不是让它悄悄失败。
  Task<Result<Candidate>> GatherRelay(RelayAllocator& allocator, CancelToken token = {});

  const std::vector<Candidate>& local_candidates() const noexcept;
  Endpoint local_endpoint() const;

  // --- remote side ----------------------------------------------------------

  void SetRemoteCredentials(std::string ufrag, std::string password);
  /// Rejects a candidate of another family or component (`UV_EINVAL`), a missing
  /// address, and a duplicate. Priority/foundation are filled in when zero/empty.
  Result<void> AddRemoteCandidate(Candidate candidate);
  void SetRemoteCandidates(std::vector<Candidate> candidates);
  const std::vector<Candidate>& remote_candidates() const noexcept;

  // --- connectivity ---------------------------------------------------------

  /// Runs the checks in pair-priority order. The controlling agent nominates the
  /// first pair that works; the controlled agent answers and returns once the peer
  /// nominates. `UV_ECANCELED` when |token| fires, `UV_ETIMEDOUT` when every pair
  /// failed, `UV_ENOENT` when there is nothing to check.
  Task<Result<SelectedPair>> Connect(CancelToken token = {});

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

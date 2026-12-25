// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#ifndef UVPP_P2P_MUX_H_
#define UVPP_P2P_MUX_H_

/// @file p2p_mux.h
/// @brief 一条数据报通路上的多流复用：`stream_id` 前缀 + 每流窗口 + 可单独关流。
///
/// 一条 ICE 通路（`p2p::Socket` 的那个端口）上要同时跑"片请求"、"控制/心跳"、"预读"，
/// 甚至几条并行的取片流。把它们混成一条字节流会让一个流的卡顿拖住全部；开多条 KCP 会话
/// 则每条都有一份拥塞窗口、各自丢包各自退让——一条通路的代价付了 N 遍。`p2p::Mux`
/// 是第三条路：**一条通路，帧头里带 stream_id**。
///
/// ## 线格式
///
/// 固定 12 字节头（网络字节序），**一个数据报一帧**（不把多帧塞进一个报文：省掉"帧内偏移"
/// 这类解析状态，KCP 与裸 UDP 都能直接挂）：
///
/// ```
///  0        1        2        3        4        8       12
/// +--------+--------+--------+--------+--------+--------+-------------------+
/// | type(1)| flags  | reserved(2)     | stream_id(4)    | length(4) | payload
/// +--------+--------+--------+--------+--------+--------+-------------------+
/// ```
///
/// | type | 名字 | payload | 含义 |
/// | --- | --- | --- | --- |
/// | 1 | `kOpen` | u32 window | 本端接收窗口（对端据此得到它的发送额度） |
/// | 2 | `kData` | 原始字节 | 数据 |
/// | 3 | `kFin` | 空 | 本端写方向结束（半关） |
/// | 4 | `kReset` | u32 reason | 立刻废弃这条流（不等对端 ACK） |
/// | 5 | `kWindow` | u32 increment | 应用读走数据后补充发送额度 |
///
/// `stream_id` 的奇偶是"谁先开的"：`Role::kClient` 用奇数（1,3,5…）、`Role::kServer`
/// 用偶数（2,4,6…），双方在建立通路时就确定角色（谁发起连接谁是 client），不需要额外
/// 握手来约定 id，也不会撞号。角色只影响 id 分配与 `kOpen` 的奇偶校验。
///
/// ## 四件必须做对的事
///
/// 1. **窗口是信用制（credit-based）的。** 发送方 `Write` 最多只能写入对端宣布的
///    `send_window` 字节；写满了返回 0（"现在不行"，不是错误）。接收方应用 `Read` 把数据
///    读走之后，攒够半个窗口才回一个 `kWindow` 补充额度——逐片回的话，一个 8 KB 窗口会被
///    拆成 20 个控制帧。
/// 2. **接收方守住自己的窗口。** 对端发来的数据超过本端宣布的窗口 = 违约。
///    这时候不是"多缓存一点"（那等于没有窗口），而是 `Reset` 这条流并记 `window_violations`——
///    受影响的只有这一条流，同通路上别的流继续跑。
/// 3. **`kReset` 是唯一"立刻"的关流。** `Close` 是半关（还能读对端后续的数据），
///    `Reset` 是整条丢掉（收发缓冲一起清）。单条流被关不影响同通路其它流。
/// 4. **未知流的帧要回 `kReset`。** 对端可能在一个本端已经关掉的流上继续发（帧在路上时
///    本地已经 `Reset` 了）。静默忽略会让对端一直把窗口占着；回一个 `kReset(UV_ENOENT)`
///    让它立刻停。
///
/// 与 `piece::Reader` / `pcdn::Scheduler` 同一约定：**不做 IO**。`OnDatagram()` 吃一个
/// 收到报文，`NextOutbound()` 吐一个该发的报文——KCP、裸 UDP、内存里的单测都一样用。
///
/// @code
/// #include <uvpp/p2p/p2p_mux.h>
///
/// uvpp::p2p::Mux mux;                             // 默认 64 KiB 窗口 / 1200 字节报文
/// auto a = mux.Open();                            // 本端开的流（奇数 id）
/// (void)mux.Write(*a, payload);                   // 返回写进窗口的字节数
/// while (mux.HasOutbound()) send(mux.NextOutbound());
/// mux.OnDatagram(received);                       // 收到的报文喂进来
/// std::byte buffer[4096];
/// auto n = mux.Read(*a, buffer);                  // 读多少都会自动补窗口
/// mux.Reset(*a);                                  // 只关这一条流
/// @endcode

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <span>
#include <string>
#include <vector>

#include <uv.h>

#include <uvpp/core/result.h>

namespace uvpp {
namespace p2p {

/// 帧头长度：type(1) + flags(1) + reserved(2) + stream_id(4) + length(4)。
inline constexpr std::size_t kMuxHeaderSize = 12;

enum class FrameType : std::uint8_t {
  kOpen = 1,
  kData = 2,
  kFin = 3,
  kReset = 4,
  kWindow = 5,
};

/// 本端在通路里的角色：只决定"本端主动开的流用哪一半 id 空间"。
enum class Role : std::uint8_t {
  kClient = 0,  ///< 本端开奇数流（1,3,5…），对端开偶数流（2,4,6…）
  kServer = 1,  ///< 本端开偶数流（2,4,6…），对端开奇数流（1,3,5…）
};

struct MuxOptions {
  /// 本端角色（与对端必须相反）。见 `Role`。
  Role role = Role::kClient;
  /// 每条流的接收窗口（字节）。也是本端宣布给对端的发送额度。
  std::uint32_t window = 64 * 1024;
  /// 单个数据报的字节上限（头 + payload）。必须 > 帧头。
  std::uint32_t max_datagram = 1200;
  /// 同时活着的流数上限（本端开的 + 对端开的，不含已关的）。
  std::size_t max_streams = 1024;
  /// 待 `Accept` 的对端新流上限；超出的直接 `kReset` 回去（不建流）。
  std::size_t max_pending_accepts = 64;
};

/// 流的生命阶段（对外可观测的那个粗粒度状态）。
enum class StreamState : std::uint8_t {
  kOpen = 0,          ///< 双向可读写
  kLocalFin = 1,      ///< 本端写方向已关（还能读）
  kRemoteFin = 2,     ///< 对端写方向已关（还能写）
  kClosed = 3,        ///< 两端都关了（数据也已读尽、等着被回收）
  kReset = 4,         ///< 被 `kReset` 废弃（只出现在 `TakeResets()` 的事件里）
};

const char* Name(FrameType type) noexcept;
const char* Name(StreamState state) noexcept;

struct MuxStats {
  std::uint64_t datagrams_in = 0;
  std::uint64_t datagrams_out = 0;
  std::uint64_t frames_in = 0;
  std::uint64_t frames_out = 0;
  std::uint64_t bytes_in = 0;
  std::uint64_t bytes_out = 0;
  std::uint64_t streams_opened = 0;   ///< 本端 `Open` 的流数
  std::uint64_t streams_accepted = 0; ///< 对端开、本端 `Accept` 的流数
  std::uint64_t streams_closed = 0;   ///< 正常关闭（双方 FIN）的流数
  std::uint64_t streams_reset = 0;    ///< 本端或对端 Reset 的流数
  std::uint64_t window_violations = 0;  ///< 对端超出本端窗口 → 本端 Reset 该流
  std::uint64_t window_updates_sent = 0;  ///< 本端发出的 kWindow（自动补额 + ResumeReceive）
  std::uint64_t window_updates_received = 0;  ///< 收到并接受的 kWindow
  std::uint64_t unknown_stream = 0;   ///< 收到未知流的非 Open 帧（已回 kReset）
  std::uint64_t malformed = 0;        ///< 头不对/长度不符/未知 type
};

/// 多流复用器。非线程安全（一条通路归一个 loop 线程）。
class Mux {
 public:
  explicit Mux(MuxOptions options = {}) : options_(options) {
    if (options_.max_datagram <= kMuxHeaderSize) {
      options_.max_datagram = kMuxHeaderSize + 1;
    }
    if (options_.window == 0) {
      options_.window = 1;
    }
    next_local_id_ = options_.role == Role::kClient ? 1u : 2u;
  }

  const MuxOptions& options() const noexcept { return options_; }
  const MuxStats& stats() const noexcept { return stats_; }
  void ResetStats() noexcept { stats_ = MuxStats{}; }

  // --- 流管理 ---------------------------------------------------------------

  /// 本端主动开一条流（奇数 id）。流数到上限返回 `UV_EMFILE`。
  Result<std::uint32_t> Open();
  /// 有没有对端开过来的流等 `Accept`。
  bool HasPendingAccept() const noexcept { return !pending_accepts_.empty(); }
  /// 取一条对端开的流（偶数 id）；没有则 `UV_EAGAIN`。
  Result<std::uint32_t> Accept();
  /// 流是否还活着（未关/未 Reset）。
  bool StreamExists(std::uint32_t stream) const noexcept;
  /// 流状态；不存在返回 `UV_ENOENT`（用 `StateOf` 的 Result 形态）。
  Result<StreamState> StateOf(std::uint32_t stream) const;
  /// 活着的流数。
  std::size_t streams() const noexcept { return streams_.size(); }
  /// 某流当前的接收缓冲字节数 / 剩余发送额度（观测与测试用）。
  std::size_t RecvBuffered(std::uint32_t stream) const noexcept;
  std::uint32_t SendWindow(std::uint32_t stream) const noexcept;

  /// 暂停对某流自动补接收窗口（背压/上游降速）：之后 `Read()` 消耗的数据记入
  /// 待宣布额度但不发 `kWindow`，对端发送额度耗尽后 `Write()` 返回 0 停发；
  /// `ResumeReceive()` 一次性把累积额度补回去。流不存在返回 `UV_ENOENT`。
  Result<void> PauseReceive(std::uint32_t stream);
  Result<void> ResumeReceive(std::uint32_t stream);
  bool ReceivePaused(std::uint32_t stream) const noexcept;
  /// 已读走但尚未向对端宣布的额度（诊断用）。
  std::uint32_t PendingWindow(std::uint32_t stream) const noexcept;

  // --- 读写 -----------------------------------------------------------------

  /// 往一条流写。返回**被接受**的字节数：可能小于 `data.size()`（发送窗口不够），
  /// 0 表示窗口已满（等对端 `kWindow`，不是错误）。流不存在 `UV_ENOENT`；
  /// 本端已半关/已 Reset `UV_EPIPE`。
  Result<std::size_t> Write(std::uint32_t stream, std::span<const std::byte> data);
  /// 从一条流的接收缓冲读，最多填满 `out`。返回读到的字节数（0 = 暂时没有）。
  /// 读走的数据攒到半个窗口后自动回一个 `kWindow` 给对端。
  Result<std::size_t> Read(std::uint32_t stream, std::span<std::byte> out);

  // --- 关流 -----------------------------------------------------------------

  /// 半关本端写方向：发 `kFin`，之后还能读；`Read` 读尽对端的 FIN 之后流被回收。
  Result<void> Close(std::uint32_t stream);
  /// 立刻废弃一条流：发 `kReset(reason)`，清空收发缓冲，流立即消失。
  /// **只影响这一条流**——同通路其它流继续跑。
  Result<void> Reset(std::uint32_t stream, std::uint32_t reason = 0);

  // --- 报文 -----------------------------------------------------------------

  /// 喂一个收到的数据报。返回 `UV_EPROTO` 表示它畸形（已计入 `malformed`，状态不变）。
  Result<void> OnDatagram(std::span<const std::byte> datagram);
  /// 有没有该发的报文。
  bool HasOutbound() const noexcept { return !outbound_.empty(); }
  /// 取一个待发报文（帧）；没有则返回空 vector。
  std::vector<std::byte> NextOutbound();

  /// 自上次调用以来被 Reset 的流 id（本端 `Reset` 的也会记，便于上层收尾）。
  std::vector<std::uint32_t> TakeResets();

 private:
  struct Stream {
    std::uint32_t id = 0;
    bool local_fin = false;
    bool remote_fin = false;
    std::uint32_t send_window = 0;
    std::vector<std::byte> recv;
    std::size_t recv_head = 0;        ///< `recv` 里已读走的前缀（懒删除，避免 O(n) erase）
    std::uint32_t pending_window = 0; ///< 已读走、还没向对端宣布的字节数
    bool receive_paused = false;      ///< 暂停补窗口（背压）
    bool reset = false;
  };

  Stream* Find(std::uint32_t id) noexcept;
  const Stream* Find(std::uint32_t id) const noexcept;
  std::size_t RecvSize(const Stream& stream) const noexcept { return stream.recv.size() - stream.recv_head; }
  void EmitFrame(FrameType type, std::uint32_t stream, std::span<const std::byte> payload);
  void EmitU32(FrameType type, std::uint32_t stream, std::uint32_t value);
  void EmitDataChunks(Stream& stream, std::span<const std::byte> data);
  void HandleOpen(std::uint32_t stream, std::span<const std::byte> payload);
  void HandleWindow(std::uint32_t stream, std::span<const std::byte> payload);
  void HandleReset(std::uint32_t stream, std::span<const std::byte> payload);
  void HandleFin(std::uint32_t stream);
  void HandleData(std::uint32_t stream, std::span<const std::byte> payload);
  void DropStream(std::uint32_t id);
  void ReapIfDone(std::uint32_t id, Stream& stream);

  MuxOptions options_;
  MuxStats stats_;
  std::map<std::uint32_t, Stream> streams_;
  std::deque<std::uint32_t> pending_accepts_;
  std::deque<std::vector<std::byte>> outbound_;
  std::vector<std::uint32_t> resets_;
  std::uint32_t next_local_id_ = 1;  // 按 role：client 1,3,5…；server 2,4,6…
};

// ---------------------------------------------------------------------------
// 实现
// ---------------------------------------------------------------------------

inline const char* Name(FrameType type) noexcept {
  switch (type) {
    case FrameType::kOpen:
      return "open";
    case FrameType::kData:
      return "data";
    case FrameType::kFin:
      return "fin";
    case FrameType::kReset:
      return "reset";
    case FrameType::kWindow:
      return "window";
  }
  return "unknown";
}

inline const char* Name(StreamState state) noexcept {
  switch (state) {
    case StreamState::kOpen:
      return "open";
    case StreamState::kLocalFin:
      return "local_fin";
    case StreamState::kRemoteFin:
      return "remote_fin";
    case StreamState::kClosed:
      return "closed";
    case StreamState::kReset:
      return "reset";
  }
  return "unknown";
}

inline void PutU32(std::byte* out, std::uint32_t value) {
  out[0] = static_cast<std::byte>((value >> 24) & 0xFF);
  out[1] = static_cast<std::byte>((value >> 16) & 0xFF);
  out[2] = static_cast<std::byte>((value >> 8) & 0xFF);
  out[3] = static_cast<std::byte>(value & 0xFF);
}

inline std::uint32_t GetU32(const std::byte* in) {
  return (static_cast<std::uint32_t>(in[0]) << 24) | (static_cast<std::uint32_t>(in[1]) << 16) |
         (static_cast<std::uint32_t>(in[2]) << 8) | static_cast<std::uint32_t>(in[3]);
}

inline Mux::Stream* Mux::Find(std::uint32_t id) noexcept {
  auto it = streams_.find(id);
  return it == streams_.end() ? nullptr : &it->second;
}

inline const Mux::Stream* Mux::Find(std::uint32_t id) const noexcept {
  auto it = streams_.find(id);
  return it == streams_.end() ? nullptr : &it->second;
}

inline void Mux::EmitFrame(FrameType type, std::uint32_t stream, std::span<const std::byte> payload) {
  std::vector<std::byte> frame(kMuxHeaderSize + payload.size());
  frame[0] = static_cast<std::byte>(type);
  frame[1] = std::byte{0};
  frame[2] = std::byte{0};
  frame[3] = std::byte{0};
  PutU32(frame.data() + 4, stream);
  PutU32(frame.data() + 8, static_cast<std::uint32_t>(payload.size()));
  if (!payload.empty()) {
    std::memcpy(frame.data() + kMuxHeaderSize, payload.data(), payload.size());
  }
  outbound_.push_back(std::move(frame));
  ++stats_.frames_out;
  stats_.bytes_out += kMuxHeaderSize + payload.size();
}

inline void Mux::EmitU32(FrameType type, std::uint32_t stream, std::uint32_t value) {
  std::byte payload[4];
  PutU32(payload, value);
  EmitFrame(type, stream, std::span<const std::byte>(payload, 4));
}

inline void Mux::EmitDataChunks(Stream& stream, std::span<const std::byte> data) {
  (void)stream;
  const std::size_t max_payload = options_.max_datagram - kMuxHeaderSize;
  std::size_t offset = 0;
  while (offset < data.size()) {
    const std::size_t take = std::min(max_payload, data.size() - offset);
    EmitFrame(FrameType::kData, stream.id, data.subspan(offset, take));
    offset += take;
  }
}

inline Result<std::uint32_t> Mux::Open() {
  if (streams_.size() >= options_.max_streams) {
    return Error(UV_EMFILE);
  }
  Stream stream;
  stream.id = next_local_id_;
  stream.send_window = options_.window;  // 对端窗口按同一份 Options 假设；kWindow 可以更正
  next_local_id_ += 2;
  const std::uint32_t id = stream.id;
  streams_.emplace(id, std::move(stream));
  ++stats_.streams_opened;
  EmitU32(FrameType::kOpen, id, options_.window);
  return id;
}

inline Result<std::uint32_t> Mux::Accept() {
  if (pending_accepts_.empty()) {
    return Error(UV_EAGAIN);
  }
  const std::uint32_t id = pending_accepts_.front();
  pending_accepts_.pop_front();
  ++stats_.streams_accepted;
  return id;
}

inline bool Mux::StreamExists(std::uint32_t stream) const noexcept {
  const Stream* found = Find(stream);
  return found != nullptr && !found->reset;
}

inline Result<StreamState> Mux::StateOf(std::uint32_t stream) const {
  const Stream* found = Find(stream);
  if (found == nullptr) {
    return Error(UV_ENOENT);
  }
  if (found->local_fin && found->remote_fin) {
    return StreamState::kClosed;
  }
  if (found->local_fin) {
    return StreamState::kLocalFin;
  }
  if (found->remote_fin) {
    return StreamState::kRemoteFin;
  }
  return StreamState::kOpen;
}

inline std::size_t Mux::RecvBuffered(std::uint32_t stream) const noexcept {
  const Stream* found = Find(stream);
  return found == nullptr ? 0 : RecvSize(*found);
}

inline std::uint32_t Mux::SendWindow(std::uint32_t stream) const noexcept {
  const Stream* found = Find(stream);
  return found == nullptr ? 0 : found->send_window;
}

inline Result<void> Mux::PauseReceive(std::uint32_t stream) {
  Stream* found = Find(stream);
  if (found == nullptr) {
    return Error(UV_ENOENT);
  }
  found->receive_paused = true;
  return Result<void>{};
}

inline Result<void> Mux::ResumeReceive(std::uint32_t stream) {
  Stream* found = Find(stream);
  if (found == nullptr) {
    return Error(UV_ENOENT);
  }
  found->receive_paused = false;
  if (found->pending_window > 0) {
    const std::uint32_t increment = found->pending_window;
    found->pending_window = 0;
    EmitU32(FrameType::kWindow, stream, increment);
    ++stats_.window_updates_sent;
  }
  return Result<void>{};
}

inline bool Mux::ReceivePaused(std::uint32_t stream) const noexcept {
  const Stream* found = Find(stream);
  return found == nullptr ? false : found->receive_paused;
}

inline std::uint32_t Mux::PendingWindow(std::uint32_t stream) const noexcept {
  const Stream* found = Find(stream);
  return found == nullptr ? 0 : found->pending_window;
}

inline Result<std::size_t> Mux::Write(std::uint32_t stream, std::span<const std::byte> data) {
  Stream* found = Find(stream);
  if (found == nullptr) {
    return Error(UV_ENOENT);
  }
  if (found->reset || found->local_fin) {
    return Error(UV_EPIPE);
  }
  const std::size_t fit = std::min<std::size_t>(data.size(), found->send_window);
  if (fit == 0) {
    return static_cast<std::size_t>(0);  // 窗口满：调用方等 kWindow，不是错误
  }
  found->send_window -= static_cast<std::uint32_t>(fit);
  EmitDataChunks(*found, data.first(fit));
  return fit;
}

inline Result<std::size_t> Mux::Read(std::uint32_t stream, std::span<std::byte> out) {
  Stream* found = Find(stream);
  if (found == nullptr) {
    return Error(UV_ENOENT);
  }
  const std::size_t available = RecvSize(*found);
  const std::size_t take = std::min(out.size(), available);
  if (take > 0) {
    std::memcpy(out.data(), found->recv.data() + found->recv_head, take);
    found->recv_head += take;
    if (found->recv_head == found->recv.size()) {
      found->recv.clear();
      found->recv_head = 0;
    } else if (found->recv_head >= found->recv.size() / 2) {
      found->recv.erase(found->recv.begin(),
                        found->recv.begin() + static_cast<std::ptrdiff_t>(found->recv_head));
      found->recv_head = 0;
    }
    found->pending_window += static_cast<std::uint32_t>(take);
    // 攒够半个窗口才宣布：逐片回会让一个 8 KB 窗口被拆成 20 个控制帧。
    if (!found->receive_paused && found->pending_window >= options_.window / 2 &&
        found->pending_window > 0) {
      const std::uint32_t increment = found->pending_window;
      found->pending_window = 0;
      EmitU32(FrameType::kWindow, stream, increment);
      ++stats_.window_updates_sent;
    }
  }
  ReapIfDone(stream, *found);
  return take;
}

inline Result<void> Mux::Close(std::uint32_t stream) {
  Stream* found = Find(stream);
  if (found == nullptr) {
    return Error(UV_ENOENT);
  }
  if (found->reset) {
    return Result<void>();
  }
  if (!found->local_fin) {
    found->local_fin = true;
    // kFin 的 payload 必须为空（协议表：payload 空）；这里不能用 EmitU32，否则对端判畸形。
    EmitFrame(FrameType::kFin, stream, std::span<const std::byte>());
  }
  ReapIfDone(stream, *found);
  return Result<void>();
}

inline Result<void> Mux::Reset(std::uint32_t stream, std::uint32_t reason) {
  Stream* found = Find(stream);
  if (found == nullptr) {
    return Error(UV_ENOENT);
  }
  EmitU32(FrameType::kReset, stream, reason);
  DropStream(stream);
  return Result<void>();
}

inline void Mux::DropStream(std::uint32_t id) {
  const auto it = streams_.find(id);
  if (it == streams_.end()) {
    return;
  }
  ++stats_.streams_reset;
  resets_.push_back(id);
  streams_.erase(it);
  // 待 accept 队列里的同 id 条目也摘掉（对端开了又立刻 Reset 的情形）。
  pending_accepts_.erase(std::remove(pending_accepts_.begin(), pending_accepts_.end(), id),
                         pending_accepts_.end());
}

inline void Mux::ReapIfDone(std::uint32_t id, Stream& stream) {
  if (stream.local_fin && stream.remote_fin && RecvSize(stream) == 0) {
    ++stats_.streams_closed;
    streams_.erase(id);
  }
}

inline void Mux::HandleOpen(std::uint32_t stream, std::span<const std::byte> payload) {
  if (payload.size() != 4 || Find(stream) != nullptr) {
    ++stats_.malformed;
    return;
  }
  if (streams_.size() >= options_.max_streams || pending_accepts_.size() >= options_.max_pending_accepts) {
    EmitU32(FrameType::kReset, stream, UV_EMFILE);
    return;
  }
  Stream fresh;
  fresh.id = stream;
  fresh.send_window = GetU32(payload.data());  // 对端宣布的接收窗口 = 本端发送额度
  streams_.emplace(stream, std::move(fresh));
  pending_accepts_.push_back(stream);
}

inline void Mux::HandleWindow(std::uint32_t stream, std::span<const std::byte> payload) {
  Stream* found = Find(stream);
  if (payload.size() != 4) {
    ++stats_.malformed;
    return;
  }
  if (found == nullptr) {
    ++stats_.unknown_stream;
    EmitU32(FrameType::kReset, stream, UV_ENOENT);
    return;
  }
  const std::uint32_t increment = GetU32(payload.data());
  ++stats_.window_updates_received;
  // 夹到 2×窗口：对端算错或恶意补爆额度时，本端缓冲仍然有界。
  const std::uint64_t cap = static_cast<std::uint64_t>(options_.window) * 2;
  const std::uint64_t sum = static_cast<std::uint64_t>(found->send_window) + increment;
  found->send_window = static_cast<std::uint32_t>(std::min(sum, cap));
}

inline void Mux::HandleFin(std::uint32_t stream) {
  Stream* found = Find(stream);
  if (found == nullptr) {
    ++stats_.unknown_stream;
    EmitU32(FrameType::kReset, stream, UV_ENOENT);
    return;
  }
  found->remote_fin = true;
  ReapIfDone(stream, *found);
}

inline void Mux::HandleReset(std::uint32_t stream, std::span<const std::byte> payload) {
  (void)payload;
  if (Find(stream) == nullptr) {
    return;  // 双方都 Reset 了：幂等
  }
  DropStream(stream);
}

inline void Mux::HandleData(std::uint32_t stream, std::span<const std::byte> payload) {
  Stream* found = Find(stream);
  if (found == nullptr) {
    ++stats_.unknown_stream;
    EmitU32(FrameType::kReset, stream, UV_ENOENT);
    return;
  }
  if (found->remote_fin) {
    return;  // 对端 FIN 之后不该再有数据：忽略（已计入一次窗口违约以外的路径）
  }
  if (RecvSize(*found) + payload.size() > options_.window) {
    ++stats_.window_violations;
    // 超出本端宣布的窗口：不"多缓存一点"，直接 Reset 这一条流；别的流照常跑。
    EmitU32(FrameType::kReset, stream, UV_EOVERFLOW);
    DropStream(stream);
    return;
  }
  found->recv.insert(found->recv.end(), payload.begin(), payload.end());
}

inline Result<void> Mux::OnDatagram(std::span<const std::byte> datagram) {
  ++stats_.datagrams_in;
  if (datagram.size() < kMuxHeaderSize) {
    ++stats_.malformed;
    return Error(UV_EPROTO);
  }
  const auto raw_type = std::to_integer<std::uint8_t>(datagram[0]);
  const std::uint32_t stream = GetU32(datagram.data() + 4);
  const std::uint32_t length = GetU32(datagram.data() + 8);
  if (length != datagram.size() - kMuxHeaderSize) {
    ++stats_.malformed;  // 长度字段与报文长度不符：整条丢弃，不猜
    return Error(UV_EPROTO);
  }
  if (datagram[1] != std::byte{0} || datagram[2] != std::byte{0} || datagram[3] != std::byte{0}) {
    ++stats_.malformed;  // flags/reserved 必须为 0：给未来留的位，现在不接受
    return Error(UV_EPROTO);
  }
  if (stream == 0) {
    ++stats_.malformed;  // stream 0 保留
    return Error(UV_EPROTO);
  }
  const std::span<const std::byte> payload = datagram.subspan(kMuxHeaderSize);
  // 对端开的流必须是"对端那一半"的奇偶：client 的对端（server）开偶数，反之开奇数。
  const std::uint32_t peer_parity = options_.role == Role::kClient ? 0u : 1u;
  switch (static_cast<FrameType>(raw_type)) {
    case FrameType::kOpen:
      if (payload.size() != 4 || (stream % 2) != peer_parity) {
        ++stats_.malformed;
        return Error(UV_EPROTO);
      }
      HandleOpen(stream, payload);
      break;
    case FrameType::kData:
      HandleData(stream, payload);
      break;
    case FrameType::kFin:
      if (!payload.empty()) {
        ++stats_.malformed;
        return Error(UV_EPROTO);
      }
      HandleFin(stream);
      break;
    case FrameType::kReset:
      if (payload.size() != 4) {
        ++stats_.malformed;
        return Error(UV_EPROTO);
      }
      HandleReset(stream, payload);
      break;
    case FrameType::kWindow:
      HandleWindow(stream, payload);
      break;
    default:
      ++stats_.malformed;
      return Error(UV_EPROTO);
  }
  ++stats_.frames_in;
  stats_.bytes_in += datagram.size();
  return Result<void>();
}

inline std::vector<std::byte> Mux::NextOutbound() {
  if (outbound_.empty()) {
    return {};
  }
  std::vector<std::byte> frame = std::move(outbound_.front());
  outbound_.pop_front();
  ++stats_.datagrams_out;
  return frame;
}

inline std::vector<std::uint32_t> Mux::TakeResets() {
  std::vector<std::uint32_t> out;
  out.swap(resets_);
  return out;
}

}  // namespace p2p
}  // namespace uvpp

#endif  // UVPP_P2P_MUX_H_
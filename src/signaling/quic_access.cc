// uvpp - QUIC 接入监听的实现（ngtcp2，无 socket）。
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/quic_access.h>

#if UVPP_HAS_NGTCP2

#include <uvpp/core/timer.h>
#include <uvpp/p2p/ngtcp2_backend.h>
#include <uvpp/transport/security_profile.h>

#include <algorithm>
#include <cstring>
#include <map>
#include <utility>
#include <vector>

namespace uvpp {
namespace signaling {

namespace {

/// QUIC 变长整数/CID 长度的上限（RFC 9000 §18.2：DCID 最长 20 字节）。
constexpr std::size_t kMaxCidLen = 20;
/// 一个合法的 client Initial 至少要 1200 字节（RFC 9000 §14.1）。低于它的"Initial"
/// 只可能是垃圾或探测，直接丢掉，不必为它建连接。
constexpr std::size_t kMinInitialBytes = 1200;

/// RFC 9000 §17.2：long header 的第一个字节是 `1 1 T T ...`，这里只取类型位。
bool IsLongHeader(std::uint8_t first) noexcept { return (first & 0x80) != 0; }

/// long header 里的 packet type：Initial 是 0（v1）。
bool IsInitial(std::uint8_t first) noexcept { return ((first >> 4) & 0x03) == 0x00; }

struct CidView {
  const std::uint8_t* data = nullptr;
  std::size_t size = 0;
};

/// 从 long header 里取出 DCID。失败时 `out.size == 0`。
CidView ParseLongDcid(std::span<const std::uint8_t> d) noexcept {
  CidView out;
  // 1 字节首部 + 4 字节版本 + 1 字节 DCID 长度。
  if (d.size() < 6) return out;
  const std::size_t len = d[5];
  if (len == 0 || len > kMaxCidLen) return out;
  if (d.size() < 6 + len) return out;
  out.data = d.data() + 6;
  out.size = len;
  return out;
}

/// short header：首部 1 字节 + DCID，长度由本端上一次学到的固定长度决定
/// （ngtcp2 给本端的 SCID 定长，见 `Ngtcp2Backend::local_cids()`）。
CidView ParseShortDcid(std::span<const std::uint8_t> d, std::size_t cid_len) noexcept {
  CidView out;
  if (cid_len == 0 || d.size() < 1 + cid_len) return out;
  out.data = d.data() + 1;
  out.size = cid_len;
  return out;
}

std::string ToKey(const CidView& cid) {
  if (cid.size == 0) return std::string();
  return std::string(reinterpret_cast<const char*>(cid.data), cid.size);
}

}  // namespace

struct QuicAccessListener::Impl {
  struct Conn {
    std::shared_ptr<p2p::Ngtcp2Backend> backend;
    Endpoint peer{};
    std::chrono::steady_clock::time_point created{};
    bool accepted = false;
    bool ready_noted = false;
    bool closed = false;
  };

  Loop* loop = nullptr;
  QuicAccessOptions options;
  p2p::QuicSendFn send;
  AcceptHandler handler;
  std::map<std::string, std::shared_ptr<Conn>> by_cid;
  std::vector<std::shared_ptr<Conn>> conns;
  /// 本端 SCID 的固定长度，第一次建连接后学到；0 = 还不知道，short header 一律丢。
  std::size_t cid_len = 0;
  bool stopped = false;
  std::string stop_reason;
  Stats stats;
  /// 有 `Loop` 时由它每 100 ms 巡检一次（握手超时 + 连接回收）。
  /// 重传/ACK/流控的定时不归它管：每条 conn 的 `Ngtcp2Backend` 自己拿着 `loop` 在
  /// ngtcp2 的 expiry 上 arm 一个精确 timer，这里只做"人会忘"的那两件事。
  std::shared_ptr<Timer> tick;

  ~Impl() = default;

  void Forget(const std::shared_ptr<Conn>& conn) {
    if (conn->closed) return;
    conn->closed = true;
    ++stats.connections_closed;
    for (auto it = by_cid.begin(); it != by_cid.end();) {
      if (it->second == conn) {
        it = by_cid.erase(it);
      } else {
        ++it;
      }
    }
  }

  /// 把 `conn` 当前的 local CID 全部登记到路由表：ngtcp2 可能给出多个（含 retired 之外
  /// 的 spare），少登记一个就会让对端的合法报文变成"查不到路由"。
  void IndexCids(const std::shared_ptr<Conn>& conn) {
    for (const std::string& cid : conn->backend->local_cids()) {
      if (cid.empty()) continue;
      if (cid_len == 0) cid_len = cid.size();
      by_cid[cid] = conn;
    }
  }

  std::shared_ptr<Conn> CreateConn(const Endpoint& from) {
    p2p::Ngtcp2Options be_options;
    be_options.cert_file = options.cert_file;
    be_options.key_file = options.key_file;
    be_options.alpn = options.alpn;
    be_options.cc_algo = options.cc_algo;
    be_options.local = options.local;
    // 把 `loop` 交给后端：ngtcp2 的 expiry（重传、PTO、空闲超时）由它自己 arm timer，
    // 不必等下一次 `Feed()`。没有 `Loop` 时（单测）仍靠调用方 `Pump()` 推进。
    auto made = p2p::Ngtcp2Backend::Create(loop, std::move(be_options));
    if (!made) return nullptr;

    auto conn = std::make_shared<Conn>();
    conn->backend = std::move(*made);
    conn->peer = from;
    conn->created = std::chrono::steady_clock::now();

    p2p::QuicBackendContext ctx;
    ctx.session_id = 0;
    ctx.peer = from;
    ctx.security = SecurityMode::kTransportNative;
    ctx.alpn = options.alpn;
    ctx.send = [this](const Endpoint& to, std::span<const std::uint8_t> bytes) {
      ++stats.datagrams_out;
      stats.bytes_out += bytes.size();
      if (!send) return 0;
      const int rc = send(to, bytes);
      if (rc < 0) ++stats.send_errors;
      return rc;
    };
    if (!conn->backend->Attach(std::move(ctx))) return nullptr;
    ++stats.connections_created;
    conns.push_back(conn);
    return conn;
  }

  /// 握手完成的那一瞬交给上层：只交一次，且只在 ready 之后交（交早了上层会读到一个
  /// 还不能写流）。
  void MaybeAccept(const std::shared_ptr<Conn>& conn) {
    if (conn->closed) return;
    const bool ready = conn->backend->ready();
    if (ready && !conn->ready_noted) {
      conn->ready_noted = true;
      ++stats.connections_ready;
    }
    if (conn->accepted || !ready) return;
    // 握手完成不等于"有流可用"：QUIC 的流由对端开，服务端在此之前手里是空的。
    auto stream = conn->backend->stream();
    if (stream == nullptr) return;
    conn->accepted = true;
    ++stats.connections_accepted;
    if (handler) handler(std::move(stream), conn->peer);
  }

  void ReapClosed() {
    for (auto it = conns.begin(); it != conns.end();) {
      const std::shared_ptr<Conn>& conn = *it;
      // 判活看连接本身，不看"有没有流"：QUIC 的流由对端开，握手刚成时
      // `stream()` 本来就是空，拿它当"已关"会把还在握手的连接整条摘掉
      // （症状：路由表被清空，后续每个报文都查不到 CID）。
      const bool dead = conn->backend->is_closed() ||
                        (conn->accepted && (conn->backend->stream() == nullptr ||
                                            !conn->backend->stream()->IsOpen()));
      if (!conn->closed && dead) {
        Forget(conn);
      }
      if (conn->closed) {
        it = conns.erase(it);
      } else {
        ++it;
      }
    }
  }

  void Tick();

  void CheckTimeouts() {
    if (options.handshake_timeout.count() <= 0) return;
    const auto now = std::chrono::steady_clock::now();
    for (const auto& conn : conns) {
      if (conn->closed || conn->accepted) continue;
      if (now - conn->created < options.handshake_timeout) continue;
      ++stats.handshake_timeouts;
      conn->backend->Close();
      Forget(conn);
    }
  }
};

QuicAccessListener::QuicAccessListener(Loop* loop, QuicAccessOptions options,
                                       p2p::QuicSendFn send)
    : impl_(std::make_unique<Impl>()) {
  impl_->loop = loop;
  impl_->options = std::move(options);
  impl_->send = std::move(send);
}

QuicAccessListener::~QuicAccessListener() {
  // 先断开回调里的 self 引用再拆连接：`Stop()` 里发出去的 CONNECTION_CLOSE 会走
  // `send`，而 `send` 可能是把数据报喂回本监听器的那条链路。
  if (!impl_->stopped) Stop("listener destroyed");
}

Result<std::shared_ptr<QuicAccessListener>> QuicAccessListener::Create(
    Loop* loop, QuicAccessOptions options, p2p::QuicSendFn send) {
  if (!send) return Error(UV_EINVAL);  // 没有出口的监听器只会在握手时静默失败
  if (options.cert_file.empty() || options.key_file.empty()) {
    // 空证书 = client-only 上下文，接不进来任何连接。这里拒绝而不是"起来但从不 accept"。
    return Error(UV_EINVAL);
  }
  if (options.max_connections == 0) return Error(UV_EINVAL);
  auto listener = std::shared_ptr<QuicAccessListener>(
      new QuicAccessListener(loop, std::move(options), std::move(send)));
  if (loop != nullptr) {
    int timer_error = 0;
    auto tick = Timer::Create(loop, &timer_error);
    if (tick != nullptr) {
      Impl* raw = listener->impl_.get();
      tick->Start(std::chrono::milliseconds(100), std::chrono::milliseconds(100),
                  [raw]() { raw->Tick(); });
      listener->impl_->tick = std::move(tick);
    }
  }
  return listener;
}

void QuicAccessListener::SetAcceptHandler(AcceptHandler handler) {
  impl_->handler = std::move(handler);
}

int QuicAccessListener::Feed(const Endpoint& from, std::span<const std::uint8_t> datagram) {
  Impl& d = *impl_;
  if (d.stopped || datagram.empty()) return 0;
  ++d.stats.datagrams_in;
  d.stats.bytes_in += datagram.size();

  const std::uint8_t first = datagram[0];
  if (IsLongHeader(first)) {
    const CidView dcid = ParseLongDcid(datagram);
    const std::string key = ToKey(dcid);
    if (!key.empty()) {
      const auto hit = d.by_cid.find(key);
      if (hit != d.by_cid.end()) {
        const int rc = hit->second->backend->FeedDatagram(from, datagram);
        d.IndexCids(hit->second);  // 握手可能刚换过 CID
        d.MaybeAccept(hit->second);
        return rc;
      }
    }
    // 表里没有：只有 Initial 才允许建新连接（Handshake/0-RTT 落到未知连接上是攻击面）。
    if (!IsInitial(first)) {
      ++d.stats.rejected_not_initial;
      return 0;
    }
    if (datagram.size() < kMinInitialBytes) {
      ++d.stats.rejected_unroutable;
      return 0;
    }
    if (d.conns.size() >= d.options.max_connections) {
      ++d.stats.rejected_over_cap;
      return 0;
    }
    const auto conn = d.CreateConn(from);
    if (conn == nullptr) {
      ++d.stats.send_errors;
      return 0;
    }
    const int rc = conn->backend->FeedDatagram(from, datagram);
    d.IndexCids(conn);
    d.MaybeAccept(conn);
    return rc;
  }

  const CidView dcid = ParseShortDcid(datagram, d.cid_len);
  const std::string key = ToKey(dcid);
  if (key.empty()) {
    ++d.stats.rejected_unroutable;
    return 0;
  }
  const auto hit = d.by_cid.find(key);
  if (hit == d.by_cid.end()) {
    ++d.stats.rejected_unroutable;
    return 0;
  }
  const int rc = hit->second->backend->FeedDatagram(from, datagram);
  d.IndexCids(hit->second);
  d.MaybeAccept(hit->second);
  return rc;
}

void QuicAccessListener::Pump() { impl_->Tick(); }

void QuicAccessListener::Impl::Tick() {
  Impl& d = *this;
  if (d.stopped) return;
  // 先推进所有连接（重传、ACK、流控），再判握手与存活：`Pump()` 期间 ready 可能刚翻真。
  for (const auto& conn : d.conns) {
    if (conn->closed) continue;
    (void)conn->backend->Pump();
    d.IndexCids(conn);
    d.MaybeAccept(conn);
  }
  d.CheckTimeouts();
  d.ReapClosed();
}

void QuicAccessListener::Stop(std::string reason) noexcept {
  Impl& d = *impl_;
  if (d.stopped) return;
  d.stopped = true;
  d.stop_reason = std::move(reason);
  if (d.tick) d.tick->Stop();
  for (const auto& conn : d.conns) {
    if (conn->closed) continue;
    conn->backend->Close();
    d.Forget(conn);
  }
  d.by_cid.clear();
  d.conns.clear();
  d.handler = nullptr;
}

bool QuicAccessListener::stopped() const noexcept { return impl_->stopped; }

std::size_t QuicAccessListener::connections() const noexcept {
  return impl_->conns.size();
}

QuicAccessListener::Stats QuicAccessListener::stats() const { return impl_->stats; }

const QuicAccessOptions& QuicAccessListener::options() const noexcept {
  return impl_->options;
}

}  // namespace signaling
}  // namespace uvpp

#endif  // UVPP_HAS_NGTCP2

// uvpp - optional multi-socket group for high-isolation / multi-NIC PCDN-P2P.
// SPDX-License-Identifier: MIT

#include <uvpp/p2p/p2p_socket_group.h>

#include <utility>

namespace uvpp {
namespace p2p {

#if defined(UVPP_HAS_P2P_MULTI_SOCKET) && UVPP_HAS_P2P_MULTI_SOCKET && \
    defined(UVPP_HAS_P2P_UDP) && UVPP_HAS_P2P_UDP

namespace {

void AddStats(UdpMainSocketStats& total, const UdpMainSocketStats& one) noexcept {
  total.datagrams += one.datagrams;
  total.stun += one.stun;
  total.binder += one.binder;
  total.probe += one.probe;
  total.negotiate += one.negotiate;
  total.kcp += one.kcp;
  total.quic += one.quic;
  total.signaling += one.signaling;
  total.too_short += one.too_short;
  total.unknown_magic += one.unknown_magic;
  total.unknown_type += one.unknown_type;
  total.malformed += one.malformed;
  total.unsupported += one.unsupported;
  total.rate_limited += one.rate_limited;
  total.per_source_limited += one.per_source_limited;
  total.dropped_no_sink += one.dropped_no_sink;
  total.recv_errors += one.recv_errors;
  total.send_calls += one.send_calls;
  total.send_failures += one.send_failures;
  total.port_rotations += one.port_rotations;
}

}  // namespace

P2pSocketGroup::P2pSocketGroup(Loop* loop, P2pSocketGroupOptions options)
    : loop_(loop), options_(std::move(options)) {}

P2pSocketGroup::~P2pSocketGroup() { Close(); }

Result<std::shared_ptr<P2pSocketGroup>> P2pSocketGroup::Create(
    Loop* loop, P2pSocketGroupOptions options) {
  if (loop == nullptr) return Error(UV_EINVAL);
  if (options.max_sockets == 0 || options.max_sockets > kP2pSocketGroupHardMaxSockets) {
    return Error(UV_EINVAL);
  }
  const bool implicit = options.sockets.empty();
  if (!implicit) {
    std::size_t controls = 0;
    for (const auto& spec : options.sockets) {
      if (spec.role == UdpSocketRole::kControl) ++controls;
    }
    if (controls != 1) return Error(UV_EINVAL);
  }
  if (options.sockets.size() > options.max_sockets) return Error(UV_ENOSPC);

  std::shared_ptr<P2pSocketGroup> group(new P2pSocketGroup(loop, std::move(options)));
  if (implicit) {
    P2pSocketSpec control;
    control.name = "control";
    control.role = UdpSocketRole::kControl;
    control.options.bind_address = Endpoint::AnyIpv4(0);
    auto added = group->AddSocketInternal(std::move(control), true);
    if (!added) return Error(added.error());
  } else {
    auto specs = std::move(group->options_.sockets);
    group->options_.sockets.clear();
    for (auto& spec : specs) {
      auto added = group->AddSocketInternal(std::move(spec), true);
      if (!added) {
        const int rc = added.error();
        group->Close();
        return Error(rc);
      }
    }
  }
  return group;
}

bool P2pSocketGroup::HasName(std::string_view name) const noexcept {
  for (const auto& e : sockets_) {
    if (e.name == name) return true;
  }
  return false;
}

bool P2pSocketGroup::HasLocalEndpoint(const Endpoint& ep) const noexcept {
  if (!ep.valid()) return false;
  for (const auto& e : sockets_) {
    if (e.socket && e.socket->local_endpoint() == ep) return true;
  }
  return false;
}

P2pSocketGroup::Entry* P2pSocketGroup::FindEntry(std::string_view name) noexcept {
  for (auto& e : sockets_) {
    if (e.name == name) return &e;
  }
  return nullptr;
}

const P2pSocketGroup::Entry* P2pSocketGroup::FindEntry(std::string_view name) const noexcept {
  for (const auto& e : sockets_) {
    if (e.name == name) return &e;
  }
  return nullptr;
}

std::string P2pSocketGroup::MakeName(UdpSocketRole role) const {
  const std::string base = role == UdpSocketRole::kControl   ? "control"
                           : role == UdpSocketRole::kData    ? "data"
                                                             : "aux";
  if (!HasName(base)) return base;
  for (std::uint64_t i = 1;; ++i) {
    std::string candidate = base + "-" + std::to_string(i);
    if (!HasName(candidate)) return candidate;
  }
}

std::size_t P2pSocketGroup::role_count(UdpSocketRole role) const noexcept {
  std::size_t n = 0;
  for (const auto& e : sockets_) {
    if (e.role == role) ++n;
  }
  return n;
}

std::shared_ptr<UdpMainSocket> P2pSocketGroup::Control() const noexcept {
  return SocketFor(UdpSocketRole::kControl);
}

std::shared_ptr<UdpMainSocket> P2pSocketGroup::SocketFor(UdpSocketRole role,
                                                        std::size_t index) const noexcept {
  std::size_t seen = 0;
  for (const auto& e : sockets_) {
    if (e.role != role) continue;
    if (seen == index) return e.socket;
    ++seen;
  }
  return nullptr;
}

std::shared_ptr<UdpMainSocket> P2pSocketGroup::Find(std::string_view name) const noexcept {
  const auto* e = FindEntry(name);
  return e ? e->socket : nullptr;
}

Result<std::shared_ptr<UdpMainSocket>> P2pSocketGroup::AddSocketInternal(
    P2pSocketSpec spec, bool required_control) {
  if (closed_) return Error(UV_EBUSY);
  if (spec.role == UdpSocketRole::kControl) {
    if (!required_control || role_count(UdpSocketRole::kControl) != 0) {
      return Error(UV_EINVAL);
    }
  }
  if (sockets_.size() >= options_.max_sockets) return Error(UV_ENOSPC);

  std::string name = spec.name.empty() ? MakeName(spec.role) : std::move(spec.name);
  if (name.empty() || HasName(name)) return Error(UV_EEXIST);

  // Preserve the user's per-socket callback and group callback, but invoke
  // them only after the socket passed endpoint-collision validation.
  auto per_socket_selected = std::move(spec.options.on_port_selected);
  spec.options.on_port_selected = nullptr;
  if (!spec.options.observer && options_.observer) {
    spec.options.observer = options_.observer;
  }

  auto bound = UdpMainSocket::Create(loop_, std::move(spec.options));
  if (!bound) return Error(bound.error());
  std::shared_ptr<UdpMainSocket> socket = *bound;
  if (HasLocalEndpoint(socket->local_endpoint())) {
    socket->Close();
    return Error(UV_EADDRINUSE);
  }

  sockets_.push_back(Entry{std::move(name), spec.role, socket});
  // Copy before invoking user callbacks: a callback may add another socket,
  // which can reallocate sockets_ and invalidate references into it.
  const std::string selected_name = sockets_.back().name;
  const UdpSocketRole selected_role = sockets_.back().role;
  const std::uint16_t port = socket->port();
  if (per_socket_selected) per_socket_selected(port);
  if (options_.on_port_selected) {
    options_.on_port_selected(selected_name, selected_role, port);
  }
  return socket;
}

Result<std::shared_ptr<UdpMainSocket>> P2pSocketGroup::AddSocket(P2pSocketSpec spec) {
  if (closed_) return Error(UV_EBUSY);
  if (spec.role == UdpSocketRole::kControl) return Error(UV_EINVAL);
  return AddSocketInternal(std::move(spec), false);
}

Result<void> P2pSocketGroup::RemoveSocket(std::string_view name) {
  if (closed_) return Error(UV_EBUSY);
  for (auto it = sockets_.begin(); it != sockets_.end(); ++it) {
    if (it->name != name) continue;
    if (it->role == UdpSocketRole::kControl) return Error(UV_EBUSY);
    if (it->socket) it->socket->Close();
    sockets_.erase(it);
    return Result<void>{};
  }
  return Error(UV_ENOENT);
}

Result<void> P2pSocketGroup::SetStunSink(std::string_view name, UvnpDatagramSink sink) {
  auto* entry = FindEntry(name);
  if (!entry || !entry->socket) return Error(UV_ENOENT);
  entry->socket->SetStunSink(std::move(sink));
  return Result<void>{};
}

Result<void> P2pSocketGroup::SetSignalingSink(std::string_view name, UvnpDatagramSink sink) {
  auto* entry = FindEntry(name);
  if (!entry || !entry->socket) return Error(UV_ENOENT);
  entry->socket->SetSignalingSink(std::move(sink));
  return Result<void>{};
}

Result<void> P2pSocketGroup::SetSink(std::string_view name, UvnpMsgType type,
                                     UvnpDatagramSink sink) {
  auto* entry = FindEntry(name);
  if (!entry || !entry->socket) return Error(UV_ENOENT);
  entry->socket->SetSink(type, std::move(sink));
  return Result<void>{};
}

int P2pSocketGroup::SendRaw(std::string_view name, const Endpoint& to, std::string_view data) {
  auto* entry = FindEntry(name);
  if (!entry || !entry->socket) return UV_ENOENT;
  return entry->socket->SendRaw(to, data);
}

int P2pSocketGroup::SendPrivate(std::string_view name, const Endpoint& to, UvnpMsgType type,
                                std::uint64_t session_id, std::uint16_t flags,
                                std::span<const std::uint8_t> body) {
  auto* entry = FindEntry(name);
  if (!entry || !entry->socket) return UV_ENOENT;
  return entry->socket->SendPrivate(to, type, session_id, flags, body);
}

int P2pSocketGroup::SendPacket(std::string_view name, const Endpoint& to,
                               std::string_view packet) {
  auto* entry = FindEntry(name);
  if (!entry || !entry->socket) return UV_ENOENT;
  return entry->socket->SendPacket(to, packet);
}

P2pSocketGroupStats P2pSocketGroup::stats() const {
  P2pSocketGroupStats out;
  out.socket_count = sockets_.size();
  out.sockets.reserve(sockets_.size());
  for (const auto& e : sockets_) {
    P2pSocketStatsEntry entry;
    entry.name = e.name;
    entry.role = e.role;
    if (e.socket) entry.stats = e.socket->stats();
    AddStats(out.total, entry.stats);
    out.sockets.push_back(std::move(entry));
  }
  return out;
}

void P2pSocketGroup::Close() {
  if (closed_) return;
  for (auto& e : sockets_) {
    if (e.socket) e.socket->Close();
  }
  sockets_.clear();
  closed_ = true;
}

#endif  // UVPP_HAS_P2P_MULTI_SOCKET && UVPP_HAS_P2P_UDP

}  // namespace p2p
}  // namespace uvpp

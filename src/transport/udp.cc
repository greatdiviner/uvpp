// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/transport/udp.h>

#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <uvpp/core/detail/stream_state.h>
#include <uvpp/core/error.h>
#include <uvpp/core/loop.h>

namespace uvpp {
namespace {

/// One in-flight uv_udp_send() request; freed when libuv reports completion
/// (UV_ECANCELED included - closing the socket cancels pending sends).
struct SendRequest {
  uv_udp_send_t request{};
  std::string data;
  std::function<void(int)> callback;
};

constexpr std::size_t kMinRecvBuffer = 1024;
constexpr std::size_t kDefaultRecvBuffer = 64 * 1024;

struct UdpCore : HandleCore {
  uv_udp_t udp{};
  std::function<void(int, const Endpoint&, std::string_view)> recv_callback;
  std::vector<char> recv_buffer;
  std::size_t recv_buffer_size = kDefaultRecvBuffer;
  Endpoint scratch;  // reused as the "from" of every datagram
};

}  // namespace

std::shared_ptr<Udp> Udp::Create(Loop* loop, int* error) {
  detail::StoreError(error, 0);
  if (loop == nullptr) {
    detail::StoreError(error, UV_EINVAL);
    return nullptr;
  }
  std::shared_ptr<Udp> udp(new Udp(loop, error));
  if (udp->core() == nullptr) {
    return nullptr;
  }
  return udp;
}

Udp::Udp(Loop* loop, int* error) noexcept : Handle(loop, HandleType::kUdp, new UdpCore()) {
  auto* core = core_as<UdpCore>();
  const int rc = uv_udp_init(loop->raw(), &core->udp);
  if (rc < 0) {
    detail::StoreError(error, rc);
    AbortInit();
    return;
  }
  detail::AttachNode(core, reinterpret_cast<uv_handle_t*>(&core->udp));
}

int Udp::Bind(const Endpoint& local, unsigned flags) {
  auto* core = core_as<UdpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  if (!local.valid()) {
    return UV_EINVAL;
  }
  return uv_udp_bind(&core->udp, local.raw(), flags);
}

int Udp::Connect(const Endpoint& remote) {
  auto* core = core_as<UdpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  if (!remote.valid()) {
    return UV_EINVAL;
  }
  return uv_udp_connect(&core->udp, remote.raw());
}

int Udp::RecvStart(RecvCallback on_recv) {
  auto* core = core_as<UdpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }

  if (core->recv_buffer_size < kMinRecvBuffer) {
    core->recv_buffer_size = kMinRecvBuffer;
  }
  if (core->recv_buffer.size() < core->recv_buffer_size) {
    core->recv_buffer.resize(core->recv_buffer_size);
  }

  {
    std::lock_guard<std::mutex> lock(core->mutex);
    core->recv_callback = std::move(on_recv);
  }

  return uv_udp_recv_start(&core->udp, &Udp::OnAlloc, &Udp::OnRecv);
}

void Udp::RecvStop() {
  auto* core = core_as<UdpCore>();
  if (core == nullptr) {
    return;
  }
  uv_udp_recv_stop(&core->udp);
}

void Udp::OnAlloc(uv_handle_t* handle, std::size_t suggested_size, uv_buf_t* buf) {
  auto* core = static_cast<UdpCore*>(handle->data);

  std::size_t want = core->recv_buffer_size;
  if (want < kMinRecvBuffer) {
    want = kMinRecvBuffer;
  }
  if (suggested_size > want && suggested_size <= 256 * 1024) {
    want = suggested_size;
  }
  if (core->recv_buffer.size() < want) {
    core->recv_buffer.resize(want);
  }

  buf->base = core->recv_buffer.data();
  // uv_buf_t::len is a 32 bit unsigned on Windows and size_t elsewhere.
  buf->len = static_cast<unsigned>(core->recv_buffer.size() > 0xFFFFFFFFu
                                       ? 0xFFFFFFFFu
                                       : core->recv_buffer.size());
}

void Udp::OnRecv(uv_udp_t* handle, ssize_t nread, const uv_buf_t* buf, const sockaddr* addr,
                 unsigned flags) {
  auto* core = static_cast<UdpCore*>(handle->data);

  // nread == 0 && addr == nullptr: nothing to read (EAGAIN after a spurious
  // wakeup). nread == 0 with an address is a valid empty datagram.
  if (nread == 0 && addr == nullptr) {
    return;
  }

  std::function<void(int, const Endpoint&, std::string_view)> callback;
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    callback = core->recv_callback;
  }
  if (!callback) {
    return;
  }

  if (nread < 0) {
    callback(static_cast<int>(nread), Endpoint(), std::string_view());
    return;
  }

  core->scratch = Endpoint();
  if (addr != nullptr) {
    Endpoint::FromSockaddr(addr, addr->sa_family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6),
                           &core->scratch);
  }

  const int status = (flags & UV_UDP_PARTIAL) != 0 ? UV_EMSGSIZE : 0;
  callback(status, core->scratch, std::string_view(buf->base, static_cast<std::size_t>(nread)));
}

int Udp::Send(std::string_view data, SendCallback done) {
  auto* core = core_as<UdpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  if (core->close_requested.load(std::memory_order_acquire)) {
    return UV_ECANCELED;
  }

  auto* request = new SendRequest();
  request->data.assign(data.data(), data.size());
  request->callback = std::move(done);

  uv_buf_t buf = uv_buf_init(request->data.empty() ? const_cast<char*>("") : &request->data[0],
                             static_cast<unsigned>(request->data.size()));

  // nullptr address: "the connected peer".
  const int rc = uv_udp_send(&request->request, &core->udp, &buf, 1, nullptr, &Udp::OnSend);
  if (rc < 0) {
    delete request;
  }
  return rc;
}

int Udp::SendTo(const Endpoint& to, std::string_view data, SendCallback done) {
  auto* core = core_as<UdpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  if (!to.valid()) {
    return UV_EINVAL;
  }
  if (core->close_requested.load(std::memory_order_acquire)) {
    return UV_ECANCELED;
  }

  auto* request = new SendRequest();
  request->data.assign(data.data(), data.size());
  request->callback = std::move(done);

  uv_buf_t buf = uv_buf_init(request->data.empty() ? const_cast<char*>("") : &request->data[0],
                             static_cast<unsigned>(request->data.size()));

  const int rc = uv_udp_send(&request->request, &core->udp, &buf, 1, to.raw(), &Udp::OnSend);
  if (rc < 0) {
    delete request;
  }
  return rc;
}

int Udp::TrySend(const Endpoint& to, std::string_view data) {
  auto* core = core_as<UdpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  if (!to.valid()) {
    return UV_EINVAL;
  }
  uv_buf_t buf = uv_buf_init(const_cast<char*>(data.data()), static_cast<unsigned>(data.size()));
  return uv_udp_try_send(&core->udp, &buf, 1, to.raw());
}

int Udp::TrySend(std::string_view data) {
  auto* core = core_as<UdpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  uv_buf_t buf = uv_buf_init(const_cast<char*>(data.data()), static_cast<unsigned>(data.size()));
  return uv_udp_try_send(&core->udp, &buf, 1, nullptr);
}

void Udp::OnSend(uv_udp_send_t* request, int status) {
  std::unique_ptr<SendRequest> holder(reinterpret_cast<SendRequest*>(request));
  if (holder->callback) {
    holder->callback(status);
  }
}

int Udp::SetBroadcast(bool enable) {
  auto* core = core_as<UdpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  return uv_udp_set_broadcast(&core->udp, enable ? 1 : 0);
}

int Udp::SetTtl(int ttl) {
  auto* core = core_as<UdpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  return uv_udp_set_ttl(&core->udp, ttl);
}

int Udp::SetMulticastTtl(int ttl) {
  auto* core = core_as<UdpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  return uv_udp_set_multicast_ttl(&core->udp, ttl);
}

int Udp::SetMulticastLoop(bool enable) {
  auto* core = core_as<UdpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  return uv_udp_set_multicast_loop(&core->udp, enable ? 1 : 0);
}

namespace {

/// "239.255.0.1" / "ff02::1": uv_udp_set_membership wants a bare address, while
/// Endpoint::ToString() carries a port and brackets IPv6.
int NumericHost(const Endpoint& endpoint, std::string* out) {
  if (!endpoint.valid()) {
    return UV_EINVAL;
  }
  char buffer[64];
  int rc = UV_EINVAL;
  if (endpoint.family() == AF_INET) {
    sockaddr_in in{};
    std::memcpy(&in, endpoint.raw(), sizeof(in));
    rc = uv_ip4_name(&in, buffer, sizeof(buffer));
  } else if (endpoint.family() == AF_INET6) {
    sockaddr_in6 in6{};
    std::memcpy(&in6, endpoint.raw(), sizeof(in6));
    rc = uv_ip6_name(&in6, buffer, sizeof(buffer));
  }
  if (rc != 0) {
    return rc;
  }
  out->assign(buffer);
  return 0;
}

}  // namespace

int Udp::JoinMulticastGroup(const Endpoint& group, const std::string& interface_address) {
  auto* core = core_as<UdpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  std::string address;
  const int rc = NumericHost(group, &address);
  if (rc != 0) {
    return rc;
  }
  return uv_udp_set_membership(&core->udp, address.c_str(),
                               interface_address.empty() ? nullptr : interface_address.c_str(),
                               UV_JOIN_GROUP);
}

int Udp::LeaveMulticastGroup(const Endpoint& group, const std::string& interface_address) {
  auto* core = core_as<UdpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  std::string address;
  const int rc = NumericHost(group, &address);
  if (rc != 0) {
    return rc;
  }
  return uv_udp_set_membership(&core->udp, address.c_str(),
                               interface_address.empty() ? nullptr : interface_address.c_str(),
                               UV_LEAVE_GROUP);
}

int Udp::SetMulticastInterface(const std::string& interface_address) {
  auto* core = core_as<UdpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  return uv_udp_set_multicast_interface(
      &core->udp, interface_address.empty() ? nullptr : interface_address.c_str());
}

int Udp::SetKernelSendBufferSize(std::size_t bytes) {
  auto* core = core_as<UdpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  return detail::StreamSetKernelBuffer(reinterpret_cast<uv_handle_t*>(&core->udp), true, bytes);
}

int Udp::SetKernelRecvBufferSize(std::size_t bytes) {
  auto* core = core_as<UdpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  return detail::StreamSetKernelBuffer(reinterpret_cast<uv_handle_t*>(&core->udp), false, bytes);
}

std::size_t Udp::SendQueueSize() const {
  auto* core = core_as<UdpCore>();
  if (core == nullptr) {
    return 0;
  }
  return core->udp.send_queue_size;
}

std::size_t Udp::SendQueueCount() const {
  auto* core = core_as<UdpCore>();
  if (core == nullptr) {
    return 0;
  }
  return core->udp.send_queue_count;
}

int Udp::SetOptions(const SocketOptions& options, SocketOptionsReport* report) {
  uv_os_sock_t socket = static_cast<uv_os_sock_t>(0);
  const int rc = NativeSocket(&socket);
  if (rc < 0) {
    if (report != nullptr) {
      *report = SocketOptionsReport{};
    }
    return rc;
  }
  return ApplySocketOptions(socket, options, report);
}

int Udp::NativeSocket(uv_os_sock_t* socket) const noexcept {
  if (socket == nullptr) {
    return UV_EINVAL;
  }
  uv_os_fd_t fd = static_cast<uv_os_fd_t>(0);
  const int rc = Fileno(&fd);
  if (rc < 0) {
    return rc;
  }
#if defined(_WIN32)
  *socket = reinterpret_cast<uv_os_sock_t>(fd);
#else
  *socket = static_cast<uv_os_sock_t>(fd);
#endif
  return 0;
}

void Udp::SetRecvBufferSize(std::size_t bytes) {
  auto* core = core_as<UdpCore>();
  if (core == nullptr) {
    return;
  }
  core->recv_buffer_size = bytes < kMinRecvBuffer ? kMinRecvBuffer : bytes;
  if (core->recv_buffer.size() < core->recv_buffer_size) {
    core->recv_buffer.resize(core->recv_buffer_size);
  }
}

Endpoint Udp::Local() const {
  auto* core = core_as<UdpCore>();
  if (core == nullptr) {
    return Endpoint();
  }
  sockaddr_storage storage{};
  int length = static_cast<int>(sizeof(storage));
  if (uv_udp_getsockname(&core->udp, reinterpret_cast<sockaddr*>(&storage), &length) != 0) {
    return Endpoint();
  }
  Endpoint endpoint;
  if (Endpoint::FromSockaddr(reinterpret_cast<const sockaddr*>(&storage),
                             static_cast<unsigned>(length), &endpoint) < 0) {
    return Endpoint();
  }
  return endpoint;
}

Endpoint Udp::Remote() const {
  auto* core = core_as<UdpCore>();
  if (core == nullptr) {
    return Endpoint();
  }
  sockaddr_storage storage{};
  int length = static_cast<int>(sizeof(storage));
  if (uv_udp_getpeername(&core->udp, reinterpret_cast<sockaddr*>(&storage), &length) != 0) {
    return Endpoint();
  }
  Endpoint endpoint;
  if (Endpoint::FromSockaddr(reinterpret_cast<const sockaddr*>(&storage),
                             static_cast<unsigned>(length), &endpoint) < 0) {
    return Endpoint();
  }
  return endpoint;
}

}  // namespace uvpp

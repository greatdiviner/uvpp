// The datagram layer: a UDP endpoint that dispatches each datagram to a handler,
// and the client side that sends one and waits for the reply.
//
// UDP has no connection and no session, so it gets its own pair instead of being
// forced into `StreamServer`/`StreamClient`: `DatagramServer` owns the bound
// socket plus an in-flight ceiling, `DatagramClient` owns the reply queue. The
// suffix says the same thing it says everywhere else - Server is the accepting
// half, Client is the outgoing half - and the prefix says "messages, not bytes".
//
// SPDX-License-Identifier: MIT
#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include <uvpp/endpoint.h>
#include <uvpp/go.h>
#include <uvpp/task.h>
#include <uvpp/udp.h>

namespace uvpp {

struct DatagramServerPolicy {
  /// Datagrams being handled at once. Beyond it a datagram is dropped (and
  /// counted) rather than queued: a queue in front of an overloaded handler only
  /// adds latency to work that is already going to be stale.
  std::size_t max_inflight = 64;
};

/// One bound UDP socket, one handler per datagram.
///
///     auto server = uvpp::DatagramServer::Listen(loop, Endpoint::AnyIpv4(5353),
///                                                Handler);
///     UVPP_GO(loop, (*server)->Serve());   // 收到 Shutdown() 才返回
///
/// The handler gets the payload **by value-ish** (`std::string_view` that is only
/// valid during the call) plus the sender; anything that outlives the call must be
/// copied by the handler. Replies go through `socket()->SendTo(...)`.
class UVPP_API DatagramServer final : public std::enable_shared_from_this<DatagramServer> {
 public:
  using Handler = std::function<Task<void>(const Endpoint& from, std::string_view payload)>;

  static Result<std::shared_ptr<DatagramServer>> Listen(Loop* loop, const Endpoint& local,
                                                        Handler handler,
                                                        DatagramServerPolicy policy = {});

  DatagramServer(const DatagramServer&) = delete;
  DatagramServer& operator=(const DatagramServer&) = delete;
  ~DatagramServer();

  /// Starts receiving. Returns when `Shutdown()`/`Close()` is called, or
  /// `UV_ECANCELED` when the token fires. `UV_EALREADY` if a `Serve` is already
  /// running, `UV_EOF` if the server was already stopped.
  Task<Result<void>> Serve(CancelToken token = {});

  /// Stops receiving. Datagrams already dispatched run to completion.
  void Shutdown() noexcept;
  /// Stops receiving and closes the socket (in-flight handlers see a dead socket).
  void Close() noexcept;

  Udp* socket() const noexcept { return socket_.get(); }
  Loop* loop() const noexcept { return loop_; }
  const Endpoint& local_endpoint() const noexcept { return local_; }

  std::size_t datagrams() const noexcept { return datagrams_; }
  std::size_t dropped() const noexcept { return dropped_; }
  std::size_t inflight() const noexcept { return inflight_; }
  /// See `StreamServer::serving()`: derived from "not stopped", not remembered.
  bool serving() const noexcept { return serving_.load() && !stopping_.load(); }

 private:
  DatagramServer(Loop* loop, std::shared_ptr<Udp> socket, Endpoint local, Handler handler,
                 DatagramServerPolicy policy);

  void OnDatagram(const Endpoint& from, std::string payload);
  Task<void> Handle(Endpoint from, std::string payload);

  Loop* loop_ = nullptr;
  std::shared_ptr<Udp> socket_;
  Endpoint local_;
  Handler handler_;
  DatagramServerPolicy policy_;
  std::shared_ptr<Channel<int>> stop_;
  std::size_t datagrams_ = 0;
  std::size_t dropped_ = 0;
  std::size_t inflight_ = 0;
  std::atomic<bool> serving_{false};
  std::atomic<bool> stopping_{false};
};

struct DatagramClientPolicy {
  /// Replies buffered before the client starts dropping them. A request takes one
  /// out; anything unsolicited has to fit here.
  std::size_t reply_queue = 64;
  /// Default per-request timeout.
  std::chrono::milliseconds timeout{1000};
};

/// The outgoing half: send a datagram, wait for the answer.
///
///     auto client = uvpp::DatagramClient::Create(loop);
///     auto reply = co_await (*client)->Request(server, "ping", 500ms);
///
/// One `Request` at a time is the intended shape (that is what a DNS-style
/// exchange looks like). Concurrent requests are allowed and answers are matched
/// by sender, but two requests to the same peer are indistinguishable.
class UVPP_API DatagramClient final : public std::enable_shared_from_this<DatagramClient> {
 public:
  static Result<std::shared_ptr<DatagramClient>> Create(Loop* loop,
                                                        DatagramClientPolicy policy = {});

  DatagramClient(const DatagramClient&) = delete;
  DatagramClient& operator=(const DatagramClient&) = delete;
  ~DatagramClient();

  /// Sends |payload| to |to| and returns the first datagram that arrives from it.
  /// `UV_ETIMEDOUT` when nothing arrives in time, `UV_ECANCELED` on the token.
  Task<Result<std::string>> Request(const Endpoint& to, std::string_view payload,
                                    std::chrono::milliseconds timeout, CancelToken token = {});
  Task<Result<std::string>> Request(const Endpoint& to, std::string_view payload,
                                    CancelToken token = {}) {
    return Request(to, payload, policy_.timeout, token);
  }

  /// Fire and forget (delivery still goes through the loop).
  int SendTo(const Endpoint& to, std::string_view payload);
  /// The local address the socket got when it first sent (0.0.0.0:0 before that).
  Endpoint local_endpoint() const;

  Udp* socket() const noexcept { return socket_.get(); }
  Loop* loop() const noexcept { return loop_; }
  const DatagramClientPolicy& policy() const noexcept { return policy_; }

 private:
  struct Incoming {
    Endpoint from;
    std::string payload;
  };

  DatagramClient(Loop* loop, std::shared_ptr<Udp> socket, DatagramClientPolicy policy);

  Loop* loop_ = nullptr;
  std::shared_ptr<Udp> socket_;
  DatagramClientPolicy policy_;
  std::shared_ptr<Channel<Incoming>> replies_;
  bool receiving_ = false;
};

}  // namespace uvpp

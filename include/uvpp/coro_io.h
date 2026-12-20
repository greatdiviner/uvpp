// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/export.h>
#include <uvpp/endpoint.h>
#include <uvpp/pipe.h>
#include <uvpp/resolve.h>
#include <uvpp/task.h>
#include <uvpp/tcp.h>

#include <coroutine>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace uvpp {

/// One read from a stream: |status| == 0 means bytes arrived, UV_EOF means the
/// peer closed, anything else is an error. |data| is a copy of the chunk libuv
/// handed us (the original buffer is only valid during the callback).
struct ReadResult {
  int status = 0;
  std::string data;
};

/// Result of Lookup().
struct ResolveResult {
  int status = 0;
  std::vector<Address> addresses;
};

/// `co_await ConnectTo(tcp, Endpoint::FromString("127.0.0.1:80"))` -> 0 or a
/// negative libuv code. The awaiter lives in the coroutine frame, so the libuv
/// request cannot outlive it.
class UVPP_API TcpConnectAwaiter {
 public:
  TcpConnectAwaiter(Tcp* tcp, Endpoint remote) noexcept;

  bool await_ready() const noexcept { return tcp_ == nullptr; }
  bool await_suspend(std::coroutine_handle<> handle);
  int await_resume() const noexcept { return status_; }

 private:
  Tcp* tcp_ = nullptr;
  Endpoint remote_;
  std::coroutine_handle<> handle_{};
  int status_ = 0;
  bool suspended_ = false;
  bool completed_ = false;
};

inline TcpConnectAwaiter ConnectTo(Tcp* tcp, Endpoint remote) noexcept {
  return TcpConnectAwaiter(tcp, std::move(remote));
}

/// Same for uvpp::Pipe (Unix domain socket / Windows named pipe).
class UVPP_API PipeConnectAwaiter {
 public:
  PipeConnectAwaiter(Pipe* pipe, std::string name);

  bool await_ready() const noexcept { return pipe_ == nullptr; }
  bool await_suspend(std::coroutine_handle<> handle);
  int await_resume() const noexcept { return status_; }

 private:
  Pipe* pipe_ = nullptr;
  std::string name_;
  std::coroutine_handle<> handle_{};
  int status_ = 0;
  bool suspended_ = false;
  bool completed_ = false;
};

inline PipeConnectAwaiter ConnectPipe(Pipe* pipe, std::string name) {
  return PipeConnectAwaiter(pipe, std::move(name));
}

/// `co_await WriteTo(tcp, payload)` -> 0 when the whole buffer was accepted.
///
/// |payload| only has to live until the co_await statement finishes: Write()
/// copies it before returning. Works for Tcp and Pipe (both have the same
/// Write/ReadStart shape).
template <class Stream>
class StreamWriteAwaiter {
 public:
  StreamWriteAwaiter(Stream* stream, std::string_view payload) noexcept
      : stream_(stream), payload_(payload) {
    if (stream_ == nullptr) {
      status_ = UV_EINVAL;
    }
  }

  bool await_ready() const noexcept { return stream_ == nullptr; }

  bool await_suspend(std::coroutine_handle<> handle) {
    if (stream_ == nullptr) {
      return false;
    }
    handle_ = handle;
    const int rc = stream_->Write(payload_, [this](int status) {
      status_ = status;
      completed_ = true;
      if (suspended_) {
        handle_.resume();
      }
    });
    if (rc < 0) {
      status_ = rc;
      return false;
    }
    if (completed_) {
      return false;  // libuv finished inside Write(): nothing to suspend for
    }
    suspended_ = true;
    return true;
  }

  int await_resume() const noexcept { return status_; }

 private:
  Stream* stream_ = nullptr;
  std::string_view payload_;
  std::coroutine_handle<> handle_{};
  int status_ = 0;
  bool suspended_ = false;
  bool completed_ = false;
};

template <class Stream>
inline StreamWriteAwaiter<Stream> WriteTo(Stream* stream, std::string_view payload) noexcept {
  return StreamWriteAwaiter<Stream>(stream, payload);
}

/// `co_await ReadFrom(tcp)` -> one chunk, then ReadStop() and resume.
///
/// One chunk, not "until EOF": that is what the underlying socket does, and it
/// keeps backpressure in the caller's hands. Loop for more:
///
///     for (;;) {
///       ReadResult r = co_await ReadFrom(tcp);
///       if (r.status == UV_EOF) break;
///       if (r.status < 0) co_return;
///       handle(r.data);
///     }
template <class Stream>
class StreamReadAwaiter {
 public:
  explicit StreamReadAwaiter(Stream* stream) noexcept : stream_(stream) {
    if (stream_ == nullptr) {
      result_.status = UV_EINVAL;
    }
  }

  bool await_ready() const noexcept { return stream_ == nullptr; }

  bool await_suspend(std::coroutine_handle<> handle) {
    if (stream_ == nullptr) {
      return false;
    }
    handle_ = handle;
    const int rc = stream_->ReadStart([this](int status, std::string_view data) {
      result_.status = status;
      result_.data.assign(data.data(), data.size());
      stream_->ReadStop();  // one chunk per co_await
      completed_ = true;
      if (suspended_) {
        handle_.resume();
      }
    });
    if (rc < 0) {
      result_.status = rc;
      return false;
    }
    if (completed_) {
      return false;
    }
    suspended_ = true;
    return true;
  }

  ReadResult await_resume() { return std::move(result_); }

 private:
  Stream* stream_ = nullptr;
  ReadResult result_;
  std::coroutine_handle<> handle_{};
  bool suspended_ = false;
  bool completed_ = false;
};

template <class Stream>
inline StreamReadAwaiter<Stream> ReadFrom(Stream* stream) noexcept {
  return StreamReadAwaiter<Stream>(stream);
}

#if defined(UVPP_HAS_DNS)
/// `co_await Lookup(resolver, "example.com", "443")`.
///
/// Forward lookups only; use Resolver::Reverse() for PTR, which always goes
/// through the thread pool (see resolve.h).
class UVPP_API ResolveAwaiter {
 public:
  ResolveAwaiter(Resolver* resolver, std::string host, std::string service);

  bool await_ready() const noexcept { return resolver_ == nullptr; }
  bool await_suspend(std::coroutine_handle<> handle);
  ResolveResult await_resume() { return std::move(result_); }

 private:
  Resolver* resolver_ = nullptr;
  std::string host_;
  std::string service_;
  std::coroutine_handle<> handle_{};
  ResolveResult result_;
  std::shared_ptr<ResolveRequest> request_;
  bool suspended_ = false;
  bool completed_ = false;
};

inline ResolveAwaiter Lookup(Resolver* resolver, std::string host, std::string service) {
  return ResolveAwaiter(resolver, std::move(host), std::move(service));
}
#endif  // UVPP_HAS_DNS

}  // namespace uvpp

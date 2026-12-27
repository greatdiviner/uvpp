// uvpp - store::postgres connection (non-blocking connect + query loop).
//
// SPDX-License-Identifier: MIT

#include <uvpp/store/postgres/pg_connection.h>

#include <libpq-fe.h>

#include <uvpp/core/error.h>

namespace uvpp {
namespace store {
namespace postgres {

const char* ConnStateName(ConnState state) noexcept {
  switch (state) {
    case ConnState::kIdle:
      return "idle";
    case ConnState::kConnecting:
      return "connecting";
    case ConnState::kSession:
      return "session";
    case ConnState::kReady:
      return "ready";
    case ConnState::kPoisoned:
      return "poisoned";
  }
  return "idle";
}

// PG1 骨架：建连状态机（PQconnectStartParams / PQconnectPoll + uv_poll）在 PG2 落地，
// 执行循环（PQflush 三态 / PQconsumeInput / PQgetResult 到 NULL）在 PG1 之后的第一批
// 数据面工作里落地。骨架期所有入口都返回 UV_ENOTSUP，绝不返回"看起来成功"的空结果。
struct Connection::Impl {
  Loop* loop = nullptr;
  ConnectionOptions options;
  ConnState state = ConnState::kIdle;
  PgConn* handle = nullptr;
  int socket = -1;
};

Connection::Connection(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

Connection::~Connection() { Close(); }

Task<Result<std::shared_ptr<Connection>>> Connection::Create(Loop* loop, ConnectionOptions options,
                                                            CancelToken token) {
  (void)loop;
  (void)options;
  (void)token;
  co_return Error(UV_ENOTSUP);
}

Loop* Connection::loop() const noexcept { return impl_ ? impl_->loop : nullptr; }

const ConnectionOptions& Connection::options() const noexcept {
  static const ConnectionOptions kEmpty;
  return impl_ ? impl_->options : kEmpty;
}

ConnState Connection::state() const noexcept {
  return impl_ ? impl_->state : ConnState::kIdle;
}

bool Connection::healthy() const noexcept { return state() == ConnState::kReady; }

Task<Result<QueryResult>> Connection::Execute(const Query& query, CancelToken token) {
  (void)query;
  (void)token;
  co_return Error(UV_ENOTSUP);
}

void Connection::Close() noexcept {
  if (!impl_) return;
  impl_->state = ConnState::kIdle;
}

void Connection::Poison() noexcept {
  if (impl_) impl_->state = ConnState::kPoisoned;
}

int Connection::transaction_status() const noexcept { return PQTRANS_UNKNOWN; }

PgConn* Connection::handle() const noexcept { return impl_ ? impl_->handle : nullptr; }

}  // namespace postgres
}  // namespace store
}  // namespace uvpp

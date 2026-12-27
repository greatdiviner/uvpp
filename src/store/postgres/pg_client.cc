// uvpp - store::postgres client facade.
//
// SPDX-License-Identifier: MIT

#include <uvpp/store/postgres/pg_client.h>

#include <uvpp/core/error.h>

namespace uvpp {
namespace store {
namespace postgres {

// PG1 骨架：门面本身只是"选项 → 池"的一层装配，真正的装配逻辑随 PG5（池）落地。
struct Client::Impl {
  Loop* loop = nullptr;
  ClientOptions options;
  std::shared_ptr<Pool> pool;
};

Client::Client(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

Client::~Client() = default;

Result<std::shared_ptr<Client>> Client::Create(Loop* loop, ClientOptions options) {
  (void)loop;
  (void)options;
  return Error(UV_ENOTSUP);
}

Loop* Client::loop() const noexcept { return impl_ ? impl_->loop : nullptr; }

const ClientOptions& Client::options() const noexcept {
  static const ClientOptions kEmpty;
  return impl_ ? impl_->options : kEmpty;
}

Pool& Client::pool() { return *impl_->pool; }

Task<Result<QueryResult>> Client::Execute(const Query& query, CancelToken token) {
  (void)query;
  (void)token;
  co_return Error(UV_ENOTSUP);
}

Task<Result<Lease>> Client::Acquire(CancelToken token) {
  (void)token;
  co_return Error(UV_ENOTSUP);
}

void Client::Close() noexcept {
  if (impl_ && impl_->pool) impl_->pool->Close();
}

}  // namespace postgres
}  // namespace store
}  // namespace uvpp

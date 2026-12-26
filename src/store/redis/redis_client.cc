// uvpp - store::redis Client implementation (任务书 §15/§16/§17).
//
// SPDX-License-Identifier: MIT

#include <uvpp/store/redis/redis_client.h>

#include <uvpp/core/loop.h>
#include <uvpp/store/redis/redis_error.h>

#include <chrono>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace uvpp {
namespace store {
namespace redis {

namespace {

const char* KindName(ErrorKind kind) noexcept {
  switch (kind) {
    case ErrorKind::kGeneric: return "generic";
    case ErrorKind::kAuth: return "auth";
    case ErrorKind::kWrongType: return "wrongtype";
    case ErrorKind::kNoScript: return "noscript";
    case ErrorKind::kBusy: return "busy";
    case ErrorKind::kOom: return "oom";
    case ErrorKind::kReadOnly: return "readonly";
    case ErrorKind::kMoved: return "moved";
    case ErrorKind::kAsk: return "ask";
    case ErrorKind::kTryAgain: return "tryagain";
    case ErrorKind::kCrossSlot: return "crossslot";
    case ErrorKind::kUnknownCommand: return "unknown_command";
  }
  return "generic";
}

void EmitPoolGauges(const std::shared_ptr<metrics::MetricSink>& sink, const Pool& pool) {
  if (!sink) return;
  sink->OnGauge("redis.pool.idle", static_cast<double>(pool.idle()), {}, {});
  sink->OnGauge("redis.pool.total", static_cast<double>(pool.total()), {}, {});
}

void EmitCommandMetrics(const std::shared_ptr<metrics::MetricSink>& sink, const Command& command,
                        const Reply* reply, int error, double latency_us) {
  if (!sink) return;
  std::string labels("op=");
  labels.append(command.Arg(0).data(), command.Arg(0).size());
  sink->OnCounter("redis.cmd.total", 1.0, labels, {});
  sink->OnHistogram("redis.cmd.latency_us", latency_us, {}, "us");
  if (error != 0) {
    sink->OnCounter("redis.cmd.errors", 1.0, "kind=transport", {});
  } else if (reply != nullptr && reply->IsError()) {
    const RedisError classified = Classify(reply->View());
    std::string kind_labels("kind=");
    kind_labels.append(KindName(classified.kind));
    sink->OnCounter("redis.cmd.errors", 1.0, kind_labels, {});
  }
}

}  // namespace

Client::Client(Loop* loop, Endpoint endpoint, ClientOptions options, std::shared_ptr<Pool> pool,
               std::shared_ptr<SlotCache> slots, std::unique_ptr<DirectDialer> owned_dialer)
    : loop_(loop),
      endpoint_(endpoint),
      options_(std::move(options)),
      pool_(std::move(pool)),
      slots_(std::move(slots)),
      owned_dialer_(std::move(owned_dialer)) {
  pipeline_options_ = options_.pipeline;
  if (!pipeline_options_.slots) pipeline_options_.slots = slots_;
  if (pipeline_options_.dialer == nullptr) pipeline_options_.dialer = owned_dialer_.get();
}

Client::~Client() { Close(); }

Result<std::shared_ptr<Client>> Client::Create(Loop* loop, Endpoint endpoint, ClientOptions options) {
  if (loop == nullptr || !endpoint.valid()) return Error(UV_EINVAL);
  if (options.pool.sink == nullptr) options.pool.sink = options.sink;

  auto pool = Pool::Create(loop, endpoint, options.conn, options.dial, options.pool);
  if (!pool) return Error(pool.error());

  auto slots = std::make_shared<SlotCache>();
  std::unique_ptr<DirectDialer> owned_dialer;
  if (options.pipeline.dialer == nullptr) {
    owned_dialer = std::make_unique<DirectDialer>(loop, options.conn, options.dial);
  }
  std::shared_ptr<Client> client(new Client(loop, endpoint, std::move(options), std::move(*pool), std::move(slots),
                                            std::move(owned_dialer)));
  return Result<std::shared_ptr<Client>>(std::move(client));
}

Task<Result<Reply>> Client::Execute(const Command& command, CancelToken token) {
  const auto started = std::chrono::steady_clock::now();
  auto lease = co_await pool_->Acquire(token);
  if (!lease) {
    const auto elapsed = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - started).count();
    EmitCommandMetrics(options_.sink, command, nullptr, lease.error(), elapsed);
    EmitPoolGauges(options_.sink, *pool_);
    co_return Error(lease.error());
  }
  auto result = co_await lease->conn().Execute(command, token);
  lease->Release();
  const auto elapsed = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - started).count();
  if (!result) {
    EmitCommandMetrics(options_.sink, command, nullptr, result.error(), elapsed);
    EmitPoolGauges(options_.sink, *pool_);
    co_return Error(result.error());
  }
  EmitCommandMetrics(options_.sink, command, &*result, 0, elapsed);
  EmitPoolGauges(options_.sink, *pool_);
  co_return result;
}

Task<Result<BatchResult>> Client::Pipeline(std::span<const Command> commands, CancelToken token) {
  const auto started = std::chrono::steady_clock::now();
  auto lease = co_await pool_->Acquire(token);
  if (!lease) {
    if (options_.sink) {
      for (const auto& command : commands) {
        EmitCommandMetrics(options_.sink, command, nullptr, lease.error(), 0.0);
      }
      options_.sink->OnCounter("redis.pipeline.batches", 0.0, {}, {});
      options_.sink->OnCounter("redis.pipeline.commands", 0.0, {}, {});
    }
    EmitPoolGauges(options_.sink, *pool_);
    co_return Error(lease.error());
  }
  auto result = co_await lease->conn().Pipeline(commands, pipeline_options_, token);
  lease->Release();
  const auto elapsed = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - started).count();

  if (options_.sink) {
    options_.sink->OnCounter("redis.pipeline.batches", 1.0, {}, {});
    options_.sink->OnCounter("redis.pipeline.commands", static_cast<double>(commands.size()), {}, {});
    if (result) {
      options_.sink->OnCounter("redis.redirect.moved", static_cast<double>(result->moved), {}, {});
      options_.sink->OnCounter("redis.redirect.ask", static_cast<double>(result->ask), {}, {});
      options_.sink->OnGauge("redis.slot.cache_size", static_cast<double>(slots_->size()), {}, {});
      if (elapsed > 0.0) {
        options_.sink->OnHistogram("redis.cmd.latency_us", elapsed, {}, "us");
      }
      for (std::size_t i = 0; i < commands.size(); ++i) {
        const Reply* reply = i < result->outcomes.size() ? &result->outcomes[i].reply : nullptr;
        const int error = i < result->outcomes.size() ? result->outcomes[i].error : 0;
        EmitCommandMetrics(options_.sink, commands[i], reply, error, 0.0);
      }
    } else {
      for (const auto& command : commands) {
        EmitCommandMetrics(options_.sink, command, nullptr, result.error(), 0.0);
      }
    }
  }
  EmitPoolGauges(options_.sink, *pool_);
  if (!result) co_return Error(result.error());
  co_return result;
}

void Client::Close() noexcept {
  if (pool_) pool_->Close();
}

}  // namespace redis
}  // namespace store
}  // namespace uvpp

// uvpp - store::redis Connection implementation.
//
// SPDX-License-Identifier: MIT

#include <uvpp/store/redis/redis_connection.h>

#include <uvpp/store/redis/redis_error.h>

#include <uvpp/core/coro_io.h>
#include <uvpp/core/loop.h>
#include <uvpp/transport/tcp.h>
#include <uvpp/store/redis/redis_timeout.h>
#include <uvpp/transport/tls.h>
#include <uvpp/transport/tcp_stream.h>

#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace uvpp {
namespace store {
namespace redis {

namespace {

/// A cancelled awaitable reports UV_ECANCELED regardless of why the token was
/// cancelled. Only a deadline owned by |timeout| turns that into UV_ETIMEDOUT;
/// a caller's CancelToken stays UV_ECANCELED (first cancel cause wins inside
/// CancelState, and Timeout::expired() is true only for its own timer).
int MapDeadline(int error, const Timeout& timeout) noexcept {
  if (error == UV_ECANCELED && timeout.expired()) return UV_ETIMEDOUT;
  return error;
}

/// ASK 重放：ASKING 与命令编码进同一段字节（同一次写，逐字节相邻）。MOVED 重放：
/// 只有命令本身。任务书 §10.3：ASKING 必须紧邻重放命令，中间不能插别的命令。
int EncodeReplay(const Command& command, bool with_asking, std::string* request) {
  request->clear();
  if (with_asking) {
    const Command asking = Command::Of({"ASKING"});
    const int rc = asking.Encode(*request);
    if (rc < 0) return rc;
  }
  return command.Encode(*request);
}

/// 整批共用 `command_timeout` 与调用方 token：期限到点或被取消都算整批失败，
/// 不降级成"某一条失败"。
bool IsBatchDeadline(int error, const Timeout& timeout) noexcept {
  return timeout.expired() || error == UV_ECANCELED;
}

}  // namespace

Connection::Connection(std::shared_ptr<Stream> stream, Options options)
    : stream_(std::move(stream)), options_(std::move(options)), reader_(options_.limits) {}

Connection::~Connection() { Close(); }

Result<std::shared_ptr<Connection>> Connection::Create(std::shared_ptr<Stream> stream, Options options) {
  if (!stream) return Error(UV_EINVAL);
  // Loop-affine and timer-backed: a stream without a loop cannot host a
  // connection (MockStream's null-loop sync mode included).
  if (stream->loop() == nullptr) return Error(UV_EINVAL);
  if (options.db < 0) return Error(UV_EINVAL);
  if (options.command_timeout.count() < 0) return Error(UV_EINVAL);
  std::shared_ptr<Connection> connection(new Connection(std::move(stream), std::move(options)));
  return Result<std::shared_ptr<Connection>>(std::move(connection));
}

Task<Result<std::shared_ptr<Connection>>> Connection::Dial(Loop* loop, Endpoint endpoint, Options options,
                                                           DialOptions dial, CancelToken token) {
  if (loop == nullptr || !endpoint.valid()) co_return Error(UV_EINVAL);
  if (options.db < 0 || options.command_timeout.count() < 0) co_return Error(UV_EINVAL);
#if !defined(UVPP_HAS_TLS)
  // Never fall back to cleartext: refused before any socket is created.
  if (dial.tls.enabled) co_return Error(UV_ENOTSUP);
#endif

  auto armed = Timeout::Arm(loop, token, dial.connect_timeout);
  if (!armed) co_return Error(armed.error());
  Timeout timeout = std::move(*armed);
  const CancelToken wait = timeout.token();

  int create_error = 0;
  auto tcp = Tcp::Create(loop, &create_error);
  if (!tcp) co_return Error(create_error < 0 ? create_error : UV_ENOMEM);
  auto connected = co_await ConnectTo(tcp.get(), endpoint, wait);
  if (!connected) {
    const int error = MapDeadline(connected.error(), timeout);
    tcp->Close();
    co_return Error(error);
  }

  std::shared_ptr<Stream> stream = TcpStream::Create(std::move(tcp));
  if (!stream) co_return Error(UV_ENOMEM);

#if defined(UVPP_HAS_TLS)
  if (dial.tls.enabled) {
    std::shared_ptr<TlsContext> context = dial.tls.context;
    if (!context) {
      int context_error = 0;
      // 全限定：本命名空间里的 TlsOptions 是 Dial 的 TLS 开关，不是 TLS 上下文选项。
      uvpp::TlsOptions tls_options;  // role kClient, verify_peer true
      tls_options.server_name = dial.tls.server_name;
      context = TlsContext::Create(std::move(tls_options), &context_error);
      if (!context) {
        stream->Close();
        co_return Error(context_error < 0 ? context_error : UV_EINVAL);
      }
    }
    int tls_error = 0;
    auto tls = TlsStream::Create(stream, std::move(context), &tls_error, dial.tls.server_name);
    if (!tls) {
      stream->Close();
      co_return Error(tls_error < 0 ? tls_error : UV_EINVAL);
    }
    auto handshake = co_await tls->Handshake(wait);
    if (!handshake) {
      const int error = MapDeadline(handshake.error(), timeout);
      tls->Close();
      co_return Error(error);
    }
    stream = std::static_pointer_cast<Stream>(tls);
  }
#endif

  timeout.Disarm();
  auto created = Create(std::move(stream), std::move(options));
  if (!created) co_return Error(created.error());
  co_return *created;
}

Task<Result<std::vector<Reply>>> Connection::ExchangeFrames(std::string_view request, std::size_t reply_count,
                                                            const Timeout& timeout) {
  const CancelToken wait = timeout.token();

  auto written = co_await stream_->Write(request, wait);
  if (!written) co_return Error(MapDeadline(written.error(), timeout));

  std::vector<Reply> replies;
  replies.reserve(reply_count);
  Reply reply;
  while (replies.size() < reply_count) {
    const int parsed = reader_.Next(&reply);
    if (parsed == 1) {
      replies.push_back(std::move(reply));
      reply = Reply{};
      continue;
    }
    if (parsed < 0) co_return Error(parsed);

    auto chunk = co_await stream_->Read(wait);
    if (!chunk) co_return Error(MapDeadline(chunk.error(), timeout));
    if (chunk->empty()) continue;
    const int fed = reader_.Feed(*chunk);
    if (fed < 0) co_return Error(fed);
  }

  // The server sent more frames than it owes us. On a request/reply connection
  // that is never legitimate (RESP2 has no server push outside pub/sub, which
  // uses its own connection type): the stream is out of sync, so the caller
  // must poison it.
  if (reader_.HasPending()) co_return Error(UV_EPROTO);
  co_return replies;
}

Task<Result<Reply>> Connection::Exchange(std::string_view request, const Timeout& timeout) {
  auto frames = co_await ExchangeFrames(request, 1, timeout);
  if (!frames) co_return Error(frames.error());
  co_return std::move((*frames)[0]);
}

Task<Result<void>> Connection::Handshake(CancelToken token) {
  if (poisoned_ || busy_) co_return Error(UV_EBUSY);
  if (handshaken_) co_return Result<void>{};
  busy_ = true;
  UVPP_DEFER(busy_ = false);

  // No internal deadline: the caller's connect budget is the token.
  auto armed = Timeout::Arm(loop(), token, std::chrono::milliseconds{0});
  if (!armed) co_return Error(armed.error());
  Timeout timeout = std::move(*armed);

  auto abort = [this]() noexcept {
    Poison();
    Close();
  };

  // 1. AUTH [user] password
  if (!options_.password.empty()) {
    Command auth = Command::Of({"AUTH"});
    if (!options_.user.empty()) auth.Arg(options_.user);
    auth.Arg(options_.password);
    std::string request;
    const int encoded = auth.Encode(request);
    if (encoded < 0) {
      abort();
      co_return Error(encoded);
    }
    auto reply = co_await Exchange(request, timeout);
    if (!reply) {
      abort();
      co_return Error(reply.error());
    }
    if (reply->IsError()) {
      const int code = Classify(reply->View()).kind == ErrorKind::kAuth ? UV_EACCES : UV_EPROTO;
      abort();
      co_return Error(code);
    }
  }

  // 2. SELECT db (only when db != 0)
  if (options_.db != 0) {
    Command select = Command::Of({"SELECT"});
    select.ArgInt(options_.db);
    std::string request;
    const int encoded = select.Encode(request);
    if (encoded < 0) {
      abort();
      co_return Error(encoded);
    }
    auto reply = co_await Exchange(request, timeout);
    if (!reply) {
      abort();
      co_return Error(reply.error());
    }
    if (reply->IsError()) {
      // A server refusing SELECT is a configuration error (e.g. db configured
      // against a cluster node): surface it at connect time, never ignore it.
      abort();
      co_return Error(UV_EINVAL);
    }
  }

  // 3. CLIENT SETNAME name (non-fatal when the server rejects it)
  if (!options_.client_name.empty()) {
    Command setname = Command::Of({"CLIENT", "SETNAME", options_.client_name});
    std::string request;
    const int encoded = setname.Encode(request);
    if (encoded < 0) {
      abort();
      co_return Error(encoded);
    }
    auto reply = co_await Exchange(request, timeout);
    if (!reply) {
      abort();
      co_return Error(reply.error());
    }
    if (reply->IsError()) ++setname_failures_;
  }

  handshaken_ = true;
  timeout.Disarm();
  co_return Result<void>{};
}

Task<Result<Reply>> Connection::Execute(const Command& command, CancelToken token) {
  if (subscriber_mode_) co_return Error(UV_EBUSY);
  if (poisoned_ || busy_) co_return Error(UV_EBUSY);
  if (!handshaken_) co_return Error(UV_EPROTO);
  if (command.argc() == 0) co_return Error(UV_EINVAL);

  std::string request;
  const int encoded = command.Encode(request);
  if (encoded < 0) co_return Error(encoded);

  busy_ = true;
  UVPP_DEFER(busy_ = false);

  auto armed = Timeout::Arm(loop(), token, options_.command_timeout);
  if (!armed) co_return Error(armed.error());
  Timeout timeout = std::move(*armed);

  auto reply = co_await Exchange(request, timeout);
  timeout.Disarm();
  if (!reply) {
    // Deadline, cancellation, protocol error, EOF: any of them may leave half a
    // reply in the decoder, so the connection is never reused afterwards.
    Poison();
    Close();
    co_return Error(reply.error());
  }
  co_return std::move(*reply);
}

Task<Result<BatchResult>> Connection::Pipeline(std::span<const Command> commands, CancelToken token) {
  co_return co_await Pipeline(commands, options_.pipeline, token);
}

Task<Result<BatchResult>> Connection::Pipeline(std::span<const Command> commands, const PipelineOptions& options,
                                               CancelToken token) {
  if (subscriber_mode_) co_return Error(UV_EBUSY);
  if (poisoned_ || busy_) co_return Error(UV_EBUSY);
  if (!handshaken_) co_return Error(UV_EPROTO);
  for (const Command& command : commands) {
    if (command.argc() == 0) co_return Error(UV_EINVAL);
  }
  BatchResult result;
  if (commands.empty()) co_return result;

  busy_ = true;
  UVPP_DEFER(busy_ = false);

  // One deadline for the whole call (initial write + every replay). While the
  // batch is in flight this connection is exclusively ours: nobody else can slip
  // an ASKING or a command between two frames that must stay adjacent.
  auto armed = Timeout::Arm(loop(), token, options_.command_timeout);
  if (!armed) co_return Error(armed.error());
  Timeout timeout = std::move(*armed);

  result.outcomes.reserve(commands.size());

  // Phase 1: split on max_batch_bytes (a single oversized command still goes
  // alone - a command is never split), one Write per batch, replies bound in
  // arrival order.
  std::size_t begin = 0;
  while (begin < commands.size()) {
    std::string request;
    std::size_t count = 0;
    while (begin + count < commands.size()) {
      const Command& next = commands[begin + count];
      const std::size_t size = next.EncodedSize();
      if (count > 0 && options.max_batch_bytes != 0 && request.size() + size > options.max_batch_bytes) break;
      const int encoded = next.Encode(request);
      if (encoded < 0) co_return Error(encoded);  // argc == 0 was rejected above; defensive
      ++count;
    }
    auto frames = co_await ExchangeFrames(request, count, timeout);
    if (!frames) {
      Poison();
      Close();
      co_return Error(frames.error());
    }
    for (std::size_t i = 0; i < frames->size(); ++i) {
      CommandOutcome outcome;
      outcome.reply = std::move((*frames)[i]);
      result.outcomes.push_back(std::move(outcome));
    }
    begin += count;
  }

  // Phase 2: only entries that came back as -MOVED / -ASK go on the wire again,
  // one at a time. There is deliberately no "resend the whole batch" path:
  // MOVED/ASK are returned before execution, so replaying one command is safe,
  // while replaying a batch would re-execute the commands that already ran.
  std::unordered_map<std::string, std::shared_ptr<Connection>> opened;
  for (std::size_t index = 0; index < result.outcomes.size(); ++index) {
    CommandOutcome& outcome = result.outcomes[index];
    for (;;) {
      if (outcome.error != 0 || !outcome.reply.IsError()) break;
      const RedisError error = Classify(outcome.reply.View());
      if (error.kind == ErrorKind::kCrossSlot) {
        ++result.cross_slot;
        break;
      }
      if (error.kind != ErrorKind::kMoved && error.kind != ErrorKind::kAsk) break;  // TRYAGAIN/CLUSTERDOWN/其它：不重试
      const bool asking = error.kind == ErrorKind::kAsk;
      if (asking) {
        ++result.ask;
      } else {
        ++result.moved;
      }

      Endpoint target;
      const bool parsed = ParseRedirectEndpoint(error.endpoint, endpoint(), &target);
      // MOVED 是持久的槽位归属：端点可解析就学进表里（即使这次不重放）。
      // ASK 是迁移中的临时目标，不写 slot 表。
      if (parsed && !asking && options.slots) options.slots->Set(error.slot, target);
      // 不重放：畸形/主机名端点（不做 DNS）、没有拨号器、额度已用完。
      // 该条以最后一次重定向回复告终（error == 0, reply.IsError()）。
      if (!parsed || options.dialer == nullptr || outcome.redirects >= options.max_redirects) break;

      Reply next;
      if (target == endpoint() && healthy()) {
        // Redirect back to this very connection (e.g. ASK to the same node): we
        // already own it for this Pipeline call, so replay directly.
        std::string request;
        const int encoded = EncodeReplay(commands[index], asking, &request);
        if (encoded < 0) {
          outcome.error = encoded;
          outcome.reply = Reply{};
          break;
        }
        auto frames = co_await ExchangeFrames(request, asking ? 2u : 1u, timeout);
        if (!frames) {
          Poison();
          Close();
          co_return Error(frames.error());
        }
        if (asking) {
          if (!(*frames)[0].Is("OK")) {
            Poison();
            Close();
            co_return Error(UV_EPROTO);
          }
          next = std::move((*frames)[1]);
        } else {
          next = std::move((*frames)[0]);
        }
      } else {
        std::shared_ptr<Connection> target_conn;
        const std::string key = target.ToString();
        auto found = opened.find(key);
        if (found != opened.end() && found->second->healthy() && !found->second->busy_) target_conn = found->second;
        if (!target_conn) {
          auto dialed = co_await options.dialer->Open(target, timeout.token());
          if (!dialed) {
            if (IsBatchDeadline(dialed.error(), timeout)) {
              Poison();
              Close();
              co_return Error(dialed.error());
            }
            outcome.error = dialed.error();
            outcome.reply = Reply{};
            break;
          }
          target_conn = *dialed;
          if (!target_conn || !target_conn->handshaken_ || !target_conn->healthy() ||
              target_conn->loop() != loop()) {
            if (target_conn) target_conn->Close();
            outcome.error = UV_EINVAL;
            outcome.reply = Reply{};
            break;
          }
          opened[key] = target_conn;
        }
        target_conn->busy_ = true;
        auto replayed = co_await ReplayOn(target_conn.get(), commands[index], asking, timeout);
        target_conn->busy_ = false;
        if (!replayed) {
          if (IsBatchDeadline(replayed.error(), timeout)) {
            Poison();
            Close();
            co_return Error(replayed.error());
          }
          outcome.error = replayed.error();
          outcome.reply = Reply{};
          break;
        }
        next = std::move(*replayed);
      }
      ++outcome.redirects;
      outcome.redelivered = true;
      outcome.reply = std::move(next);
      // Loop: the reply may itself be another -MOVED / -ASK (bounded by max_redirects).
    }
  }
  timeout.Disarm();
  co_return result;
}

Task<Result<Reply>> Connection::ReplayOn(Connection* target, const Command& command, bool with_asking,
                                         const Timeout& timeout) {
  std::string request;
  const int encoded = EncodeReplay(command, with_asking, &request);
  if (encoded < 0) co_return Error(encoded);

  auto frames = co_await target->ExchangeFrames(request, with_asking ? 2u : 1u, timeout);
  if (!frames) {
    target->Poison();
    target->Close();
    co_return Error(frames.error());
  }
  if (with_asking) {
    // ASKING 必须回 +OK 才轮到重放命令的结果；否则说明目标端没接受 ASKING，
    // 第二条回复的真实归属不可信 -> 协议错，连接弃用。
    if (!(*frames)[0].Is("OK")) {
      target->Poison();
      target->Close();
      co_return Error(UV_EPROTO);
    }
    co_return std::move((*frames)[1]);
  }
  co_return std::move((*frames)[0]);
}

DirectDialer::DirectDialer(Loop* loop, Connection::Options options, Connection::DialOptions dial)
    : loop_(loop), options_(std::move(options)), dial_(std::move(dial)) {}

Task<Result<std::shared_ptr<Connection>>> DirectDialer::Open(const Endpoint& endpoint, CancelToken token) {
  if (loop_ == nullptr) co_return Error(UV_EINVAL);
  // Named locals: Connection::Dial takes these by value and GCC 11.4 must not see
  // a temporary here (same defect as in the tests, see CHANGELOG 5.6.6).
  Connection::Options options = options_;
  Connection::DialOptions dial = dial_;
  auto dialed = co_await Connection::Dial(loop_, endpoint, std::move(options), dial, token);
  if (!dialed) co_return Error(dialed.error());
  std::shared_ptr<Connection> connection = *dialed;
  auto handshake = co_await connection->Handshake(token);
  if (!handshake) {
    connection->Close();
    co_return Error(handshake.error());
  }
  co_return Result<std::shared_ptr<Connection>>(std::move(connection));
}

Result<void> Connection::EnterSubscriberMode() {
  if (poisoned_ || busy_) return Error(UV_EBUSY);
  if (!handshaken_) return Error(UV_EPROTO);
  subscriber_mode_ = true;
  return Result<void>{};
}

Task<Result<void>> Connection::SubscriberWrite(const Command& command, CancelToken token) {
  if (!subscriber_mode_) co_return Error(UV_EPROTO);
  if (poisoned_ || busy_) co_return Error(UV_EBUSY);
  if (command.argc() == 0) co_return Error(UV_EINVAL);

  std::string request;
  const int encoded = command.Encode(request);
  if (encoded < 0) co_return Error(encoded);

  busy_ = true;
  UVPP_DEFER(busy_ = false);

  auto armed = Timeout::Arm(loop(), token, options_.command_timeout);
  if (!armed) co_return Error(armed.error());
  Timeout timeout = std::move(*armed);

  auto written = co_await stream_->Write(request, timeout.token());
  if (!written) {
    const int error = MapDeadline(written.error(), timeout);
    timeout.Disarm();
    Poison();
    Close();
    co_return Error(error);
  }
  timeout.Disarm();
  co_return Result<void>{};
}

Task<Result<Reply>> Connection::SubscriberRead(CancelToken token) {
  if (!subscriber_mode_) co_return Error(UV_EPROTO);
  if (poisoned_ || busy_) co_return Error(UV_EBUSY);

  busy_ = true;
  UVPP_DEFER(busy_ = false);

  auto armed = Timeout::Arm(loop(), token, options_.command_timeout);
  if (!armed) co_return Error(armed.error());
  Timeout timeout = std::move(*armed);

  for (;;) {
    Reply reply;
    const int parsed = reader_.Next(&reply);
    if (parsed == 1) {
      timeout.Disarm();
      co_return Result<Reply>(std::move(reply));
    }
    if (parsed < 0) {
      timeout.Disarm();
      Poison();
      Close();
      co_return Error(parsed);
    }

    auto chunk = co_await stream_->Read(timeout.token());
    if (!chunk) {
      const int error = MapDeadline(chunk.error(), timeout);
      timeout.Disarm();
      if (error == UV_ETIMEDOUT || error == UV_ECANCELED) co_return Error(error);
      Poison();
      Close();
      co_return Error(error);
    }
    if (chunk->empty()) continue;
    const int fed = reader_.Feed(*chunk);
    if (fed < 0) {
      timeout.Disarm();
      Poison();
      Close();
      co_return Error(fed);
    }
  }
}

bool Connection::healthy() const noexcept {
  return handshaken_ && !poisoned_ && stream_ != nullptr && stream_->IsOpen();
}

void Connection::Poison() noexcept { poisoned_ = true; }

void Connection::Close() noexcept {
  if (stream_) stream_->Close();
}

Endpoint Connection::endpoint() const noexcept {
  return stream_ ? stream_->peer_endpoint() : Endpoint{};
}

Loop* Connection::loop() const noexcept { return stream_ ? stream_->loop() : nullptr; }

}  // namespace redis
}  // namespace store
}  // namespace uvpp
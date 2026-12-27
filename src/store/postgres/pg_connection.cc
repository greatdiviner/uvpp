// uvpp - store::postgres connection (non-blocking connect + query loop).
//
// SPDX-License-Identifier: MIT

#include <uvpp/store/postgres/pg_connection.h>

#include <libpq-fe.h>

#include <atomic>
#include <chrono>
#include <coroutine>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <uvpp/core/error.h>
#include <uvpp/core/loop.h>
#include <uvpp/core/poll.h>
#include <uvpp/core/timer.h>
#include <uvpp/core/work.h>
#include <uvpp/store/postgres/pg_error.h>
#include <uvpp/store/postgres/pg_timeout.h>

namespace uvpp {
namespace store {
namespace postgres {
namespace {

/// `UV_ECANCELED` 只是"被取消了"这个事实；真正的原因（超时 / 调用方取消）在
/// `CancelToken::reason()` 里。把它映射回错误码，调用方才能区分 `ETIMEDOUT`。
int CancelReasonOrCanceled(const CancelToken& token) noexcept {
  const int reason = token.reason();
  return reason != 0 ? reason : UV_ECANCELED;
}

/// `error_text` 的兜底文案：本地判定的超时 / 取消还没有 libpq 原文可抄。
std::string FallbackConnectMessage(int code) {
  switch (code) {
    case UV_ETIMEDOUT:
      return "postgres: connect timed out";
    case UV_ECANCELED:
      return "postgres: connect canceled";
    default:
      return "postgres: connect failed: " + StrError(code);
  }
}

/// `pg.cancel.sent` / `pg.cancel.timeout` 的进程级计数（PG6 接 MetricSink）。
std::atomic<std::uint64_t> g_cancel_sent{0};
std::atomic<std::uint64_t> g_cancel_timeout{0};

// ---------------------------------------------------------------- FdAwaitable

/// 把 `Poll` 的一次「等 fd 就绪」包成协程可 `co_await` 的东西。
///
/// 关键点：
///  * **不创建/销毁 Poll**：`Poll` 由调用方（`Connection::Connect` 的协程帧）按建连全程
///    持有一个。libuv 的 `uv_poll_init` 对同一个 fd 在旧句柄还没真正 close 前会返回
///    `UV_EEXIST`，每次 await 新建/销毁会踩这个坑；复用同一个句柄只 `Start`/`Stop`。
///  * 回调与取消钩子都只捕获 `shared_ptr<Slot>`，不捕获 `this`：协程帧先没了而回调迟到时，
///    写完 slot 就返回，不会碰到已释放的栈内存。
///  * `await_resume` 负责 `Stop` 与卸载取消钩子：都在协程恢复点、回调返回之前做完，
///    下一轮再 `Start` 时句柄是干净的。
struct PollSlot {
  std::coroutine_handle<> handle{};
  int status = 0;
  bool done = false;
};

class FdAwaitable {
 public:
  FdAwaitable(Poll* poll, unsigned events, CancelToken token) noexcept
      : poll_(poll), events_(events), token_(std::move(token)) {}

  bool await_ready() const noexcept { return false; }

  bool await_suspend(std::coroutine_handle<> handle) {
    if (poll_ == nullptr) {
      status_ = UV_EBADF;
      return false;
    }
    if (token_.cancelled()) {
      status_ = CancelReasonOrCanceled(token_);
      return false;
    }
    slot_ = std::make_shared<PollSlot>();
    slot_->handle = handle;
    std::shared_ptr<PollSlot> slot = slot_;
    const int rc = poll_->Start(events_, [slot](int status, unsigned) {
      if (slot->done) return;
      slot->done = true;
      slot->status = status;
      ::uvpp::detail::ResumeCoroutine(slot->handle);
    });
    if (rc < 0) {
      status_ = rc;
      return false;
    }
    if (token_.valid()) {
      hook_ = ::uvpp::detail::HookRegistration(token_.state(), [slot]() {
        if (slot->done) return;
        slot->done = true;
        slot->status = UV_ECANCELED;
        ::uvpp::detail::ResumeCoroutine(slot->handle);
      });
    }
    return true;
  }

  int await_resume() noexcept {
    int result = slot_ ? slot_->status : status_;
    hook_.Reset();
    if (poll_ != nullptr) poll_->Stop();
    if (result == UV_ECANCELED && token_.cancelled()) result = CancelReasonOrCanceled(token_);
    return result;
  }

 private:
  Poll* poll_ = nullptr;
  unsigned events_ = 0;
  CancelToken token_;
  std::shared_ptr<PollSlot> slot_;
  ::uvpp::detail::HookRegistration hook_;
  int status_ = 0;
};

}  // namespace

// ------------------------------------------------------------------ public API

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

const char* TxStatusName(TxStatus status) noexcept {
  switch (status) {
    case TxStatus::kIdle:
      return "idle";
    case TxStatus::kActive:
      return "active";
    case TxStatus::kInTx:
      return "in_tx";
    case TxStatus::kInError:
      return "in_error";
    case TxStatus::kUnknown:
      return "unknown";
  }
  return "unknown";
}

std::uint64_t CancelSentCount() noexcept {
  return g_cancel_sent.load(std::memory_order_relaxed);
}

std::uint64_t CancelTimeoutCount() noexcept {
  return g_cancel_timeout.load(std::memory_order_relaxed);
}

ConnectParamList BuildConnectParams(const ConnectionOptions& options) {
  ConnectParamList list;
  auto add = [&list](const char* key, const std::string& value) {
    if (value.empty()) return;
    list.keys.emplace_back(key);
    list.values.push_back(value);
  };
  add("host", options.host);
  add("hostaddr", options.hostaddr);
  if (options.port != 0) add("port", std::to_string(options.port));
  add("dbname", options.dbname);
  add("user", options.user);
  add("password", options.password);
  add("sslmode", options.sslmode);
  if (options.connect_timeout.count() > 0) {
    // libpq 的 connect_timeout 单位是秒；毫秒精度的预算由 Timeout 负责。
    const auto secs = (options.connect_timeout.count() + 999) / 1000;
    add("connect_timeout", std::to_string(secs));
  }
  add("application_name", options.application_name);
  add("options", options.options);
  return list;
}

std::string_view SessionInitSql() noexcept {
  return "SET client_encoding = 'UTF8';\n"
         "SET standard_conforming_strings = on;\n"
         "SET bytea_output = 'hex';\n"
         "SET DateStyle = 'ISO, MDY';\n"
         "SET TimeZone = 'UTC';";
}

// ------------------------------------------------------------------- Impl

struct Connection::Impl {
  Loop* loop = nullptr;
  ConnectionOptions options;
  ConnState state = ConnState::kIdle;
  PgConn* handle = nullptr;
  /// libpq 的 socket 整个连接生命期只建一个 `Poll`：`uv_poll_init` 对同一个 fd 在旧句柄
  /// 还没真正 close 前会报 `UV_EEXIST`，所以建连与每次 `Execute` 都复用这一个句柄。
  std::shared_ptr<Poll> poll;
  std::string last_error;
  SqlError last_sql_error;
};

Connection::Connection(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

Connection::~Connection() { Close(); }

Task<Result<std::shared_ptr<Connection>>> Connection::Create(Loop* loop, ConnectionOptions options,
                                                            CancelToken token,
                                                            std::string* error_text,
                                                            bool* session_init_failed) {
  if (loop == nullptr) co_return Error(UV_EINVAL);
  if (token.cancelled()) co_return Error(CancelReasonOrCanceled(token));

  auto impl = std::make_unique<Impl>();
  impl->loop = loop;
  impl->options = std::move(options);
  auto connection = std::shared_ptr<Connection>(new Connection(std::move(impl)));

  // 阶段预算在 `Connect` 里按段起表：建连（TCP + TLS + 认证）用 `connect_timeout`，
  // 五条会话 `SET` 用 `session_timeout`（任务书 §13.2）。
  auto compiled = co_await connection->Connect(token);
  if (!compiled) {
    // Connection 在这里销毁；原文必须在这之前拷出去，否则调用方什么都看不到。
    // 超时 / 取消是本地判定，libpq 还没写错误信息，给一句按错误码生成的兜底文案。
    // 会话初始化阶段（五条 SET）失败单独标出：调用方据此报 `pg.session.init_failed`
    // （多半是权限或老集群，而不是网络问题）。
    if (session_init_failed != nullptr) {
      *session_init_failed = connection->state() == ConnState::kSession;
    }
    if (error_text != nullptr) {
      const std::string& detail = connection->last_error();
      if (!detail.empty()) {
        *error_text = detail;
      } else if (connection->state() == ConnState::kSession && compiled.error() == UV_ETIMEDOUT) {
        *error_text = "postgres: session init timed out";
      } else {
        *error_text = FallbackConnectMessage(compiled.error());
      }
    }
    co_return Error(compiled.error());
  }
  co_return connection;
}

Task<Result<void>> Connection::Connect(CancelToken token) {
  Impl& impl = *impl_;
  PgConn* raw = nullptr;

  // 阶段预算之一：建连（TCP + TLS + 认证）。这一段结束（`PQsetnonblocking` 之后）就
  // `Disarm` 停表，下面会话初始化单独起 `session_timeout`（任务书 §13.2）。
  auto connect_budget = Timeout::Arm(impl.loop, token, impl.options.connect_timeout);
  if (!connect_budget) co_return Error(connect_budget.error());
  const CancelToken connect_token = connect_budget->token();

  // 1) 参数数组（不用 conninfo 字符串，免得转义问题）。
  ConnectParamList params = BuildConnectParams(impl.options);
  std::vector<const char*> keys;
  std::vector<const char*> values;
  keys.reserve(params.keys.size() + 1);
  values.reserve(params.values.size() + 1);
  for (std::size_t i = 0; i < params.keys.size(); ++i) {
    keys.push_back(params.keys[i].c_str());
    values.push_back(params.values[i].c_str());
  }
  keys.push_back(nullptr);
  values.push_back(nullptr);

  // 2) 启动非阻塞建连。
  impl.state = ConnState::kConnecting;
  raw = PQconnectStartParams(keys.data(), values.data(), 0);
  if (raw == nullptr) {
    impl.state = ConnState::kIdle;
    co_return Error(UV_ENOMEM);
  }
  impl.handle = raw;

  auto fail = [&impl, raw](int code) -> Result<void> {
    const char* message = PQerrorMessage(raw);
    impl.last_error = message != nullptr ? message : "";
    return Error(code);
  };

  if (PQstatus(raw) == CONNECTION_BAD) {
    const char* message = PQerrorMessage(raw);
    impl.last_error = message != nullptr ? message : "";
    co_return Error(ConnectErrorFromMessage(impl.last_error));
  }

  // 3) PQconnectPoll 循环：READING / WRITING 挂同一个 Poll；ACTIVE 立刻再 poll。
  //
  // Poll 对 libpq 的 socket 只建一次（存在 impl.poll 里，Execute 也复用它）：libpq 在
  // 建连全程（含 TLS 握手）复用同一个 fd，而且 uv_poll_init 对尚未真正 close 的旧句柄
  // 会报 UV_EEXIST，不能每次 await 重建。
  for (;;) {
    const PostgresPollingStatusType polling = PQconnectPoll(raw);
    if (polling == PGRES_POLLING_OK) break;
    if (polling == PGRES_POLLING_FAILED) {
      co_return fail(ConnectErrorFromMessage(PQerrorMessage(raw) != nullptr
                                                 ? PQerrorMessage(raw)
                                                 : ""));
    }
    if (polling == PGRES_POLLING_ACTIVE) continue;  // 不需要等待，直接再 poll

    unsigned events = 0;
    if (polling == PGRES_POLLING_READING) {
      events = Poll::kReadable;
    } else if (polling == PGRES_POLLING_WRITING) {
      events = Poll::kWritable;
    } else {
      co_return fail(UV_EPROTO);
    }

    const int fd = PQsocket(raw);
    if (fd < 0) co_return fail(UV_EPIPE);
    if (impl.poll == nullptr) {
      int create_error = 0;
      impl.poll = Poll::FromFd(impl.loop, fd, &create_error);
      if (impl.poll == nullptr) co_return fail(create_error < 0 ? create_error : UV_EIO);
    }
    if (connect_token.cancelled()) co_return Error(CancelReasonOrCanceled(connect_token));
    const int status = co_await FdAwaitable(impl.poll.get(), events, connect_token);
    if (status < 0) co_return Error(status);
  }

  // 4) 切非阻塞，后续的会话初始化与所有 Execute 都跑在非阻塞模式上。
  //    §9.1-5：不设非阻塞，PQsendQueryParams / PQflush 内部会阻塞 flush，loop 被大查询卡住。
  //    §9.1-9：必须等 PQconnectPoll == PGRES_POLLING_OK 之后再设（建连前设是未定义行为）。
  if (PQsetnonblocking(raw, 1) != 0) co_return fail(UV_EPIPE);

  // 建连过程一次都没等过 fd（理论上只有本地 socket 会这样）时，Poll 还没建；
  // 后面的会话初始化要复用同一个句柄，这里补建一次。
  if (impl.poll == nullptr) {
    const int fd = PQsocket(raw);
    if (fd < 0) co_return fail(UV_EPIPE);
    int create_error = 0;
    impl.poll = Poll::FromFd(impl.loop, fd, &create_error);
    if (impl.poll == nullptr) co_return fail(create_error < 0 ? create_error : UV_EIO);
  }

  // 阶段预算之二：五条会话 `SET`（`session_timeout`，默认 3000 ms）。到点直接失败返回，
  // 不发 cancel：此时还没有业务语句在途，`Create` 失败后连接整体销毁。
  connect_budget->Disarm();
  auto session_budget = Timeout::Arm(impl.loop, token, impl.options.session_timeout);
  if (!session_budget) co_return Error(session_budget.error());
  const CancelToken session_token = session_budget->token();

  // 5) 五条会话 SET：一次多语句发送，随后按 §9 的循环读到 NULL，每条必须是 COMMAND_OK。
  //
  // 这里不复用 Execute：Execute 走 $n 参数化路径（$n 扫描会把 SET 文本里的 $ 当占位符），
  // 而 SET 是固定文本、且发生在 state 还是 kSession 的时候。
  impl.state = ConnState::kSession;
  const std::string init_sql(SessionInitSql());
  if (PQsendQuery(raw, init_sql.c_str()) == 0) co_return fail(UV_EPIPE);

  for (;;) {
    // 5a. 把发送缓冲冲干净（PQflush: 1 = 还有未写完，0 = 写完，-1 = 出错）。
    for (;;) {
      const int flushed = PQflush(raw);
      if (flushed == 0) break;
      if (flushed < 0) co_return fail(UV_EPIPE);
      if (session_token.cancelled()) co_return Error(CancelReasonOrCanceled(session_token));
      const int status = co_await FdAwaitable(impl.poll.get(), Poll::kWritable, session_token);
      if (status < 0) co_return Error(status);
    }

    // 5b. 读输入直到有一条结果可拿（PQisBusy == 0）。
    for (;;) {
      if (PQconsumeInput(raw) == 0) co_return fail(UV_EPIPE);
      if (PQisBusy(raw) == 0) break;
      if (session_token.cancelled()) co_return Error(CancelReasonOrCanceled(session_token));
      const int status = co_await FdAwaitable(impl.poll.get(), Poll::kReadable, session_token);
      if (status < 0) co_return Error(status);
    }

    // 5c. 取这一条结果；NULL 表示整个多语句查询结束。
    //
    // 失败即弃：本函数返回错误时 `Create` 不会把 `Connection` 交出去，析构里 PQfinish，
    // 所以不需要再把剩余结果 drain 干净——只有「连接会继续用」的路径才必须 drain。
    PGresult* result = PQgetResult(raw);
    if (result == nullptr) break;
    const ExecStatusType status = PQresultStatus(result);
    if (status != PGRES_COMMAND_OK) {
      if (PQresultErrorMessage(result) != nullptr) impl.last_error = PQresultErrorMessage(result);
      PQclear(result);
      while (PGresult* rest = PQgetResult(raw)) PQclear(rest);
      co_return Error(UV_EPROTO);
    }
    PQclear(result);
  }

  impl.state = ConnState::kReady;
  co_return Result<void>();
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

const std::string& Connection::last_error() const noexcept {
  static const std::string kEmpty;
  return impl_ ? impl_->last_error : kEmpty;
}

const SqlError& Connection::last_sql_error() const noexcept {
  static const SqlError kEmpty;
  return impl_ ? impl_->last_sql_error : kEmpty;
}

void Connection::RequestCancel() noexcept {
  if (!impl_ || impl_->handle == nullptr || impl_->loop == nullptr) return;
  // `PQgetCancel` 把 host/port/pid/secret 复制进 PGcancel：必须在 `PQfinish` 之前取出来，
  // 取完之后工作线程只碰 PGcancel、不碰 PGconn（`PGcancel` 本身是线程安全的，§13.1）。
  PGcancel* cancel = PQgetCancel(impl_->handle);
  if (cancel == nullptr) return;

  // 只由 loop 线程读写：Work 的 after 回调与 Timer 回调都跑在 loop 上。
  struct Progress {
    bool done = false;
    bool timed_out = false;
  };
  auto progress = std::make_shared<Progress>();
  Loop* loop = impl_->loop;
  const std::chrono::milliseconds limit = impl_->options.cancel_timeout;

  // `PQcancel` 是阻塞调用（自己建 TCP 连到服务端发 CancelRequest），时限只能"计时不打断"：
  // 到点记一次 pg.cancel.timeout，工作线程里的 PQcancel 仍会跑完并自行释放 PGcancel。
  std::shared_ptr<Timer> timer;
  if (limit.count() > 0) {
    int create_error = 0;
    timer = Timer::Create(loop, &create_error);
    if (timer != nullptr) {
      std::shared_ptr<Progress> guard = progress;
      const int started = timer->Start(limit, [guard]() {
        if (guard->done || guard->timed_out) return;
        guard->timed_out = true;
        g_cancel_timeout.fetch_add(1, std::memory_order_relaxed);
      });
      if (started < 0) timer.reset();
    }
  }

  std::shared_ptr<Work> work = Work::Submit(
      loop,
      [cancel]() {
        // Work 线程：发送 CancelRequest（不等结果），无论成败都在这里释放 PGcancel。
        char errbuf[256];
        (void)PQcancel(cancel, errbuf, sizeof(errbuf));
        PQfreeCancel(cancel);
      },
      [progress, timer](int /*status*/) {
        progress->done = true;
        if (timer != nullptr) timer->Stop();
      });
  if (work == nullptr) {
    // 队列没收下：工作函数不会跑，PGcancel 还在我们手里。
    PQfreeCancel(cancel);
    if (timer != nullptr) timer->Stop();
    return;
  }
  g_cancel_sent.fetch_add(1, std::memory_order_relaxed);
}

Task<Result<QueryResult>> Connection::Execute(const Query& query, CancelToken token) {
  return ExecuteImpl(query, token, false);
}

Task<Result<void>> Connection::ExecuteControl(std::string_view sql, CancelToken token) {
  auto query = Query::Make(sql, std::span<const Param>());
  if (!query) co_return Error(query.error());
  auto executed = co_await ExecuteImpl(query.value(), token, true);
  if (!executed) co_return Error(executed.error());
  co_return Result<void>();
}

Task<Result<QueryResult>> Connection::ExecuteImpl(const Query& query, CancelToken token,
                                                  bool allow_in_error) {
  Impl& impl = *impl_;
  PgConn* raw = impl.handle;
  // 本地小 lambda，只同步调用（不进任何协程帧）：传输级失败一律先毒化再关连接。
  auto close_and_fail = [this](int code) {
    Poison();
    Close();
    return code;
  };
  if (raw == nullptr || impl.state != ConnState::kReady) {
    co_return Error(impl.state == ConnState::kPoisoned ? UV_EPIPE : UV_EPROTO);
  }
  // 事务已废（PQTRANS_INERROR）：libpq 的权威判据，后面的语句都会被服务端以 25P02 拒，
  // 必须由调用方先 ROLLBACK。这里连接还活着，不 Poison。控制语句（ROLLBACK）走
  // `allow_in_error` 通道放行。
  if (!allow_in_error && PQtransactionStatus(raw) == PQTRANS_INERROR) co_return Error(UV_EPIPE);
  if (PQstatus(raw) != CONNECTION_OK) co_return Error(close_and_fail(UV_EPIPE));

  auto deadline = Timeout::Arm(impl.loop, token, impl.options.command_timeout);
  if (!deadline) co_return Error(deadline.error());
  const CancelToken budget = deadline->token();

  // 超时 / 调用方取消：语句还在服务端跑，先发 CancelRequest（Work 线程池，不阻塞 loop），
  // 再作废连接（取消之后连接状态不再可信）；其它 poll 错误（如 POLLERR）直接作废。
  auto abort_statement = [this, &budget](int status) {
    if (budget.cancelled()) RequestCancel();
    Poison();
    Close();
    return status;
  };

  // Poll 与建连共用同一个句柄（见 Impl::poll 的注释）；建连阶段一次都没等过 fd 时补建。
  if (impl.poll == nullptr) {
    const int fd = PQsocket(raw);
    if (fd < 0) co_return Error(close_and_fail(UV_EPIPE));
    int create_error = 0;
    impl.poll = Poll::FromFd(impl.loop, fd, &create_error);
    if (impl.poll == nullptr) {
      co_return Error(close_and_fail(create_error < 0 ? create_error : UV_EIO));
    }
  }

  // 1) 发送：SQL 与参数同源生成。`query.sql().data()` 以 NUL 结尾（`Query::Make` 存的是
  //    std::string、`sql()` 返回整串）；`paramTypes=nullptr` 让服务端按上下文推断类型，
  //    推断不出的（`SELECT $1`）必须由调用方显式 cast（§11-4）。
  //    §9.1-10：一条 PQsendQueryParams 只能带一条 SQL（参数化模式不支持多语句，服务端以
  //    42601 拒 → kSql）；`Query::Make` 也不拦分号后拼第二条，属调用方契约。
  if (PQsendQueryParams(raw, query.sql().data(), query.argc(), nullptr, query.values(), nullptr,
                        nullptr, 0) == 0) {
    const char* message = PQerrorMessage(raw);
    impl.last_error = message != nullptr ? message : "";
    // 连不上 / 已断：连接作废；否则是"另一条命令还在途"这类本地状态错（不失为致命）。
    if (PQstatus(raw) != CONNECTION_OK) co_return Error(close_and_fail(UV_EPIPE));
    co_return Error(UV_EBUSY);
  }

  // 2) 冲刷：1 = 还有数据没写完（等可写再 flush）/ 0 = 已清 / -1 = 错。
  //    §9.1-1：只调一次不判返回值，大 SQL 只发出去一半，PQisBusy 永远为真，卡死到超时。
  for (;;) {
    const int flushed = PQflush(raw);
    if (flushed == 0) break;
    if (flushed < 0) co_return Error(close_and_fail(UV_EPIPE));
    const int status = co_await FdAwaitable(impl.poll.get(), Poll::kWritable, budget);
    if (status < 0) co_return Error(abort_statement(status));
  }

  // 3) + 4) DrainUntilReady：consumeInput 必须一直读到 PQisBusy 为假——
  //    §9.1-2：只 consume 一次就判 busy，libpq 内部还有缓冲没消费，会白多挂一次 poll。
  for (;;) {
    if (PQconsumeInput(raw) == 0) co_return Error(close_and_fail(UV_EPIPE));
    if (PQisBusy(raw) == 0) break;
    const int status = co_await FdAwaitable(impl.poll.get(), Poll::kReadable, budget);
    if (status < 0) co_return Error(abort_statement(status));
  }

  // 5) 取结果：循环到 NULL（§9.1-3/4：只取一次或出错不取干净，下条查询读到残留、静默错位）。
  std::vector<ResultSet> sets;
  SqlError sql_error;
  bool has_sql_error = false;
  for (;;) {
    PGresult* result = PQgetResult(raw);
    if (result == nullptr) break;
    const ExecStatusType status = PQresultStatus(result);
    if (status == PGRES_COPY_IN || status == PGRES_COPY_OUT || status == PGRES_COPY_BOTH) {
      // COPY 不在 v1 范围（PLAN §6 不做清单）：连接会停在 copy 状态，只能作废。
      PQclear(result);
      while (PGresult* rest = PQgetResult(raw)) PQclear(rest);
      co_return Error(close_and_fail(UV_ENOTSUP));
    }
    if (status != PGRES_TUPLES_OK && status != PGRES_COMMAND_OK) {
      // PGRES_COMMAND_OK（INSERT/UPDATE/SET…）是成功，不是失败（§9.1-6）。
      sql_error = Classify(result);
      has_sql_error = true;
      PQclear(result);
      // 错误路径也必须把剩余结果取干净（多语句 / 多结果的全量 drain），否则连接错位。
      while (PGresult* rest = PQgetResult(raw)) PQclear(rest);
      break;
    }
    sets.push_back(ResultSet::Adopt(result));
  }

  if (has_sql_error) {
    impl.last_sql_error = std::move(sql_error);
    const char* message = PQerrorMessage(raw);
    impl.last_error = message != nullptr ? message : "";
    const int code = SqlErrorCode(impl.last_sql_error.kind);
    // 连接类 SQLSTATE（08xxx 等）之后 PQstatus 已经不是 OK：连接作废，不归还池（§12.3）。
    if (PQstatus(raw) != CONNECTION_OK) {
      Poison();
      Close();
    }
    co_return Error(code);
  }

  impl.last_sql_error = SqlError{};
  co_return QueryResult(std::move(sets));
}

void Connection::Close() noexcept {
  if (!impl_) return;
  if (impl_->poll != nullptr) {
    impl_->poll->Stop();
    impl_->poll.reset();
  }
  if (impl_->handle != nullptr) {
    PQfinish(impl_->handle);
    impl_->handle = nullptr;
  }
  if (impl_->state != ConnState::kPoisoned) impl_->state = ConnState::kIdle;
}

void Connection::Poison() noexcept {
  if (impl_) impl_->state = ConnState::kPoisoned;
}

int Connection::transaction_status() const noexcept {
  if (!impl_ || impl_->handle == nullptr) return PQTRANS_UNKNOWN;
  return static_cast<int>(PQtransactionStatus(impl_->handle));
}

TxStatus Connection::transaction_state() const noexcept {
  if (!impl_ || impl_->handle == nullptr) return TxStatus::kUnknown;
  switch (PQtransactionStatus(impl_->handle)) {
    case PQTRANS_IDLE:
      return TxStatus::kIdle;
    case PQTRANS_ACTIVE:
      return TxStatus::kActive;
    case PQTRANS_INTRANS:
      return TxStatus::kInTx;
    case PQTRANS_INERROR:
      return TxStatus::kInError;
    default:
      return TxStatus::kUnknown;
  }
}

PgConn* Connection::handle() const noexcept { return impl_ ? impl_->handle : nullptr; }

}  // namespace postgres
}  // namespace store
}  // namespace uvpp
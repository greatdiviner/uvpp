// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file postgres/pg_connection.h
/// @brief 一条 libpq 连接：建连状态机（非阻塞）+ 查询执行循环（A 型五步）。
///
/// 建连（`PLAN-POSTGRES` §8）：
///
/// ```text
/// 参数数组（host / hostaddr / port / dbname / user / password / sslmode /
///           connect_timeout / application_name / options）
///   → PQconnectStartParams → PQconnectPoll 挂 uv_poll 循环
///   → PQsetnonblocking(1) → 五条 SET（一次性发完，逐结果集判 COMMAND_OK）→ Ready
/// ```
///
/// `hostaddr` 必须由应用层先解析好：libpq 在 `PQconnectStart` 内部做 DNS 时会**阻塞**，
/// 这一步不受非阻塞开关控制。`host` 仍然要填，用于 TLS SNI 与证书校验。
///
/// 执行（§9）：`PQsendQueryParams` → `PQflush` 三态 → `PQconsumeInput` 读到不 busy →
/// `PQgetResult` 循环到 NULL；错误路径也要把剩余结果取干净，否则下一条查询会读到上一条
/// 的残留（静默错位）。
///
/// 本头文件不 include `libpq-fe.h`：`PGconn` 前置声明为 `struct pg_conn`，与 libpq 的
/// `typedef struct pg_conn PGconn;` 是同一个类型。

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <uvpp/core/cancel.h>
#include <uvpp/core/export.h>
#include <uvpp/core/loop.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/store/postgres/pg_error.h>
#include <uvpp/store/postgres/pg_param.h>
#include <uvpp/store/postgres/pg_result.h>

struct pg_conn;

namespace uvpp {
namespace store {
namespace postgres {

/// libpq 的 `PGconn`。
using PgConn = ::pg_conn;

/// 连接配置（`PLAN-POSTGRES` §16）。
struct ConnectionOptions {
  std::string host;                 ///< 域名：TLS SNI 与证书校验用
  std::string hostaddr;             ///< 已解析 IP：规避 libpq 内部 DNS 阻塞
  std::uint16_t port = 5432;
  std::string dbname;
  std::string user;
  std::string password;             ///< 建议留空，改用 .pgpass / 环境变量
  std::string sslmode = "prefer";   ///< disable|allow|prefer|require|verify-ca|verify-full
  std::string application_name = "uvpp";
  std::string options;              ///< 透传服务端，如 "-c statement_timeout=10s"
  std::chrono::milliseconds connect_timeout{5000};
  /// 五条会话 `SET` 的独立预算（任务书 §13.2）：与 `connect_timeout` 分开起表，卡在握手
  /// 不会吃掉初始化预算，反之亦然。
  std::chrono::milliseconds session_timeout{3000};
  std::chrono::milliseconds command_timeout{10000};
  /// `PQcancel` 自身时限（任务书 §13.2）：`Work` 线程里的 `PQcancel` 是阻塞调用，环上只
  /// 计时不打断——到点记一次 `CancelTimeoutCount()`（`pg.cancel.timeout`），工作线程仍会
  /// 自己跑完并释放 `PGcancel`。
  std::chrono::milliseconds cancel_timeout{1000};
};

/// `PQconnectStartParams` 的 keyword / value 参数数组（顺序固定，逐项可单测）。
struct ConnectParamList {
  std::vector<std::string> keys;
  std::vector<std::string> values;
};

/// 由 `ConnectionOptions` 组装参数数组。**不调用任何 `PQ*`**，纯逻辑。
///
/// 顺序固定为：`host, hostaddr, port, dbname, user, password, sslmode,
/// connect_timeout, application_name, options`。空串字段不传（libpq 把空串当作
/// "显式给了空值"，与"没给"语义不同）；`port == 0` 也不传（走 libpq 默认 5432）。
/// `connect_timeout` 以秒向上取整（libpq 的该参数是秒；毫秒精度由 `Timeout` 保证）。
UVPP_API ConnectParamList BuildConnectParams(const ConnectionOptions& options);

/// 建连后一次性下发的五条会话 `SET`（`PLAN-POSTGRES` §4-2 / 任务书 §8.2）。
///
/// 这五条是解码器的前提：`bytea_output='hex'`、`standard_conforming_strings=on`、
/// `client_encoding='UTF8'`、`DateStyle='ISO, MDY'`、`TimeZone='UTC'`。业务 SQL 不得
/// 再改这些 GUC，归还连接时也不得 `DISCARD ALL`。
UVPP_API std::string_view SessionInitSql() noexcept;

/// `PQtransactionStatus` 的语义化镜像（`PLAN-POSTGRES` §14-4）。
enum class TxStatus {
  kIdle,     ///< `PQTRANS_IDLE`：不在事务里
  kActive,   ///< `PQTRANS_ACTIVE`：命令在途（只在执行过程中短暂出现）
  kInTx,     ///< `PQTRANS_INTRANS`：事务中，可继续执行
  kInError,  ///< `PQTRANS_INERROR`：事务已废，业务 `Execute` 一律 `UV_EPIPE`，只能 ROLLBACK
  kUnknown,  ///< `PQTRANS_UNKNOWN`：连接已坏 / 无连接
};

UVPP_API const char* TxStatusName(TxStatus status) noexcept;

/// `pg.cancel.sent` 的进程级计数：已提交到 `Work` 线程池的 `PQcancel` 次数（PG6 接 MetricSink）。
UVPP_API std::uint64_t CancelSentCount() noexcept;
/// `pg.cancel.timeout` 的进程级计数：`PQcancel` 超过 `cancel_timeout` 仍未返回的次数。
UVPP_API std::uint64_t CancelTimeoutCount() noexcept;

/// 连接状态：只有 `kReady` 允许 `Execute`。
enum class ConnState {
  kIdle,      ///< 未建连 / 已关闭
  kConnecting,///< PQconnectPoll 循环中
  kSession,   ///< 建连完成，正在下发五条 SET
  kReady,     ///< 可执行语句
  kPoisoned,  ///< 已判死：只允许 Close
};

UVPP_API const char* ConnStateName(ConnState state) noexcept;

class Lease;
class Transaction;

/// 一条连接（非线程安全，只在自己的 loop 线程上使用）。
class UVPP_API Connection final : public std::enable_shared_from_this<Connection> {
 public:
  /// 建连（非阻塞）：`PQconnectStartParams` → `PQconnectPoll` 循环（`Poll` 等 fd）→
  /// `PQsetnonblocking` → 五条会话 `SET`。
  ///
  /// 失败时**不返回 `Connection`**（对象连同 `PGconn` 一起销毁），所以错误原文走
  /// `error_text` 这个可选 out 参数：非空时写上 `PQerrorMessage` 原文（含 `SqlError`
  /// 的会话初始化失败写 `PQresultErrorMessage`）；超时 / 取消是本地判定、没有 libpq
  /// 原文，写按错误码生成的兜底文案（如 `postgres: connect timed out`），保证失败时
  /// 非空。`error_text` 由调用方保证在 `co_await` 期间存活；不需要原文时传 `nullptr`。
  ///
  /// `session_init_failed`（可选）在失败时写入：失败发生在五条会话 `SET` 阶段
  /// （`pg.session.init_failed`）为 `true`，发生在建连（TCP + TLS + 认证）阶段为 `false`；
  /// 成功时不改写。
  static Task<Result<std::shared_ptr<Connection>>> Create(Loop* loop, ConnectionOptions options,
                                                         CancelToken token = {},
                                                         std::string* error_text = nullptr,
                                                         bool* session_init_failed = nullptr);

  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;
  ~Connection();

  Loop* loop() const noexcept;
  const ConnectionOptions& options() const noexcept;
  ConnState state() const noexcept;
  bool healthy() const noexcept;

  /// 执行一条参数化语句（任务书 §9 的五步：`PQsendQueryParams` → `PQflush` 三态 →
  /// `PQconsumeInput` 读到不 busy（即 `DrainUntilReady`）→ `PQgetResult` 循环到 NULL）。
  ///
  /// 前置：`state() == kReady`；`PQTRANS_INERROR` 直接 `UV_EPIPE`（必须先 `ROLLBACK`，
  /// 否则后续语句全被服务端以 `25P02` 拒绝）。
  ///
  /// 失败时 `Result::error()` 的含义：
  ///
  /// * `UV_EPIPE`：连接级失败——`PQstatus != CONNECTION_OK`、`PQconsumeInput` 返回 0、
  ///   或入口的 `PQTRANS_INERROR`。传输类失败时连接已 `Poison()` + `Close()`，不可再用；
  ///   `INERROR` 时连接还活着，但必须先 `ROLLBACK`；
  /// * `UV_ETIMEDOUT` / `UV_ECANCELED`：超出 `options.command_timeout` 或被调用方取消。
  ///   连接在途的语句无法安全接续，同样 `Poison()` + `Close()`（`PQcancel` 走 `Work`
  ///   在 PG4 接上，届时先 cancel 再关）；
  /// * `SqlErrorCode(kind)`：服务端拒绝了这条 SQL。结构化快照在 `last_sql_error()`；
  ///   连接仍可用（除 SQLSTATE 属连接类，此时 `PQstatus` 已不是 OK，连接同样作废）；
  /// * `UV_EBUSY` / `UV_EPROTO` / `UV_ENOTSUP`：本地状态错（已有命令在途 / 未就绪 /
  ///   COPY 状态——`COPY` 不在 v1 范围）。
  /// * `UV_EINVAL`：`Timeout::Arm` 失败（loop 为空）等本地参数错。
  ///
  /// 成功时 `last_sql_error()` 清零。`token` 由调用方持有取消源；`command_timeout` 只
  /// 负责挂表，两者任一触发都返回对应原因码。错误路径上的 `PQgetResult` 一律取到 NULL
  /// （结果取干净），否则下一条查询会读到上一条的残留（§9.1-3/4）。
  Task<Result<QueryResult>> Execute(const Query& query, CancelToken token = {});

  /// 关闭并按需释放；幂等。
  void Close() noexcept;
  /// 标记为不可复用：归还路径据此丢弃而不是放回空闲队列。
  void Poison() noexcept;

  /// 最近一次 `PQerrorMessage` 原文（建连失败 / 会话初始化失败 / 传输级失败时）；成功时为空。
  const std::string& last_error() const noexcept;

  /// 最近一次 SQL 执行失败的结构化快照：`Execute` 因 SQLSTATE 错误失败时填充
  /// （`sqlstate` 五字符 + `kind` / `message` / `detail` / `hint`）；成功或传输级失败时
  /// 清零（`SqlState()` 为空）。
  const SqlError& last_sql_error() const noexcept;

  /// `PQtransactionStatus` 的原始值（`PQTRANS_IDLE` / `PQTRANS_INTRANS` / `PQTRANS_INERROR`）。
  int transaction_status() const noexcept;

  /// `PQtransactionStatus` 的语义枚举（`TxStatus::kInError` 即事务已废）。
  TxStatus transaction_state() const noexcept;

  /// 底层句柄（`store` 内部与适配层用；对外不要持有）。
  PgConn* handle() const noexcept;

 private:
  struct Impl;
  explicit Connection(std::unique_ptr<Impl> impl) noexcept;

  /// 建连状态机本体（`Create` 里调用）：建连段用 `connect_timeout`、会话初始化段用
  /// `session_timeout` 两段独立预算（§13.2）。
  Task<Result<void>> Connect(CancelToken token);

  /// `Execute` 的本体：`allow_in_error` 为真时放行 `PQTRANS_INERROR`（只给 `ROLLBACK` 用）。
  Task<Result<QueryResult>> ExecuteImpl(const Query& query, CancelToken token, bool allow_in_error);

  /// 控制语句通道（`BEGIN` / `COMMIT` / `ROLLBACK`）：不发参数、允许穿过 `PQTRANS_INERROR`
  /// 拦截。只开放给 `Transaction` 与 `Lease` 归还路径，业务 SQL 走 `Execute`。
  Task<Result<void>> ExecuteControl(std::string_view sql, CancelToken token = {});

  /// 把 `PQcancel` 提交到 `Work` 线程池（不阻塞 loop、不等结果，回调里 `PQfreeCancel`）。
  /// `Execute` 超时 / 取消时调用；先取 `PGcancel` 副本再关连接，工作线程不碰 `PGconn`。
  void RequestCancel() noexcept;

  friend class Lease;
  friend class Transaction;

  std::unique_ptr<Impl> impl_;
};

}  // namespace postgres
}  // namespace store
}  // namespace uvpp

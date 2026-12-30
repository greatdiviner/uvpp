// uvpp - pcdn::deploy::PgTaskStore：部署任务的 PostgreSQL 持久化（S5）。
//
// SPDX-License-Identifier: MIT
//
// 表（`docs/sql/0002_pcdn_services.sql` S5 段落）：
//   task              — 每条部署任务一行（状态机、attempts、lease_misses、deadline、spec）
//   task_event        — 状态迁移审计（created/dispatched/ack/pulled/lease_miss/retry/done/failed/expired/dead_letter）
//   task_dead_letter  — 重派耗尽的任务（与 `task.state = failed` 同步写）
//
// `spec` 是 `jsonb`，但本库不带 JSON 解析器，所以只存/取固定形状 `{"source_nodes":["a","b"]}`：
// 编码/解码由本文件的成对最小实现完成（只处理 `"` 与 `\` 转义），解码失败返回 `UV_EPROTO`；
// 其余字段（group_hash/priority/deadline/attempts/lease_misses/detail/state）各占一列。
// 时间列用 `to_timestamp($n::bigint / 1000.0)` 写、`(EXTRACT(EPOCH FROM ts)*1000)::bigint` 读回。
//
// 只在 `UVPP_HAS_POSTGRES=1` 时可见/编译。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#if defined(UVPP_HAS_POSTGRES) && UVPP_HAS_POSTGRES

#include <uvpp/pcdn/deploy_dispatcher.h>
#include <uvpp/store/postgres/pg_pool.h>

#include <string>
#include <string_view>

namespace uvpp {
namespace pcdn {
namespace deploy {

/// `spec` 列（`{"source_nodes":[...]}`）的编解码，公开出来供单测直接断言。
UVPP_API std::string EncodeTaskSpec(const std::vector<std::string>& source_nodes);
UVPP_API bool DecodeTaskSpec(std::string_view spec_json,
                             std::vector<std::string>* source_nodes);

class UVPP_API PgTaskStore final : public TaskStore {
 public:
  explicit PgTaskStore(store::postgres::Pool& pool) : pool_(pool) {}

  Task<Result<bool>> Insert(const TaskRecord& record) override;
  Task<Result<std::optional<TaskRecord>>> Get(std::string_view task_id) override;
  Task<Result<void>> Save(const TaskRecord& record) override;
  Task<Result<void>> AppendEvent(std::string_view task_id, std::string_view kind,
                                 std::string_view detail_json, std::uint64_t ts_ms) override;
  Task<Result<void>> DeadLetter(std::string_view task_id, std::string_view reason,
                                std::uint64_t ts_ms) override;
  Task<Result<std::vector<TaskRecord>>> ListActive(std::size_t limit) override;

 private:
  store::postgres::Pool& pool_;
};

}  // namespace deploy
}  // namespace pcdn
}  // namespace uvpp

#endif  // UVPP_HAS_POSTGRES
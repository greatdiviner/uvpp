// uvpp - pcdn::heat::PgHeatRollup：热度汇聚的 PG 落库（S4）。
//
// SPDX-License-Identifier: MIT
//
// 表（`docs/sql/0002_pcdn_services.sql` 的 S4 部分）：
//
//   heat_rollup(bucket_ts, kind, key, score, bytes, updated_at, pk(bucket_ts, kind, key))
//   heat_delta(node_id, epoch, seq, ts, payload, pk(node_id, epoch, seq))  -- 审计表，热路径不写
//
// 三条与语义层对齐的硬约束：
//   1. `WriteBucket` 一个桶的 TopN 行放在**一个事务**里：一个桶要么整份可见，要么一行都不可见；
//      重复写同一个桶（`ON CONFLICT DO UPDATE`）是幂等的（写者重试 / 双写）。
//   2. `score` 是已衰减的定点分数（1 hit = 1000 分），`bytes` 是该 5 分钟桶内的字节累计
//      （不衰减）——两者语义不同，不混列。
//   3. `kind` 用 `HeatKind` 的枚举值（1 = piece, 2 = file），不存文本，避免大小写/别名漂移。
//
// 只在 `UVPP_HAS_POSTGRES=1` 时可见/编译。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#if defined(UVPP_HAS_POSTGRES) && UVPP_HAS_POSTGRES

#include <uvpp/core/task.h>
#include <uvpp/pcdn/resource/heat_aggregate.h>
#include <uvpp/store/postgres/pg_pool.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace uvpp {
namespace pcdn {
namespace heat {

class UVPP_API PgHeatRollup final : public HeatRollupStore {
 public:
  explicit PgHeatRollup(store::postgres::Pool& pool) noexcept : pool_(pool) {}

  Task<Result<void>> WriteBucket(std::uint64_t bucket_ts_ms,
                                 std::span<const RollupRecord> rows) override;
  Task<Result<std::vector<RollupRecord>>> TopAt(std::uint64_t bucket_ts_ms, HeatKind kind,
                                                std::size_t limit) override;
  Task<Result<std::vector<RollupRecord>>> History(HeatKind kind, std::string_view key_text,
                                                  std::uint64_t from_bucket_ms,
                                                  std::uint64_t to_bucket_ms) override;

 private:
  store::postgres::Pool& pool_;
};

}  // namespace heat
}  // namespace pcdn
}  // namespace uvpp

#endif  // UVPP_HAS_POSTGRES
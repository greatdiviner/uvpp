// PgCatalog 契约测试（PG6）：同一套 `RunCatalogContract` 分别在
//   1) 假 `PgCommandPort`（进程内存模拟 catalog 用到的 SQL 子集，本地必跑）；
//   2) `PgPoolPort`（`store::postgres::Client/Pool` → 真 PostgreSQL，`PGTEST_DSN` 门控，
//      本机未设 DSN 打印 SKIP）上执行。
// 覆盖 ResourceCatalog 的全部 15 个方法：资源接入幂等/拒绝改长度、分页排序、状态更新、
// block 权威冻结（改 hash → UV_EEXIST）、部署任务、投票唯一（重复不覆盖）、副本 upsert /
// 排序 / 删除（含 UV_ENOENT）、未知条目 nullopt / UV_ENOENT。
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"
#include "test_support.h"

#include <uvpp/core/go.h>
#include <uvpp/core/loop_thread.h>
#include <uvpp/core/task.h>
#include <uvpp/pcdn/resource/catalog.h>
#include <uvpp/pcdn/resource/file_id.h>
#include <uvpp/pcdn/resource/layout.h>
#include <uvpp/pcdn/resource/redis_index.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#if defined(UVPP_HAS_POSTGRES) && UVPP_HAS_POSTGRES
#include "../store/pg_test_dsn.h"
#include <uvpp/pcdn/resource/pg_port.h>
#include <uvpp/store/postgres/pg_client.h>
#include <uvpp/store/postgres/pg_pool.h>
#endif

using namespace std::chrono_literals;

namespace {

using uvpp::LoopThread;
using uvpp::Result;
using uvpp::Task;
using uvpp::pcdn::resource::BlockAuthority;
using uvpp::pcdn::resource::BlockStatus;
using uvpp::pcdn::resource::BuildFileId;
using uvpp::pcdn::resource::CatalogEntry;
using uvpp::pcdn::resource::DeployTaskRow;
using uvpp::pcdn::resource::Digest;
using uvpp::pcdn::resource::FileStatus;
using uvpp::pcdn::resource::PgCatalog;
using uvpp::pcdn::resource::PgCommandPort;
using uvpp::pcdn::resource::PgResult;
using uvpp::pcdn::resource::PgSchemaSql;
using uvpp::pcdn::resource::RegistrationResult;
using uvpp::pcdn::resource::ReplicaRow;
using uvpp::pcdn::resource::ReplicaState;
using uvpp::pcdn::resource::ResourceCatalog;
using uvpp::pcdn::resource::ResourceRegistration;
using uvpp::pcdn::resource::VoteInsert;
using uvpp::pcdn::resource::VoteRow;
using uvpp::pcdn::resource::kBlockSize;
using uvpp::pcdn::resource::kPieceSize;
using uvpp_test::Cell;

Digest Pattern(std::uint8_t seed) {
  Digest digest{};
  for (std::size_t i = 0; i < digest.size(); ++i) {
    digest[i] = static_cast<std::uint8_t>(seed + i * 7 + 1);
  }
  return digest;
}

Result<Digest> DigestOf(const std::string& url) {
  auto identity = BuildFileId(url);
  if (!identity) return uvpp::Error(identity.error());
  return Result<Digest>(identity->digest);
}

// ---------------------------------------------------------------------------
// 进程内存版 `PgCommandPort`：按 catalog 发出的固定 SQL 做状态机模拟
// ---------------------------------------------------------------------------

class InMemoryPgPort final : public PgCommandPort {
 public:
  Task<Result<PgResult>> Query(std::string_view sql,
                               std::span<const std::string_view> params) override {
    co_return Handle(sql, params);
  }

 private:
  struct ResourceRow {
    std::string digest;
    std::string file_id;
    std::string source_url;
    std::uint64_t total_size = 0;
    std::uint64_t block_size = 0;
    std::uint64_t piece_size = 0;
    std::uint64_t block_count = 0;
    std::uint64_t status = 0;
    std::uint64_t created_at = 0;
    std::uint64_t updated_at = 0;
  };
  struct BlockRow {
    std::string digest;
    std::uint32_t block_id = 0;
    std::string block_sha256;
    std::uint64_t total_size = 0;
    std::uint64_t block_length = 0;
    std::uint64_t status = 0;
    std::uint64_t confirmed_at = 0;
    std::uint64_t created_at = 0;
    std::uint64_t updated_at = 0;
  };
  struct TaskRow {
    std::string task_id;
    std::string digest;
    std::uint32_t block_id = 0;
    std::string source_url;
    std::uint64_t status = 0;
    std::uint64_t created_at = 0;
    std::uint64_t updated_at = 0;
  };
  struct VoteData {
    std::uint64_t id = 0;
    std::string task_id;
    std::string digest;
    std::uint32_t block_id = 0;
    std::string node_id;
    std::string reported_hash;
    std::uint64_t actual_length = 0;
    std::uint64_t created_at = 0;
  };
  struct ReplicaData {
    std::string digest;
    std::uint32_t block_id = 0;
    std::string node_id;
    std::string endpoint_ref;
    std::uint64_t state = 0;
    bool has_hash = false;
    std::string reported_hash;
    bool has_report_at = false;
    std::uint64_t last_report_at = 0;
    bool has_load = false;
    std::uint64_t load = 0;
    bool has_weight = false;
    std::uint64_t weight = 0;
  };

  static bool IsNull(std::string_view param) noexcept { return param.data() == nullptr; }

  /// bytea 文本参数（`\x` + 小写 hex）→ 纯 hex 串（模拟 PG 的 `encode(col,'hex')`）。
  static std::string HexOf(std::string_view param) {
    if (param.size() >= 2 && param[0] == '\\' && param[1] == 'x') {
      return std::string(param.substr(2));
    }
    static const char kDigits[] = "0123456789abcdef";
    std::string out;
    for (unsigned char c : param) {
      out.push_back(kDigits[c >> 4]);
      out.push_back(kDigits[c & 0x0F]);
    }
    return out;
  }
  static std::uint64_t U64(std::string_view text) {
    std::uint64_t value = 0;
    for (char c : text) {
      if (c < '0' || c > '9') break;
      value = value * 10 + static_cast<std::uint64_t>(c - '0');
    }
    return value;
  }
  static std::uint64_t OptU64(std::string_view text) { return IsNull(text) ? 0 : U64(text); }
  static std::uint64_t U32(std::string_view text) { return U64(text); }
  static std::string ToText(std::uint64_t value) { return std::to_string(value); }
  static std::optional<std::string> Nullable(std::string_view text) {
    if (IsNull(text)) return std::nullopt;
    return std::string(text);
  }

  std::uint64_t Tick() { return ++clock_; }

  Result<PgResult> Handle(std::string_view sql, std::span<const std::string_view> params) {
    if (sql.find("INSERT INTO resource_catalog") != std::string_view::npos) {
      return UpsertResource(params);
    }
    if (sql.find("UPDATE resource_catalog SET status") != std::string_view::npos) {
      const std::string digest = HexOf(params[0]);
      auto it = resources_.find(digest);
      if (it == resources_.end()) return Command("UPDATE 0", 0);
      it->second.status = U64(params[1]);
      it->second.updated_at = Tick();
      return Command("UPDATE 1", 1);
    }
    if (sql.find("FROM resource_catalog") != std::string_view::npos) {
      return SelectResources(sql, params);
    }
    if (sql.find("INSERT INTO block_index_authority") != std::string_view::npos) {
      return UpsertBlock(params);
    }
    if (sql.find("FROM block_index_authority") != std::string_view::npos) {
      return SelectBlocks(sql, params);
    }
    if (sql.find("INSERT INTO deployment_task") != std::string_view::npos) {
      return UpsertTask(params);
    }
    if (sql.find("UPDATE deployment_task SET status") != std::string_view::npos) {
      const std::string task = HexOf(params[0]);
      auto it = tasks_.find(task);
      if (it == tasks_.end()) return Command("UPDATE 0", 0);
      it->second.status = U64(params[1]);
      it->second.updated_at = Tick();
      return Command("UPDATE 1", 1);
    }
    if (sql.find("FROM deployment_task") != std::string_view::npos) {
      const std::string task = HexOf(params[0]);
      auto it = tasks_.find(task);
      if (it == tasks_.end()) return Rows({});
      const TaskRow& row = it->second;
      return Rows({std::vector<std::optional<std::string>>{row.task_id, row.digest,
                                                           ToText(row.block_id), row.source_url,
                                                           ToText(row.status),
                                                           ToText(row.created_at),
                                                           ToText(row.updated_at)}});
    }
    if (sql.find("INSERT INTO block_vote") != std::string_view::npos) {
      return InsertVote(params);
    }
    if (sql.find("FROM block_vote") != std::string_view::npos) {
      return SelectVotes(params);
    }
    if (sql.find("INSERT INTO block_replica") != std::string_view::npos) {
      return UpsertReplica(params);
    }
    if (sql.find("DELETE FROM block_replica") != std::string_view::npos) {
      const auto key = std::make_tuple(HexOf(params[0]), static_cast<std::uint32_t>(U32(params[1])),
                                       HexOf(params[2]));
      if (replicas_.erase(key) == 0) return Command("DELETE 0", 0);
      return Command("DELETE 1", 1);
    }
    if (sql.find("FROM block_replica") != std::string_view::npos) {
      return SelectReplicas(params);
    }
    return uvpp::Error(UV_ENOTSUP);
  }

  static Result<PgResult> Command(const char* tag, std::uint64_t affected) {
    PgResult result;
    result.command_tag = tag;
    result.affected_rows = affected;
    return Result<PgResult>(std::move(result));
  }
  static Result<PgResult> Rows(std::vector<std::vector<std::optional<std::string>>> rows) {
    PgResult result;
    result.rows = std::move(rows);
    return Result<PgResult>(std::move(result));
  }

  Result<PgResult> UpsertResource(std::span<const std::string_view> params) {
    if (params.size() != 8) return uvpp::Error(UV_EINVAL);
    const std::string digest = HexOf(params[0]);
    const std::uint64_t total = U64(params[3]);
    auto it = resources_.find(digest);
    if (it == resources_.end()) {
      ResourceRow row;
      row.digest = digest;
      row.file_id = std::string(params[1]);
      row.source_url = std::string(params[2]);
      row.total_size = total;
      row.block_size = U64(params[4]);
      row.piece_size = U64(params[5]);
      row.block_count = U64(params[6]);
      row.status = U64(params[7]);
      row.created_at = Tick();
      row.updated_at = row.created_at;
      resources_.emplace(digest, std::move(row));
      return Rows({{std::optional<std::string>("t")}});
    }
    if (it->second.total_size == total) {
      it->second.source_url = std::string(params[2]);
      it->second.updated_at = Tick();
      return Rows({{std::optional<std::string>("f")}});
    }
    return Rows({});  // ON CONFLICT ... WHERE total_size 相等 不成立 → 0 行
  }

  Result<PgResult> SelectResources(std::string_view sql,
                                   std::span<const std::string_view> params) {
    auto emit = [](const ResourceRow& row) {
      return std::vector<std::optional<std::string>>{
          row.digest, row.file_id, row.source_url, ToText(row.total_size), ToText(row.block_size),
          ToText(row.piece_size), ToText(row.block_count), ToText(row.status),
          ToText(row.created_at), ToText(row.updated_at)};
    };
    if (sql.find("WHERE file_id_sha256 = $1::bytea LIMIT 1") != std::string_view::npos) {
      auto it = resources_.find(HexOf(params[0]));
      if (it == resources_.end()) return Rows({});
      std::vector<std::vector<std::optional<std::string>>> rows;
      rows.push_back(emit(it->second));
      return Rows(std::move(rows));
    }
    const std::uint64_t limit = U64(params[0]);
    const std::uint64_t offset = U64(params[1]);
    std::vector<std::vector<std::optional<std::string>>> rows;
    std::uint64_t index = 0;
    for (const auto& [key, row] : resources_) {
      if (index++ < offset) continue;
      if (rows.size() >= limit) break;
      rows.push_back(emit(row));
    }
    return Rows(std::move(rows));
  }

  Result<PgResult> UpsertBlock(std::span<const std::string_view> params) {
    if (params.size() != 7) return uvpp::Error(UV_EINVAL);
    const std::string digest = HexOf(params[0]);
    const auto block_id = static_cast<std::uint32_t>(U32(params[1]));
    const std::string hash = HexOf(params[2]);
    const auto key = std::make_pair(digest, block_id);
    const std::uint64_t status = U64(params[5]);
    auto it = blocks_.find(key);
    if (it != blocks_.end()) {
      // 已确认（status == 2）的 hash 冻死：改 hash 被 WHERE 拦下 → 0 行。
      if (it->second.status == 2 && it->second.block_sha256 != hash) return Rows({});
      it->second.block_sha256 = hash;
      it->second.total_size = U64(params[3]);
      it->second.block_length = U64(params[4]);
      it->second.status = status;
      it->second.confirmed_at = U64(params[6]);
      it->second.updated_at = Tick();
    } else {
      BlockRow row;
      row.digest = digest;
      row.block_id = block_id;
      row.block_sha256 = hash;
      row.total_size = U64(params[3]);
      row.block_length = U64(params[4]);
      row.status = status;
      row.confirmed_at = U64(params[6]);
      row.created_at = Tick();
      row.updated_at = row.created_at;
      blocks_.emplace(key, std::move(row));
    }
    return Rows({{std::optional<std::string>(std::to_string(block_id))}});
  }

  Result<PgResult> SelectBlocks(std::string_view sql, std::span<const std::string_view> params) {
    auto emit = [](const BlockRow& row) {
      return std::vector<std::optional<std::string>>{
          row.digest, ToText(row.block_id), row.block_sha256, ToText(row.total_size),
          ToText(row.block_length), ToText(row.status), ToText(row.confirmed_at),
          ToText(row.created_at), ToText(row.updated_at)};
    };
    const std::string digest = HexOf(params[0]);
    if (sql.find("WHERE file_id_sha256 = $1::bytea AND block_id = $2::integer") !=
        std::string_view::npos) {
      auto it = blocks_.find(std::make_pair(digest, static_cast<std::uint32_t>(U32(params[1]))));
      if (it == blocks_.end()) return Rows({});
      std::vector<std::vector<std::optional<std::string>>> rows;
      rows.push_back(emit(it->second));
      return Rows(std::move(rows));
    }
    const std::uint64_t limit = U64(params[1]);
    const std::uint64_t offset = U64(params[2]);
    std::vector<std::vector<std::optional<std::string>>> rows;
    std::uint64_t seen = 0;
    for (const auto& [key, row] : blocks_) {  // map 按 (digest, block_id) 升序
      if (key.first != digest) continue;
      if (seen++ < offset) continue;
      if (rows.size() >= limit) break;
      rows.push_back(emit(row));
    }
    return Rows(std::move(rows));
  }

  Result<PgResult> UpsertTask(std::span<const std::string_view> params) {
    if (params.size() != 5) return uvpp::Error(UV_EINVAL);
    const std::string task = HexOf(params[0]);
    auto it = tasks_.find(task);
    if (it != tasks_.end()) {
      it->second.status = U64(params[4]);
      it->second.updated_at = Tick();
      return Command("INSERT 0 1", 1);
    }
    TaskRow row;
    row.task_id = task;
    row.digest = HexOf(params[1]);
    row.block_id = static_cast<std::uint32_t>(U32(params[2]));
    row.source_url = std::string(params[3]);
    row.status = U64(params[4]);
    row.created_at = Tick();
    row.updated_at = row.created_at;
    tasks_.emplace(task, std::move(row));
    return Command("INSERT 0 1", 1);
  }

  Result<PgResult> InsertVote(std::span<const std::string_view> params) {
    if (params.size() != 6) return uvpp::Error(UV_EINVAL);
    const std::string task = HexOf(params[0]);
    const std::string node = HexOf(params[3]);
    for (const auto& vote : votes_) {
      if (vote.task_id == task && vote.node_id == node) return Rows({});  // DO NOTHING → 0 行
    }
    VoteData row;
    row.id = ++next_vote_id_;
    row.task_id = task;
    row.digest = HexOf(params[1]);
    row.block_id = static_cast<std::uint32_t>(U32(params[2]));
    row.node_id = node;
    row.reported_hash = HexOf(params[4]);
    row.actual_length = U64(params[5]);
    row.created_at = Tick();
    votes_.push_back(std::move(row));
    return Rows({{std::optional<std::string>(std::to_string(next_vote_id_))}});
  }

  Result<PgResult> SelectVotes(std::span<const std::string_view> params) {
    const std::string task = HexOf(params[0]);
    std::vector<std::vector<std::optional<std::string>>> rows;
    for (const auto& vote : votes_) {
      if (vote.task_id != task) continue;
      rows.push_back({vote.task_id, vote.digest, ToText(vote.block_id), vote.node_id,
                      vote.reported_hash, ToText(vote.actual_length), ToText(vote.created_at)});
    }
    return Rows(std::move(rows));
  }

  Result<PgResult> UpsertReplica(std::span<const std::string_view> params) {
    if (params.size() != 9) return uvpp::Error(UV_EINVAL);
    ReplicaData row;
    row.digest = HexOf(params[0]);
    row.block_id = static_cast<std::uint32_t>(U32(params[1]));
    row.node_id = HexOf(params[2]);
    row.endpoint_ref = HexOf(params[3]);
    row.state = U64(params[4]);
    if (!IsNull(params[5])) {
      row.has_hash = true;
      row.reported_hash = HexOf(params[5]);
    }
    if (!IsNull(params[6])) {
      row.has_report_at = true;
      row.last_report_at = U64(params[6]);
    }
    if (!IsNull(params[7])) {
      row.has_load = true;
      row.load = U64(params[7]);
    }
    if (!IsNull(params[8])) {
      row.has_weight = true;
      row.weight = U64(params[8]);
    }
    replicas_[std::make_tuple(row.digest, row.block_id, row.node_id)] = std::move(row);
    return Command("INSERT 0 1", 1);
  }

  Result<PgResult> SelectReplicas(std::span<const std::string_view> params) {
    const std::string digest = HexOf(params[0]);
    const auto block_id = static_cast<std::uint32_t>(U32(params[1]));
    std::vector<std::vector<std::optional<std::string>>> rows;
    for (const auto& [key, row] : replicas_) {  // map 按 (digest, block_id, node_id) 升序
      if (row.digest != digest || row.block_id != block_id) continue;
      std::vector<std::optional<std::string>> cells;
      cells.emplace_back(row.digest);
      cells.emplace_back(ToText(row.block_id));
      cells.emplace_back(row.node_id);
      cells.emplace_back(row.endpoint_ref);
      cells.emplace_back(ToText(row.state));
      cells.emplace_back(row.has_hash ? std::optional<std::string>(row.reported_hash)
                                      : std::nullopt);
      cells.emplace_back(row.has_report_at ? std::optional<std::string>(ToText(row.last_report_at))
                                           : std::nullopt);
      cells.emplace_back(row.has_load ? std::optional<std::string>(ToText(row.load)) : std::nullopt);
      cells.emplace_back(row.has_weight ? std::optional<std::string>(ToText(row.weight))
                                        : std::nullopt);
      rows.push_back(std::move(cells));
    }
    return Rows(std::move(rows));
  }

  std::uint64_t clock_ = 1700000000;
  std::uint64_t next_vote_id_ = 0;
  std::map<std::string, ResourceRow> resources_;
  std::map<std::pair<std::string, std::uint32_t>, BlockRow> blocks_;
  std::map<std::string, TaskRow> tasks_;
  std::vector<VoteData> votes_;
  std::map<std::tuple<std::string, std::uint32_t, std::string>, ReplicaData> replicas_;
};

// ---------------------------------------------------------------------------
// 契约本体（协程内不抛断言：只记录失败步骤与错误码，断言在测试主体）
// ---------------------------------------------------------------------------

struct ContractOutcome {
  int error = 0;  ///< 0 = 全部通过；-1 = 布尔断言失败；>0 = 意外的错误码
  std::string step;
};

Task<ContractOutcome> RunCatalogContract(ResourceCatalog& catalog, const std::string& tag) {
  ContractOutcome out;
  auto expect = [&out](bool condition, const char* step) {
    if (!condition && out.error == 0) {
      out.error = -1;
      out.step = step;
    }
  };
  auto fail = [&out](int code, const char* step) {
    if (out.error == 0) {
      out.error = code;
      out.step = step;
    }
  };

  const std::string url_a = "https://example.test/" + tag + "/a";
  const std::string url_b = "https://example.test/" + tag + "/b";
  const std::string url_c = "https://example.test/" + tag + "/c";
  const std::string url_missing = "https://example.test/" + tag + "/missing";
  auto digest_a = DigestOf(url_a);
  auto digest_b = DigestOf(url_b);
  auto digest_c = DigestOf(url_c);
  auto digest_missing = DigestOf(url_missing);
  if (!digest_a || !digest_b || !digest_c || !digest_missing) {
    fail(UV_EINVAL, "digest-of-urls");
    co_return out;
  }

  // ---- 资源接入：created=true，字段回读 ----
  {
    ResourceRegistration registration{url_a, 1024};
    auto result = co_await catalog.RegisterResource(registration, 1700000000);
    if (!result) {
      fail(result.error(), "register-a-first");
      co_return out;
    }
    expect(result->created, "register-a-created");
    expect(result->entry.file_id_sha256 == digest_a.value(), "register-a-digest");
    expect(result->entry.source_url == url_a, "register-a-url");
    expect(result->entry.total_size == 1024, "register-a-total");
    expect(result->entry.block_size == kBlockSize, "register-a-block-size");
    expect(result->entry.piece_size == kPieceSize, "register-a-piece-size");
    expect(result->entry.block_count == 1, "register-a-block-count");
    expect(result->entry.status == FileStatus::kPending, "register-a-status");
  }

  // ---- 重复接入：created=false，URL 刷新；不同长度拒绝 UV_EINVAL ----
  {
    const std::string url_a_v2 = url_a + "?sig=2";
    ResourceRegistration again{url_a_v2, 1024};
    auto result = co_await catalog.RegisterResource(again, 1700000001);
    if (!result) {
      fail(result.error(), "register-a-again");
      co_return out;
    }
    expect(!result->created, "register-a-again-not-created");
    expect(result->entry.source_url == url_a_v2, "register-a-again-url-refreshed");

    ResourceRegistration bigger{url_a, 2048};
    auto rejected = co_await catalog.RegisterResource(bigger, 1700000002);
    if (rejected) {
      fail(0, "register-a-size-change-should-fail");
      co_return out;
    }
    expect(rejected.error() == UV_EINVAL, "register-a-size-change-einval");
  }

  // ---- 查询：命中 / 未知 nullopt ----
  {
    auto found = co_await catalog.FindResource(digest_a.value());
    if (!found) {
      fail(found.error(), "find-a");
      co_return out;
    }
    expect(found->has_value(), "find-a-present");
    if (found->has_value()) {
      expect((*found)->total_size == 1024, "find-a-total");
      expect((*found)->source_url == url_a + "?sig=2", "find-a-refreshed-url");
    }
    auto missing = co_await catalog.FindResource(digest_missing.value());
    if (!missing) {
      fail(missing.error(), "find-missing");
      co_return out;
    }
    expect(!missing->has_value(), "find-missing-absent");
  }

  // ---- 状态更新：命中生效；未知 → UV_ENOENT ----
  {
    auto updated = co_await catalog.UpdateResourceStatus(digest_a.value(), FileStatus::kReady,
                                                         1700000003);
    if (!updated) {
      fail(updated.error(), "update-status-a");
      co_return out;
    }
    auto found = co_await catalog.FindResource(digest_a.value());
    if (!found || !found->has_value()) {
      fail(found ? 0 : found.error(), "find-a-after-status");
      co_return out;
    }
    expect((*found)->status == FileStatus::kReady, "update-status-a-reflected");

    auto unknown = co_await catalog.UpdateResourceStatus(digest_missing.value(),
                                                         FileStatus::kReady, 1700000004);
    if (unknown) {
      fail(0, "update-status-missing-should-fail");
      co_return out;
    }
    expect(unknown.error() == UV_ENOENT, "update-status-missing-enoent");
  }

  // ---- 分页：按 digest 字节序升序 ----
  {
    ResourceRegistration b{url_b, 2048};
    auto rb = co_await catalog.RegisterResource(b, 1700000005);
    if (!rb) {
      fail(rb.error(), "register-b");
      co_return out;
    }
    ResourceRegistration c{url_c, 4096};
    auto rc = co_await catalog.RegisterResource(c, 1700000006);
    if (!rc) {
      fail(rc.error(), "register-c");
      co_return out;
    }
    auto page1 = co_await catalog.ListResources(0, 2);
    if (!page1) {
      fail(page1.error(), "list-page1");
      co_return out;
    }
    expect(page1->size() == 2, "list-page1-size");
    if (page1->size() == 2) {
      expect((*page1)[0].file_id_sha256 < (*page1)[1].file_id_sha256, "list-page1-sorted");
    }
    auto page2 = co_await catalog.ListResources(2, 10);
    if (!page2) {
      fail(page2.error(), "list-page2");
      co_return out;
    }
    expect(page2->size() == 1, "list-page2-size");
    if (page1->size() == 2 && page2->size() == 1) {
      expect((*page1)[1].file_id_sha256 < (*page2)[0].file_id_sha256, "list-page2-sorted");
    }
    auto empty_page = co_await catalog.ListResources(10, 10);
    if (!empty_page) {
      fail(empty_page.error(), "list-empty");
      co_return out;
    }
    expect(empty_page->empty(), "list-empty-page");
  }

  // ---- block 权威：写入 / 回读 / 已确认 hash 冻结 / 分页 ----
  {
    BlockAuthority block;
    block.file_id_sha256 = digest_a.value();
    block.block_id = 0;
    block.block_sha256 = Pattern(0x11);
    block.total_size = 1024;
    block.block_length = 1024;
    block.status = BlockStatus::kPendingVerification;
    auto put = co_await catalog.PutBlockAuthority(block);
    if (!put) {
      fail(put.error(), "put-block-pending");
      co_return out;
    }
    auto got = co_await catalog.GetBlockAuthority(digest_a.value(), 0);
    if (!got) {
      fail(got.error(), "get-block-pending");
      co_return out;
    }
    expect(got->has_value(), "get-block-present");
    if (got->has_value()) {
      expect((*got)->block_sha256 == block.block_sha256, "get-block-hash");
      expect((*got)->block_length == 1024, "get-block-length");
      expect((*got)->status == BlockStatus::kPendingVerification, "get-block-status-pending");
      // PG 侧 `to_timestamp(value_or(0))`：未确认时回读为 0（不是 NULL），两边语义一致。
      expect(!(*got)->confirmed_at.has_value() || *(*got)->confirmed_at == 0,
             "get-block-unconfirmed-zero");
    }

    // 确认：hash H1 + 时间戳落库并原样回读。
    const std::uint64_t confirmed_epoch = 1700000123;
    BlockAuthority confirmed = block;
    confirmed.block_sha256 = Pattern(0x21);
    confirmed.status = BlockStatus::kConfirmed;
    confirmed.confirmed_at = confirmed_epoch;
    auto put_confirmed = co_await catalog.PutBlockAuthority(confirmed);
    if (!put_confirmed) {
      fail(put_confirmed.error(), "put-block-confirmed");
      co_return out;
    }
    auto got_confirmed = co_await catalog.GetBlockAuthority(digest_a.value(), 0);
    if (!got_confirmed || !got_confirmed->has_value()) {
      fail(got_confirmed ? 0 : got_confirmed.error(), "get-block-confirmed");
      co_return out;
    }
    expect((**got_confirmed).status == BlockStatus::kConfirmed, "block-confirmed-status");
    expect((**got_confirmed).block_sha256 == Pattern(0x21), "block-confirmed-hash");
    expect((**got_confirmed).confirmed_at.has_value(), "block-confirmed-at-present");
    if ((**got_confirmed).confirmed_at.has_value()) {
      expect(*(**got_confirmed).confirmed_at == confirmed_epoch, "block-confirmed-at-value");
    }

    // 已确认后换 hash → UV_EEXIST；同 hash 重复确认 → 成功（幂等）。
    BlockAuthority tampered = confirmed;
    tampered.block_sha256 = Pattern(0x31);
    auto rejected = co_await catalog.PutBlockAuthority(tampered);
    if (rejected) {
      fail(0, "put-block-tampered-should-fail");
      co_return out;
    }
    expect(rejected.error() == UV_EEXIST, "put-block-tampered-eexist");
    auto repeat = co_await catalog.PutBlockAuthority(confirmed);
    if (!repeat) {
      fail(repeat.error(), "put-block-repeat-same-hash");
      co_return out;
    }

    // block 1 / 2 + 分页（block_id 升序）。
    for (std::uint32_t id = 1; id <= 2; ++id) {
      BlockAuthority extra = block;
      extra.block_id = id;
      extra.block_sha256 = Pattern(static_cast<std::uint8_t>(0x40 + id));
      auto put_extra = co_await catalog.PutBlockAuthority(extra);
      if (!put_extra) {
        fail(put_extra.error(), "put-block-extra");
        co_return out;
      }
    }
    auto blocks_page1 = co_await catalog.ListBlockAuthority(digest_a.value(), 0, 2);
    if (!blocks_page1) {
      fail(blocks_page1.error(), "list-blocks-page1");
      co_return out;
    }
    expect(blocks_page1->size() == 2, "list-blocks-page1-size");
    if (blocks_page1->size() == 2) {
      expect((*blocks_page1)[0].block_id == 0, "list-blocks-id0");
      expect((*blocks_page1)[1].block_id == 1, "list-blocks-id1");
    }
    auto blocks_page2 = co_await catalog.ListBlockAuthority(digest_a.value(), 2, 2);
    if (!blocks_page2) {
      fail(blocks_page2.error(), "list-blocks-page2");
      co_return out;
    }
    expect(blocks_page2->size() == 1 && (*blocks_page2)[0].block_id == 2,
           "list-blocks-page2-id2");

    auto unknown_block = co_await catalog.GetBlockAuthority(digest_missing.value(), 0);
    if (!unknown_block) {
      fail(unknown_block.error(), "get-block-missing");
      co_return out;
    }
    expect(!unknown_block->has_value(), "get-block-missing-absent");
  }

  // ---- 部署任务：upsert / 回读 / 状态更新（未知 → UV_ENOENT） ----
  const std::string task_id = "task-" + tag;
  {
    DeployTaskRow task;
    task.task_id = task_id;
    task.file_id_sha256 = digest_a.value();
    task.block_id = 0;
    task.source_url = url_a;
    task.status = FileStatus::kDeploying;
    auto put = co_await catalog.PutDeployTask(task);
    if (!put) {
      fail(put.error(), "put-task");
      co_return out;
    }
    auto got = co_await catalog.GetDeployTask(task_id);
    if (!got) {
      fail(got.error(), "get-task");
      co_return out;
    }
    expect(got->has_value(), "get-task-present");
    if (got->has_value()) {
      expect((*got)->task_id == task_id, "task-id-roundtrip");
      expect((*got)->file_id_sha256 == digest_a.value(), "task-digest");
      expect((*got)->block_id == 0, "task-block-id");
      expect((*got)->source_url == url_a, "task-url");
      expect((*got)->status == FileStatus::kDeploying, "task-status-deploying");
    }
    auto updated = co_await catalog.UpdateDeployTaskStatus(task_id, FileStatus::kReady, 1700000010);
    if (!updated) {
      fail(updated.error(), "update-task-status");
      co_return out;
    }
    auto after = co_await catalog.GetDeployTask(task_id);
    if (!after || !after->has_value()) {
      fail(after ? 0 : after.error(), "get-task-after");
      co_return out;
    }
    expect((*after)->status == FileStatus::kReady, "task-status-updated");

    auto unknown = co_await catalog.UpdateDeployTaskStatus("no-such-" + tag, FileStatus::kReady,
                                                           1700000011);
    if (unknown) {
      fail(0, "update-task-missing-should-fail");
      co_return out;
    }
    expect(unknown.error() == UV_ENOENT, "update-task-missing-enoent");

    auto missing = co_await catalog.GetDeployTask("no-such-" + tag);
    if (!missing) {
      fail(missing.error(), "get-task-missing");
      co_return out;
    }
    expect(!missing->has_value(), "get-task-missing-absent");
  }

  // ---- 投票：唯一约束 (task_id, node_id)，重复不覆盖 ----
  {
    VoteRow vote;
    vote.task_id = task_id;
    vote.file_id_sha256 = digest_a.value();
    vote.block_id = 0;
    vote.node_id = "node-1";
    vote.reported_hash = Pattern(0x51);
    vote.actual_length = 1024;
    auto first = co_await catalog.RecordVote(vote);
    if (!first) {
      fail(first.error(), "record-vote-first");
      co_return out;
    }
    expect(first->inserted, "record-vote-first-inserted");

    VoteRow duplicate = vote;
    duplicate.reported_hash = Pattern(0x61);
    duplicate.actual_length = 999;
    auto second = co_await catalog.RecordVote(duplicate);
    if (!second) {
      fail(second.error(), "record-vote-duplicate");
      co_return out;
    }
    expect(!second->inserted, "record-vote-duplicate-ignored");

    VoteRow other = vote;
    other.node_id = "node-2";
    other.reported_hash = Pattern(0x71);
    other.actual_length = 1024;
    auto third = co_await catalog.RecordVote(other);
    if (!third) {
      fail(third.error(), "record-vote-other-node");
      co_return out;
    }
    expect(third->inserted, "record-vote-other-node-inserted");

    auto votes = co_await catalog.ListVotes(task_id);
    if (!votes) {
      fail(votes.error(), "list-votes");
      co_return out;
    }
    expect(votes->size() == 2, "list-votes-size");
    if (votes->size() == 2) {
      expect((*votes)[0].node_id == "node-1", "list-votes-order-first-node1");
      expect((*votes)[0].reported_hash == Pattern(0x51), "list-votes-first-not-overwritten");
      expect((*votes)[0].actual_length == 1024, "list-votes-first-length");
      expect((*votes)[1].node_id == "node-2", "list-votes-order-second-node2");
      expect((*votes)[1].reported_hash == Pattern(0x71), "list-votes-second-hash");
    }
  }

  // ---- 副本：upsert（含可选字段 NULL）/ 排序 / 删除（未知 → UV_ENOENT） ----
  {
    ReplicaRow replica;
    replica.file_id_sha256 = digest_a.value();
    replica.block_id = 0;
    replica.node_id = "node-1";
    replica.endpoint_ref = "ep-1";
    replica.state = ReplicaState::kReady;
    replica.reported_hash = Pattern(0x81);
    replica.last_report_at = 1700000300;
    replica.load = 7;
    replica.weight = 100;
    auto put = co_await catalog.PutReplica(replica);
    if (!put) {
      fail(put.error(), "put-replica");
      co_return out;
    }
    auto list = co_await catalog.ListReplicas(digest_a.value(), 0);
    if (!list) {
      fail(list.error(), "list-replicas");
      co_return out;
    }
    expect(list->size() == 1, "list-replicas-size");
    if (list->size() == 1) {
      const ReplicaRow& got = (*list)[0];
      expect(got.node_id == "node-1", "replica-node");
      expect(got.endpoint_ref == "ep-1", "replica-endpoint");
      expect(got.state == ReplicaState::kReady, "replica-state");
      expect(got.reported_hash.has_value() && *got.reported_hash == Pattern(0x81),
             "replica-hash");
      expect(got.last_report_at.has_value() && *got.last_report_at == 1700000300,
             "replica-last-report-at");
      expect(got.load.has_value() && *got.load == 7, "replica-load");
      expect(got.weight.has_value() && *got.weight == 100, "replica-weight");
    }

    // 同键 upsert：更新 state / load，可选字段清成 NULL（"没上报"与 0 区分）。
    ReplicaRow cleared = replica;
    cleared.state = ReplicaState::kBad;
    cleared.reported_hash.reset();
    cleared.last_report_at.reset();
    cleared.load = 0;
    cleared.weight.reset();
    auto put_cleared = co_await catalog.PutReplica(cleared);
    if (!put_cleared) {
      fail(put_cleared.error(), "put-replica-cleared");
      co_return out;
    }
    auto after = co_await catalog.ListReplicas(digest_a.value(), 0);
    if (!after) {
      fail(after.error(), "list-replicas-after");
      co_return out;
    }
    expect(after->size() == 1, "list-replicas-after-size");
    if (after->size() == 1) {
      const ReplicaRow& got = (*after)[0];
      expect(got.state == ReplicaState::kBad, "replica-updated-state");
      expect(!got.reported_hash.has_value(), "replica-cleared-hash");
      expect(!got.last_report_at.has_value(), "replica-cleared-last-report-at");
      expect(got.load.has_value() && *got.load == 0, "replica-load-zero-kept");
      expect(!got.weight.has_value(), "replica-cleared-weight");
    }

    // 第二个节点：按 node_id 升序。
    ReplicaRow second = replica;
    second.node_id = "node-2";
    second.endpoint_ref = "ep-2";
    auto put_second = co_await catalog.PutReplica(second);
    if (!put_second) {
      fail(put_second.error(), "put-replica-second");
      co_return out;
    }
    auto both = co_await catalog.ListReplicas(digest_a.value(), 0);
    if (!both) {
      fail(both.error(), "list-replicas-both");
      co_return out;
    }
    expect(both->size() == 2, "list-replicas-both-size");
    if (both->size() == 2) {
      expect((*both)[0].node_id == "node-1", "replicas-sorted-first");
      expect((*both)[1].node_id == "node-2", "replicas-sorted-second");
    }

    auto removed = co_await catalog.DeleteReplica(digest_a.value(), 0, "node-1");
    if (!removed) {
      fail(removed.error(), "delete-replica");
      co_return out;
    }
    auto remaining = co_await catalog.ListReplicas(digest_a.value(), 0);
    if (!remaining) {
      fail(remaining.error(), "list-replicas-remaining");
      co_return out;
    }
    expect(remaining->size() == 1 && (*remaining)[0].node_id == "node-2",
           "delete-replica-removed-node1");

    auto delete_again = co_await catalog.DeleteReplica(digest_a.value(), 0, "node-1");
    if (delete_again) {
      fail(0, "delete-replica-missing-should-fail");
      co_return out;
    }
    expect(delete_again.error() == UV_ENOENT, "delete-replica-missing-enoent");

    auto none = co_await catalog.ListReplicas(digest_a.value(), 99);
    if (!none) {
      fail(none.error(), "list-replicas-none");
      co_return out;
    }
    expect(none->empty(), "list-replicas-unknown-block-empty");
  }

  co_return out;
}

// ---------------------------------------------------------------------------
// 用例
// ---------------------------------------------------------------------------

/// 独立协程（不用捕获局部的临时 lambda 协程：lambda 对象在 Spawn 后就销毁，引用悬垂）。
Task<void> RunFakeContract(PgCatalog* catalog, ContractOutcome* out, Cell<bool>* done) {
  *out = co_await RunCatalogContract(*catalog, "fake-1");
  *done = true;
  co_return;
}

UVPP_TEST(pg_catalog_contract, fake_pg_command_port_runs_full_contract) {
  InMemoryPgPort port;
  PgCatalog catalog(port);

  LoopThread thread("uvpp.pg.contract.fake");
  CHECK_EQ(thread.Start(), 0);

  ContractOutcome outcome;
  Cell<bool> done{false};
  UVPP_GO(thread.loop(), RunFakeContract(&catalog, &outcome, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 10s));
  if (outcome.error != 0) {
    std::printf("[  FAILED STEP ] %s (error=%d)\n", outcome.step.c_str(), outcome.error);
  }
  CHECK_EQ(outcome.error, 0);

  thread.RunInLoopSync([&]() {});
  thread.Stop();
  thread.Join();
}

UVPP_TEST(pg_schema, sql_file_matches_pg_schema_sql_bytes) {
#ifdef UVPP_SOURCE_DIR
  const std::string path = std::string(UVPP_SOURCE_DIR) + "/docs/sql/0001_pcdn_catalog.sql";
#else
  const std::string path = "docs/sql/0001_pcdn_catalog.sql";
#endif
  std::ifstream in(path, std::ios::binary);
  CHECK_TRUE(in.good());
  std::ostringstream buffer;
  buffer << in.rdbuf();
  const std::string file_text = buffer.str();
  const std::string_view schema = PgSchemaSql();
  CHECK_TRUE(!file_text.empty());
  CHECK_EQ(file_text.size(), schema.size());
  if (file_text.size() == schema.size()) {
    CHECK_TRUE(std::string_view(file_text) == schema);
  }
}

#if defined(UVPP_HAS_POSTGRES) && UVPP_HAS_POSTGRES

using uvpp::store::postgres::Client;
using uvpp::store::postgres::ClientOptions;
using uvpp::store::postgres::ConnectionOptions;
using uvpp::store::postgres::Param;
using uvpp::store::postgres::Query;

/// 逐条执行 `PgSchemaSql()`（建表 + 索引，全部幂等）。多语句不能用扩展协议一次发，
/// 按 `;` 拆开逐条执行；SQL 里没有字符串常量含分号，简单切分足够。
Task<int> ApplySchema(Client* client, std::string sql) {
  std::size_t start = 0;
  while (start < sql.size()) {
    std::size_t end = sql.find(';', start);
    std::string statement = sql.substr(start, end == std::string::npos ? std::string::npos
                                                                       : end - start + 1);
    // 去掉纯注释/空白行：把以 `--` 开头的行删掉后再判断是否为空。
    std::string cleaned;
    std::size_t pos = 0;
    while (pos < statement.size()) {
      std::size_t nl = statement.find('\n', pos);
      std::string line = statement.substr(pos, nl == std::string::npos ? std::string::npos
                                                                      : nl - pos + 1);
      std::size_t first = line.find_first_not_of(" \t\r\n");
      if (first != std::string::npos && line.compare(first, 2, "--") != 0) cleaned += line;
      if (nl == std::string::npos) break;
      pos = nl + 1;
    }
    const bool has_code = cleaned.find_first_not_of(" \t\r\n") != std::string::npos;
    if (has_code) {
      auto made = Query::Make(cleaned, std::span<const Param>());
      if (!made) co_return made.error();
      Query query = std::move(made.value());
      auto result = co_await client->Execute(query);
      if (!result) co_return result.error();
    }
    if (end == std::string::npos) break;
    start = end + 1;
  }
  co_return 0;
}

Task<int> RealContractScenario(Client* client, uvpp::pcdn::resource::PgCatalog* catalog,
                               const std::string& tag, ContractOutcome* out, Cell<bool>* done) {
  const int schema_error = co_await ApplySchema(client, std::string(PgSchemaSql()));
  if (schema_error != 0) {
    out->error = schema_error;
    out->step = "apply-schema";
    *done = true;
    co_return schema_error;
  }
  *out = co_await RunCatalogContract(*catalog, tag);
  *done = true;
  co_return 0;
}

UVPP_TEST(pg_catalog_contract, real_database_pg_pool_port_runs_same_contract) {
  const char* dsn_env = std::getenv("PGTEST_DSN");
  if (dsn_env == nullptr || dsn_env[0] == '\0') {
    std::printf(
        "[  SKIP  ] pg_catalog_contract.real_database_pg_pool_port_runs_same_contract: "
        "PGTEST_DSN not set\n");
    return;
  }
  ConnectionOptions conn;
  std::string dsn_error;
  CHECK_TRUE(uvpp_test::ParseDsnForTest(dsn_env, &conn, &dsn_error));
  conn.connect_timeout = 5000ms;
  conn.session_timeout = 5000ms;
  conn.command_timeout = 10000ms;

  LoopThread thread("uvpp.pg.contract.real");
  CHECK_EQ(thread.Start(), 0);

  ClientOptions options;
  options.conn = conn;
  options.pool.max_total = 2;
  options.pool.max_idle = 2;
  options.pool.validate_on_acquire = false;
  auto created = Client::Create(thread.loop(), options);
  CHECK_TRUE(created.has_value());
  if (!created) {
    thread.Stop();
    thread.Join();
    return;
  }
  std::shared_ptr<Client> client = created.value();

  // 每次运行用唯一 tag（URL / task_id 带 tag），同一库上反复跑互不干扰。
  const std::string tag = "contract-" + std::to_string(
                                          std::chrono::steady_clock::now()
                                              .time_since_epoch()
                                              .count());
  auto port = std::make_unique<uvpp::pcdn::resource::PgPoolPort>(client->pool());
  auto catalog = std::make_unique<PgCatalog>(*port);

  ContractOutcome outcome;
  Cell<bool> done{false};
  UVPP_GO(thread.loop(), RealContractScenario(client.get(), catalog.get(), tag, &outcome, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 60s));
  if (outcome.error != 0) {
    std::printf("[  FAILED STEP ] %s (error=%d)\n", outcome.step.c_str(), outcome.error);
  }
  CHECK_EQ(outcome.error, 0);

  catalog.reset();
  port.reset();
  thread.RunInLoopSync([&]() { client->Close(); });
  thread.Stop();
  thread.Join();
}

#endif  // UVPP_HAS_POSTGRES

}  // namespace
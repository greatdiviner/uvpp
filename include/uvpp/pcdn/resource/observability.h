// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file observability.h
/// @brief 资源索引 / 节点 / 客户端三类组件的指标（任务书 §13）与脱敏请求日志（§12.2 / T8）。
///
/// 指标名与任务书 §13 逐字一致，全部通过 `metrics::MetricSink` 输出（无第三方依赖）。
/// 日志脱敏是**类型层面**的：`RequestLogFields` 里根本没有 `file_id` / URL / ticket 字段，
/// 调用方只能塞 `file_id_sha256_hex`、`block_id`、`piece_id`、`node_id`、`request_id`。

#include <uvpp/core/export.h>

#include <cstdint>
#include <string>
#include <string_view>

#include <uvpp/observability/metric_sink.h>

#include <uvpp/pcdn/resource/data_plane.h>
#include <uvpp/pcdn/resource/resource_protocol.h>

namespace uvpp {
namespace pcdn {
namespace resource {

/// §13 的指标名（字符串就是协议的一部分：面板与告警按这些名字写）。
namespace metric_names {

// 索引服务
inline constexpr char kResourceQueryTotal[] = "resource_query_total";
inline constexpr char kRedisHitTotal[] = "redis_hit_total";
inline constexpr char kRedisMissTotal[] = "redis_miss_total";
inline constexpr char kRedisErrorTotal[] = "redis_error_total";
inline constexpr char kBlockIndexWriteTotal[] = "block_index_write_total";
inline constexpr char kBlockIndexWriteErrorTotal[] = "block_index_write_error_total";
inline constexpr char kDeployTaskTotal[] = "deploy_task_total";
inline constexpr char kDeployVoteTotal[] = "deploy_vote_total";
inline constexpr char kDeployConfirmedTotal[] = "deploy_confirmed_total";
inline constexpr char kDeployDisputedTotal[] = "deploy_disputed_total";
inline constexpr char kBlockDisputedTotal[] = "block_disputed_total";
inline constexpr char kBlockSha256MismatchTotal[] = "block_sha256_mismatch_total";
inline constexpr char kTicketIssueTotal[] = "ticket_issue_total";
inline constexpr char kTicketVerifyFailTotal[] = "ticket_verify_fail_total";
inline constexpr char kNodeListResponseBlocks[] = "node_list_response_blocks";
inline constexpr char kNodeListP95LatencyUs[] = "node_list_p95_latency_us";

// 节点
inline constexpr char kBlockRequestTotal[] = "block_request_total";
inline constexpr char kBlockAcceptTotal[] = "block_accept_total";
inline constexpr char kBlockRejectTotal[] = "block_reject_total";
inline constexpr char kPieceRequestTotal[] = "piece_request_total";
inline constexpr char kPieceResponseBytesTotal[] = "piece_response_bytes_total";
inline constexpr char kBlockSha256VerifyTotal[] = "block_sha256_verify_total";
inline constexpr char kLocalBlockReadBytesTotal[] = "local_block_read_bytes_total";
inline constexpr char kDiskReadLatencyUs[] = "disk_read_latency_us";
inline constexpr char kDeleteCommandTotal[] = "delete_command_total";
inline constexpr char kQuarantineTotal[] = "quarantine_total";
inline constexpr char kDeleteTotal[] = "delete_total";
inline constexpr char kNodeLoad[] = "node_load";
inline constexpr char kActiveConnections[] = "active_connections";
inline constexpr char kInflightPieces[] = "inflight_pieces";

// 客户端
inline constexpr char kBlockDownloadTotal[] = "block_download_total";
inline constexpr char kBlockCompleteTotal[] = "block_complete_total";
inline constexpr char kBlockRetryTotal[] = "block_retry_total";
inline constexpr char kBlockFailedTotal[] = "block_failed_total";
inline constexpr char kPieceDownloadTotal[] = "piece_download_total";
inline constexpr char kPieceDuplicateTotal[] = "piece_duplicate_total";
inline constexpr char kPieceMissingTotal[] = "piece_missing_total";
inline constexpr char kBlockVerifyLatencyUs[] = "block_verify_latency_us";
inline constexpr char kBlockDownloadLatencyUs[] = "block_download_latency_us";
inline constexpr char kNodeScore[] = "node_score";
inline constexpr char kNodeSwitchTotal[] = "node_switch_total";
inline constexpr char kDiskWriteBytesTotal[] = "disk_write_bytes_total";
inline constexpr char kDiskWriteErrorTotal[] = "disk_write_error_total";
inline constexpr char kP2pThroughputBytesPerSecond[] = "p2p_throughput_bytes_per_second";
inline constexpr char kP2pRttUs[] = "p2p_rtt_us";

}  // namespace metric_names

/// §13 指标上报门面。空 `sink` 等价于全部关闭；非线程安全（与判定层其它对象一致）。
class UVPP_API Metrics {
 public:
  explicit Metrics(metrics::MetricSink* sink = nullptr) noexcept;

  // 通用出口（标签串形如 "result=Ok" 或 "result=Ok,version=v1,redis=hit"）。
  void Counter(std::string_view name, double value = 1.0, std::string_view labels = {},
               std::string_view unit = {});
  void Gauge(std::string_view name, double value, std::string_view labels = {},
             std::string_view unit = {});
  void Histogram(std::string_view name, double value, std::string_view labels = {},
                 std::string_view unit = {});

  // ---- 索引服务 ----
  /// `cache` 取值 `"hit"` / `"miss"` / `"none"`（未查询 Redis）。标签 `result` / `version` / `redis`。
  void ResourceQuery(Status result, std::string_view version, std::string_view cache);
  void RedisHit();
  void RedisMiss();
  void RedisError();
  void BlockIndexWrite(bool ok);
  void DeployTask();
  void DeployVote();
  void DeployConfirmed();
  void DeployDisputed();
  void BlockDisputed();
  void TicketIssued();
  /// `reason` 自由文本（例如 `"expired"` / `"replayed"` / `"rejected"`）。
  void TicketVerifyFailed(std::string_view reason);
  void NodeListResponse(std::uint32_t blocks, double p95_latency_us);

  // ---- 节点 ----
  void BlockRequest();
  void BlockAccept();
  void BlockReject();
  void PieceRequest(std::uint32_t pieces = 1);
  void PieceResponseBytes(std::uint64_t bytes);
  void BlockSha256Verify();
  void BlockSha256Mismatch();
  void LocalBlockReadBytes(std::uint64_t bytes);
  void DiskReadLatency(double us);
  void DeleteCommand(DeleteResult result);
  void NodeLoad(double value);
  void ActiveConnections(double value);
  void InflightPieces(double value);

  // ---- 客户端 ----
  void BlockDownload();
  void BlockComplete();
  void BlockRetry();
  void BlockFailed();
  void PieceDownload();
  void PieceDuplicate();
  void PieceMissing();
  void BlockVerifyLatency(double us);
  void BlockDownloadLatency(double us);
  void NodeScore(double score);
  void NodeSwitch();
  void DiskWriteBytes(std::uint64_t bytes);
  void DiskWriteError();
  void P2pThroughput(double bytes_per_second);
  void P2pRtt(double us);

 private:
  metrics::MetricSink* sink_;
};
using PcdnMetrics [[deprecated("use Metrics")]] = Metrics;

// ---------------------------------------------------------------------------
// 脱敏请求日志（T8 / §13）
// ---------------------------------------------------------------------------

/// 允许进日志的字段集合（白名单）。**刻意不含**原始 `file_id`、URL、ticket、凭证。
struct UVPP_API RequestLogFields {
  std::string request_id;
  std::string file_id_sha256_hex;  ///< 64 位小写 hex
  std::uint32_t block_id = 0;
  bool has_block_id = false;
  std::uint32_t piece_id = 0;
  bool has_piece_id = false;
  std::string node_id;
  std::string detail;  ///< 非敏感短文本（状态名 / 错误码），不得塞 URL 或 ticket
};

/// 拼成单行 `key=value` 日志串；空字段省略。输出不含上述白名单以外的任何内容。
UVPP_API std::string FormatRequestLog(const RequestLogFields& fields);

/// 把敏感串（ticket / URL / 凭证）替换成固定占位符；空串原样返回空串。
UVPP_API std::string RedactSecret(std::string_view secret);

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp
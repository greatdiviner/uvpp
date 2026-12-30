// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn/resource/observability.h>

#include <string>

#include <uvpp/pcdn/resource/security.h>

namespace uvpp {
namespace pcdn {
namespace resource {
namespace {

std::string SanitizeValue(std::string_view value) {
  std::string out;
  out.reserve(value.size());
  for (char c : value) {
    if (c == '\n' || c == '\r' || c == ' ' || c == '\t' || c == '"') {
      out.push_back('_');
    } else {
      out.push_back(c);
    }
  }
  return out;
}

void AppendField(std::string& out, std::string_view key, std::string_view value) {
  if (value.empty()) return;
  if (!out.empty()) out.push_back(' ');
  out.append(key);
  out.push_back('=');
  out.append(SanitizeValue(value));
}

}  // namespace

Metrics::Metrics(metrics::MetricSink* sink) noexcept : sink_(sink) {}

void Metrics::Counter(std::string_view name, double value, std::string_view labels,
                          std::string_view unit) {
  metrics::EmitCounter(sink_, name, value, labels, unit);
}

void Metrics::Gauge(std::string_view name, double value, std::string_view labels,
                        std::string_view unit) {
  metrics::EmitGauge(sink_, name, value, labels, unit);
}

void Metrics::Histogram(std::string_view name, double value, std::string_view labels,
                            std::string_view unit) {
  metrics::EmitHistogram(sink_, name, value, labels, unit);
}

// ---- 索引服务 ----

void Metrics::ResourceQuery(Status result, std::string_view version,
                                std::string_view cache) {
  std::string labels = "result=";
  labels += StatusName(static_cast<std::uint16_t>(result));
  labels += ",version=";
  labels += SanitizeValue(version);
  labels += ",redis=";
  labels += cache.empty() ? std::string_view("none") : cache;
  Counter(metric_names::kResourceQueryTotal, 1.0, labels);
}

void Metrics::RedisHit() { Counter(metric_names::kRedisHitTotal); }
void Metrics::RedisMiss() { Counter(metric_names::kRedisMissTotal); }
void Metrics::RedisError() { Counter(metric_names::kRedisErrorTotal); }

void Metrics::BlockIndexWrite(bool ok) {
  if (ok) {
    Counter(metric_names::kBlockIndexWriteTotal);
  } else {
    Counter(metric_names::kBlockIndexWriteErrorTotal);
  }
}

void Metrics::DeployTask() { Counter(metric_names::kDeployTaskTotal); }
void Metrics::DeployVote() { Counter(metric_names::kDeployVoteTotal); }
void Metrics::DeployConfirmed() { Counter(metric_names::kDeployConfirmedTotal); }
void Metrics::DeployDisputed() { Counter(metric_names::kDeployDisputedTotal); }

void Metrics::BlockDisputed() { Counter(metric_names::kBlockDisputedTotal); }

void Metrics::TicketIssued() { Counter(metric_names::kTicketIssueTotal); }

void Metrics::TicketVerifyFailed(std::string_view reason) {
  std::string labels = "reason=";
  labels += reason.empty() ? std::string_view("unknown") : reason;
  Counter(metric_names::kTicketVerifyFailTotal, 1.0, labels);
}

void Metrics::NodeListResponse(std::uint32_t blocks, double p95_latency_us) {
  Histogram(metric_names::kNodeListResponseBlocks, static_cast<double>(blocks), {}, "blocks");
  Histogram(metric_names::kNodeListP95LatencyUs, p95_latency_us, {}, "us");
}

// ---- 节点 ----

void Metrics::BlockRequest() { Counter(metric_names::kBlockRequestTotal); }
void Metrics::BlockAccept() { Counter(metric_names::kBlockAcceptTotal); }
void Metrics::BlockReject() { Counter(metric_names::kBlockRejectTotal); }

void Metrics::PieceRequest(std::uint32_t pieces) {
  Counter(metric_names::kPieceRequestTotal, static_cast<double>(pieces));
}

void Metrics::PieceResponseBytes(std::uint64_t bytes) {
  Counter(metric_names::kPieceResponseBytesTotal, static_cast<double>(bytes), {}, "bytes");
}

void Metrics::BlockSha256Verify() { Counter(metric_names::kBlockSha256VerifyTotal); }

void Metrics::BlockSha256Mismatch() {
  Counter(metric_names::kBlockSha256MismatchTotal);
}

void Metrics::LocalBlockReadBytes(std::uint64_t bytes) {
  Counter(metric_names::kLocalBlockReadBytesTotal, static_cast<double>(bytes), {}, "bytes");
}

void Metrics::DiskReadLatency(double us) {
  Histogram(metric_names::kDiskReadLatencyUs, us, {}, "us");
}

void Metrics::DeleteCommand(DeleteResult result) {
  std::string labels = "result=";
  labels += DeleteResultName(result);
  Counter(metric_names::kDeleteCommandTotal, 1.0, labels);
  if (result == DeleteResult::kQuarantined) Counter(metric_names::kQuarantineTotal);
  if (result == DeleteResult::kDeleted) Counter(metric_names::kDeleteTotal);
}

void Metrics::NodeLoad(double value) { Gauge(metric_names::kNodeLoad, value); }
void Metrics::ActiveConnections(double value) {
  Gauge(metric_names::kActiveConnections, value);
}
void Metrics::InflightPieces(double value) {
  Gauge(metric_names::kInflightPieces, value);
}

// ---- 客户端 ----

void Metrics::BlockDownload() { Counter(metric_names::kBlockDownloadTotal); }
void Metrics::BlockComplete() { Counter(metric_names::kBlockCompleteTotal); }
void Metrics::BlockRetry() { Counter(metric_names::kBlockRetryTotal); }
void Metrics::BlockFailed() { Counter(metric_names::kBlockFailedTotal); }
void Metrics::PieceDownload() { Counter(metric_names::kPieceDownloadTotal); }
void Metrics::PieceDuplicate() { Counter(metric_names::kPieceDuplicateTotal); }
void Metrics::PieceMissing() { Counter(metric_names::kPieceMissingTotal); }

void Metrics::BlockVerifyLatency(double us) {
  Histogram(metric_names::kBlockVerifyLatencyUs, us, {}, "us");
}

void Metrics::BlockDownloadLatency(double us) {
  Histogram(metric_names::kBlockDownloadLatencyUs, us, {}, "us");
}

void Metrics::NodeScore(double score) { Gauge(metric_names::kNodeScore, score); }
void Metrics::NodeSwitch() { Counter(metric_names::kNodeSwitchTotal); }

void Metrics::DiskWriteBytes(std::uint64_t bytes) {
  Counter(metric_names::kDiskWriteBytesTotal, static_cast<double>(bytes), {}, "bytes");
}

void Metrics::DiskWriteError() { Counter(metric_names::kDiskWriteErrorTotal); }

void Metrics::P2pThroughput(double bytes_per_second) {
  Gauge(metric_names::kP2pThroughputBytesPerSecond, bytes_per_second, {}, "bytes/s");
}

void Metrics::P2pRtt(double us) {
  Histogram(metric_names::kP2pRttUs, us, {}, "us");
}

// ---- 脱敏日志 ----

std::string FormatRequestLog(const RequestLogFields& fields) {
  std::string out;
  AppendField(out, "request_id", fields.request_id);
  AppendField(out, "file_id_sha256", fields.file_id_sha256_hex);
  if (fields.has_block_id) {
    AppendField(out, "block_id", std::to_string(fields.block_id));
  }
  if (fields.has_piece_id) {
    AppendField(out, "piece_id", std::to_string(fields.piece_id));
  }
  AppendField(out, "node_id", fields.node_id);
  AppendField(out, "detail", fields.detail);
  return out;
}

std::string RedactSecret(std::string_view secret) {
  if (secret.empty()) return {};
  return "<redacted>";
}

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp
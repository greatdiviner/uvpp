// Tests for pcdn::resource's observability (T9/T8): §13 metric names through
// MetricSink, redacted request logs, and a scan asserting Redis keys/values never
// contain raw file_id / full URL / ticket plaintext.
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"

#include <uv.h>

#include <uvpp/observability/metric_sink.h>
#include <uvpp/pcdn/resource/data_plane.h>
#include <uvpp/pcdn/resource/observability.h>
#include <uvpp/pcdn/resource/redis_index.h>
#include <uvpp/pcdn/resource/security.h>

#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace {

using uvpp::metrics::MetricSink;
using uvpp::pcdn::resource::BlockEntry;
using uvpp::pcdn::resource::BlockKey;
using uvpp::pcdn::resource::DeleteBlockCommandRequest;
using uvpp::pcdn::resource::DeleteResult;
using uvpp::pcdn::resource::Digest;
using uvpp::pcdn::resource::EncodeBlockEntry;
using uvpp::pcdn::resource::EncodeFileMeta;
using uvpp::pcdn::resource::FileIdSha256;
using uvpp::pcdn::resource::FileMeta;
using uvpp::pcdn::resource::FileMetaKey;
using uvpp::pcdn::resource::FormatDigestHex;
using uvpp::pcdn::resource::FormatRequestLog;
using uvpp::pcdn::resource::metric_names::kActiveConnections;
using uvpp::pcdn::resource::metric_names::kBlockAcceptTotal;
using uvpp::pcdn::resource::metric_names::kBlockCompleteTotal;
using uvpp::pcdn::resource::metric_names::kBlockDisputedTotal;
using uvpp::pcdn::resource::metric_names::kBlockDownloadLatencyUs;
using uvpp::pcdn::resource::metric_names::kBlockDownloadTotal;
using uvpp::pcdn::resource::metric_names::kBlockFailedTotal;
using uvpp::pcdn::resource::metric_names::kBlockIndexWriteErrorTotal;
using uvpp::pcdn::resource::metric_names::kBlockIndexWriteTotal;
using uvpp::pcdn::resource::metric_names::kBlockRejectTotal;
using uvpp::pcdn::resource::metric_names::kBlockRequestTotal;
using uvpp::pcdn::resource::metric_names::kBlockRetryTotal;
using uvpp::pcdn::resource::metric_names::kBlockSha256MismatchTotal;
using uvpp::pcdn::resource::metric_names::kBlockSha256VerifyTotal;
using uvpp::pcdn::resource::metric_names::kBlockVerifyLatencyUs;
using uvpp::pcdn::resource::metric_names::kDeleteCommandTotal;
using uvpp::pcdn::resource::metric_names::kDeleteTotal;
using uvpp::pcdn::resource::metric_names::kDeployConfirmedTotal;
using uvpp::pcdn::resource::metric_names::kDeployDisputedTotal;
using uvpp::pcdn::resource::metric_names::kDeployTaskTotal;
using uvpp::pcdn::resource::metric_names::kDeployVoteTotal;
using uvpp::pcdn::resource::metric_names::kDiskReadLatencyUs;
using uvpp::pcdn::resource::metric_names::kDiskWriteBytesTotal;
using uvpp::pcdn::resource::metric_names::kDiskWriteErrorTotal;
using uvpp::pcdn::resource::metric_names::kInflightPieces;
using uvpp::pcdn::resource::metric_names::kLocalBlockReadBytesTotal;
using uvpp::pcdn::resource::metric_names::kNodeListP95LatencyUs;
using uvpp::pcdn::resource::metric_names::kNodeListResponseBlocks;
using uvpp::pcdn::resource::metric_names::kNodeLoad;
using uvpp::pcdn::resource::metric_names::kNodeScore;
using uvpp::pcdn::resource::metric_names::kNodeSwitchTotal;
using uvpp::pcdn::resource::metric_names::kP2pRttUs;
using uvpp::pcdn::resource::metric_names::kP2pThroughputBytesPerSecond;
using uvpp::pcdn::resource::metric_names::kPieceDownloadTotal;
using uvpp::pcdn::resource::metric_names::kPieceDuplicateTotal;
using uvpp::pcdn::resource::metric_names::kPieceMissingTotal;
using uvpp::pcdn::resource::metric_names::kPieceRequestTotal;
using uvpp::pcdn::resource::metric_names::kPieceResponseBytesTotal;
using uvpp::pcdn::resource::metric_names::kQuarantineTotal;
using uvpp::pcdn::resource::metric_names::kRedisErrorTotal;
using uvpp::pcdn::resource::metric_names::kRedisHitTotal;
using uvpp::pcdn::resource::metric_names::kRedisMissTotal;
using uvpp::pcdn::resource::metric_names::kResourceQueryTotal;
using uvpp::pcdn::resource::metric_names::kTicketIssueTotal;
using uvpp::pcdn::resource::metric_names::kTicketVerifyFailTotal;
using uvpp::pcdn::resource::PcdnMetrics;
using uvpp::pcdn::resource::RedactSecret;
using uvpp::pcdn::resource::RequestLogFields;
using uvpp::pcdn::resource::Status;

struct Point {
  std::string kind;
  std::string name;
  double value = 0.0;
  std::string labels;
  std::string unit;
};

class RecordingSink final : public MetricSink {
 public:
  void OnCounter(std::string_view name, double value, std::string_view labels,
                 std::string_view unit) override {
    points.push_back({"counter", std::string(name), value, std::string(labels),
                      std::string(unit)});
  }
  void OnGauge(std::string_view name, double value, std::string_view labels,
               std::string_view unit) override {
    points.push_back({"gauge", std::string(name), value, std::string(labels),
                      std::string(unit)});
  }
  void OnHistogram(std::string_view name, double value, std::string_view labels,
                   std::string_view unit) override {
    points.push_back({"histogram", std::string(name), value, std::string(labels),
                      std::string(unit)});
  }
  void OnEvent(std::string_view name, std::string_view labels,
               std::string_view detail) override {
    points.push_back({"event", std::string(name), 0.0, std::string(labels),
                      std::string(detail)});
  }

  const Point* Find(std::string_view name) const {
    for (const auto& p : points) {
      if (p.name == name) return &p;
    }
    return nullptr;
  }

  std::vector<Point> points;
};

UVPP_TEST(pcdn_observability, metrics_emit_all_section13_names_and_labels) {
  RecordingSink sink;
  PcdnMetrics metrics(&sink);
  PcdnMetrics off(nullptr);  // 空 sink 不得崩
  off.BlockRequest();
  off.ResourceQuery(Status::kOk, "v1", "hit");

  // 索引服务
  metrics.ResourceQuery(Status::kResourceNotFound, "v1", "miss");
  metrics.RedisHit();
  metrics.RedisMiss();
  metrics.RedisError();
  metrics.BlockIndexWrite(true);
  metrics.BlockIndexWrite(false);
  metrics.DeployTask();
  metrics.DeployVote();
  metrics.DeployConfirmed();
  metrics.DeployDisputed();
  metrics.BlockDisputed();
  metrics.TicketIssued();
  metrics.TicketVerifyFailed("replayed");
  metrics.NodeListResponse(12, 340.0);
  // 节点
  metrics.BlockRequest();
  metrics.BlockAccept();
  metrics.BlockReject();
  metrics.PieceRequest(4);
  metrics.PieceResponseBytes(32768);
  metrics.BlockSha256Verify();
  metrics.BlockSha256Mismatch();
  metrics.LocalBlockReadBytes(65536);
  metrics.DiskReadLatency(120.0);
  metrics.DeleteCommand(DeleteResult::kQuarantined);
  metrics.DeleteCommand(DeleteResult::kDeleted);
  metrics.NodeLoad(0.5);
  metrics.ActiveConnections(3);
  metrics.InflightPieces(2);
  // 客户端
  metrics.BlockDownload();
  metrics.BlockComplete();
  metrics.BlockRetry();
  metrics.BlockFailed();
  metrics.PieceDownload();
  metrics.PieceDuplicate();
  metrics.PieceMissing();
  metrics.BlockVerifyLatency(900.0);
  metrics.BlockDownloadLatency(1800.0);
  metrics.NodeScore(97.5);
  metrics.NodeSwitch();
  metrics.DiskWriteBytes(4096);
  metrics.DiskWriteError();
  metrics.P2pThroughput(123456.0);
  metrics.P2pRtt(2500.0);

  std::set<std::string> names;
  for (const auto& p : sink.points) names.insert(p.name);
  const char* required[] = {
      kResourceQueryTotal,
      kRedisHitTotal,
      kRedisMissTotal,
      kRedisErrorTotal,
      kBlockIndexWriteTotal,
      kBlockIndexWriteErrorTotal,
      kDeployTaskTotal,
      kDeployVoteTotal,
      kDeployConfirmedTotal,
      kDeployDisputedTotal,
      kBlockDisputedTotal,
      kBlockSha256MismatchTotal,
      kTicketIssueTotal,
      kTicketVerifyFailTotal,
      kNodeListResponseBlocks,
      kNodeListP95LatencyUs,
      kBlockRequestTotal,
      kBlockAcceptTotal,
      kBlockRejectTotal,
      kPieceRequestTotal,
      kPieceResponseBytesTotal,
      kBlockSha256VerifyTotal,
      kLocalBlockReadBytesTotal,
      kDiskReadLatencyUs,
      kDeleteCommandTotal,
      kQuarantineTotal,
      kDeleteTotal,
      kNodeLoad,
      kActiveConnections,
      kInflightPieces,
      kBlockDownloadTotal,
      kBlockCompleteTotal,
      kBlockRetryTotal,
      kBlockFailedTotal,
      kPieceDownloadTotal,
      kPieceDuplicateTotal,
      kPieceMissingTotal,
      kBlockVerifyLatencyUs,
      kBlockDownloadLatencyUs,
      kNodeScore,
      kNodeSwitchTotal,
      kDiskWriteBytesTotal,
      kDiskWriteErrorTotal,
      kP2pThroughputBytesPerSecond,
      kP2pRttUs,
  };
  for (const char* name : required) {
    CHECK_TRUE(names.count(name) == 1);
  }

  // resource_query_total 按结果状态 / 版本 / 是否命中 Redis 打标签。
  bool saw_query_labels = false;
  for (const auto& p : sink.points) {
    if (p.name == kResourceQueryTotal && p.labels.find("result=ResourceNotFound") != std::string::npos) {
      CHECK_TRUE(p.labels.find("version=v1") != std::string::npos);
      CHECK_TRUE(p.labels.find("redis=miss") != std::string::npos);
      saw_query_labels = true;
    }
  }
  CHECK_TRUE(saw_query_labels);

  const Point* fail = sink.Find(kTicketVerifyFailTotal);
  CHECK_TRUE(fail != nullptr);
  CHECK_TRUE(fail->labels.find("reason=replayed") != std::string::npos);

  bool saw_delete_label = false;
  for (const auto& p : sink.points) {
    if (p.name == kDeleteCommandTotal && p.labels == "result=quarantined") saw_delete_label = true;
  }
  CHECK_TRUE(saw_delete_label);

  const Point* bytes = sink.Find(kPieceResponseBytesTotal);
  CHECK_TRUE(bytes != nullptr);
  CHECK_EQ(bytes->value, 32768.0);
  CHECK_TRUE(bytes->unit == "bytes");
  const Point* disk = sink.Find(kDiskReadLatencyUs);
  CHECK_TRUE(disk != nullptr);
  CHECK_TRUE(disk->unit == "us");
  const Point* gauge = sink.Find(kNodeLoad);
  CHECK_TRUE(gauge != nullptr);
  CHECK_TRUE(gauge->kind == "gauge");
}

UVPP_TEST(pcdn_observability, request_log_never_contains_raw_file_id_url_or_ticket) {
  const std::string raw_file_id = "cdn.example.com/media/secret-movie-12345.bin";
  auto digest = FileIdSha256(raw_file_id);
  CHECK_TRUE(digest.has_value());

  RequestLogFields fields;
  fields.request_id = "req-42";
  fields.file_id_sha256_hex = FormatDigestHex(*digest);
  fields.block_id = 3;
  fields.has_block_id = true;
  fields.piece_id = 8195;
  fields.has_piece_id = true;
  fields.node_id = "node-a";
  fields.detail = "status=Ok";
  const std::string line = FormatRequestLog(fields);
  CHECK_TRUE(line.find("request_id=req-42") != std::string::npos);
  CHECK_TRUE(line.find("file_id_sha256=" + fields.file_id_sha256_hex) != std::string::npos);
  CHECK_TRUE(line.find("block_id=3") != std::string::npos);
  CHECK_TRUE(line.find("piece_id=8195") != std::string::npos);
  CHECK_TRUE(line.find("node_id=node-a") != std::string::npos);
  CHECK_TRUE(line.find(raw_file_id) == std::string::npos);
  CHECK_TRUE(line.find("secret-movie") == std::string::npos);
  CHECK_TRUE(line.find("://") == std::string::npos);
  CHECK_EQ(fields.file_id_sha256_hex.size(), std::size_t{64});

  // 换行 / 空格被压平成单行，不能借 detail 注入伪造字段行。
  RequestLogFields injected;
  injected.request_id = "req-1";
  injected.detail = "a\nfile_id=raw value";
  const std::string flat = FormatRequestLog(injected);
  CHECK_TRUE(flat.find('\n') == std::string::npos);
  CHECK_TRUE(flat.find('\r') == std::string::npos);
  CHECK_TRUE(flat.find("detail=a_file_id=raw_value") != std::string::npos);

  CHECK_TRUE(RedactSecret("").empty());
  CHECK_TRUE(RedactSecret("ticket-abc-123") == "<redacted>");
  CHECK_TRUE(RedactSecret("https://cdn.example.com/x?sign=1") == "<redacted>");
}

UVPP_TEST(pcdn_observability, redis_key_and_value_scan_has_no_raw_file_id_or_url) {
  const std::string raw_file_id = "cdn.example.com/media/secret-movie-12345.bin";
  auto digest = FileIdSha256(raw_file_id);
  CHECK_TRUE(digest.has_value());

  BlockEntry entry;
  entry.file_id_sha256 = *digest;
  entry.block_id = 0;
  entry.total_size = 64ull << 20;
  entry.block_sha256 = Digest{};
  entry.block_sha256[0] = 0xAB;
  entry.status = uvpp::pcdn::resource::BlockStatus::kConfirmed;
  uvpp::pcdn::resource::ReplicaInfo replica;
  replica.node_id = "node-a";
  replica.endpoint_ref = "10.0.0.1:9000";
  replica.state = uvpp::pcdn::resource::ReplicaState::kReady;
  replica.reported_hash = entry.block_sha256;
  entry.replicas.push_back(replica);
  entry.replica_count = 1;

  auto block_value = EncodeBlockEntry(entry);
  CHECK_TRUE(block_value.has_value());
  FileMeta meta;
  meta.file_id_sha256 = *digest;
  meta.total_size = 64ull << 20;
  meta.block_count = 1;
  meta.status = uvpp::pcdn::resource::FileStatus::kReady;
  meta.catalog_ref = "catalog:0001";
  auto meta_value = EncodeFileMeta(meta);
  CHECK_TRUE(meta_value.has_value());

  const std::string block_key = BlockKey(*digest, 0);
  const std::string meta_key = FileMetaKey(*digest);
  const std::string haystacks[] = {
      block_key,
      meta_key,
      std::string(reinterpret_cast<const char*>(block_value->data()), block_value->size()),
      std::string(reinterpret_cast<const char*>(meta_value->data()), meta_value->size()),
  };
  for (const auto& blob : haystacks) {
    CHECK_TRUE(blob.find(raw_file_id) == std::string::npos);
    CHECK_TRUE(blob.find("secret-movie") == std::string::npos);
    CHECK_TRUE(blob.find("cdn.example.com") == std::string::npos);
    CHECK_TRUE(blob.find("http://") == std::string::npos);
    CHECK_TRUE(blob.find("https://") == std::string::npos);
    CHECK_TRUE(blob.find(".bin") == std::string::npos);
  }
  // key 只含可见 ASCII。
  for (const auto& key : {block_key, meta_key}) {
    for (char c : key) {
      CHECK_TRUE(c >= 0x21 && c <= 0x7e);
    }
  }
}

}  // namespace
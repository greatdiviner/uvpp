// uvpp - signaling::OpsService 的实现。
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/signaling_ops.h>

#include <cstdio>
#include <utility>
#include <vector>

#include <uvpp/core/clock.h>
#include <uvpp/core/task.h>
#include <uvpp/core/tlv.h>
#include <uvpp/version.h>

namespace uvpp {
namespace signaling {

namespace {

ServiceReply Replied(Message message) { return ServiceReply::Of(std::move(message)); }

void WriteUintIf(tlv::Writer& writer, std::uint32_t tag, std::uint64_t value) {
  if (value != 0) {
    writer.WriteUint(tag, value);
  }
}

std::uint64_t UintOr(const tlv::Map& map, std::uint32_t tag, std::uint64_t fallback) {
  return map.GetUint(tag, fallback);
}

/// 取一个 repeated bytes 字段的全部值（嵌套 TLV 用）。
///
/// `tlv::Map` 只给单值访问，而链路质量是 repeated——这里按"扫一遍同样的 tag"读，
/// 逻辑与 `src/signaling.cc` 里的 `NestedFields` 一致（那边是内部静态函数，不导出）。
std::vector<std::string_view> RepeatedBytes(const tlv::Map& map, std::uint32_t tag) {
  std::vector<std::string_view> out;
  for (const tlv::Field& field : map.fields()) {
    if (field.tag == tag) {
      out.push_back(field.value);
    }
  }
  return out;
}

std::string_view BytesOr(const tlv::Map& map, std::uint32_t tag, std::string_view fallback) {
  auto value = map.GetBytes(tag);
  return value ? *value : fallback;
}

/// 快照里的每个 uint 字段都必须是"恰好一个规范 varint"。
///
/// `GetUint(tag, fallback)` 会把"存在但解不出来"也折叠成 fallback —— 对计数器这是
/// **撒谎**（畸形字段被读成 0，监控上表现为"这台机器一切归零"）。所以先做一遍严格
/// 校验，只有 `UV_ENOENT`（真的没有这个字段）才允许用 fallback。
constexpr std::uint32_t kStrictUintTags[] = {
    stats_tags::kUptimeMs,     stats_tags::kTakenUnix,       stats_tags::kSessions,
    stats_tags::kClients,      stats_tags::kRoutes,         stats_tags::kLoopCount,
    stats_tags::kLoopEvents,   stats_tags::kLoopWaiting,    stats_tags::kLoopIdleNs,
    stats_tags::kAccepted,     stats_tags::kHandshakes,     stats_tags::kFramesIn,
    stats_tags::kFramesOut,    stats_tags::kBytesIn,        stats_tags::kBytesOut,
    stats_tags::kRejected,     stats_tags::kDuplicates,     stats_tags::kMalformed,
    stats_tags::kDelivered,    stats_tags::kNotOnline,      stats_tags::kSessionsClosed,
    stats_tags::kOfflineQueued, stats_tags::kOfflineReplayed, stats_tags::kOfflineDropped,
    stats_tags::kReachReports,
};

}  // namespace

// ---------------------------------------------------------------------------
// 快照编解码
// ---------------------------------------------------------------------------

Result<std::string> PackSnapshot(const NodeSnapshot& snapshot) {
  std::string body;
  tlv::Writer writer(&body);
  if (!snapshot.node.empty()) {
    writer.WriteString(tags::kNode, snapshot.node);
  }
  if (!snapshot.version.empty()) {
    writer.WriteString(stats_tags::kVersion, snapshot.version);
  }
  WriteUintIf(writer, stats_tags::kUptimeMs, snapshot.uptime_ms);
  WriteUintIf(writer, stats_tags::kTakenUnix, static_cast<std::uint64_t>(snapshot.taken_unix));
  WriteUintIf(writer, stats_tags::kSessions, snapshot.sessions);
  WriteUintIf(writer, stats_tags::kClients, snapshot.clients);
  WriteUintIf(writer, stats_tags::kRoutes, snapshot.routes);

  WriteUintIf(writer, stats_tags::kLoopCount, snapshot.loop.loop_count);
  WriteUintIf(writer, stats_tags::kLoopEvents, snapshot.loop.events);
  WriteUintIf(writer, stats_tags::kLoopWaiting, snapshot.loop.events_waiting);
  WriteUintIf(writer, stats_tags::kLoopIdleNs, snapshot.loop.idle_time_ns);

  const ServerStats& server = snapshot.server;
  WriteUintIf(writer, stats_tags::kAccepted, server.accepted);
  WriteUintIf(writer, stats_tags::kHandshakes, server.handshakes);
  WriteUintIf(writer, stats_tags::kFramesIn, server.frames_in);
  WriteUintIf(writer, stats_tags::kFramesOut, server.frames_out);
  WriteUintIf(writer, stats_tags::kBytesIn, server.bytes_in);
  WriteUintIf(writer, stats_tags::kBytesOut, server.bytes_out);
  WriteUintIf(writer, stats_tags::kRejected, server.rejected);
  WriteUintIf(writer, stats_tags::kDuplicates, server.duplicates);
  WriteUintIf(writer, stats_tags::kMalformed, server.malformed);
  WriteUintIf(writer, stats_tags::kDelivered, server.delivered);
  WriteUintIf(writer, stats_tags::kNotOnline, server.not_online);
  WriteUintIf(writer, stats_tags::kSessionsClosed, server.sessions_closed);
  WriteUintIf(writer, stats_tags::kOfflineQueued, server.offline_queued);
  WriteUintIf(writer, stats_tags::kOfflineReplayed, server.offline_replayed);
  WriteUintIf(writer, stats_tags::kOfflineDropped, server.offline_dropped);
  WriteUintIf(writer, stats_tags::kReachReports, server.reachability_reports);

  // 链路质量：每条一个嵌套 TLV。没有链路就一个字节都不写（单机快照与 v3.34 完全一致）。
  for (const LinkQuality& link : snapshot.links) {
    std::string entry;
    tlv::Writer nested(&entry);
    if (!link.node.empty()) {
      nested.WriteString(tags::kNode, link.node);
    }
    if (!link.peer.empty()) {
      nested.WriteString(tags::kPeer, link.peer);
    }
    WriteUintIf(nested, tags::kRttUs, link.rtt_us);
    WriteUintIf(nested, tags::kJitterUs, link.jitter_us);
    WriteUintIf(nested, tags::kLossPpm, link.loss_ppm);
    WriteUintIf(nested, tags::kLinkFrames, link.frames);
    WriteUintIf(nested, tags::kFailures, link.failures);
    writer.WriteBytes(tags::kLink, entry);
  }

  if (!writer.ok()) {
    return Error(writer.error());
  }
  return body;
}

Result<NodeSnapshot> ParseSnapshot(std::string_view body) {
  auto map = tlv::Map::Parse(body, tlv::Limits{});
  if (!map) {
    return Error(map.error());
  }

  NodeSnapshot snapshot;
  for (std::uint32_t tag : kStrictUintTags) {
    auto value = map->GetUint(tag);
    if (!value && !IsError(value, UV_ENOENT)) {
      return Error(value.error());
    }
  }
  snapshot.node.assign(BytesOr(*map, tags::kNode, std::string_view{}));
  snapshot.version.assign(BytesOr(*map, stats_tags::kVersion, std::string_view{}));
  snapshot.uptime_ms = UintOr(*map, stats_tags::kUptimeMs, 0);
  snapshot.taken_unix = static_cast<std::int64_t>(UintOr(*map, stats_tags::kTakenUnix, 0));
  snapshot.sessions = static_cast<std::size_t>(UintOr(*map, stats_tags::kSessions, 0));
  snapshot.clients = static_cast<std::size_t>(UintOr(*map, stats_tags::kClients, 0));
  snapshot.routes = static_cast<std::size_t>(UintOr(*map, stats_tags::kRoutes, 0));

  snapshot.loop.loop_count = UintOr(*map, stats_tags::kLoopCount, 0);
  snapshot.loop.events = UintOr(*map, stats_tags::kLoopEvents, 0);
  snapshot.loop.events_waiting = UintOr(*map, stats_tags::kLoopWaiting, 0);
  snapshot.loop.idle_time_ns = UintOr(*map, stats_tags::kLoopIdleNs, 0);

  ServerStats& server = snapshot.server;
  server.accepted = UintOr(*map, stats_tags::kAccepted, 0);
  server.handshakes = UintOr(*map, stats_tags::kHandshakes, 0);
  server.frames_in = UintOr(*map, stats_tags::kFramesIn, 0);
  server.frames_out = UintOr(*map, stats_tags::kFramesOut, 0);
  server.bytes_in = UintOr(*map, stats_tags::kBytesIn, 0);
  server.bytes_out = UintOr(*map, stats_tags::kBytesOut, 0);
  server.rejected = UintOr(*map, stats_tags::kRejected, 0);
  server.duplicates = UintOr(*map, stats_tags::kDuplicates, 0);
  server.malformed = UintOr(*map, stats_tags::kMalformed, 0);
  server.delivered = UintOr(*map, stats_tags::kDelivered, 0);
  server.not_online = UintOr(*map, stats_tags::kNotOnline, 0);
  server.sessions_closed = UintOr(*map, stats_tags::kSessionsClosed, 0);
  server.offline_queued = UintOr(*map, stats_tags::kOfflineQueued, 0);
  server.offline_replayed = UintOr(*map, stats_tags::kOfflineReplayed, 0);
  server.offline_dropped = UintOr(*map, stats_tags::kOfflineDropped, 0);
  server.reachability_reports = UintOr(*map, stats_tags::kReachReports, 0);

  // 链路质量是 repeated 的嵌套 TLV。**畸形条目必须失败**，理由与上面的严格 uint 校验
  // 相同：把一条读不出数字的链路当成 rtt=0，会让监控看到"链路突然变完美"。
  for (std::string_view entry : RepeatedBytes(*map, tags::kLink)) {
    auto nested = tlv::Map::Parse(entry, tlv::Limits{});
    if (!nested) {
      return Error(nested.error());
    }
    for (std::uint32_t tag : {tags::kRttUs, tags::kJitterUs, tags::kLossPpm, tags::kLinkFrames,
                              tags::kFailures}) {
      auto value = nested->GetUint(tag);
      if (!value && !IsError(value, UV_ENOENT)) {
        return Error(value.error());
      }
    }
    LinkQuality link;
    link.node.assign(BytesOr(*nested, tags::kNode, std::string_view{}));
    link.peer.assign(BytesOr(*nested, tags::kPeer, std::string_view{}));
    link.rtt_us = static_cast<std::uint32_t>(UintOr(*nested, tags::kRttUs, 0));
    link.jitter_us = static_cast<std::uint32_t>(UintOr(*nested, tags::kJitterUs, 0));
    link.loss_ppm = static_cast<std::uint32_t>(UintOr(*nested, tags::kLossPpm, 0));
    link.frames = UintOr(*nested, tags::kLinkFrames, 0);
    link.failures = UintOr(*nested, tags::kFailures, 0);
    snapshot.links.push_back(std::move(link));
  }

  return snapshot;
}

// ---------------------------------------------------------------------------
// Prometheus 文本
// ---------------------------------------------------------------------------

namespace {

/// 标签值里的 `\` / `"` / 换行必须转义，否则一个带引号的节点名能把整个抓取点搞挂。
void AppendLabelValue(std::string* out, std::string_view value) {
  for (char c : value) {
    switch (c) {
      case '\\':
        out->append("\\\\");
        break;
      case '"':
        out->append("\\\"");
        break;
      case '\n':
        out->append("\\n");
        break;
      default:
        out->push_back(c);
        break;
    }
  }
}

void AppendDouble(std::string* out, double value) {
  char buffer[64];
  std::snprintf(buffer, sizeof(buffer), "%.3f", value);
  out->append(buffer);
}

struct MetricWriter {
  std::string* out;
  std::string prefix;
  std::string labels;

  void Header(std::string_view name, std::string_view help, std::string_view type) {
    out->append("# HELP ");
    out->append(prefix);
    out->append("_");
    out->append(name);
    out->push_back(' ');
    out->append(help);
    out->push_back('\n');
    out->append("# TYPE ");
    out->append(prefix);
    out->append("_");
    out->append(name);
    out->push_back(' ');
    out->append(type);
    out->push_back('\n');
  }

  void Uint(std::string_view name, std::uint64_t value) {
    out->append(prefix);
    out->append("_");
    out->append(name);
    out->append(labels);
    out->push_back(' ');
    out->append(std::to_string(value));
    out->push_back('\n');
  }

  void Double(std::string_view name, double value) {
    out->append(prefix);
    out->append("_");
    out->append(name);
    out->append(labels);
    out->push_back(' ');
    AppendDouble(out, value);
    out->push_back('\n');
  }
};

}  // namespace

std::string ToPrometheus(const NodeSnapshot& snapshot, std::string_view prefix) {
  std::string out;
  out.reserve(2048);

  MetricWriter writer;
  writer.out = &out;
  writer.prefix.assign(prefix.empty() ? "uvpp" : std::string(prefix));
  writer.labels = "{node=\"";
  AppendLabelValue(&writer.labels, snapshot.node);
  writer.labels.append("\"}");

  // `node_info` 只带版本，恒为 1：Prometheus 的惯用法，用来把"版本"挂到一个时间序列上。
  writer.Header("node_info", "节点自述（恒为 1）；version 见标签", "gauge");
  out.append(writer.prefix);
  out.append("_node_info{node=\"");
  AppendLabelValue(&out, snapshot.node);
  out.append("\",version=\"");
  AppendLabelValue(&out, snapshot.version);
  out.append("\"} 1\n");

  writer.Header("uptime_seconds", "进程/服务启动到现在的秒数", "gauge");
  writer.Double("uptime_seconds", static_cast<double>(snapshot.uptime_ms) / 1000.0);

  writer.Header("sessions", "当前在线连接数", "gauge");
  writer.Uint("sessions", snapshot.sessions);

  if (snapshot.clients != 0) {
    writer.Header("clients", "客户端台账条数", "gauge");
    writer.Uint("clients", snapshot.clients);
  }
  if (snapshot.routes != 0) {
    writer.Header("routes", "路由表条数", "gauge");
    writer.Uint("routes", snapshot.routes);
  }

  writer.Header("loop_iterations_total", "事件循环轮数", "counter");
  writer.Uint("loop_iterations_total", snapshot.loop.loop_count);
  writer.Header("loop_events_total", "事件循环处理的事件数", "counter");
  writer.Uint("loop_events_total", snapshot.loop.events);
  writer.Header("loop_events_waiting", "等待处理的事件数（持续 > 0 说明 loop 忙不过来）", "gauge");
  writer.Uint("loop_events_waiting", snapshot.loop.events_waiting);
  writer.Header("loop_idle_seconds_total", "阻塞在网络后端里的累计秒数", "counter");
  writer.Double("loop_idle_seconds_total",
                static_cast<double>(snapshot.loop.idle_time_ns) / 1e9);

  const ServerStats& server = snapshot.server;
  struct Counter {
    const char* name;
    const char* help;
    std::uint64_t value;
  };
  const Counter counters[] = {
      {"server_accepted_total", "接受的连接数", server.accepted},
      {"server_handshakes_total", "完成握手的连接数", server.handshakes},
      {"server_frames_in_total", "收到的帧数", server.frames_in},
      {"server_frames_out_total", "发出的帧数", server.frames_out},
      {"server_bytes_in_total", "收到的字节数", server.bytes_in},
      {"server_bytes_out_total", "发出的字节数", server.bytes_out},
      {"server_rejected_total", "被拒的连接数", server.rejected},
      {"server_duplicates_total", "重复 request_id 被去重的次数", server.duplicates},
      {"server_malformed_total", "畸形帧数", server.malformed},
      {"server_delivered_total", "成功投递的消息数", server.delivered},
      {"server_not_online_total", "目标不在线且不可靠丢弃的消息数", server.not_online},
      {"server_sessions_closed_total", "关闭的会话数", server.sessions_closed},
      {"server_offline_queued_total", "进离线队列的消息数", server.offline_queued},
      {"server_offline_replayed_total", "重连补发的消息数", server.offline_replayed},
      {"server_offline_dropped_total", "离线队列丢弃的消息数", server.offline_dropped},
      {"server_reachability_reports_total", "可达性上报次数", server.reachability_reports},
  };
  for (const Counter& counter : counters) {
    writer.Header(counter.name, counter.help, "counter");
    writer.Uint(counter.name, counter.value);
  }

  // 链路质量按 node + peer 两个标签导出（v3.35）。标签在**每条样本上重写**：
  // 同一份文本里各条链路的 peer 不同，共用 `writer.labels` 只会让所有链路看起来
  // 都是同一条。
  if (!snapshot.links.empty()) {
    writer.Header("link_rtt_seconds", "到对端节点的 RTT（按 node/peer 标签）", "gauge");
    writer.Header("link_jitter_seconds", "到对端节点的 RTT 抖动（按 node/peer 标签）", "gauge");
    writer.Header("link_loss_ratio", "跨节点投递的应用层失败率（按 node/peer 标签）", "gauge");
    writer.Header("link_frames_total", "交到这条链路上的帧数", "counter");
    writer.Header("link_failures_total", "这条链路上投递失败的帧数", "counter");
    const std::string base_labels = writer.labels;
    for (const LinkQuality& link : snapshot.links) {
      std::string labels = "{node=\"";
      AppendLabelValue(&labels, link.node.empty() ? snapshot.node : link.node);
      labels.append("\",peer=\"");
      AppendLabelValue(&labels, link.peer);
      labels.append("\"}");
      writer.labels = labels;
      writer.Double("link_rtt_seconds", static_cast<double>(link.rtt_us) / 1e6);
      writer.Double("link_jitter_seconds", static_cast<double>(link.jitter_us) / 1e6);
      writer.Double("link_loss_ratio", static_cast<double>(link.loss_ppm) / 1e6);
      writer.Uint("link_frames_total", link.frames);
      writer.Uint("link_failures_total", link.failures);
    }
    writer.labels = base_labels;
  }

  return out;
}

// ---------------------------------------------------------------------------
// OpsService
// ---------------------------------------------------------------------------

OpsService::OpsService(OpsOptions options) : options_(std::move(options)) {
  started_ = std::chrono::steady_clock::now();
  started_unix_ = UnixSeconds();
}

Result<std::shared_ptr<OpsService>> OpsService::Create(OpsOptions options) {
  if (options.expose_as_service && options.node.empty()) {
    // 允许：`AttachServer` 会从 `ServerOptions::node` 补上。这里只保证不因此失败——
    // "先建服务、后建 Server"是常见的装配顺序，不该被一个可推导的字段卡住。
  }
  return std::shared_ptr<OpsService>(new OpsService(std::move(options)));
}

void OpsService::AttachServer(std::shared_ptr<Server> server) {
  server_ = std::move(server);
}

NodeSnapshot OpsService::Build() {
  NodeSnapshot snapshot;
  auto server = server_.lock();
  if (server) {
    snapshot.node = options_.node.empty() ? server->options().node : options_.node;
    snapshot.sessions = server->session_count();
    snapshot.server = server->stats();
    if (server->loop() != nullptr) {
      // `metrics_idle_time` 没开时 `idle_time_ns` 恒为 0，这是选项语义，不是 bug。
      (void)server->loop()->GetMetrics(&snapshot.loop);
    }
  } else {
    snapshot.node = options_.node;
  }
  if (snapshot.node.empty()) {
    snapshot.node = "unnamed";
  }
  snapshot.version = UVPP_VERSION_STRING;
  snapshot.taken_unix = UnixSeconds();
  const auto now = std::chrono::steady_clock::now();
  snapshot.uptime_ms =
      static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::milliseconds>(now - started_).count());
  if (options_.clients) {
    snapshot.clients = options_.clients();
  }
  if (options_.routes) {
    snapshot.routes = options_.routes();
  }
  if (options_.links) {
    snapshot.links = options_.links();
    // 快照里的 `node` 是这份快照的归属节点；链路条目各自带 node（= 本节点）。
    // 这里不替它们改：业务可能在一个进程里聚合多台节点的快照。
  }
  return snapshot;
}

NodeSnapshot OpsService::Snapshot() const {
  auto* self = const_cast<OpsService*>(this);
  ++self->stats_.scrapes;
  return self->Build();
}

std::string OpsService::Prometheus(std::string_view prefix) const {
  return ToPrometheus(Snapshot(), prefix);
}

Task<Result<ServiceReply>> OpsService::Handle(std::shared_ptr<Session> session,
                                             const Envelope& request) {
  if (request.type != MessageType::kStats) {
    co_return ServiceReply::Ignored();
  }
  // 应答方向（`kResponse`）不是请求：放它过去，免得把"服务端自己的应答"再答一遍。
  if ((request.flags & flags::kResponse) != 0) {
    co_return ServiceReply::Ignored();
  }
  if (!options_.expose_as_service) {
    co_return ServiceReply::Ignored();
  }
  if (!session || !session->client_id().valid()) {
    // 没握手就来拉运维数据 = 未授权。回一条错误而不是沉默，否则运维只会看到超时。
    ++stats_.rejected;
    ErrorReply reply;
    reply.status = Status::kNotReady;
    reply.detail = "stats: 先握手";
    co_return Replied(Message{reply});
  }

  auto body = PackSnapshot(Snapshot());
  if (!body) {
    ErrorReply reply;
    reply.status = Status::kBadRequest;
    reply.detail = "stats: 快照打包失败";
    co_return Replied(Message{reply});
  }
  Unknown stats;
  stats.type = MessageType::kStats;
  stats.body = std::move(*body);
  co_return Replied(Message{stats});
}

}  // namespace signaling
}  // namespace uvpp

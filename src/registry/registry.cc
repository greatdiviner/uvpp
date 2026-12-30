// uvpp - registry 实现：校验、编码、命令计划、内存存储、注册中心核心。
//
// 文件结构（按依赖顺序）：
//   1. 名称表与校验     —— 文本形态是存储格式的一部分，先定死；
//   2. 行式编码/解码     —— `k=v`，字段顺序固定，解码按 key；
//   3. 命令计划         —— 纯函数，产出 argv，供 Redis 实现与测试共用；
//   4. `MemoryStore`    —— 进程内介质（含模拟 TTL）；
//   5. `Core`           —— 与介质无关的租约语义 + 事件分发。
//
// 关于时间：`lease_expire_unix_ms` 一律用 `system_clock`（跨机器可比）；
// 进程内的"多久以后"用不着，所以本文件没有单调时钟。唯一一处例外是
// `MemoryStore` 的模拟 TTL，它同样用 Unix 毫秒——与真实 Redis 行为一致。
//
// SPDX-License-Identifier: MIT

#include <uvpp/registry/registry.h>

#include <uvpp/core/error.h>
#include <uvpp/registry/store.h>
#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF
#include <uvpp/registry/wire_proto.h>
#endif

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace uvpp {
namespace registry {

namespace {

constexpr std::string_view kCodecVersion = "1";

std::uint64_t NowUnixMs() {
  return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::system_clock::now().time_since_epoch())
                                        .count());
}

std::chrono::milliseconds PositiveOr(std::chrono::milliseconds value,
                                    std::chrono::milliseconds fallback) {
  return value.count() > 0 ? value : fallback;
}

bool HasControlOrSeparator(std::string_view text) {
  for (char c : text) {
    const auto uc = static_cast<unsigned char>(c);
    if (uc < 0x20 || uc == 0x7f) return true;
    if (c == '=' || c == '\n' || c == '\r') return true;
  }
  return false;
}

Result<void> CheckText(std::string_view text, std::size_t limit, bool allow_empty) {
  if (text.empty()) return allow_empty ? Result<void>{} : Result<void>{Error(UV_EINVAL)};
  if (text.size() > limit) return Result<void>{Error(UV_ENAMETOOLONG)};
  if (HasControlOrSeparator(text)) return Result<void>{Error(UV_EINVAL)};
  return Result<void>{};
}

std::string JsonEscape(std::string_view text) {
  // 事件摘要里只出现 id/序号/时间，id 已被校验为可打印 ASCII 且不含控制字符，
  // 但仍保留最小转义：以后放宽校验时这里不会变成注入点。
  std::string out;
  out.reserve(text.size() + 2);
  for (char c : text) {
    if (c == '"' || c == '\\') out.push_back('\\');
    out.push_back(c);
  }
  return out;
}

}  // namespace

// ---------------------------------------------------------------------------
// 名称表与校验
// ---------------------------------------------------------------------------

std::string_view RoleName(NodeRole role) noexcept {
  switch (role) {
    case NodeRole::kSignaling:
      return "signaling";
    case NodeRole::kResource:
      return "resource";
    case NodeRole::kHeat:
      return "heat";
    case NodeRole::kDeploy:
      return "deploy";
    case NodeRole::kConfig:
      return "config";
    case NodeRole::kStun:
      return "stun";
    case NodeRole::kNone:
    default:
      return {};
  }
}

std::string RolesToString(NodeRole roles) {
  std::string out;
  for (std::uint32_t bit = 1; bit <= static_cast<std::uint32_t>(NodeRole::kStun); bit <<= 1) {
    const auto role = static_cast<NodeRole>(bit);
    const auto name = RoleName(role);
    if (name.empty() || !HasRole(roles, role)) continue;
    if (!out.empty()) out.push_back(',');
    out.append(name);
  }
  return out;
}

Result<NodeRole> ParseRoles(std::string_view text) {
  if (text.empty()) return NodeRole::kNone;
  NodeRole roles = NodeRole::kNone;
  std::size_t pos = 0;
  while (pos <= text.size()) {
    const auto comma = text.find(',', pos);
    const auto token = text.substr(pos, comma == std::string_view::npos ? std::string_view::npos : comma - pos);
    if (token.empty()) return Result<NodeRole>{Error(UV_EINVAL)};
    bool matched = false;
    for (std::uint32_t bit = 1; bit <= static_cast<std::uint32_t>(NodeRole::kStun); bit <<= 1) {
      const auto role = static_cast<NodeRole>(bit);
      if (RoleName(role) == token) {
        roles |= role;
        matched = true;
        break;
      }
    }
    if (!matched) return Result<NodeRole>{Error(UV_EINVAL)};
    if (comma == std::string_view::npos) break;
    pos = comma + 1;
  }
  return roles;
}

std::string_view StatusName(NodeStatus status) noexcept {
  switch (status) {
    case NodeStatus::kStarting:
      return "starting";
    case NodeStatus::kReady:
      return "ready";
    case NodeStatus::kDegraded:
      return "degraded";
    case NodeStatus::kDraining:
      return "draining";
    case NodeStatus::kStopping:
      return "stopping";
    case NodeStatus::kOffline:
      return "offline";
    case NodeStatus::kUnknown:
    default:
      return "unknown";
  }
}

NodeStatus ParseStatus(std::string_view text, bool* ok) noexcept {
  struct Pair {
    std::string_view name;
    NodeStatus status;
  };
  static constexpr Pair kPairs[] = {
      {"starting", NodeStatus::kStarting}, {"ready", NodeStatus::kReady},
      {"degraded", NodeStatus::kDegraded}, {"draining", NodeStatus::kDraining},
      {"stopping", NodeStatus::kStopping}, {"offline", NodeStatus::kOffline},
      {"unknown", NodeStatus::kUnknown},
  };
  for (const auto& pair : kPairs) {
    if (pair.name == text) {
      if (ok != nullptr) *ok = true;
      return pair.status;
    }
  }
  if (ok != nullptr) *ok = false;
  return NodeStatus::kUnknown;
}

Result<void> ValidateNodeInfo(const NodeInfo& info) {
  if (auto rc = CheckText(info.node_id, kMaxNodeIdLength, false); !rc) return rc;
  if (info.roles == NodeRole::kNone) return Result<void>{Error(UV_EINVAL)};
  if (!info.public_endpoint.valid()) return Result<void>{Error(UV_EINVAL)};
  if (!info.internal_endpoint.valid()) return Result<void>{Error(UV_EINVAL)};
  if (auto rc = CheckText(info.region, kMaxRegionLength, true); !rc) return rc;
  if (auto rc = CheckText(info.zone, kMaxZoneLength, true); !rc) return rc;
  if (auto rc = CheckText(info.isp, kMaxIspLength, true); !rc) return rc;
  if (info.transport_mask == 0 ||
      (info.transport_mask & ~kTransportFlagsAll) != 0) {
    return Result<void>{Error(UV_EINVAL)};
  }
  if (info.weight == 0 || info.weight > kMaxNodeWeight) {
    return Result<void>{Error(UV_EINVAL)};
  }
  if (auto rc = CheckText(info.version, kMaxVersionLength, true); !rc) return rc;
  if (auto rc = CheckText(info.instance_id, kMaxInstanceIdLength, true); !rc) return rc;
  if (info.status == NodeStatus::kOffline) return Result<void>{Error(UV_EINVAL)};
  if (info.load.current_connections > info.load.max_connections && info.load.has_capacity()) {
    return Result<void>{Error(UV_EINVAL)};
  }
  return Result<void>{};
}

Result<void> RegistryOptions::Validate() const {
  if (key_prefix.empty() || HasControlOrSeparator(key_prefix)) return Result<void>{Error(UV_EINVAL)};
  if (events_channel.empty() || HasControlOrSeparator(events_channel)) {
    return Result<void>{Error(UV_EINVAL)};
  }
  if (key_prefix.back() == ':' ) return Result<void>{Error(UV_EINVAL)};
  if (lease_ttl.count() <= 0 || heartbeat_interval.count() <= 0 ||
      maintenance_interval.count() <= 0) {
    return Result<void>{Error(UV_EINVAL)};
  }
  if (lease_ttl < heartbeat_interval * 2) return Result<void>{Error(UV_EINVAL)};
  if (max_list_nodes == 0 || max_subscribers == 0) return Result<void>{Error(UV_EINVAL)};
  return Result<void>{};
}

// ---------------------------------------------------------------------------
// 行式编码
// ---------------------------------------------------------------------------

std::string EncodeRecord(const NodeRecord& record) {
  const auto& info = record.info;
  std::string out;
  auto put = [&out](std::string_view key, std::string_view value) {
    out.append(key);
    out.push_back('=');
    out.append(value);
    out.push_back('\n');
  };
  put("v", kCodecVersion);
  put("id", info.node_id);
  put("roles", RolesToString(info.roles));
  put("pub", info.public_endpoint.ToString());
  put("int", info.internal_endpoint.ToString());
  put("region", info.region);
  put("zone", info.zone);
  put("isp", info.isp);
  put("tm", std::to_string(info.transport_mask));
  put("wt", std::to_string(info.weight));
  put("lv", std::to_string(info.list_version));
  put("ver", info.version);
  put("inst", info.instance_id);
  put("cc", std::to_string(info.load.current_connections));
  put("mc", std::to_string(info.load.max_connections));
  put("status", StatusName(info.status));
  put("started", std::to_string(info.started_at_unix_ms));
  put("updated", std::to_string(info.updated_at_unix_ms));
  put("epoch", std::to_string(record.lease_epoch));
  put("exp", std::to_string(record.lease_expire_unix_ms));
  return out;
}

Result<NodeRecord> DecodeRecord(std::string_view text) {
  NodeRecord record;
  bool have_version = false;
  bool have_id = false;
  bool have_roles = false;
  bool have_pub = false;
  bool have_epoch = false;
  bool have_exp = false;

  std::size_t pos = 0;
  while (pos < text.size()) {
    const auto eol = text.find('\n', pos);
    const auto line = text.substr(pos, eol == std::string_view::npos ? std::string_view::npos : eol - pos);
    const auto eq = line.find('=');
    if (eq == std::string_view::npos || eq == 0) return Result<NodeRecord>{Error(UV_EINVAL)};
    const auto key = line.substr(0, eq);
    const auto value = line.substr(eq + 1);

    auto parse_u64 = [&value](std::uint64_t* out) -> bool {
      if (value.empty()) return false;
      std::uint64_t acc = 0;
      for (char c : value) {
        if (c < '0' || c > '9') return false;
        acc = acc * 10 + static_cast<std::uint64_t>(c - '0');
      }
      *out = acc;
      return true;
    };

    if (key == "v") {
      if (value != kCodecVersion) return Result<NodeRecord>{Error(UV_EINVAL)};
      have_version = true;
    } else if (key == "id") {
      record.info.node_id.assign(value);
      have_id = true;
    } else if (key == "roles") {
      auto roles = ParseRoles(value);
      if (!roles) return Result<NodeRecord>{Error(roles.error())};
      record.info.roles = roles.value();
      have_roles = true;
    } else if (key == "pub") {
      const std::string tmp(value);
      record.info.public_endpoint = Endpoint::FromString(tmp.c_str(), 0);
      if (!record.info.public_endpoint.valid()) return Result<NodeRecord>{Error(UV_EINVAL)};
      have_pub = true;
    } else if (key == "int") {
      const std::string tmp(value);
      record.info.internal_endpoint = Endpoint::FromString(tmp.c_str(), 0);
      if (!record.info.internal_endpoint.valid()) return Result<NodeRecord>{Error(UV_EINVAL)};
    } else if (key == "region") {
      record.info.region.assign(value);
    } else if (key == "zone") {
      record.info.zone.assign(value);
    } else if (key == "isp") {
      record.info.isp.assign(value);
    } else if (key == "tm") {
      std::uint64_t v = 0;
      if (!parse_u64(&v) || v == 0 || v > kTransportFlagsAll) {
        return Result<NodeRecord>{Error(UV_EINVAL)};
      }
      record.info.transport_mask = static_cast<std::uint32_t>(v);
    } else if (key == "wt") {
      std::uint64_t v = 0;
      if (!parse_u64(&v) || v == 0 || v > kMaxNodeWeight) {
        return Result<NodeRecord>{Error(UV_EINVAL)};
      }
      record.info.weight = static_cast<std::uint32_t>(v);
    } else if (key == "lv") {
      std::uint64_t v = 0;
      if (!parse_u64(&v)) return Result<NodeRecord>{Error(UV_EINVAL)};
      record.info.list_version = v;
    } else if (key == "ver") {
      record.info.version.assign(value);
    } else if (key == "inst") {
      record.info.instance_id.assign(value);
    } else if (key == "cc") {
      std::uint64_t v = 0;
      if (!parse_u64(&v)) return Result<NodeRecord>{Error(UV_EINVAL)};
      record.info.load.current_connections = static_cast<std::uint32_t>(v);
    } else if (key == "mc") {
      std::uint64_t v = 0;
      if (!parse_u64(&v)) return Result<NodeRecord>{Error(UV_EINVAL)};
      record.info.load.max_connections = static_cast<std::uint32_t>(v);
    } else if (key == "status") {
      bool ok = false;
      record.info.status = ParseStatus(value, &ok);
      if (!ok) return Result<NodeRecord>{Error(UV_EINVAL)};
    } else if (key == "started") {
      std::uint64_t v = 0;
      if (!parse_u64(&v)) return Result<NodeRecord>{Error(UV_EINVAL)};
      record.info.started_at_unix_ms = v;
    } else if (key == "updated") {
      std::uint64_t v = 0;
      if (!parse_u64(&v)) return Result<NodeRecord>{Error(UV_EINVAL)};
      record.info.updated_at_unix_ms = v;
    } else if (key == "epoch") {
      std::uint64_t v = 0;
      if (!parse_u64(&v)) return Result<NodeRecord>{Error(UV_EINVAL)};
      record.lease_epoch = v;
      have_epoch = true;
    } else if (key == "exp") {
      std::uint64_t v = 0;
      if (!parse_u64(&v)) return Result<NodeRecord>{Error(UV_EINVAL)};
      record.lease_expire_unix_ms = v;
      have_exp = true;
    } else {
      // 未知字段直接拒：编码是版本化的，读到不认识的字段说明写入方比我们新，
      // 继续解析会产出一个"少一截"的节点。
      return Result<NodeRecord>{Error(UV_EINVAL)};
    }
    if (eol == std::string_view::npos) break;
    pos = eol + 1;
  }

  if (!have_version || !have_id || !have_roles || !have_pub || !have_epoch || !have_exp) {
    return Result<NodeRecord>{Error(UV_EINVAL)};
  }
  if (!record.info.internal_endpoint.valid()) record.info.internal_endpoint = record.info.public_endpoint;
  return record;
}

std::string EncodeEventSummary(const RegistryEventType& type, std::string_view node_id,
                               std::uint64_t lease_epoch, std::uint64_t event_seq,
                               std::uint64_t event_unix_ms) {
  std::string out;
  out.reserve(128);
  out.append("{\"t\":\"");
  out.append(EventTypeName(type));
  out.append("\",\"node\":\"");
  out.append(JsonEscape(node_id));
  out.append("\",\"epoch\":");
  out.append(std::to_string(lease_epoch));
  out.append(",\"seq\":");
  out.append(std::to_string(event_seq));
  out.append(",\"ts\":");
  out.append(std::to_string(event_unix_ms));
  out.push_back('}');
  return out;
}

std::string_view EventTypeName(RegistryEventType type) noexcept {
  switch (type) {
    case RegistryEventType::kRegistered:
      return "registered";
    case RegistryEventType::kUpdated:
      return "updated";
    case RegistryEventType::kStatusChanged:
      return "status";
    case RegistryEventType::kDraining:
      return "draining";
    case RegistryEventType::kDeregistered:
      return "deregistered";
    case RegistryEventType::kExpired:
      return "expired";
    default:
      return "unknown";
  }
}

// ---------------------------------------------------------------------------
// 键与命令计划
// ---------------------------------------------------------------------------

std::string NodeKey(const RegistryOptions& options, std::string_view node_id) {
  std::string out = options.key_prefix;
  out.append(":node:");
  out.append(node_id);
  return out;
}

std::string SetKey(const RegistryOptions& options, std::string_view logical_key) {
  std::string out = options.key_prefix;
  out.push_back(':');
  out.append(logical_key);
  return out;
}

std::vector<std::string> RoleSetNames(NodeRole roles) {
  std::vector<std::string> names;
  for (std::uint32_t bit = 1; bit <= static_cast<std::uint32_t>(NodeRole::kStun); bit <<= 1) {
    const auto role = static_cast<NodeRole>(bit);
    const auto name = RoleName(role);
    if (name.empty() || !HasRole(roles, role)) continue;
    std::string set_name = "role:";
    set_name.append(name);
    names.push_back(std::move(set_name));
  }
  return names;
}

namespace {

/// 按 `k=v` 行拆成 argv 的 `HSET` 形式（field, value, field, value …）。
void AppendFields(std::vector<std::string>* argv, const NodeRecord& record) {
  const auto encoded = EncodeRecord(record);
  std::size_t pos = 0;
  while (pos < encoded.size()) {
    const auto eol = encoded.find('\n', pos);
    const auto line = encoded.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
    const auto eq = line.find('=');
    if (eq != std::string::npos) {
      argv->push_back(line.substr(0, eq));
      argv->push_back(line.substr(eq + 1));
    }
    if (eol == std::string::npos) break;
    pos = eol + 1;
  }
}

std::int64_t TtlSeconds(std::chrono::milliseconds ttl) {
  // 向上取整，并留 1 s 余量：Redis 先过期会造成"逻辑上还活着、存储里没了"，
  // 反过来（存储比逻辑多留一会儿）只是多一条垃圾行，由维护任务补刀。
  const auto seconds = (ttl.count() + 999) / 1000;
  return seconds + 1;
}

}  // namespace

std::vector<PlannedCommand> PlanPut(const NodeRecord& record, std::chrono::milliseconds ttl,
                                    const RegistryOptions& options) {
  std::vector<PlannedCommand> plan;

  PlannedCommand hset;
  hset.argv.reserve(2 + 32);
  hset.argv.push_back("HSET");
  hset.argv.push_back(NodeKey(options, record.info.node_id));
#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF
  // P6 起**单写**：只写 `v2` 一条 protobuf 记录（`docs/PLAN-PROTOBUF.md` §6 P6）。
  // 5.92.0 起读侧**只认** `v2`（旧 `k=v` 读路径已删），所以这里也不再退回写旧字段——
  // 写旧字段的行没人能读。编码失败（理论上只有超限/必填缺失）时写一个**空的** `v2`：
  // 行还在、集合成员也在，读的时候 `DecodeRecordProto("")` 会明确报 `UV_EINVAL`，
  // 比"没有 v2 → 未迁移旧行 `UV_EPROTO`"更能指向真正的原因。
  hset.argv.emplace_back(kRecordProtoField);
  if (auto proto = EncodeRecordProto(record)) {
    hset.argv.push_back(std::move(proto.value()));
  } else {
    hset.argv.emplace_back();
  }
#else
  AppendFields(&hset.argv, record);
#endif
  plan.push_back(std::move(hset));

  PlannedCommand expire;
  expire.argv = {"EXPIRE", NodeKey(options, record.info.node_id),
                 std::to_string(TtlSeconds(ttl))};
  plan.push_back(std::move(expire));

  PlannedCommand nodes_add;
  nodes_add.argv = {"SADD", SetKey(options, "nodes"), record.info.node_id};
  plan.push_back(std::move(nodes_add));

  for (const auto& set_name : RoleSetNames(record.info.roles)) {
    PlannedCommand role_add;
    role_add.argv = {"SADD", SetKey(options, set_name), record.info.node_id};
    plan.push_back(std::move(role_add));
  }
  return plan;
}

std::vector<PlannedCommand> PlanErase(const NodeRecord& record, const RegistryOptions& options) {
  std::vector<PlannedCommand> plan;
  PlannedCommand del;
  del.argv = {"DEL", NodeKey(options, record.info.node_id)};
  plan.push_back(std::move(del));

  PlannedCommand nodes_remove;
  nodes_remove.argv = {"SREM", SetKey(options, "nodes"), record.info.node_id};
  plan.push_back(std::move(nodes_remove));

  for (const auto& set_name : RoleSetNames(record.info.roles)) {
    PlannedCommand role_remove;
    role_remove.argv = {"SREM", SetKey(options, set_name), record.info.node_id};
    plan.push_back(std::move(role_remove));
  }
  return plan;
}

// ---------------------------------------------------------------------------
// MemoryStore
// ---------------------------------------------------------------------------

std::shared_ptr<MemoryStore> MemoryStore::Create() { return std::shared_ptr<MemoryStore>(new MemoryStore()); }

Task<Result<void>> MemoryStore::Put(const NodeRecord& record, std::chrono::milliseconds ttl) {
  const auto now = NowUnixMs();
  const auto store_expire = now + static_cast<std::uint64_t>(std::max<std::int64_t>(ttl.count(), 0)) + 1000;
  std::lock_guard<std::mutex> lock(mutex_);
  nodes_[record.info.node_id] = Entry{record, store_expire};
  co_return Result<void>{};
}

Task<Result<std::optional<NodeRecord>>> MemoryStore::Get(std::string_view node_id) {
  const auto now = NowUnixMs();
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = nodes_.find(std::string(node_id));
  if (it == nodes_.end()) co_return std::optional<NodeRecord>{};
  if (it->second.store_expire_unix_ms <= now) {
    // 模拟 Redis 的 TTL：介质自己把行删了，逻辑层再也看不到它。
    nodes_.erase(it);
    ++expired_by_ttl_;
    co_return std::optional<NodeRecord>{};
  }
  co_return std::optional<NodeRecord>{it->second.record};
}

Task<Result<void>> MemoryStore::Erase(const NodeRecord& record) {
  std::lock_guard<std::mutex> lock(mutex_);
  nodes_.erase(record.info.node_id);
  for (auto& [key, members] : sets_) {
    members.erase(std::remove(members.begin(), members.end(), record.info.node_id), members.end());
  }
  co_return Result<void>{};
}

Task<Result<void>> MemoryStore::AddMember(std::string_view key, std::string_view member) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto& members = sets_[std::string(key)];
  const std::string value(member);
  if (std::find(members.begin(), members.end(), value) == members.end()) members.push_back(value);
  co_return Result<void>{};
}

Task<Result<void>> MemoryStore::RemoveMember(std::string_view key, std::string_view member) {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = sets_.find(std::string(key));
  if (it == sets_.end()) co_return Result<void>{};
  const std::string value(member);
  it->second.erase(std::remove(it->second.begin(), it->second.end(), value), it->second.end());
  co_return Result<void>{};
}

Task<Result<std::vector<std::string>>> MemoryStore::Members(std::string_view key) {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = sets_.find(std::string(key));
  if (it == sets_.end()) co_return std::vector<std::string>{};
  co_return it->second;
}

Task<Result<void>> MemoryStore::Publish(std::string_view channel, std::string_view payload) {
  static_cast<void>(channel);
  static_cast<void>(payload);
  co_return Result<void>{};
}

std::size_t MemoryStore::expired_by_ttl() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return expired_by_ttl_;
}

// ---------------------------------------------------------------------------
// Core：与介质无关的租约语义
// ---------------------------------------------------------------------------

namespace {

class Core final : public Registry, public std::enable_shared_from_this<Core> {
 public:
  static std::shared_ptr<Core> Create(std::shared_ptr<RegistryStore> store, RegistryOptions options) {
    return std::shared_ptr<Core>(new Core(std::move(store), std::move(options)));
  }

  Task<Result<std::uint64_t>> Register(const NodeInfo& info, LeaseOptions lease) override;
  Task<Result<void>> Heartbeat(std::string_view node_id, std::uint64_t lease_epoch,
                               const NodeLoad& load) override;
  Task<Result<void>> UpdateStatus(std::string_view node_id, std::uint64_t lease_epoch,
                                  NodeStatus status) override;
  Task<Result<void>> Deregister(std::string_view node_id, std::uint64_t lease_epoch) override;
  Task<Result<std::optional<NodeInfo>>> Get(std::string_view node_id) override;
  Task<Result<std::vector<NodeInfo>>> List() override;
  Task<Result<std::vector<NodeInfo>>> ListByRole(NodeRole role) override;
  Result<SubscriptionId> Subscribe(RegistryEventHandler handler) override;
  Result<void> Unsubscribe(SubscriptionId id) override;
  Task<Result<std::size_t>> RunMaintenance() override;
  RegistryStats Stats() const override;

 private:
  Core(std::shared_ptr<RegistryStore> store, RegistryOptions options)
      : store_(std::move(store)), options_(std::move(options)) {}

  /// 读一条"逻辑上活着"的记录；缺失/过期都是 `UV_ENOENT`。
  Task<Result<NodeRecord>> LoadLive(std::string_view node_id, std::uint64_t now);
  /// 发布摘要 + 本地分发。必须在释放内部锁之后调用。
  Task<void> Emit(RegistryEventType type, const NodeRecord& record);
  void Dispatch(const RegistryEvent& event);

  std::shared_ptr<RegistryStore> store_;
  RegistryOptions options_;

  mutable std::mutex mutex_;
  std::map<SubscriptionId, RegistryEventHandler> subscribers_;
  SubscriptionId next_subscription_ = 1;
  std::uint64_t event_seq_ = 0;
  mutable RegistryStats stats_{};
};

Task<Result<NodeRecord>> Core::LoadLive(std::string_view node_id, std::uint64_t now) {
  auto got = co_await store_->Get(node_id);
  if (!got) co_return Error(got.error());
  if (!got.value().has_value()) co_return Error(UV_ENOENT);
  NodeRecord record = std::move(*got.value());
  if (record.expired(now)) co_return Error(UV_ENOENT);
  co_return record;
}

void Core::Dispatch(const RegistryEvent& event) {
  std::vector<RegistryEventHandler> handlers;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    handlers.reserve(subscribers_.size());
    for (const auto& [id, handler] : subscribers_) {
      static_cast<void>(id);
      handlers.push_back(handler);
    }
  }
  // 锁外调用：回调通常会回查 `Get()`，持锁调用必然自锁。
  for (const auto& handler : handlers) {
    if (handler) handler(event);
  }
}

Task<void> Core::Emit(RegistryEventType type, const NodeRecord& record) {
  RegistryEvent event;
  event.type = type;
  event.node = record.info;
  event.event_unix_ms = NowUnixMs();
  {
    std::lock_guard<std::mutex> lock(mutex_);
    event.event_seq = ++event_seq_;
    stats_.events_total = event_seq_;
  }
  // 外发是"尽力"：Redis 写失败不能阻断注册成功，否则一次 Redis 抖动会让整个
  // 集群拒绝服务。失败只体现在调用方自己的指标里（S1 不打点，S8 接 MetricSink）。
  auto published = co_await store_->Publish(
      options_.events_channel,
      EncodeEventSummary(type, record.info.node_id, record.lease_epoch, event.event_seq,
                         event.event_unix_ms));
  static_cast<void>(published);
  Dispatch(event);
  co_return;
}

Task<Result<std::uint64_t>> Core::Register(const NodeInfo& info, LeaseOptions lease) {
  if (auto rc = ValidateNodeInfo(info); !rc) co_return Error(rc.error());

  const auto ttl = PositiveOr(lease.ttl, options_.lease_ttl);
  const auto heartbeat = PositiveOr(lease.heartbeat_interval, options_.heartbeat_interval);
  if (ttl < heartbeat * 2) co_return Error(UV_EINVAL);

  const auto now = NowUnixMs();
  NodeRecord record;
  record.info = info;
  if (record.info.started_at_unix_ms == 0) record.info.started_at_unix_ms = now;
  record.info.updated_at_unix_ms = now;
  if (record.info.status == NodeStatus::kUnknown) record.info.status = NodeStatus::kReady;

  auto existing = co_await store_->Get(info.node_id);
  if (!existing) co_return Error(existing.error());
  std::optional<NodeRecord> previous =
      existing.value().has_value() ? std::optional<NodeRecord>(std::move(*existing.value())) : std::nullopt;

  // epoch 单调：即使旧记录已过期也继续加一，避免"过期-复活"区间里旧 epoch 撞回 1。
  record.lease_epoch = previous.has_value() ? previous->lease_epoch + 1 : 1;
  record.lease_expire_unix_ms = now + static_cast<std::uint64_t>(ttl.count());

  auto put = co_await store_->Put(record, ttl);
  if (!put) co_return Error(put.error());

  auto nodes_add = co_await store_->AddMember("nodes", record.info.node_id);
  if (!nodes_add) co_return Error(nodes_add.error());

  // 角色可能变少（同一 node_id 从 signaling+resource 改成只做 resource），旧集合要清掉。
  if (previous.has_value()) {
    for (std::uint32_t bit = 1; bit <= static_cast<std::uint32_t>(NodeRole::kStun); bit <<= 1) {
      const auto role = static_cast<NodeRole>(bit);
      const auto name = RoleName(role);
      if (name.empty()) continue;
      if (!HasRole(previous->info.roles, role) || HasRole(record.info.roles, role)) continue;
      std::string set_name = "role:";
      set_name.append(name);
      auto removed = co_await store_->RemoveMember(set_name, record.info.node_id);
      static_cast<void>(removed);
    }
  }
  for (const auto& set_name : RoleSetNames(record.info.roles)) {
    auto added = co_await store_->AddMember(set_name, record.info.node_id);
    if (!added) co_return Error(added.error());
  }

  {
    std::lock_guard<std::mutex> lock(mutex_);
    ++stats_.registered_total;
    stats_.nodes = 0;  // 让下一次 List/Stats 重新统计
  }
  co_await Emit(previous.has_value() ? RegistryEventType::kUpdated : RegistryEventType::kRegistered,
                record);
  co_return record.lease_epoch;
}

Task<Result<void>> Core::Heartbeat(std::string_view node_id, std::uint64_t lease_epoch,
                                  const NodeLoad& load) {
  const auto now = NowUnixMs();
  auto live = co_await LoadLive(node_id, now);
  if (!live) {
    std::lock_guard<std::mutex> lock(mutex_);
    ++stats_.heartbeat_failures;
    co_return Error(live.error());
  }
  if (live.value().lease_epoch != lease_epoch) {
    std::lock_guard<std::mutex> lock(mutex_);
    ++stats_.heartbeat_failures;
    co_return Error(UV_EPERM);
  }

  NodeRecord record = std::move(live.value());
  const bool load_changed = record.info.load != load;
  record.info.load = load;
  record.info.updated_at_unix_ms = now;
  record.lease_expire_unix_ms = now + static_cast<std::uint64_t>(options_.lease_ttl.count());

  auto put = co_await store_->Put(record, options_.lease_ttl);
  if (!put) co_return Error(put.error());

  // 只有变了才发事件：心跳每 5 s 一次，全量发会把订阅者的队列打满。
  if (load_changed) co_await Emit(RegistryEventType::kUpdated, record);
  co_return Result<void>{};
}

Task<Result<void>> Core::UpdateStatus(std::string_view node_id, std::uint64_t lease_epoch,
                                     NodeStatus status) {
  if (status == NodeStatus::kOffline) co_return Error(UV_EINVAL);
  const auto now = NowUnixMs();
  auto live = co_await LoadLive(node_id, now);
  if (!live) co_return Error(live.error());
  if (live.value().lease_epoch != lease_epoch) co_return Error(UV_EPERM);

  NodeRecord record = std::move(live.value());
  const bool changed = record.info.status != status;
  record.info.status = status;
  record.info.updated_at_unix_ms = now;

  auto put = co_await store_->Put(record, options_.lease_ttl);
  if (!put) co_return Error(put.error());
  if (changed) {
    co_await Emit(status == NodeStatus::kDraining ? RegistryEventType::kDraining
                                                 : RegistryEventType::kStatusChanged,
                  record);
  }
  co_return Result<void>{};
}

Task<Result<void>> Core::Deregister(std::string_view node_id, std::uint64_t lease_epoch) {
  const auto now = NowUnixMs();
  auto got = co_await store_->Get(node_id);
  if (!got) co_return Error(got.error());
  if (!got.value().has_value()) co_return Error(UV_ENOENT);
  NodeRecord record = std::move(*got.value());
  // 过期记录的 epoch 也可能匹配（进程自己活过了租约），此时按"已消失"处理：
  // 让调用方走重新注册，而不是给一条死记录发注销事件。
  if (record.expired(now)) co_return Error(UV_ENOENT);
  if (record.lease_epoch != lease_epoch) co_return Error(UV_EPERM);

  auto erased = co_await store_->Erase(record);
  if (!erased) co_return Error(erased.error());
  {
    std::lock_guard<std::mutex> lock(mutex_);
    ++stats_.deregistered_total;
    stats_.nodes = 0;
  }
  co_await Emit(RegistryEventType::kDeregistered, record);
  co_return Result<void>{};
}

Task<Result<std::optional<NodeInfo>>> Core::Get(std::string_view node_id) {
  const auto now = NowUnixMs();
  auto got = co_await store_->Get(node_id);
  if (!got) co_return Error(got.error());
  if (!got.value().has_value()) co_return std::optional<NodeInfo>{};
  if (got.value()->expired(now)) co_return std::optional<NodeInfo>{};
  co_return std::optional<NodeInfo>{std::move(got.value()->info)};
}

Task<Result<std::vector<NodeInfo>>> Core::List() {
  auto members = co_await store_->Members("nodes");
  if (!members) co_return Error(members.error());

  const auto now = NowUnixMs();
  std::vector<NodeInfo> out;
  std::size_t inspected = 0;
  for (const auto& id : members.value()) {
    if (++inspected > options_.max_list_nodes) break;
    auto got = co_await store_->Get(id);
    if (!got) continue;  // 单条读失败不该让整张表失败
    if (!got.value().has_value()) continue;
    if (got.value()->expired(now)) continue;
    out.push_back(std::move(got.value()->info));
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stats_.nodes = out.size();
  }
  co_return out;
}

Task<Result<std::vector<NodeInfo>>> Core::ListByRole(NodeRole role) {
  if (role == NodeRole::kNone) co_return co_await List();
  auto members = co_await store_->Members(std::string("role:") + std::string(RoleName(role)));
  if (!members) co_return Error(members.error());

  const auto now = NowUnixMs();
  std::vector<NodeInfo> out;
  std::size_t inspected = 0;
  for (const auto& id : members.value()) {
    if (++inspected > options_.max_list_nodes) break;
    auto got = co_await store_->Get(id);
    if (!got || !got.value().has_value()) continue;
    if (got.value()->expired(now)) continue;
    // 集合是后来加的索引，可能与主数据短暂不一致：以主数据的角色位为准再过滤一次。
    if (!HasRole(got.value()->info.roles, role)) continue;
    out.push_back(std::move(got.value()->info));
  }
  co_return out;
}

Result<SubscriptionId> Core::Subscribe(RegistryEventHandler handler) {
  if (!handler) return Result<SubscriptionId>{Error(UV_EINVAL)};
  std::lock_guard<std::mutex> lock(mutex_);
  if (subscribers_.size() >= options_.max_subscribers) return Result<SubscriptionId>{Error(UV_ENOSPC)};
  const auto id = next_subscription_++;
  subscribers_.emplace(id, std::move(handler));
  stats_.subscribers = subscribers_.size();
  return id;
}

Result<void> Core::Unsubscribe(SubscriptionId id) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (subscribers_.erase(id) == 0) return Result<void>{Error(UV_ENOENT)};
  stats_.subscribers = subscribers_.size();
  return Result<void>{};
}

Task<Result<std::size_t>> Core::RunMaintenance() {
  auto members = co_await store_->Members("nodes");
  if (!members) co_return Error(members.error());

  const auto now = NowUnixMs();
  std::size_t cleaned = 0;
  for (const auto& id : members.value()) {
    auto got = co_await store_->Get(id);
    if (!got) continue;
    if (!got.value().has_value()) {
      // 介质侧（Redis TTL）已经清掉了行，但索引集合里还有：补一次索引清理。
      for (std::uint32_t bit = 1; bit <= static_cast<std::uint32_t>(NodeRole::kStun); bit <<= 1) {
        auto removed = co_await store_->RemoveMember(
            std::string("role:") + std::string(RoleName(static_cast<NodeRole>(bit))), id);
        static_cast<void>(removed);
      }
      auto removed = co_await store_->RemoveMember("nodes", id);
      static_cast<void>(removed);
      continue;
    }
    if (!got.value()->expired(now)) continue;

    NodeRecord record = std::move(*got.value());
    auto erased = co_await store_->Erase(record);
    static_cast<void>(erased);
    ++cleaned;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      ++stats_.expired_total;
      stats_.nodes = 0;
    }
    co_await Emit(RegistryEventType::kExpired, record);
  }
  co_return cleaned;
}

RegistryStats Core::Stats() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return stats_;
}

}  // namespace

Result<std::shared_ptr<Registry>> CreateRegistryWithStore(std::shared_ptr<RegistryStore> store,
                                                         RegistryOptions options) {
  if (!store) return Result<std::shared_ptr<Registry>>{Error(UV_EINVAL)};
  if (auto rc = options.Validate(); !rc) return Result<std::shared_ptr<Registry>>{Error(rc.error())};
  return std::shared_ptr<Registry>(Core::Create(std::move(store), std::move(options)));
}

Result<std::shared_ptr<Registry>> CreateInMemoryRegistry(RegistryOptions options) {
  if (auto rc = options.Validate(); !rc) return Result<std::shared_ptr<Registry>>{Error(rc.error())};
  return std::shared_ptr<Registry>(Core::Create(MemoryStore::Create(), std::move(options)));
}

}  // namespace registry
}  // namespace uvpp

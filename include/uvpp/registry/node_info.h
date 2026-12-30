// uvpp - registry::NodeInfo：注册中心的节点描述（角色、端点、负载、状态）。
//
// SPDX-License-Identifier: MIT
//
// 这是七个控制面服务共同的"我在哪、我能干什么、我现在多忙"的单一数据形状。
// 三条设计约束写在最前面，因为后面所有代码都在守它们：
//
//   1. **端点分两个**。`public_endpoint` 给客户端与跨集群用，`internal_endpoint`
//      只给集群内互调用。合成一个字段的后果是 NAT 后的内网地址被发给客户端，
//      而且以后想拆开要动全部调用方。
//   2. **时间分两种**。`started_at_unix_ms` / `updated_at_unix_ms` 是 Unix 毫秒
//      （跨进程可比较）；租约到期同样是 Unix 毫秒。进程内的"经过多久"一律用
//      单调时钟，不进本结构——否则别的机器没法解释这个数。
//   3. **角色是位掩码**。一个进程同时跑信令 + 索引是常态（`uvppd` 就是这么部署的），
//      用枚举集合会让"按角色查节点"变成 N 次查询。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/endpoint.h>

#include <cstdint>
#include <string>
#include <ostream>
#include <string_view>

namespace uvpp {
namespace registry {

/// 位数固定，序列化成逗号分隔的短名（`signaling,index`），不序列化数字：
/// 数字会随枚举增删漂移，短名不会。
enum class NodeRole : std::uint32_t {
  kNone = 0,
  kSignaling = 1u << 0,
  kResource = 1u << 1,  ///< 资源索引更新/查询
  kHeat = 1u << 2,      ///< 热度汇聚
  kDeploy = 1u << 3,    ///< 部署任务生成与下发
  kConfig = 1u << 4,    ///< 配置中心
  kStun = 1u << 5,      ///< 打洞配套（STUN 等）
};

/// `kReady` 是唯一"可接活"的状态；`kDraining` 表示已摘流量但租约还在
/// （排空期要给在途会话留时间），`kOffline` 只出现在事件里，不落存储。
enum class NodeStatus : std::uint8_t {
  kUnknown = 0,
  kStarting,
  kReady,
  kDegraded,
  kDraining,
  kStopping,
  kOffline,
};

/// 节点的忙闲。`current_connections` 由心跳刷新，`max_connections` 来自配置。
struct UVPP_API NodeLoad {
  std::uint32_t current_connections = 0;
  std::uint32_t max_connections = 0;

  bool operator==(const NodeLoad& other) const noexcept {
    return current_connections == other.current_connections &&
           max_connections == other.max_connections;
  }
  bool operator!=(const NodeLoad& other) const noexcept { return !(*this == other); }

  /// 0 表示"没报容量"，不是"容量为零"；两者在调度端含义完全不同。
  bool HasCapacity() const noexcept { return max_connections != 0; }
  [[deprecated("use HasCapacity")]] bool has_capacity() const noexcept { return HasCapacity(); }
};

// 字段上限：全部参与 Redis 键值与时序存储，必须防住一条异常数据撑爆内存/索引。
// 取值来自"节点 id 是 uuid/主机名级别、region/zone 是云厂商标签级别"。
inline constexpr std::size_t kMaxNodeIdLength = 128;
inline constexpr std::size_t kMaxInstanceIdLength = 128;
inline constexpr std::size_t kMaxVersionLength = 64;
inline constexpr std::size_t kMaxRegionLength = 64;
inline constexpr std::size_t kMaxZoneLength = 64;
inline constexpr std::size_t kMaxIspLength = 64;

/// 调度权重默认值与上限（L4 EndpointList 加权选择）。
inline constexpr std::uint32_t kDefaultNodeWeight = 100;
inline constexpr std::uint32_t kMaxNodeWeight = 10000;

/// 一个节点在注册中心里的全部信息。
struct UVPP_API NodeInfo {
  std::string node_id;
  NodeRole roles = NodeRole::kNone;

  Endpoint public_endpoint;    ///< 客户端/跨集群可达地址
  Endpoint internal_endpoint;  ///< 集群内互调地址，可与 public 相同

  std::string region;
  std::string zone;
  std::string isp;          ///< 运营商分组标签（可空；L4 EndpointList 按 region/isp 分组）
  std::string version;
  std::string instance_id;  ///< 同一 node_id 的进程代次，用于区分重启前后

  NodeLoad load;
  /// 支持的接入传输位掩码（kTransportFlag*，默认 TLS/TCP）。
  std::uint32_t transport_mask = kTransportFlagTlsTcp;
  /// 调度权重（1..kMaxNodeWeight），EndpointList 的加权选择使用。
  std::uint32_t weight = kDefaultNodeWeight;
  /// 该节点所知的接入点列表版本（0 = 未上报；由控制面写入）。
  std::uint64_t list_version = 0;

  NodeStatus status = NodeStatus::kUnknown;
  std::uint64_t started_at_unix_ms = 0;
  std::uint64_t updated_at_unix_ms = 0;
};

// ---------------------------------------------------------------------------
// 角色与状态的文本形态
// ---------------------------------------------------------------------------

/// 单个角色的短名；`kNone` 返回空视图，未知位返回空视图。
UVPP_API std::string_view RoleName(NodeRole role) noexcept;

/// 位掩码 → `"signaling,index"`（顺序固定按位从低到高，便于比对与日志聚合）。
/// `kNone` 编码成空串。
UVPP_API std::string RolesToString(NodeRole roles);

/// 短名 → 位掩码。空串是合法的 `kNone`；出现未知短名返回 `UV_EINVAL`
/// （静默忽略会让"角色拼错"变成"节点永远查不到"，是最难查的一类故障）。
UVPP_API Result<NodeRole> ParseRoles(std::string_view text);

UVPP_API std::string_view StatusName(NodeStatus status) noexcept;

/// 未知名字返回 `NodeStatus::kUnknown` 并置 `ok=false`（解析场景需要区分
/// "真的是 unknown" 与"拼错了"，所以给一个只读出口而不是让调用方自己比）。
UVPP_API NodeStatus ParseStatus(std::string_view text, bool* ok = nullptr) noexcept;

/// 日志与测试断言用：直接输出短名（`signaling` / `ready`），不带位掩码数值。
inline std::ostream& operator<<(std::ostream& os, NodeRole role) {
  return os << RoleName(role);
}
inline std::ostream& operator<<(std::ostream& os, NodeStatus status) {
  return os << StatusName(status);
}

inline bool HasRole(NodeRole roles, NodeRole role) noexcept {
  return (static_cast<std::uint32_t>(roles) & static_cast<std::uint32_t>(role)) != 0;
}

inline NodeRole operator|(NodeRole a, NodeRole b) noexcept {
  return static_cast<NodeRole>(static_cast<std::uint32_t>(a) | static_cast<std::uint32_t>(b));
}
inline NodeRole& operator|=(NodeRole& a, NodeRole b) noexcept {
  a = a | b;
  return a;
}
inline NodeRole operator&(NodeRole a, NodeRole b) noexcept {
  return static_cast<NodeRole>(static_cast<std::uint32_t>(a) & static_cast<std::uint32_t>(b));
}

/// 逐项校验：非空且不超长、端点已解析、至少一个角色、时间非零。
/// 失败返回 `UV_EINVAL`（非法值）或 `UV_ENAMETOOLONG`（超长）。
/// 注意：**不校验端点可达性**——注册中心不做连通性判定，那是 S6 的建立连接与
/// STUN 探测的事。
UVPP_API Result<void> ValidateNodeInfo(const NodeInfo& info);

}  // namespace registry
}  // namespace uvpp

// uvpp - 接入点列表（EndpointList；PLAN-SIGNALING §14 L4）。
//
// SPDX-License-Identifier: MIT
//
// L4 把注册中心里的信令节点投影成客户端可消费的接入点列表：
//   * 按 region / isp 分组，组内按 node_id 稳定排序；
//   * 只收录 `EndpointListState::kReady` 节点，DRAINING / OFFLINE 不进新列表；
//   * 版本单调递增（仅内容变化时 +1），整个列表用 HMAC-SHA256 签名；
//   * 加权选择 `Select()` 按节点 weight 抽样，供接入调度使用；
//   * `EndpointListPublisher::Publish()` 在版本变化时生成 `wire::ConfigPush`
//     并通知观察者，实现"版本变化推送"。
//
// 键约定（PLAN-SIGNALING §14.4）：`sig:endpoints:{region}` 的 Hash 存列表
// 序列化体 + `list_version` + HMAC 签名；本头文件的 `EndpointListKeys` 给出键名。
//
// 线程模型：Publisher 与 Access 一致，在单个 loop 线程调用；本模块不引入锁。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/signaling/signaling_wire.h>
#include <uvpp/core/endpoint.h>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp {
namespace signaling {

/// `sig:endpoints:{region}` 键名（PLAN-SIGNALING §14.4）。
struct UVPP_API EndpointListKeys {
  std::string prefix = "sig";
  std::string Endpoints(std::string_view region) const;
};

/// 接入点列表只收录 kReady；DRAINING 在重建列表时摘除，OFFLINE 同理。
enum class EndpointListState : std::uint8_t {
  kReady = 0,
  kDraining = 1,
  kOffline = 2,
};

/// 节点输入（由应用层从 registry::NodeInfo 投影；本模块不依赖 registry）。
struct UVPP_API EndpointListEntry {
  std::string node_id;
  std::string region;
  std::string isp;   ///< 可空；空串成为一个独立分组
  std::string zone;  ///< 可空
  std::string host;  ///< 裸地址（IPv4 或 IPv6，不带方括号）
  std::uint32_t port = 0;
  /// kTransportFlag* 位掩码（默认 TLS/TCP）；0 视作未配置。
  std::uint32_t transport_mask = kTransportFlagTlsTcp;
  std::uint32_t weight = 100;
  std::uint64_t list_version = 0;
  EndpointListState state = EndpointListState::kReady;
};

/// 列表中的一条稳定记录（不可变快照的一部分）。
struct UVPP_API EndpointListRecord {
  std::string node_id;
  std::string region;
  std::string isp;
  std::string zone;
  std::string host;
  std::uint32_t port = 0;
  std::uint32_t transport_mask = kTransportFlagTlsTcp;
  std::uint32_t weight = 100;
  std::uint64_t list_version = 0;

  bool operator==(const EndpointListRecord& other) const noexcept;
  bool operator!=(const EndpointListRecord& other) const noexcept {
    return !(*this == other);
  }
};

/// 一个 region/isp 分组；组内记录按 node_id 升序。
struct UVPP_API EndpointListGroup {
  std::string region;
  std::string isp;
  std::vector<EndpointListRecord> endpoints;
};

/// 已签名、版本化的接入点列表快照。
struct UVPP_API EndpointList {
  std::uint64_t version = 0;
  /// HMAC-SHA256(canonical bytes) 的小写 hex；64 字符。
  std::string signature;
  /// 按 region、isp 升序排列。
  std::vector<EndpointListGroup> groups;

  bool empty() const noexcept;
  /// 所有记录（保持 groups 的规范顺序：region, isp, node_id）。
  std::vector<EndpointListRecord> Records() const;
  const EndpointListGroup* FindGroup(std::string_view region,
                                     std::string_view isp) const;

  /// 某分组的 wire::Endpoint 展开（每个支持的传输输出一条，endpoint_id 唯一）。
  /// `required_transport_mask` 非 0 时只保留与之有交集的节点，并只输出交集传输。
  std::vector<wire::Endpoint> Endpoints(std::string_view region,
                                        std::string_view isp,
                                        std::uint32_t required_transport_mask = 0) const;
  /// 全列表展开（ConfigPush / RegisterResponse 使用）。
  std::vector<wire::Endpoint> AllEndpoints(std::uint32_t required_transport_mask = 0) const;

  /// 按 weight 加权选择一个节点。`random` 任意 64 位数，算法对其取模；测试可传
  /// 递增序列验证分布。分组为空或没有可用传输时返回 nullopt。
  std::optional<EndpointListRecord> Select(
      std::string_view region, std::string_view isp, std::uint64_t random,
      std::uint32_t required_transport_mask = 0) const;
};

/// 计算 HMAC-SHA256 签名（hex）。空 key 返回 UV_EINVAL。
UVPP_API Result<std::string> SignEndpointList(const EndpointList& list,
                                               std::string_view hmac_key);

/// 常量时间校验签名；空 key 或签名长度不对直接 false。
UVPP_API bool VerifyEndpointListSignature(const EndpointList& list,
                                          std::string_view hmac_key);

struct UVPP_API EndpointListPublisherOptions {
  /// ConfigPush 下发的心跳参数（秒）。
  std::uint32_t heartbeat_interval_sec = 15;
  /// ConfigPush 下发的租户配置（原样透传）。
  std::map<std::string, std::string> tenant_config;
};

/// 一次 Publish 的结果：内容未变时 version/changed/config_push 都保持原样。
struct UVPP_API EndpointListUpdate {
  std::shared_ptr<const EndpointList> list;
  bool changed = false;
  /// 仅当 changed=true 时存在，版本号等于 list->version。
  std::optional<wire::ConfigPush> config_push;
};

/// 版本化接入点列表发布器：维护当前快照，内容变化时递增版本、重签并生成
/// ConfigPush；相同内容重复 Publish 不会递增版本、也不会触发推送。
class UVPP_API EndpointListPublisher {
 public:
  using ChangeCallback =
      std::function<void(const EndpointList&, const wire::ConfigPush&)>;

  static Result<std::shared_ptr<EndpointListPublisher>> Create(
      std::string_view hmac_key, EndpointListPublisherOptions options = {});

  /// 发布一份节点快照。DRAINING/OFFLINE 被自动摘除；校验失败返回错误且
  /// 不改变当前快照与版本。
  Result<EndpointListUpdate> Publish(std::vector<EndpointListEntry> entries);

  /// 版本变化时同步回调（在 Publish 的调用线程）。空回调返回 UV_EINVAL。
  Result<void> OnChange(ChangeCallback callback);

  std::shared_ptr<const EndpointList> current() const noexcept { return current_; }
  const EndpointListPublisherOptions& options() const noexcept { return options_; }

  /// 为版本落后的客户端生成 ConfigPush；`known_version == 当前版本` 返回 nullopt。
  std::optional<wire::ConfigPush> ConfigPushFor(std::uint64_t known_version) const;

 private:
  EndpointListPublisher(std::string hmac_key, EndpointListPublisherOptions options,
                        std::shared_ptr<const EndpointList> initial);

  std::string hmac_key_;
  EndpointListPublisherOptions options_;
  std::shared_ptr<const EndpointList> current_;
  std::vector<ChangeCallback> callbacks_;
};

}  // namespace signaling
}  // namespace uvpp

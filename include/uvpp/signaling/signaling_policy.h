// uvpp - signaling::PolicyService（业务策略：放行、配额、紧急阻断、兜底中继）。
//
// 设计取舍见 docs/DESIGN.md §17.41。这里的核心判断是：
//
//   1. **策略必须结构化**。`kPolicy` 在协议里是"不透明字节"，但"不透明"最终一定会
//      退化成各端各写一套解析：客户端要照着它少连谁、最多多重连、打不通去哪。库里给
//      一个最小结构（`PolicyDocument`），业务要加自己的字段就加 tag——未知 tag 在
//      `tlv::` 里原样保留，所以加字段不会打断老客户端。
//   2. **存储是接口**。ACL、配额、紧急阻断是**集群级事实**（Redis / MySQL），不是某个
//      节点的内存。`PolicyStore` 只给契约，`MemoryPolicyStore` 是单机实现。
//   3. **阻断是双边的**。服务端拒绝协商（`NegotiationService` 查 `IsBlocked`）之外，还要
//      把名单下发给客户端（`Push`），否则客户端会一直重试一个注定被拒的对端。

#ifndef UVPP_SIGNALING_POLICY_H_
#define UVPP_SIGNALING_POLICY_H_

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <uvpp/signaling/signaling.h>
#include <uvpp/signaling/signaling_router.h>

namespace uvpp {

namespace signaling {

/// `policy` 消息的体（`kPolicy` 那条语义）。字段全部可选：缺省 = 库默认。
///
/// 它同时是 `Server::Migrate()` 写的那条 `policy{reconnect_to}` 的超集——迁移只要
/// `reconnect_to` 一个字段，其余字段缺省即可，所以两种用法共用一套编解码。
struct UVPP_API PolicyDocument {
  /// 是否允许发起 P2P。`false` = 只走中继/回源（企业网、计费敏感节点）。
  bool allow_p2p = true;
  /// 每分钟最多发起几次协商。`0` = 用 `NegotiationOptions::max_per_minute`。
  std::uint32_t max_p2p_per_minute = 0;
  /// 业务自定义标志位（库不解释，原样带回）。
  std::uint32_t flags = 0;
  /// 兜底中继列表，按顺序试。空 = 没有中继。
  std::vector<Endpoint> relay;
  /// 客户端也该知道的阻断名单（自己被封时服务端会单独下发，这里是"别去连这些人"）。
  std::vector<ClientId> blocked;
  /// 迁移建议的重连地址（`bye{kMigrate}` 之前那条 `policy` 用它）。
  std::string reconnect_to;
};

/// 解析 / 打包 `policy` 的体。`UV_EPROTO` = 体不是合法 TLV。
UVPP_API Result<PolicyDocument> ParsePolicy(std::string_view body);
UVPP_API Result<std::string> PackPolicy(const PolicyDocument& policy);

/// ACL / 配额 / 紧急阻断的存储契约。
///
/// 全部返回 `Task<Result<T>>`：生产实现是 Redis / MySQL，接口不能假设"马上就有答案"。
class UVPP_API PolicyStore {
 public:
  virtual ~PolicyStore() = default;
  /// 没有记录 = 默认策略（不是错误）。
  virtual Task<Result<PolicyDocument>> Get(const ClientId& client) = 0;
  /// 注意参数是 `const PolicyDocument&` 而不是值：**别把非平凡对象按值穿过协程
  /// 边界**。GCC 11 会把"按值参数"和调用点的临时对象折叠成同一块存储，而协程帧
  /// 是另一块存储，两边的 `std::string`（SSO 小字符串）指针会指向已经销毁的那一边，
  /// 症状是析构时报 `free(): invalid pointer`——隔三层才看得出来。实现需要跨挂起
  /// 持有副本时，自己拷一份（`MemoryPolicyStore` 干脆只存协议字节）。
  virtual Task<Result<void>> Set(const ClientId& client, const PolicyDocument& policy) = 0;
  /// 阻断到 `until_unix`（`0` = 永久）。返回 `true` = 状态从"未封"变成"已封"。
  virtual Task<Result<bool>> Block(const ClientId& client, std::int64_t until_unix) = 0;
  virtual Task<Result<bool>> Unblock(const ClientId& client) = 0;
  virtual Task<Result<bool>> IsBlocked(const ClientId& client, std::int64_t now_unix) = 0;
};

/// 内存实现：单机与测试用，不是线程安全的（一个 loop 一个实例）。
class UVPP_API MemoryPolicyStore final : public PolicyStore {
 public:
  Task<Result<PolicyDocument>> Get(const ClientId& client) override;
  Task<Result<void>> Set(const ClientId& client, const PolicyDocument& policy) override;
  Task<Result<bool>> Block(const ClientId& client, std::int64_t until_unix) override;
  Task<Result<bool>> Unblock(const ClientId& client) override;
  Task<Result<bool>> IsBlocked(const ClientId& client, std::int64_t now_unix) override;

  std::size_t size() const noexcept { return documents_.size(); }
  std::size_t blocked_count() const noexcept { return blocked_.size(); }

 private:
  /// 存的是**协议字节**（`PackPolicy` 的结果），不是 `PolicyDocument`。
  ///
  /// 两个理由：① 结构体里有 `std::string`/`std::vector`，而这里的入口是协程——
  /// 参数对象住在协程帧里，把它的短字符串（SSO）搬进容器等于把一个"指向帧内的
  /// 指针"带出去，帧一销毁就是悬垂（本仓库在这上面踩过一次，症状是析构时报
  /// "free on address which was not malloc-ed"，根因隔了三层才看出来）；
  /// ② 协议字节是这条数据的**唯一真相**：未知 tag 原样保留，`Get()` 解析回来时
  /// 不会因为结构体字段的增减而丢字段。
  std::map<ClientId, std::string> documents_;
  /// client -> 到期时间（UNIX 秒；`0` = 永久）。过期即视为解封，不需要定时清理。
  std::map<ClientId, std::int64_t> blocked_;
};

struct UVPP_API PolicyOptions {
  /// 推给客户端的策略里是否带上"我自己被封了"这一条。默认带：客户端早知道，
  /// 就少一次注定被拒的协商。
  bool tell_client_it_is_blocked = true;
};

struct UVPP_API PolicyStats {
  std::uint64_t served = 0;    ///< 应答过多少次 `policy` 请求
  std::uint64_t pushed = 0;    ///< 主动推过多少条
  std::uint64_t dropped = 0;   ///< 推失败（不在线）
  std::uint64_t blocks = 0;    ///< 阻断过多少次
  std::uint64_t unblocks = 0;
};

/// `policy` 这条业务线：客户端可以拉（`kPolicy` 请求），服务端可以推（`Push`）。
///
/// 它**不**管强制：真正的拒绝发生在 `NegotiationService`（它查同一个 `PolicyStore`）。
/// 一条业务线管"告诉"，另一条管"执行"——否则策略一变就要重启协商服务。
class UVPP_API PolicyService final : public Service,
                                    public std::enable_shared_from_this<PolicyService> {
 public:
  static Result<std::shared_ptr<PolicyService>> Create(std::shared_ptr<PolicyStore> store,
                                                       PolicyOptions options = {});

  /// 推送要走 `Server::Deliver`。**持有 weak_ptr**（同上层的环问题）。
  void AttachServer(std::shared_ptr<Server> server);

  /// 推送改走 `Router`（3.35）：被推的人可能在另一个节点上，`Server::Deliver`
  /// 只会把他当"本节点离线"塞进离线队列，那条队列对他永远送不出去。
  /// **持有 weak_ptr**；空 = 退回本节点直投。
  void AttachRouter(std::shared_ptr<Router> router);

  Task<Result<ServiceReply>> Handle(std::shared_ptr<Session> session,
                                    const Envelope& request) override;

  /// 把 `client` 的策略推给它（不在线不报错，计入 `stats().dropped`）。
  Task<Result<Server::Delivery>> Push(const ClientId& client);

  /// 紧急阻断：写存储 + 把"你被封了"推给他本人。返回 `true` = 之前没封。
  ///
  /// **不关连接**：阻断的语义是"这个人的 P2P 行为被停"，不是"这个人下线"。把信令也
  /// 掐掉，他就连心跳、订阅、策略更新都收不到，恢复时只能靠重启客户端。
  Task<Result<bool>> Block(const ClientId& client, std::int64_t until_unix = 0);

  Task<Result<bool>> Unblock(const ClientId& client);

  const PolicyOptions& options() const noexcept { return options_; }
  PolicyStats stats() const { return stats_; }
  PolicyStore* store() const noexcept { return store_.get(); }

  ~PolicyService() override;

 private:
  PolicyService(std::shared_ptr<PolicyStore> store, PolicyOptions options);

  /// 拼一条 `policy` 消息（`kPolicy` 在协议里是**不透明字节**，所以它就是 `Unknown`）。
  /// 客户端用 `ParsePolicy(body)` 解；服务端之间的 `Migrate()` 也写同一种体。
  static Result<Message> MakePolicyMessage(const PolicyDocument& policy);

  std::shared_ptr<PolicyStore> store_;
  PolicyOptions options_;
  std::weak_ptr<Server> server_;
  std::weak_ptr<Router> router_;
  PolicyStats stats_;
};

}  // namespace signaling
}  // namespace uvpp

#endif  // UVPP_SIGNALING_POLICY_H_

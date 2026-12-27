// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file query.h
/// @brief 资源索引服务查询链路（T4）：`ResourceNodeList` 请求/响应、分页游标、节点选择、ticket。
///
/// 任务书 §7 规定了线上格式，本文件把「格式」与「判定」分成两半：
///
/// * `Encode*` / `Decode*` 只做 TLV 往返，不做业务判定——这样老解码器遇到新字段能跳过；
/// * `PlanPage` / `SelectBlockNodes` / `IssueTicket` / `VerifyTicket` 是纯函数式判定，
///   不碰网络、不碰时钟（时间一律由调用方传入 `now_unix`），因此可以在没有 loop 的单测里
///   把「分页不重不漏」「争议块不调度」「ticket 越权被拒」这些语义钉死。
///
/// 三条写死的规则（对应任务书 §7.3/§7.5 与 `PLAN-PCDN` §7.4）：
///
/// 1. **只有 `confirmed` 且存在 `ready` 副本的 block 可调度**；`degraded` 可以返回但排在后面
///    并降权；`disputed` / `pending_verification` / `disabled` / `deleted` 一律不进正常调度
///    （`BlockSelection::schedulable == false`），由调用方决定是回 404 还是触发部署。
/// 2. **游标是 `block_id` 单调游标，不是偏移量**。偏移游标在「查询期间有块插入/删除」时必然
///    重复或遗漏；`block_id` 在文件内唯一且有序，按 `block_id > cursor` 取下一页天然稳定。
/// 3. **ticket 里不放 `file_id`**，只放 `file_id_sha256`；签名由 `TicketSignerPort` 注入，
///    本模块不内置密钥，也不依赖 `signaling::HmacTicketSigner` 的具体格式。

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <uvpp/pcdn/resource/file_id.h>
#include <uvpp/pcdn/resource/redis_index.h>

namespace uvpp {
namespace pcdn {
namespace resource {

// ---------------------------------------------------------------------------
// §7.1 BlockIdList：u32 count + u32 block_id[count]（全部大端）
// ---------------------------------------------------------------------------

/// 打包成 `u32 count || u32 ids[]`（大端）。`count` 超过 `kMaxPageBlocks` 返回 `UV_EMSGSIZE`：
/// 客户端一次要几千个块，等同于一次全量查询，必须分页。
UVPP_API Result<std::vector<std::uint8_t>> PackBlockIds(std::span<const std::uint32_t> block_ids);

/// 解包。长度与 `count` 不一致（多出的字节、少给的条目）都返回 `UV_EPROTO`。
UVPP_API Result<std::vector<std::uint32_t>> UnpackBlockIds(std::span<const std::uint8_t> packed);

/// 分页游标里 block_id 的排序依据：升序、去重（重复请求同一个块不该占两页）。
UVPP_API void NormalizeBlockIds(std::vector<std::uint32_t>* block_ids);

// ---------------------------------------------------------------------------
// §7.4 NodeList
// ---------------------------------------------------------------------------

/// 一个候选资源节点。`endpoint` 按任务书是 `bytes`（紧凑地址或字符串），本层**不解释**它：
/// 解释规则属于传输层（`transport::Endpoint`），pcdn::resource 不该知道 QUIC/KCP 的地址形态。
struct UVPP_API NodeEntry {
  std::string node_id;                    ///< `0x0301` bytes
  std::string endpoint;                   ///< `0x0302` bytes
  std::uint32_t weight = 0;               ///< `0x0303`
  std::uint32_t load = 0;                 ///< `0x0304`
  std::uint32_t priority = 0;             ///< `0x0305`
  std::uint64_t capability_flags = 0;     ///< `0x0306`
  std::uint8_t endpoint_type = 0;         ///< `0x0307`
  std::uint32_t rtt_us = 0;               ///< `0x0308`
  std::string zone_ref;                   ///< `0x0309` bytes
};

UVPP_API Result<std::vector<std::uint8_t>> EncodeNodeEntry(const NodeEntry& entry);
UVPP_API Result<NodeEntry> DecodeNodeEntry(std::span<const std::uint8_t> body);

// ---------------------------------------------------------------------------
// §7.3 BlockLocation
// ---------------------------------------------------------------------------

struct UVPP_API BlockLocation {
  std::uint32_t block_id = 0;                  ///< `0x0201`
  Digest block_sha256{};                         ///< `0x0202`
  std::vector<NodeEntry> nodes;                 ///< `0x0203` 重复
  std::string block_ticket_ref;                 ///< `0x0204` bytes
  BlockStatus status = BlockStatus::kPendingVerification;  ///< `0x0205`
  std::optional<std::uint64_t> block_length;    ///< `0x0206`，仅调试回显
};

UVPP_API Result<std::vector<std::uint8_t>> EncodeBlockLocation(const BlockLocation& location);
UVPP_API Result<BlockLocation> DecodeBlockLocation(std::span<const std::uint8_t> body);

// ---------------------------------------------------------------------------
// §7.1 / §7.2 请求与响应
// ---------------------------------------------------------------------------

/// 每页 block 数上限（§7.1 的 `MaxBlocks` 最大值）。
inline constexpr std::uint32_t kMaxPageBlocks = 1024;
/// `MaxBlocks` 缺省值（§7.1）。
inline constexpr std::uint32_t kDefaultPageBlocks = 256;

struct UVPP_API NodeListRequest {
  std::string file_id;                        ///< `0x0001`，原始 file_id；索引服务自己算 digest
  std::string client_id;                      ///< `0x0002` bytes
  std::uint64_t client_capabilities = 0;      ///< `0x0003`
  std::string network_hint;                   ///< `0x0004` bytes，解释权归调度层
  std::vector<std::uint32_t> block_ids;       ///< `0x0005` 打包数组；空 = 按游标翻页
  std::optional<Digest> known_manifest_hash;  ///< `0x0006`，v1 可空
  std::string auth_context;                   ///< `0x0007` bytes
  std::optional<std::uint64_t> requested_at;  ///< `0x0008` Unix 秒
  std::string cursor;                         ///< `0x0009` bytes，上一页响应给的
  std::uint32_t max_blocks = kDefaultPageBlocks;  ///< `0x000A`
};

struct UVPP_API NodeListResponse {
  Digest file_id_sha256{};                       ///< `0x0001`
  std::uint64_t total_size = 0;               ///< `0x0002`
  std::uint64_t block_size = 0;               ///< `0x0003`
  std::uint64_t piece_size = 0;               ///< `0x0004`
  std::uint64_t block_count = 0;              ///< `0x0005`
  std::vector<BlockLocation> blocks;          ///< `0x0006` 重复
  std::string ticket;                         ///< `0x0007` bytes
  std::uint64_t ticket_expire_at = 0;          ///< `0x0008`
  std::string schedule_hint;                  ///< `0x0009` bytes
  std::string manifest_ref;                   ///< `0x000A` bytes
  std::optional<Digest> content_root_hash;    ///< `0x000B`
  std::string error_message;                  ///< `0x000C`
  std::string next_cursor;                    ///< `0x000D`
  std::optional<std::uint8_t> has_more;       ///< `0x000E` 0/1
};

UVPP_API Result<std::vector<std::uint8_t>> EncodeNodeListRequest(const NodeListRequest& request);
UVPP_API Result<NodeListRequest> DecodeNodeListRequest(std::span<const std::uint8_t> payload);
UVPP_API Result<std::vector<std::uint8_t>> EncodeNodeListResponse(const NodeListResponse& response);
UVPP_API Result<NodeListResponse> DecodeNodeListResponse(std::span<const std::uint8_t> payload);

// ---------------------------------------------------------------------------
// 分页
// ---------------------------------------------------------------------------

/// 游标 = `u32 last_block_id`（大端，4 字节）。空串表示第一页。
UVPP_API Result<std::string> EncodeCursor(std::uint32_t last_block_id);

/// 解游标。空串或长度不为 4 都返回 `UV_EPROTO`——游标是索引服务自己发的，
/// 客户端拼错不该被当成"从头开始"。
UVPP_API Result<std::uint32_t> DecodeCursor(std::string_view cursor);

/// 一页的结果。
struct UVPP_API PageResult {
  std::vector<std::uint32_t> block_ids;  ///< 本页的 block_id（升序）
  std::string next_cursor;               ///< 空 = 没有下一页
  bool has_more = false;
};

/// 按游标切页。`all_block_ids` 内部会先排序去重，因此调用方给"已有块的集合"即可，
/// 不必自己维护顺序。三条性质（单测钉住）：不重复、不遗漏、`has_more` 与
/// `next_cursor` 一致（`has_more` 为真时游标必非空）。
UVPP_API Result<PageResult> PlanPage(std::vector<std::uint32_t> all_block_ids,
                                     std::string_view cursor,
                                     std::uint32_t max_blocks = kDefaultPageBlocks);

// ---------------------------------------------------------------------------
// 节点选择
// ---------------------------------------------------------------------------

struct UVPP_API SelectionOptions {
  /// 每个 block 回给客户端的候选节点数上限。多给不增加成功率（客户端只会拿前几个试），
  /// 但会把响应撑大：一份 1024 块的页 × 6 节点就是 6144 条 NodeList。
  std::uint32_t max_nodes_per_block = 6;
  /// 是否允许 `degraded` block 参与调度（返回但排后）。
  bool allow_degraded = true;
};

/// 一条 RTT 实测样本（客户端或调度器最近测到的）。索引侧的 `BlockEntry` 里**没有** RTT：
/// 它随时间变化，写进索引等于把过期数据当权威。
struct UVPP_API RttHint {
  std::string_view node_id;
  std::uint32_t rtt_us = 0;
};

/// 没有 RTT 样本时用的哨兵值（`UINT32_MAX`）。**没有样本的节点排在有样本的后面**：
/// 把"没测过"当成"最快"会让每次新节点上线都抢流量，然后用真实故障证明它不快。
inline constexpr std::uint32_t kUnknownRtt = 0xFFFFFFFFu;

/// 一个 block 的调度视图。
struct UVPP_API BlockSelection {
  BlockStatus status = BlockStatus::kPendingVerification;
  /// 是否可交给客户端去下载。`false` 时 `nodes` 为空。
  bool schedulable = false;
  std::vector<NodeEntry> nodes;
};

/// 由 Redis 索引里的 `BlockEntry` 算出「能不能调度 + 给哪几个节点」。
///
/// `rtts` 是可选的实测样本（节点侧测量结果），按 `node_id` 查；没给样本的节点用
/// `kUnknownRtt` 参与排序，因此不会被误当成最优。
///
/// 排序是**全整数比较**（无浮点，跨平台一致）：
/// `priority` 降序 → `rtt_us` 升序 → `load` 升序 → `weight` 降序 → `node_id` 升序。
/// 最后的 `node_id` 是稳定终判：同分节点的顺序在两次查询之间必须一致，否则客户端
/// 的"上次连的是哪个"这类经验缓存会失效。
///
/// 只有 `ReplicaState::kReady` 的副本会进候选：`deploying`/`checking` 的副本还没写完，
/// `bad`/`disabled`/`deleting` 的不该被推荐。
UVPP_API BlockSelection SelectBlockNodes(const BlockEntry& entry, SelectionOptions options = {},
                                        std::span<const RttHint> rtts = {});

// ---------------------------------------------------------------------------
// 未命中处置（T4「Redis 未命中时查询 PostgreSQL 或触发部署」）
// ---------------------------------------------------------------------------

enum class MissAction : std::uint8_t {
  kServeFromIndex = 0,      ///< 索引命中，正常返回
  kRebuildFromCatalog = 1,  ///< 权威目录有这个块：索引丢了，重建它（不是重新部署）
  kTriggerDeploy = 2,       ///< 目录里也没有，但资源已确认：触发部署任务
  kNotFound = 3,            ///< 资源本身不存在/未确认：明确 404，不能触发部署去拉不存在的东西
};

struct UVPP_API MissContext {
  bool index_hit = false;
  bool catalog_has_block = false;
  bool resource_confirmed = false;
};

/// 判定顺序必须是「索引 → 目录 → 部署 → 404」：反了会出现"索引抖动一下就给全网派一遍部署任务"。
UVPP_API MissAction DecideMiss(const MissContext& context);

// ---------------------------------------------------------------------------
// ticket（§7.5）
// ---------------------------------------------------------------------------

/// 权限位。
inline constexpr std::uint64_t kPermReadBlock = 1ull << 0;
inline constexpr std::uint64_t kPermReadPiece = 1ull << 1;

/// 票据声明。**不含 `file_id`**（§7.5 末条）：节点只需要 `file_id_sha256`。
struct UVPP_API TicketGrant {
  Digest file_id_sha256{};        ///< 必填，不能全 0
  /// 连续区间 `[block_first, block_first + block_count)`；`block_count == 0` 且
  /// `block_ids` 为空表示「全部 block」。
  std::uint32_t block_first = 0;
  std::uint32_t block_count = 0;
  /// 显式白名单（与连续区间互斥）。用于「只补缺失的几十个块」这种请求。
  std::vector<std::uint32_t> block_ids;
  std::string client_id;       ///< 空 = 不绑定客户端
  std::vector<std::string> node_ids;  ///< 空 = 不限定节点
  std::uint64_t perms = kPermReadBlock | kPermReadPiece;
  std::int64_t issued_at = 0;
  std::int64_t expires_at = 0; ///< 必须 > issued_at
  std::string nonce;           ///< 防重放的最小手段；一次性台账可选
  std::string issuer;          ///< 签发者标识（多服务部署时用于选密钥）
};

/// 签名端口。适配 `signaling::TicketSigner` 只需要两行 lambda：
/// `Sign(claims) -> Sign(TicketClaims{...})`，`Verify` 反过来。
///
/// 为什么不让本模块直接调 `HmacTicketSigner`：签名算法是可替换的（v1 HMAC，
/// 多服务部署可能换非对称），而 PCDN 的声明结构也不是 `signaling::TicketClaims`。
/// 用端口隔离，测试可以注入一个"错一位就失败"的假签名器。
class UVPP_API TicketSignerPort {
 public:
  virtual ~TicketSignerPort() = default;
  /// 对 `payload`（票据 TLV 体的原始字节）签名，返回可打印签名文本。
  virtual Result<std::string> Sign(std::string_view payload) = 0;
  /// 验签。签名不符返回 `false`（不是错误码：这是正常的拒绝路径）。
  virtual Result<bool> Verify(std::string_view payload, std::string_view signature) = 0;
};

struct UVPP_API IssuedTicket {
  std::string ticket;          ///< 可直接放进 `NodeListResponse::ticket`
  std::int64_t expires_at = 0; ///< 与 `TicketGrant::expires_at` 一致，回显给客户端
};

/// 编码 + 签名。`expires_at <= issued_at` 返回 `UV_EINVAL`（写错时间等于发永久票据）。
UVPP_API Result<IssuedTicket> IssueTicket(const TicketGrant& grant, TicketSignerPort& signer,
                                          std::int64_t now_unix);

/// 校验要求。字段为空/0 表示该项不校验。
struct UVPP_API TicketCheck {
  Digest file_id_sha256{};        ///< 非全 0 时比对资源
  std::uint32_t block_id = 0;  ///< 与 `check_block` 一起用
  bool check_block = false;    ///< 为真时校验 `block_id` 在票据范围内
  std::string client_id;       ///< 非空时比对客户端
  std::string node_id;         ///< 非空时比对节点白名单
  std::uint64_t required_perms = 0;  ///< 要求的权限位（全包含）
};

/// 验签 + 过期 + 资源 + 范围 + 客户端 + 节点 + 权限。任何一项不符返回 `UV_EACCES`；
/// 结构坏（TLV 截断、签名字段缺失）返回 `UV_EPROTO`。两者必须区分：前者是"拒绝这次请求"，
/// 后者是"这个实现/这张票据对不上"，排障方向完全不同。
UVPP_API Result<TicketGrant> VerifyTicket(std::string_view ticket, TicketSignerPort& signer,
                                          std::int64_t now_unix, const TicketCheck& check);

/// 只解析 ticket 容器（不验签、不查过期、不校验权限）。**禁止用于授权判断**，
/// 仅供拒绝后的原因分类（过期 / 权限不符 / 结构坏）与排障日志使用。
/// 结构坏（TLV 截断、缺少 payload）返回 `UV_EPROTO`。
UVPP_API Result<TicketGrant> DecodeTicket(std::string_view ticket);

/// 票据体内某个 block 是否被授予（供节点侧按需做二次判断）。
UVPP_API bool TicketCovers(const TicketGrant& grant, std::uint32_t block_id);

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp

// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file redis_index.h
/// @brief Redis 热索引（任务书 §4、T2，rev60）：可见 ASCII key + TLV value + pipeline + TTL + 损坏忽略。
///
/// 这一层的职责边界必须先讲清楚，否则后面一定有人往里塞错误的东西：
///
/// * Redis 是**热缓存和调度索引**，不是权威存储。任何一条读不出来都只是"未命中"，
///   真相在 `ResourceCatalog`（PostgreSQL）。所以这里的错误分两类，绝不能混：
///   - **数据坏了**（版本不符、TLV 截断、key/value 不一致）→ 当 `miss`，计数器 +1，调用方回源 PG。
///   - **Redis 不可用**（连接失败、超时、`LOADING`）→ 返回错误，**不能**退化成 miss：
///     否则一次 Redis 抖动会被上层读成"所有 block 都不存在"，进而触发全量重新部署。
/// * key 一律可见 ASCII（§4.1/§4.2 rev60）：`file_index:v1:` + 64 位小写
///   `file_id_sha256_hex` + `.` + `block_id` 十进制；`file_meta:v1:` + 64 位小写 hex。
///   摘要只在拼 key 时转 hex，TLV value 里仍是 32 字节原始值。
///   `file_id`、URL、query、fragment 一律不得出现（§4.6 有专门的扫描用例）。
///   `KEYS *` 已可读；`ParseBlockKey()` 仍把输入当不可信数据做严格正则校验。
/// * **不加 hash tag**（§4.1）：同一文件的 block 允许散到不同 slot，避免热门文件打成单 slot 热点。
///   代价是批量查询必须按 slot 分组、不能用跨 slot 事务——这个约束在
///   `GetBlocks()` 里由"每条 pipeline 只含一个 slot"来兑现。
///
/// 槽位算法有一个容易写错的点：Redis 的 slot 计算**不是**直接对整串 CRC16，
/// 而是先按 `{...}` hash tag 规则取子串。本模块的 key 只含 `[0-9a-f]`、`.`、`:`，
/// 实际不会出现花括号；但 `ClusterSlot()` 仍逐字节复刻服务端规则，供外部传入任意
/// key 时使用（含 `{}` 的自定义 key 也能算对）。
///
/// @code
/// uvpp::pcdn::resource::BlockEntry entry;
/// entry.file_id_sha256 = digest;  entry.block_id = 7;  entry.total_size = 200u << 20;
/// entry.block_sha256 = block_sha; entry.status = BlockStatus::kConfirmed;
/// entry.replicas.push_back(replica);  entry.replica_count = 1;
/// co_await index.PutBlock(entry);                       // SET <key> <tlv> PX <ttl>
/// auto got = co_await index.GetBlock(digest, 7);        // nullopt = miss 或损坏已忽略
/// @endcode

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <uv.h>

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/pcdn/resource/file_id.h>
#include <uvpp/pcdn/resource/layout.h>

namespace uvpp {
namespace pcdn {
namespace resource {

// ---------------------------------------------------------------------------
// 键空间（§4.1、§4.2）
// ---------------------------------------------------------------------------

/// `file_index:v1:` —— 后面紧跟 64 位小写十六进制摘要、一个点号、`block_id` 无前导零十进制 ASCII。
inline constexpr std::string_view kBlockKeyPrefix = "file_index:v1:";
/// `file_meta:v1:` —— 后面紧跟 64 位小写十六进制摘要。
inline constexpr std::string_view kFileMetaKeyPrefix = "file_meta:v1:";
/// key 里摘要的十六进制文本长度（32 字节 → 64 个 `[0-9a-f]`）。
inline constexpr std::size_t kKeyHexDigestSize = kDigestBytes * 2;
/// 当前索引格式版本（`0x0001` 字段）。写侧只写这个值，读侧不等于它的条目一律当损坏。
inline constexpr std::uint16_t kIndexFormatVersion = 1;

/// 构造 block key：`file_index:v1:<64 位小写 hex>.<block_id>`（rev60 §4.1）。
///
/// 摘要只在拼 key 的这一处转 hex；TLV value 里仍是 32 字节原始值。
/// `block_id` 用无前导零十进制 ASCII，补零会破坏扫描与解析的一致性。
UVPP_API std::string BlockKey(const Digest& file_id_sha256, std::uint32_t block_id);
/// 构造 file meta key：`file_meta:v1:<64 位小写 hex>`（rev60 §4.2）。
UVPP_API std::string FileMetaKey(const Digest& file_id_sha256);

struct UVPP_API BlockKeyParts {
  Digest file_id_sha256{};
  std::uint32_t block_id = 0;
};

/// 反解 block key（运维工具、离线扫描、损坏排查用）。
///
/// 严格解析（不信任输入）：前缀 `file_index:v1:`、恰好 64 位小写 hex（大写拒绝）、
/// 唯一一个点号、纯十进制且无前导零、无尾随垃圾、值不超 uint32。
/// 任何一条不满足返回 `UV_EINVAL`——这个函数用于运维工具与 SCAN 结果，不能容忍模糊。
UVPP_API Result<BlockKeyParts> ParseBlockKey(std::string_view key);
/// 反解 file meta key：前缀 `file_meta:v1:` + 恰好 64 位小写 hex，多一个字符都拒绝。
UVPP_API Result<Digest> ParseFileMetaKey(std::string_view key);

/// KeyBuilder（任务书 §16.2）：可见 ASCII key 的统一构造入口，转发上面的自由函数。
/// 摘要只在构造 key 时转一次 hex；TLV value 里仍是 32 字节原始值。
struct UVPP_API KeyBuilder {
  static std::string BlockKey(const Digest& file_id_sha256, std::uint32_t block_id) {
    return ::uvpp::pcdn::resource::BlockKey(file_id_sha256, block_id);
  }
  static std::string FileMetaKey(const Digest& file_id_sha256) {
    return ::uvpp::pcdn::resource::FileMetaKey(file_id_sha256);
  }
};

/// 32 字节 → 64 位小写十六进制。Redis key 的唯一 hex 转换点；日志与工具复用同一个格式。
UVPP_API std::string FormatDigestHex(const Digest& digest);

/// Redis Cluster 槽位数，固定值（不由本库配置）。
inline constexpr std::uint16_t kRedisSlotCount = 16384;

/// 按 Redis 规则计算 key 的集群槽位。
///
/// 规则（逐字节复刻服务端）：找到第一个 `{`，若其后存在 `}` 且两者之间非空，
/// 只对花括号内的字节做 CRC16-XMODEM 再对 16384 取模；否则对整串计算。
/// key 是可见 ASCII（`[0-9a-f]`、`.`、`:`），不含 `{}`，因此不会被误当 hash tag。
UVPP_API std::uint16_t ClusterSlot(std::string_view key);
/// CRC16-XMODEM（多项式 0x1021，初值 0）。Redis 集群用它，不是 CRC16-CCITT-FALSE。
UVPP_API std::uint16_t Crc16Xmodem(std::string_view data);

// ---------------------------------------------------------------------------
// 值模型（§4.3、§4.4、§4.2）
// ---------------------------------------------------------------------------

/// `BlockStatus`（§4.3）。数值即线上字节，不得重排。
enum class BlockStatus : std::uint8_t {
  kPendingVerification = 0,
  kDisputed = 1,
  kConfirmed = 2,
  kDegraded = 3,
  kDisabled = 4,
  kDeleted = 5,
};

/// `FileStatus`（§4.2）。
enum class FileStatus : std::uint8_t {
  kPending = 0,
  kDeploying = 1,
  kReady = 2,
  kPartial = 3,
  kDisputed = 4,
  kDisabled = 5,
};

/// `ReplicaState`（§4.4）。
enum class ReplicaState : std::uint8_t {
  kUnknown = 0,
  kDeploying = 1,
  kReady = 2,
  kChecking = 3,
  kBad = 4,
  kDisabled = 5,
  kDeleting = 6,
};

/// 只有 `confirmed` 和 `degraded` 可调度（§4.3、§7.4-4）；`degraded` 需降权。
UVPP_API bool IsSchedulable(BlockStatus status) noexcept;
/// `degraded` 是否为"可调度但要降权"。
UVPP_API bool IsWeightedDown(BlockStatus status) noexcept;
/// 枚举值是否在定义域内。越界值按损坏处理，不猜。
UVPP_API bool IsValidBlockStatus(std::uint8_t raw) noexcept;
UVPP_API bool IsValidFileStatus(std::uint8_t raw) noexcept;
UVPP_API bool IsValidReplicaState(std::uint8_t raw) noexcept;

/// 一个副本（§4.4 的 `0x000A` 嵌套 TLV）。
///
/// 可选字段用 `std::optional` 而不是 0 哨兵：`Load = 0` 是合法负载，
/// 用 0 表示"没上报"会让调度把最空的节点误判成没数据。
struct UVPP_API ReplicaInfo {
  std::string node_id;       ///< `0x0101` bytes
  std::string endpoint_ref;  ///< `0x0102` bytes，紧凑地址或引用，**不是**可读 URL 的必需载体
  ReplicaState state = ReplicaState::kUnknown;  ///< `0x0103`
  std::optional<Digest> reported_hash;          ///< `0x0104`
  std::optional<std::uint64_t> last_report_at;  ///< `0x0105` Unix 秒
  std::optional<std::uint32_t> load;            ///< `0x0106`
  std::optional<std::uint32_t> weight;          ///< `0x0107`
  std::optional<std::uint32_t> priority;        ///< `0x0108`
  std::optional<std::uint64_t> capability_flags;  ///< `0x0109`
  std::optional<std::uint8_t> verified;           ///< `0x010A` 0/1
  std::optional<std::uint8_t> endpoint_type;      ///< `0x010B`
  std::string zone_ref;                           ///< `0x010C` bytes
};

/// 一个 block 的索引条目（§4.3 的 block value）。
///
/// v1 **不存** `block_offset` / `block_length`：由 `total_size` 和固定常量算，
/// 存冗余字段只会制造两份不一致的真相（§4.3 末段）。
struct UVPP_API BlockEntry {
  std::uint16_t index_version = kIndexFormatVersion;  ///< `0x0001`
  Digest file_id_sha256{};                               ///< `0x0002`
  std::uint32_t block_id = 0;                         ///< `0x0003`
  std::uint64_t total_size = 0;                       ///< `0x0004`
  Digest block_sha256{};                                ///< `0x0005`
  BlockStatus status = BlockStatus::kPendingVerification;  ///< `0x0006`
  std::optional<std::uint64_t> created_at;            ///< `0x0007`
  std::optional<std::uint64_t> updated_at;            ///< `0x0008`
  std::uint32_t replica_count = 0;                    ///< `0x0009`，必须等于 `replicas.size()`
  std::vector<ReplicaInfo> replicas;                  ///< `0x000A` 重复
  std::string manifest_ref;                           ///< `0x000B` bytes
  std::optional<Digest> content_root_hash;            ///< `0x000C`
  std::string schedule_hint;                          ///< `0x000D` bytes，编码由调度模块定义
  std::optional<std::uint64_t> confirmed_at;          ///< `0x000E`
};

/// 文件级元数据（§4.2 的 file meta value）。
struct UVPP_API FileMeta {
  std::uint16_t index_version = kIndexFormatVersion;  ///< `0x0001`
  Digest file_id_sha256{};                               ///< `0x0002`
  std::uint64_t total_size = 0;                       ///< `0x0003`
  std::uint64_t block_size = kBlockSize;              ///< `0x0004`，必须是固定常量
  std::uint64_t piece_size = kPieceSize;              ///< `0x0005`，必须是固定常量
  std::uint64_t block_count = 0;                      ///< `0x0006`
  FileStatus status = FileStatus::kPending;           ///< `0x0007`
  std::optional<std::uint64_t> created_at;            ///< `0x0008`
  std::optional<std::uint64_t> updated_at;            ///< `0x0009`
  std::optional<Digest> content_root_hash;            ///< `0x000A`
  std::string catalog_ref;                            ///< `0x000B` bytes，PG 侧主键引用，**不含 URL**
};

// ---------------------------------------------------------------------------
// 值编解码
// ---------------------------------------------------------------------------

/// 编码 block value。
///
/// 写侧做**自洽检查**（长度必须 32、`replica_count` 必须等于 `replicas.size()`、
/// `total_size` 必须能容纳 `block_id`）：这些是调用方的编程错误，返回 `UV_EINVAL`，
/// 不允许把自相矛盾的条目写进 Redis 再去让读侧猜。
UVPP_API Result<std::vector<std::uint8_t>> EncodeBlockEntry(const BlockEntry& entry);
/// 解码 block value。
///
/// 返回 `UV_EPROTO` / `UV_ENOTSUP` 的情形（上层一律当 miss，不当致命错误）：
/// 截断、长度越界、关键字段重复、版本不支持、`replica_count` 与实际副本数不符、
/// `block_size`/`piece_size` 不是固定常量、`block_count` 与 `BlockLayout::Count` 不一致、
/// `block_id` 超出该文件的块数、状态值越界、`block_sha256` 不足 32 字节。
UVPP_API Result<BlockEntry> DecodeBlockEntry(std::span<const std::uint8_t> body);

UVPP_API Result<std::vector<std::uint8_t>> EncodeFileMeta(const FileMeta& meta);
UVPP_API Result<FileMeta> DecodeFileMeta(std::span<const std::uint8_t> body);

UVPP_API Result<std::vector<std::uint8_t>> EncodeReplicaInfo(const ReplicaInfo& replica);
UVPP_API Result<ReplicaInfo> DecodeReplicaInfo(std::span<const std::uint8_t> body);

// ---------------------------------------------------------------------------
// RESP（只为"二进制安全"存在的最小集）
// ---------------------------------------------------------------------------

/// 一条 Redis 回复。RESP2 全集 + RESP3 的 `_\r\n`（null）。
///
/// 不实现的（也不需要）：RESP3 map/set/push、cluster 管理命令、`MONITOR`。
/// 客户端不发 `HELLO 3`，所以服务端永远按 RESP2 回话。
struct UVPP_API RedisReply {
  enum class Type : std::uint8_t {
    kStatus,   ///< `+OK\r\n`
    kError,    ///< `-ERR ...\r\n`
    kInteger,  ///< `:1\r\n`
    kBulk,     ///< `$3\r\nabc\r\n`
    kNil,      ///< `$-1\r\n`、`*-1\r\n` 或 `_\r\n`
    kArray,    ///< `*2\r\n...`
  };

  Type type = Type::kNil;
  /// status/error 的文本，或 bulk 的**原始字节**（二进制安全，可含 `\0` 与 `\r\n`）。
  std::string text;
  long long integer = 0;
  std::vector<RedisReply> array;

  bool ok() const noexcept { return type != Type::kError; }
};

/// 追加一条命令（`*N\r\n$len\r\n<arg>\r\n...`）。`args` 可含任意二进制。
UVPP_API void AppendCommand(std::string& out, std::span<const std::string_view> args);
/// 把多条命令拼成一个 pipeline。
UVPP_API std::string EncodePipeline(const std::vector<std::vector<std::string_view>>& commands);

/// 从 `buf` 头部解析一条回复；`consumed` 回填消费的字节数（含 `\r\n`）。
///
/// 返回 `UV_EPROTO`：`\r\n` 缺失、长度字段非数字、长度为负但不是 -1、嵌套超过 8 层。
/// 返回 `UV_EAGAIN`：**数据还没到齐**（截断），调用方应继续读，而不是断连。
/// 这两者必须区分，否则网络分片会被当成协议错误，短读一次就掉线。
UVPP_API Result<RedisReply> ParseReply(std::string_view buf, std::size_t& consumed);
/// 解析 `count` 条连续回复（pipeline 的应答）。
UVPP_API Result<std::vector<RedisReply>> ParseReplies(std::string_view buf, std::size_t count,
                                                      std::size_t* consumed = nullptr);

/// `-MOVED` / `-ASK` 重定向（§4.1 cluster 场景）。
struct UVPP_API RedisRedirect {
  bool ask = false;  ///< true = `ASK`（单命令重定向，重发前必须先发 `ASKING`）
  std::uint16_t slot = 0;
  std::string endpoint;  ///< `host:port`
};

/// 从 error 文本解析重定向。不是重定向返回 `UV_EINVAL`。
UVPP_API Result<RedisRedirect> ParseRedirect(std::string_view error_text);

// ---------------------------------------------------------------------------
// 往返口（IO 边界）
// ---------------------------------------------------------------------------

/// Redis 的一趟往返。
///
/// 本库**不带** TCP/TLS 客户端：`uvpp` core 不实现 PCDN 业务，Redis 客户端按
/// `docs/PLAN-PCDN.md` §7.4-9 独立交付（最小集：binary bulk、pipeline、AUTH、TLS、MOVED/ASK）。
/// 这里只钉住"输入是整个 pipeline 的字节、输出是原始应答字节"这一个契约，
/// 于是本文件所有编解码都能在没有服务器的环境下被完整验证。
///
/// 契约：
/// 1. 必须是**异步**的（`Task`）。同步阻塞 Redis 会卡住整个 loop，§7.4-9 明令禁止。
/// 2. `pipeline` 必须以 `\r\n` 结束，可直接写入 socket。
/// 3. 返回值是服务端应答的原始字节，**不要求**一次读全；`RedisIndex` 用
///    `ParseReplies` 区分"没读全"（`UV_EAGAIN`）和"协议坏"（`UV_EPROTO`），
///    前者由实现方继续读到齐再返回。
class UVPP_API RedisCommandPort {
 public:
  virtual ~RedisCommandPort();
  RedisCommandPort(const RedisCommandPort&) = delete;
  RedisCommandPort& operator=(const RedisCommandPort&) = delete;

  virtual Task<Result<std::string>> RoundTrip(std::string_view pipeline) = 0;

 protected:
  RedisCommandPort() = default;
};

// ---------------------------------------------------------------------------
// 索引仓库
// ---------------------------------------------------------------------------

/// 索引仓库的计数器。`corrupt` 单独存在的原因：它是**唯一**能提前发现
/// "有人在往 Redis 写坏数据"的信号，必须能被导出成告警。
struct UVPP_API RedisIndexStats {
  std::uint64_t round_trips = 0;
  std::uint64_t commands = 0;
  std::uint64_t hits = 0;
  std::uint64_t misses = 0;
  std::uint64_t corrupt = 0;    ///< 解码失败 / key-value 不一致 / 版本不符，已按 miss 处理
  std::uint64_t redirects = 0;  ///< MOVED/ASK
  std::uint64_t errors = 0;     ///< 传输层或 Redis 侧错误（未降级为 miss）
};

/// Redis 索引仓库。
///
/// TTL 策略（§4.5）：稳定态 7 天；`pending_verification` / `disputed` / `degraded`
/// 用短 TTL（默认 10 分钟），让"卡在中间态"的条目自己过期、由部署流程重试，
/// 而不是靠定时任务扫全库。
class UVPP_API RedisIndex {
 public:
  struct Options {
    /// 稳定态（`confirmed`）TTL。
    std::chrono::milliseconds stable_ttl{std::chrono::hours(24 * 7)};
    /// 中间态/异常态 TTL。
    std::chrono::milliseconds transient_ttl{std::chrono::minutes(10)};
    /// 单条 pipeline 最多带多少条命令。超过就拆批，避免单次应答把内存打满。
    std::size_t max_commands_per_round_trip = 512;
    /// 是否按 slot 分批。cluster 部署必须开：一批里混两个 slot 就会 `CROSSSLOT`。
    bool cluster_mode = false;
  };

  /// `MOVED`/`ASK` 时返回的错误码。调用方据此更新路由表并重试；
  /// 重试 `ASK` 必须带 `fetch.asking = true`。
  static constexpr int kRedirect = UV_EHOSTUNREACH;

  struct FetchOptions {
    /// true = 在 pipeline 前插入 `ASKING`（Redis 要求同连接、且在命令之前）。
    bool asking = false;
  };

  /// GCC 11 在"嵌套类型的默认实参写成 `{}`"时不认（嵌套类在该上下文里仍未完备），
  /// 所以这里用两个构造 + 两个 `Get*` 重载，而不是给 `Options`/`FetchOptions` 写默认实参。
  explicit RedisIndex(RedisCommandPort& port);
  RedisIndex(RedisCommandPort& port, Options options);
  ~RedisIndex();
  RedisIndex(const RedisIndex&) = delete;
  RedisIndex& operator=(const RedisIndex&) = delete;

  const Options& options() const noexcept { return options_; }
  const RedisIndexStats& stats() const noexcept { return stats_; }
  void ResetStats() noexcept { stats_ = {}; }

  /// 写一个 block 条目。TTL 由 `entry.status` 决定。
  Task<Result<void>> PutBlock(const BlockEntry& entry);
  /// 批量写。按 slot 分批（`cluster_mode`），每条 `SET ... PX`。
  Task<Result<void>> PutBlocks(std::span<const BlockEntry> entries);

  /// 读一个 block。`nullopt` = 未命中**或**数据损坏（已计入 `corrupt`）。
  ///
  /// value 里的 `file_id_sha256` / `block_id` 必须与 key 一致：不一致说明写的时候串了行
  /// （或有人手工塞了数据），读到这种条目比读不到更危险，直接按损坏丢弃。
  Task<Result<std::optional<BlockEntry>>> GetBlock(const Digest& file_id_sha256,
                                                   std::uint32_t block_id);
  Task<Result<std::optional<BlockEntry>>> GetBlock(const Digest& file_id_sha256,
                                                   std::uint32_t block_id, FetchOptions fetch,
                                                   RedisRedirect* redirect);
  /// 批量读。返回数组与 `block_ids` 一一对应（miss/损坏为 `nullopt`）。
  Task<Result<std::vector<std::optional<BlockEntry>>>> GetBlocks(
      const Digest& file_id_sha256, std::span<const std::uint32_t> block_ids);
  Task<Result<std::vector<std::optional<BlockEntry>>>> GetBlocks(
      const Digest& file_id_sha256, std::span<const std::uint32_t> block_ids, FetchOptions fetch,
      RedisRedirect* redirect);

  Task<Result<void>> PutFileMeta(const FileMeta& meta);
  Task<Result<std::optional<FileMeta>>> GetFileMeta(const Digest& file_id_sha256);
  Task<Result<std::optional<FileMeta>>> GetFileMeta(const Digest& file_id_sha256,
                                                    RedisRedirect* redirect);

  /// `DEL`。删除是幂等的：key 不存在也返回成功（`DEL` 返回 0）。
  Task<Result<void>> DeleteBlock(const Digest& file_id_sha256, std::uint32_t block_id);
  Task<Result<void>> DeleteBlocks(const Digest& file_id_sha256,
                                  std::span<const std::uint32_t> block_ids);
  /// 删除整个文件的索引：file meta + `[0, block_count)` 的 block key。
  Task<Result<void>> DeleteFile(const Digest& file_id_sha256, std::uint64_t block_count);

 private:
  /// 把命令按 slot 分批（`cluster_mode`）并逐批往返，按原顺序拼回应答。
  /// 保证每条 pipeline 只含一个 slot：cluster 下混 slot 会直接 `CROSSSLOT`。
  Task<Result<std::vector<RedisReply>>> Run(
      const std::vector<std::pair<std::uint16_t, std::string>>& commands);
  Task<Result<std::vector<RedisReply>>> RoundTripOne(std::string_view pipeline, std::size_t expected);
  std::uint64_t TtlMillis(BlockStatus status) const noexcept;

  RedisCommandPort& port_;
  Options options_;
  std::optional<RedisRedirect> last_redirect_;
  RedisIndexStats stats_{};
};

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp

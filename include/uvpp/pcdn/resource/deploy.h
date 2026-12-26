// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#ifndef UVPP_PCDN_RESOURCE_DEPLOY_H_
#define UVPP_PCDN_RESOURCE_DEPLOY_H_

/// @file deploy.h
/// @brief block 部署与多数表决（T5）：`DeployBlock` 协议、请求/响应判定、多节点表决、流式校验。
///
/// 这一层只做「判定」，不做 I/O：真正的 HTTP/HTTPS 下载器是 `BlockSourcePort` 的实现，
/// 挂 loop 的东西在节点数据面那一批落地。把判定抽出来是为了让最容易出错的部分
/// （严格多数、Range 被忽略、长度/hash 不符、乱序重复投票）在没有网络、没有时钟的
/// 单测里可穷举。
///
/// 四条写死的规则（任务书 §6.4、§17.5）：
///
/// 1. **多数表决至少 3 个独立节点，严格多数（`> 半数`）**；平票、票数不足都不确认。
/// 2. **与已确认 hash 冲突的多数结果不覆盖**，返回 `TallyOutcome::kConflict` 并告警，
///    人工介入。这条是防「多数节点一起错」（同源污染、镜像站被替换）的唯一闸门。
/// 3. **`Succeeded` 与 `DeployErrorCode` 必须自洽**：成功时错误码为 0，失败时非 0。
///    自相矛盾的响应按协议错误处理，不当成"部分成功"。
/// 4. **`DeployType` 只接受 0/1**，其他值（含 255）返回 `UV_EINVAL`，**不降级为默认值**；
///    0 必须有 `SourceUrl`，1 必须有 `SourceNodeList`。

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <uvpp/core/hash.h>
#include <uvpp/pcdn/resource/file_id.h>
#include <uvpp/pcdn/resource/layout.h>

namespace uvpp {
namespace pcdn {
namespace resource {

// ---------------------------------------------------------------------------
// §6.1 部署类型
// ---------------------------------------------------------------------------

enum class DeployType : std::uint8_t {
  kHttp = 0,  ///< 指标服务给源 URL，节点自己拉
  kP2p = 1,   ///< 由源节点（已有该块的节点）喂数据
};

/// `DeployType` 是否合法。只有 0/1；刻意不用 `<= kP2p` 这种写法，因为枚举之外的值
/// 必须显式拒绝，而不是靠"正好最大是 1"。
UVPP_API bool IsValidDeployType(std::uint8_t raw) noexcept;

/// §6.3 的 `DeployErrorCode`。0 = 成功，其余为失败原因。
enum class DeployErrorCode : std::uint16_t {
  kOk = 0,
  kSourceUnreachable = 1,
  kSourceForbidden = 2,
  kSourceNotFound = 3,
  kRangeUnsupported = 4,
  kLengthMismatch = 5,
  kHashMismatch = 6,
  kEncodeDecodeError = 7,
  kStorageError = 8,
  kTimeout = 9,
  kCanceled = 10,
  kInternal = 11,
};

/// `DeployErrorCode` 是否合法（0..11）。未知值按协议错误处理，避免"新错误码被老服务当成成功"。
UVPP_API bool IsValidDeployErrorCode(std::uint16_t raw) noexcept;

// ---------------------------------------------------------------------------
// §6.2 / §6.3 消息
// ---------------------------------------------------------------------------

struct UVPP_API SourceNode {
  std::string node_id;      ///< `0x0001` bytes
  std::string endpoint;     ///< `0x0002` bytes
  Digest block_sha256{};      ///< `0x0003`，源节点自称的 hash（不可信，仅用于排查）
};

struct UVPP_API DeployBlockRequest {
  std::string source_url;              ///< `0x0001`，DeployType=0 必填
  Digest file_id_sha256{};                ///< `0x0002`
  std::uint32_t block_id = 0;          ///< `0x0003`
  std::uint64_t total_size = 0;        ///< `0x0004`
  std::uint64_t block_size = kBlockSize;   ///< `0x0005`
  std::uint64_t piece_size = kPieceSize;   ///< `0x0006`
  std::string deploy_task_id;          ///< `0x0007` bytes
  std::string auth_context;            ///< `0x0008` bytes
  std::optional<std::uint64_t> requested_at;  ///< `0x0009` Unix 秒
  DeployType deploy_type = DeployType::kHttp; ///< `0x000A`
  std::vector<SourceNode> source_nodes;       ///< `0x000B` 重复，DeployType=1 必填
};

/// 校验通过后算出来的目标区间。
struct UVPP_API DeployPlan {
  std::uint64_t block_offset = 0;
  std::uint64_t block_length = 0;
  DeployType deploy_type = DeployType::kHttp;
};

/// 请求判定。失败码有区分度：
/// * `UV_EINVAL`：字段本身不合法（类型、常量、区间、必填项缺失）；
/// * `UV_ENOTSUP`：`TotalSize`/`BlockId` 组合在 v1 布局下无解（块数超 `UINT32_MAX`）；
/// * `UV_E2BIG`：`SourceNodeList` 超过 `kMaxSourceNodes`。
UVPP_API Result<DeployPlan> ValidateDeployRequest(const DeployBlockRequest& request);

/// 一个部署请求最多带多少个源节点。多给只是让下游多试几轮，代价是每轮一次超时。
inline constexpr std::size_t kMaxSourceNodes = 64;

struct UVPP_API DeployBlockResponse {
  Digest file_id_sha256{};                ///< `0x0001`
  std::uint32_t block_id = 0;          ///< `0x0002`
  std::uint64_t total_size = 0;        ///< `0x0003`
  Digest block_sha256{};                 ///< `0x0004`，节点自算的 hash
  std::uint64_t actual_block_length = 0;  ///< `0x0005`
  std::string node_id;                 ///< `0x0006` bytes
  std::string deploy_task_id;          ///< `0x0007` bytes
  std::string node_local_state;        ///< `0x0008` bytes
  std::optional<std::uint64_t> finished_at;  ///< `0x0009` Unix 秒
  std::string error_message;           ///< `0x000A`
  std::string source_etag;             ///< `0x000B` bytes
  std::uint8_t succeeded = 0;          ///< `0x000C` 0/1
  std::uint16_t deploy_error_code = 0; ///< `0x000D`
};

/// 响应判定。要求：`succeeded ∈ {0,1}`；成功 → 错误码 0 且 `actual_block_length == plan.block_length`；
/// 失败 → 错误码非 0。`actual_block_length` 与计划不符时即使 `succeeded=1` 也返回
/// `UV_EPROTO`：这类响应交给表决会把「截断的块」算成一票。
UVPP_API Result<void> ValidateDeployResponse(const DeployBlockResponse& response,
                                             const DeployPlan& plan);

UVPP_API Result<std::vector<std::uint8_t>> EncodeDeployBlockRequest(const DeployBlockRequest& request);
UVPP_API Result<DeployBlockRequest> DecodeDeployBlockRequest(std::span<const std::uint8_t> payload);
UVPP_API Result<std::vector<std::uint8_t>> EncodeDeployBlockResponse(const DeployBlockResponse& response);
UVPP_API Result<DeployBlockResponse> DecodeDeployBlockResponse(std::span<const std::uint8_t> payload);

// ---------------------------------------------------------------------------
// §6.4 多节点表决
// ---------------------------------------------------------------------------

struct UVPP_API Vote {
  std::string node_id;
  Digest block_sha256{};
};

enum class TallyOutcome : std::uint8_t {
  kConfirmed = 0,     ///< 严格多数，且与已确认值不冲突（或无已确认值）
  kDisputed = 1,      ///< 平票 / 无人过半：标记争议，人工或重试
  kInsufficient = 2,  ///< 独立节点数不足：等更多节点上报
  kConflict = 3,      ///< 多数结果与已确认 hash 冲突：**不覆盖**，告警
};

struct UVPP_API TallyOptions {
  /// 最少独立节点数。低于 3 时单节点即可"确认"，等于把闸门拆了。
  std::uint32_t min_nodes = 3;
};

struct UVPP_API TallyResult {
  TallyOutcome outcome = TallyOutcome::kInsufficient;
  Digest winner{};                 ///< `kConfirmed`/`kConflict` 时有效
  std::uint32_t winner_votes = 0;
  std::uint32_t total_votes = 0;   ///< 去重后的有效票数
  std::uint32_t distinct_nodes = 0;
};

/// 计入一票。
///
/// * 同一 `node_id` 的重复票只算第一票（防单节点刷票，也防重传）；
/// * `node_id` 为空、hash 全 0 的票直接丢弃（那是没算完的响应）；
/// * `confirmed` 非空时，与它冲突的多数结果返回 `kConflict`，调用方必须**不覆盖**权威记录。
UVPP_API TallyResult TallyVotes(std::span<const Vote> votes, const Digest* confirmed = nullptr,
                                TallyOptions options = {});

// ---------------------------------------------------------------------------
// 流式校验与 HTTP 元信息判定
// ---------------------------------------------------------------------------

/// 边收边算的块校验器：长度 + SHA-256，一次 block 只有一份 32 字节摘要的内存开销。
///
/// 超长在 `Update` 当场失败（`UV_EFBIG`），不等收完：一个会吐 10 GB 的源站不该把节点
/// 的内存和磁盘先吃掉。
class UVPP_API BlockStreamVerifier {
 public:
  /// `expected_length` 为该块应得的字节数（块 0..n-2 是 64 MiB，最后一块按文件尾）。
  static Result<std::unique_ptr<BlockStreamVerifier>> Create(std::uint64_t expected_length);

  BlockStreamVerifier(const BlockStreamVerifier&) = delete;
  BlockStreamVerifier& operator=(const BlockStreamVerifier&) = delete;
  ~BlockStreamVerifier();

  Result<void> Update(std::span<const std::uint8_t> chunk);

  /// 收尾：长度不符返回 `UV_EPROTO`（不是 `UV_EINVAL`：数据来自线上）。
  Result<Digest> Finish();

  std::uint64_t bytes() const noexcept;
  std::uint64_t expected_length() const noexcept;

 private:
  struct Impl;
  explicit BlockStreamVerifier(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

/// 源站响应的元信息（`HEAD`/`GET` 的头字段，不含体）。
struct UVPP_API ResponseMeta {
  int status = 0;
  std::optional<std::uint64_t> content_length;
  std::string content_encoding;   ///< 空 或 `identity`
  std::string content_range;      ///< 形如 `bytes 0-67108863/104857600`
  std::string etag;
  std::uint32_t redirects = 0;
  bool accepts_ranges = false;    ///< `Accept-Ranges: bytes` 或历史 `Range` 探测结论
};

/// Range 判定结果。
enum class RangeVerdict : std::uint8_t {
  kFullBody = 0,    ///< 服务端忽略了 Range，回的是整个文件：必须自截 `[offset, offset+len)`
  kPartial = 1,     ///< 正常 206，`Content-Range` 与请求区间一致
  kUnsupported = 2, ///< 明确不支持（`Accept-Ranges: none` 或 416）
};

/// 判定源站对 Range 的响应。
///
/// 返回 `Result<RangeVerdict>`：`UV_EPROTO` 表示响应自相矛盾（206 但 `Content-Range`
/// 缺/越界、401/403/404 等非 2xx），这类必须判部署失败，不能猜。
UVPP_API Result<RangeVerdict> JudgeRangeResponse(const ResponseMeta& meta, const DeployPlan& plan,
                                                 std::uint64_t max_redirects = 5);

/// `Content-Encoding` 是否需要解码。`identity`/空返回 false，`gzip`/`br`/`deflate`/`zstd` 为 true；
/// 未知编码返回 `UV_ENOTSUP`（宁可失败也不把压缩数据当明文算 hash）。
UVPP_API Result<bool> NeedsContentDecoding(std::string_view content_encoding);

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp

#endif  // UVPP_PCDN_RESOURCE_DEPLOY_H_

// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#ifndef UVPP_PCDN_RESOURCE_DATA_PLANE_H_
#define UVPP_PCDN_RESOURCE_DATA_PLANE_H_

/// @file data_plane.h
/// @brief 资源节点数据面（T6）：`BlockRequest/Response`、`PieceRequest/Response`、
///        删除/隔离命令执行，以及它们的判定内核。
///
/// 与 P4 相同的分层：`Encode*/Decode*` 只管字节，`Decide*`/`Validate*` 是纯函数判定，
/// 不做 I/O。节点侧把「本地有没有这个资源、这个块、hash 对不对」压缩成一个
/// `NodeBlockContext` 传进来，于是「错误资源 / 错误 block / 错误 hash / 过期 ticket 被拒」
/// 「越界 piece、非法批次被拒」「删除命令不能误删正确数据」全部可以在单测里穷举。
///
/// 四条节点侧硬规则（§8.1、§9.1、§10.2）：
///
/// 1. **节点自己算 `SHA256(file_id)`**，从不信任客户端给的摘要；本地存的不是这个资源就拒。
/// 2. **任何一项校验失败都不得发数据**：状态码要说清是哪一项（§3.5 的 0..18）。
/// 3. **`piece_id` 是全局编号**，`piece_id / 8192` 必须等于请求的 `block_id`；
///    批次里只要有一个非法 piece，整批拒绝（v1 不返回部分结果）。
/// 4. **删除命令先看本地 hash**：本地已经对了（== `ExpectedBlockSha256`）就跳过不删；
///    只等于 `TargetBadHash` 才隔离/删除；都不等就停下报异常。
///    `Succeeded` 由 `Result` 决定：0/1/2/3 → 1，4/5/6/7 → 0。

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <uvpp/pcdn/resource/file_id.h>
#include <uvpp/pcdn/resource/layout.h>
#include <uvpp/pcdn/resource/redis_index.h>  // BlockStatus 不直接用，但 Digest/BlockKey 族同源
#include <uvpp/pcdn/resource/resource_protocol.h>

namespace uvpp {
namespace pcdn {
namespace resource {

// ---------------------------------------------------------------------------
// §8.1 BlockRequest / §8.2 BlockResponse
// ---------------------------------------------------------------------------

struct UVPP_API BlockRequest {
  std::string file_id;          ///< `0x0001`
  std::uint32_t block_id = 0;   ///< `0x0002`
  Digest block_sha256{};          ///< `0x0003`
  std::uint64_t request_id = 0; ///< `0x0004`
  std::string ticket;           ///< `0x0005`
  std::uint8_t priority = 0;    ///< `0x0006`
};

/// `AcceptStatus == 0` 表示接受（§8.2）。**不是** 1。
inline constexpr std::uint8_t kAcceptAccepted = 0;

struct UVPP_API BlockResponse {
  Digest file_id_sha256{};               ///< `0x0001`
  std::uint32_t block_id = 0;         ///< `0x0002`
  Digest block_sha256{};                ///< `0x0003`
  std::uint64_t total_size = 0;       ///< `0x0004`
  std::uint64_t block_size = kBlockSize;  ///< `0x0005`
  std::uint64_t piece_size = kPieceSize;  ///< `0x0006`
  std::uint32_t block_piece_count = 0;    ///< `0x0007`
  std::uint64_t request_id = 0;       ///< `0x0008`
  std::uint8_t accept_status = kAcceptAccepted;  ///< `0x0009`
  std::string error_message;          ///< `0x000A`
};

UVPP_API Result<std::vector<std::uint8_t>> EncodeBlockRequest(const BlockRequest& request);
UVPP_API Result<BlockRequest> DecodeBlockRequest(std::span<const std::uint8_t> payload);
UVPP_API Result<std::vector<std::uint8_t>> EncodeBlockResponse(const BlockResponse& response);
UVPP_API Result<BlockResponse> DecodeBlockResponse(std::span<const std::uint8_t> payload);

/// 节点本地关于这个请求的全部事实（由存储层填）。
struct UVPP_API NodeBlockContext {
  /// 本地是否有这个 `file_id` 对应的资源（按节点**自己**算出的 digest 找）。
  bool resource_present = false;
  /// 本地该资源的摘要。`resource_present` 为真时必须等于 `SHA256(request.file_id)`，
  /// 否则就是"两个不同资源算出同一个 digest"或存储损坏——拒绝并记录。
  Digest local_file_id_sha256{};
  std::uint64_t total_size = 0;
  bool block_present = false;
  /// 块内全部 piece 已落盘（`block_present` 为真但 piece 不全 → 数据不完整，不是不存在）。
  bool block_complete = false;
  /// 本地该块已确认的 hash（`block_present` 为真时有效）。
  Digest local_block_sha256{};
};

/// 节点侧判定结果。`accepted == false` 时 `status` 给出 §3.5 的拒绝码。
struct UVPP_API BlockDecision {
  bool accepted = false;
  Status status = Status::kOk;
  Digest file_id_sha256{};
  std::uint32_t block_piece_count = 0;
  std::uint64_t total_size = 0;
};

/// 判断顺序（§8.1 的 3→8，顺序本身就是协议的一部分：先鉴权，再谈资源）：
/// ticket → 资源存在 → 资源身份 → block_id 合法 → 本地块存在 → 块 hash → 块完整。
///
/// `ticket_status` 由调用方把 `VerifyTicket` 的结论映射过来：
/// `kOk` / `kTicketInvalid`(9) / `kTicketExpired`(10) / `kPermissionDenied`(11)。
UVPP_API BlockDecision DecideBlockRequest(const BlockRequest& request,
                                          const NodeBlockContext& local,
                                          Status ticket_status);

/// 客户端收到 `BlockResponse` 后的检查（§8.2 的 1→7），全过才返回 OK。
/// 失败返回 `UV_EPROTO`：这是对端回了一份自相矛盾的元数据，调用方应直接换节点。
UVPP_API Result<void> CheckBlockResponse(const BlockResponse& response,
                                         const BlockRequest& request,
                                         const Digest& expected_file_id_sha256,
                                         std::uint64_t total_size);

// ---------------------------------------------------------------------------
// §9.1 PieceRequest / §9.2 PieceResponse
// ---------------------------------------------------------------------------

/// 单批 piece 数：默认 64，最大 128（64 × 8 KiB = 512 KiB，128 × 8 KiB = 1 MiB）。
inline constexpr std::uint32_t kDefaultPieceBatch = 64;
inline constexpr std::uint32_t kMaxPieceBatch = 128;

/// `PieceIdList` 与 `BlockIdList` 是同一种打包（`u32 count + u32 ids[]` 大端），
/// 但上限不同（128 vs 1024），所以各写一份、各守各的上限。
UVPP_API Result<std::vector<std::uint8_t>> PackPieceIds(std::span<const std::uint32_t> piece_ids);
UVPP_API Result<std::vector<std::uint32_t>> UnpackPieceIds(std::span<const std::uint8_t> packed);

struct UVPP_API PieceRequest {
  std::string file_id;                 ///< `0x0001`
  std::uint32_t block_id = 0;          ///< `0x0002`
  std::vector<std::uint32_t> piece_ids;  ///< `0x0003`（打包全局 piece ID）
  std::uint64_t request_id = 0;        ///< `0x0004`
  std::string ticket;                  ///< `0x0005`
  std::uint8_t priority = 0;           ///< `0x0006`
};

UVPP_API Result<std::vector<std::uint8_t>> EncodePieceRequest(const PieceRequest& request);
UVPP_API Result<PieceRequest> DecodePieceRequest(std::span<const std::uint8_t> payload);

/// 一个 piece 的数据项（`0x0201`–`0x0204` 嵌套 TLV）。
struct UVPP_API PieceData {
  std::uint32_t piece_id = 0;  ///< `0x0201` 全局 piece ID
  std::vector<std::uint8_t> data;  ///< `0x0202`
  std::uint32_t piece_length = 0;  ///< `0x0203`
  std::optional<Digest> piece_hash;  ///< `0x0204`
};

struct UVPP_API PieceResponse {
  Digest file_id_sha256{};                ///< `0x0001`
  std::uint32_t block_id = 0;          ///< `0x0002`
  std::vector<PieceData> pieces;       ///< `0x0003` 重复
  std::uint64_t request_id = 0;        ///< `0x0004`
  std::uint32_t response_seq = 0;      ///< `0x0005`
  std::uint8_t final_flag = 0;         ///< `0x0006` 0/1
  std::string error_message;           ///< `0x0007`
};

UVPP_API Result<std::vector<std::uint8_t>> EncodePieceResponse(const PieceResponse& response);
UVPP_API Result<PieceResponse> DecodePieceResponse(std::span<const std::uint8_t> payload);

/// 单批 piece 的字节上限：128 × 8 KiB = 1 MiB，再给 TLV 头留 64 KiB 余量。
/// 超过 `UV_EMSGSIZE`。
inline constexpr std::size_t kMaxPieceResponseBytes = (1u << 20) + (64u << 10);

/// 校验通过后的批次。
struct UVPP_API PieceBatchPlan {
  std::uint64_t block_offset = 0;
  std::uint64_t block_length = 0;
  std::uint32_t piece_count_in_block = 0;
  /// 每项 <= kMaxPieceBatch 且全部属于同一 block、全部在文件与块范围内。
  std::vector<std::uint32_t> piece_ids;
};

/// 节点侧对 `PieceRequest` 的布局校验（§9.1 的 1→4）。失败一律 `UV_EINVAL`（参数错）：
/// 批次里有一个坏 piece 就整批拒绝，不返部分结果。
///
/// 除了逐项范围检查，还拒绝**同批重复 piece_id**：那是客户端 bug，
/// 让它过等于替客户端把同一份 8 KiB 再吐一遍。
UVPP_API Result<PieceBatchPlan> ValidatePieceRequest(const PieceRequest& request,
                                                      std::uint64_t total_size);

/// 从 `PieceRequest` 取第 i 个 piece 在块内的偏移（字节）。
/// 调用前必须已过 `ValidatePieceRequest`。
UVPP_API std::uint64_t PieceOffsetInBlock(std::uint32_t global_piece_id) noexcept;

// ---------------------------------------------------------------------------
// §10 删除/隔离命令
// ---------------------------------------------------------------------------

/// §10.2 的 `Result` 细分码。
enum class DeleteResult : std::uint8_t {
  kQuarantined = 0,     ///< 已隔离
  kDeleted = 1,         ///< 已删除
  kNotFound = 2,        ///< 数据不存在
  kAlreadyCorrect = 3,  ///< hash 已正确，跳过删除
  kHashMismatch = 4,    ///< 本地 hash 与命令不匹配，停止操作
  kAuthError = 5,       ///< 权限或签名错误
  kExpired = 6,         ///< 命令过期
  kInternalError = 7,   ///< 内部错误
};

/// `Succeeded` 是 `Result` 的布尔汇总：0/1/2/3 → true，4/5/6/7 → false。
/// **只有这一处**做这个映射；其他任何地方都不许再写一遍三元表达式。
UVPP_API bool DeleteSucceeded(DeleteResult result) noexcept;

struct UVPP_API DeleteBlockCommandRequest {
  Digest file_id_sha256{};            ///< `0x0001`
  std::uint32_t block_id = 0;      ///< `0x0002`
  Digest expected_block_sha256{};    ///< `0x0003` 正确 hash
  Digest target_bad_hash{};        ///< `0x0004` 节点上报的错误 hash
  std::string command_id;          ///< `0x0005`
  std::string reason;              ///< `0x0006`
  std::uint64_t issued_at = 0;     ///< `0x0007`
  std::uint64_t expire_at = 0;     ///< `0x0008`
  std::string auth_context;        ///< `0x0009`
  std::uint8_t force_delete = 0;   ///< `0x000A` 0=隔离优先 1=允许物理删除
  std::string source_url;          ///< `0x000B` 可选复核
};

struct UVPP_API DeleteBlockCommandResponse {
  std::string command_id;          ///< `0x0001`
  Digest file_id_sha256{};            ///< `0x0002`
  std::uint32_t block_id = 0;      ///< `0x0003`
  std::uint8_t succeeded = 0;      ///< `0x0004`
  std::uint8_t result = 0;         ///< `0x0005`
  std::optional<Digest> before_hash;  ///< `0x0006`
  std::string message;             ///< `0x0007`
  std::optional<std::uint64_t> finished_at;  ///< `0x0008`
};

UVPP_API Result<std::vector<std::uint8_t>> EncodeDeleteBlockCommandRequest(
    const DeleteBlockCommandRequest& request);
UVPP_API Result<DeleteBlockCommandRequest> DecodeDeleteBlockCommandRequest(
    std::span<const std::uint8_t> payload);
UVPP_API Result<std::vector<std::uint8_t>> EncodeDeleteBlockCommandResponse(
    const DeleteBlockCommandResponse& response);
UVPP_API Result<DeleteBlockCommandResponse> DecodeDeleteBlockCommandResponse(
    std::span<const std::uint8_t> payload);

/// 节点本地对命令的观察。
struct UVPP_API DeleteLocalView {
  bool block_found = false;
  Digest local_hash{};  ///< 操作前重新计算的本地 hash
};

/// 命令执行前的完整判定。
///
/// 顺序：`auth` → 过期 → 本地有没有 → SourceUrl 复核 → 本地 hash 比对。
/// `auth_ok` 由调用方验证签名后给出（`false` → `kAuthError`）。
///
/// `force_delete` 只影响「确实该删」那一条的取值：`true` → `kDeleted`，
/// `false` → `kQuarantined`（v1 默认隔离，不物理删）。
///
/// 幂等性：重复执行同一条命令时，第一次已把错误数据挪走，第二次走到 `kNotFound`
/// （仍是 `Succeeded=1`）——不会去动后来部署的正确数据。
UVPP_API DeleteResult DecideDelete(const DeleteBlockCommandRequest& request,
                                   const DeleteLocalView& local, bool auth_ok,
                                   std::int64_t now_unix);

/// 由判定结果生成响应：`succeeded = DeleteSucceeded(result)`，其余字段从请求原样回填。
UVPP_API DeleteBlockCommandResponse BuildDeleteResponse(const DeleteBlockCommandRequest& request,
                                                        DeleteResult result,
                                                        const DeleteLocalView& local,
                                                        const std::string& message,
                                                        std::int64_t now_unix);

/// 响应自洽性检查：`result ∈ 0..7`，且 `succeeded == DeleteSucceeded(result)`，否则 `UV_EPROTO`。
UVPP_API Result<void> ValidateDeleteResponse(const DeleteBlockCommandResponse& response);

/// 源站复核：请求带了 `SourceUrl` 时重算 `SHA256(file_id)` 并比对 `FileIdSha256`。
/// 空 `source_url` → 跳过（返回 OK）。无法解析的 URL 按 `UV_EINVAL` 拒绝。
UVPP_API Result<void> VerifyDeleteSourceUrl(const DeleteBlockCommandRequest& request);

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp

#endif  // UVPP_PCDN_RESOURCE_DATA_PLANE_H_
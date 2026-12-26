// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#ifndef UVPP_PCDN_RESOURCE_FILE_ID_H_
#define UVPP_PCDN_RESOURCE_FILE_ID_H_

/// @file file_id.h
/// @brief 资源身份 `file_id_rule_v1`：`file_id = host + path`，`file_id_sha256 = SHA256(file_id)`。
///
/// **scheme 不参与身份**（任务书 §2.2）：`http://a.com/x` 与 `https://a.com/x` 是同一个资源，
/// 共用同一个 `file_id_sha256` 和同一套 block 索引。
///
/// 这条规则的代价必须讲清楚，否则接入方一定会踩：
///
/// * 正确性前提从协议转移到了**接入层**——两种 scheme 必须返回同一份文件字节。
///   做不到就只允许一种 scheme，或给不同内容用不同 path。协议层无法校验这件事，
///   因为 `file_id` 里根本没有 scheme。
/// * 实际下载用哪个 scheme 只能来自 `ResourceCatalog` 保存的 `source_url`；
///   **任何"从 file_id 反推 scheme"的代码都是错的**。
/// * query 不参与身份，但常常是源站下载必需的参数（签名 URL 就是），
///   所以原始完整 URL 必须留在 PostgreSQL，不能只靠 `file_id` 回源。
///
/// 归一化规则（逐条对应任务书 §2.2 的 12 步，可测）：
///
/// | 输入 | 输出 | 规则 |
/// | --- | --- | --- |
/// | `HTTPS://Example.COM/a/b?x=1#s` | `example.com/a/b` | scheme 校验后丢弃、host 转小写、去 query/fragment |
/// | `http://a.com:80/x` | `a.com/x` | 默认端口删除 |
/// | `http://a.com:8080/x` | 错误 `UV_EINVAL` | 非默认端口 v1 直接报错，不静默 |
/// | `http://user:pw@a.com/x` | 错误 `UV_EINVAL` | userinfo 直接报错 |
/// | `http://a.com/a//b/` | `a.com/a//b/` | 不合并斜杠、不动末尾斜杠 |
/// | `http://a.com/%E4%B8%AD` | `a.com/%E4%B8%AD` | 不 decode、不 re-encode |
///
/// @code
/// auto id = uvpp::pcdn::resource::BuildFileId("https://Example.COM/a/b?x=1");
/// if (!id) co_return Error(id.error());
/// id->file_id;   // "example.com/a/b"
/// id->digest;    // 32 字节 SHA-256
/// @endcode

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>

namespace uvpp {
namespace pcdn {
namespace resource {

/// `file_id_sha256` / `block_sha256` 的固定宽度：32 字节原始二进制，**不是十六进制文本**。
inline constexpr std::size_t kDigestBytes = 32;
using Digest = std::array<std::uint8_t, kDigestBytes>;

/// 归一化结果。`scheme` / `host` 单独留出来只用于"该用哪个 scheme 去下载"的决策与审计，
/// **它们不参与 `file_id`**。
struct UVPP_API FileIdentity {
  /// `host + path`，UTF-8 原始字节，即 `file_id`。
  std::string file_id;
  /// `SHA256(file_id)`。
  Digest digest{};
  /// 小写 scheme（`http` / `https`），仅供调用方选择下载方式。
  std::string scheme;
  /// 小写 host（IPv6 保留方括号），不含端口。
  std::string host;
};

/// 解析并归一化 URL，返回 `file_id` 与其摘要。
///
/// 错误一律是 `UV_EINVAL`：这不是线上数据损坏，而是调用方给了不该给的东西
/// （空串、非 http/https、userinfo、非默认端口、空 host）。
UVPP_API Result<FileIdentity> BuildFileId(std::string_view url);

/// 对已归一化的 `file_id` 求摘要。热路径上不要反复对同一个 `file_id` 求摘要——调用方缓存。
UVPP_API Result<Digest> FileIdSha256(std::string_view file_id);

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp

#endif  // UVPP_PCDN_RESOURCE_FILE_ID_H_

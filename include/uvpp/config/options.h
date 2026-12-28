// uvpp - config::ConfigOptions：配置中心的硬上限与键空间。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>

#include <cstddef>
#include <string>

namespace uvpp {
namespace config {

/// 键与文档的硬上限。超限一律 `UV_ENAMETOOLONG` / `UV_EMSGSIZE`，不做静默截断：
/// 配置被截断会以"某个长度之后的行为不对"的形式出现在线上，比直接拒绝难查得多。
inline constexpr std::size_t kMaxNamespaceLength = 64;
inline constexpr std::size_t kMaxKeyLength = 128;
inline constexpr std::size_t kMaxDocBytes = 256 * 1024;
inline constexpr std::size_t kMaxEntriesPerPublish = 1024;

struct UVPP_API ConfigOptions {
  /// 键前缀：`{key_prefix}:rev:{ns}` / `{key_prefix}:doc:{ns}:{key}` /
  /// `{key_prefix}:chan:{ns}`。
  std::string key_prefix = "uvpp:config";
  /// 订阅上限（每进程）。
  std::size_t max_subscribers = 256;
  /// `Fetch` 缺省批量。
  std::size_t fetch_batch = 1000;

  /// 校验失败的信息不抛异常，返回错误码；`Validate` 只检查选项自身是否可成立。
  Result<void> Validate() const;
};

}  // namespace config
}  // namespace uvpp

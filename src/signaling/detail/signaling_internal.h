// uvpp - signaling 各业务线共用的内部小工具（不进安装树）。
//
// SPDX-License-Identifier: MIT

#ifndef UVPP_SRC_SIGNALING_INTERNAL_H_
#define UVPP_SRC_SIGNALING_INTERNAL_H_

#include <optional>
#include <utility>

#include <uvpp/signaling/signaling.h>

namespace uvpp {
namespace signaling {
namespace internal {

/// 把「旧式」的 `Result<optional<Message>>` 翻译成 `ServiceReply`。
///
/// 为什么留着旧式返回值：`OnQuery`/`OnDelta` 这类内部处理器有 3~6 个返回点，
/// 全部改签名只会制造 diff，不会让语义更清楚——**协议边界只有一个**，就是
/// `Handle`。所以三态只在 `Handle` 这一层表达，内部仍用"有值 = 回这条，
/// 空 = 我不处理"。异步业务线（协商）不用这个助手，它直接返回 `Deferred()`。
inline Result<ServiceReply> AsServiceReply(Result<std::optional<Message>> inner) {
  if (!inner) {
    return Error(inner.error());
  }
  if (!inner->has_value()) {
    return ServiceReply::Ignored();
  }
  return ServiceReply::Of(std::move(**inner));
}

}  // namespace internal
}  // namespace signaling
}  // namespace uvpp

#endif  // UVPP_SRC_SIGNALING_INTERNAL_H_

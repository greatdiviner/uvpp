// uvpp - 内部日志热路径快速分发（非公开 ABI）。
// SPDX-License-Identifier: MIT
#pragma once

#include <uvpp/observability/log.h>

namespace uvpp {
namespace log {

// 内部热路径 TLS：ELF 平台使用 initial-exec，直接以线程指针偏移访问，
// 避免每次日志都走 __tls_get_addr 动态解析（PIC 库默认会生成该调用）。
#if defined(__ELF__) && (defined(__GNUC__) || defined(__clang__))
#define UVPP_LOG_TLS __attribute__((tls_model("initial-exec")))
#else
#define UVPP_LOG_TLS
#endif

namespace detail {

enum class FastKind : unsigned char { kNone = 0, kFile = 1, kConsole = 2 };
struct FastWriteEntry {
  void* ctx = nullptr;
  FastKind kind = FastKind::kNone;
};
void RegisterFastSink(const Sink* sink, void* ctx, FastKind kind) noexcept;
void UnregisterFastSink(const Sink* sink) noexcept;
FastWriteEntry LookupFastSink(Sink* sink) noexcept;
std::uint64_t FastSinkGeneration() noexcept;

void FastStatAdd(Logger* logger, bool ok) noexcept;
void FastStatCollect(Logger* logger, Stats* out) noexcept;
void FastStatReset(Logger* logger) noexcept;
void FastStatDetach(Logger* logger) noexcept;

}  // namespace detail
}  // namespace log
}  // namespace uvpp

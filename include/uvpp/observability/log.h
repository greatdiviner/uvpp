// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp {
namespace log {

/// 日志级别（与常见日志库的递增顺序一致）。
enum class Level : int {
  kTrace = 0,
  kDebug = 1,
  kInfo = 2,
  kWarn = 3,
  kError = 4,
  kFatal = 5,
};

UVPP_API const char* LevelName(Level level) noexcept;

/// 一条日志记录。`tag`/`message` 只在 `Sink::Write` 同步调用期间有效，Sink 若需异步
/// 保存必须自行拷贝。
struct Record {
  Level level = Level::kInfo;
  std::uint64_t timestamp_ns = 0;  ///< Unix epoch 纳秒
  std::uint64_t thread_id = 0;
  const char* tag = nullptr;
  std::string_view message;
};

/// uvpp 统一日志出口回调接口：外部业务实现它即可替换日志后端，调用点不变。
/// `Write` 返回 0 表示成功；其他值按错误码计数并降级，不向业务传播异常。
class UVPP_API Sink {
 public:
  virtual ~Sink() = default;
  virtual int Write(const Record& record) noexcept = 0;
};

struct Stats {
  std::uint64_t written = 0;   ///< 成功交给 Sink 的条数
  std::uint64_t filtered = 0;  ///< 低于级别被过滤的条数
  std::uint64_t no_sink = 0;   ///< 未安装 Sink 的条数
  std::uint64_t failed = 0;    ///< Sink 返回非 0 的条数
};

/// 进程内日志器：持有可替换 Sink + 最低级别 + 统计。热路径仅原子读，不加锁。
class UVPP_API Logger {
 public:
  explicit Logger(Level min_level = Level::kInfo, Sink* sink = nullptr) noexcept;

  Logger(const Logger&) = delete;
  Logger& operator=(const Logger&) = delete;

  /// 替换后端（传 nullptr 表示静默丢弃）；线程安全。
  void SetSink(Sink* sink) noexcept;
  Sink* sink() const noexcept;
  void SetLevel(Level min_level) noexcept;
  Level level() const noexcept;
  bool Enabled(Level level) const noexcept;

  /// 写入一条日志；返回 0 表示已写入或按策略过滤/无 Sink，Sink 失败返回其错误码。
  int Log(Level level, std::string_view tag, std::string_view message) noexcept;

  int Trace(std::string_view tag, std::string_view message) noexcept {
    return Log(Level::kTrace, tag, message);
  }
  int Debug(std::string_view tag, std::string_view message) noexcept {
    return Log(Level::kDebug, tag, message);
  }
  int Info(std::string_view tag, std::string_view message) noexcept {
    return Log(Level::kInfo, tag, message);
  }
  int Warn(std::string_view tag, std::string_view message) noexcept {
    return Log(Level::kWarn, tag, message);
  }
  int Error(std::string_view tag, std::string_view message) noexcept {
    return Log(Level::kError, tag, message);
  }
  int Fatal(std::string_view tag, std::string_view message) noexcept {
    return Log(Level::kFatal, tag, message);
  }

  Stats stats() const noexcept;
  void ResetStats() noexcept;

 private:
  std::atomic<int> level_;
  std::atomic<Sink*> sink_;
  std::atomic<std::uint64_t> written_{0};
  std::atomic<std::uint64_t> filtered_{0};
  std::atomic<std::uint64_t> no_sink_{0};
  std::atomic<std::uint64_t> failed_{0};
};

/// 默认日志器（uvpp 内部统一使用 `log::Default()` / 便捷函数）。
UVPP_API Logger& Default() noexcept;

inline void SetSink(Sink* sink) noexcept { Default().SetSink(sink); }
inline void SetLevel(Level level) noexcept { Default().SetLevel(level); }
inline int Log(Level level, std::string_view tag, std::string_view message) noexcept {
  return Default().Log(level, tag, message);
}
inline int Trace(std::string_view tag, std::string_view message) noexcept {
  return Default().Trace(tag, message);
}
inline int Debug(std::string_view tag, std::string_view message) noexcept {
  return Default().Debug(tag, message);
}
inline int Info(std::string_view tag, std::string_view message) noexcept {
  return Default().Info(tag, message);
}
inline int Warn(std::string_view tag, std::string_view message) noexcept {
  return Default().Warn(tag, message);
}
inline int Error(std::string_view tag, std::string_view message) noexcept {
  return Default().Error(tag, message);
}
inline int Fatal(std::string_view tag, std::string_view message) noexcept {
  return Default().Fatal(tag, message);
}

/// 线程安全的内存 Sink：拷贝保存所有记录，便于测试与本地诊断。
struct StoredRecord {
  Level level = Level::kInfo;
  std::uint64_t timestamp_ns = 0;
  std::uint64_t thread_id = 0;
  std::string tag;
  std::string message;
};

class UVPP_API MemorySink : public Sink {
 public:
  int Write(const Record& record) noexcept override;
  std::vector<StoredRecord> records() const;
  std::size_t size() const;
  void Clear();

 private:
  mutable std::mutex mutex_;
  std::vector<StoredRecord> records_;
};

/// 可选 Mars xlog 适配组件。默认构型 `UVPP_HAS_MARS_XLOG=0`，核心不链接 xlog，
/// `Create` 返回 `UV_ENOTSUP`；以 `-DUVPP_LOG_MARS_XLOG=ON` 编译时复用 xlog 的
/// mmap 环形缓冲、zlib/zstd 压缩与崩溃保日志能力，覆盖 Windows/Linux/Android/iOS/macOS。
class UVPP_API MarsXlog : public Sink {
 public:
  struct Options {
    std::string log_dir;    ///< 必填：xlog 日志文件目录
    std::string cache_dir;  ///< 必填：xlog mmap 缓存目录（独立目录，防止 SIGBUS）
    std::string name_prefix = "uvpp";
    std::string pub_key;
    Level min_level = Level::kDebug;
    bool sync_mode = false;     ///< false=异步（默认，生产推荐），true=同步
    bool compress = true;       ///< true=zlib 压缩，false=zstd（取决于 xlog 构建）
    int compress_level = 6;
    int cache_days = 0;         ///< 0 表示使用 xlog 默认策略
    std::uint64_t max_file_size = 0;  ///< 0 表示不按大小切分
    long max_alive_seconds = 0;       ///< 0 表示使用 xlog 默认保留期
    bool console = false;
  };

  static Result<std::unique_ptr<MarsXlog>> Create(const Options& options);
  ~MarsXlog() override;

  MarsXlog(const MarsXlog&) = delete;
  MarsXlog& operator=(const MarsXlog&) = delete;

  int Write(const Record& record) noexcept override;
  void Flush() noexcept;
  void Close() noexcept;

  /// 当前二进制是否编译进了 Mars xlog 适配。
  static bool available() noexcept;

 private:
  struct Impl;
  explicit MarsXlog(std::unique_ptr<Impl> impl) noexcept;
  std::unique_ptr<Impl> impl_;
};

}  // namespace log
}  // namespace uvpp

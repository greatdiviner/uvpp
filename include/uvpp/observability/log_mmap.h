// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/observability/log.h>
#include <uvpp/core/result.h>

#include <uvpp/observability/log_sinks.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace uvpp {
namespace log {

struct MmapSinkStats {
  std::uint64_t frames_enqueued = 0;   ///< 成功写入 mmap 环形缓冲的日志条数
  std::uint64_t frames_flushed = 0;    ///< 成功刷入归档文本文件的日志条数
  std::uint64_t frames_dropped_full = 0;  ///< 环形缓冲满而丢弃的条数
  std::uint64_t frames_dropped_io = 0;    ///< mmap/磁盘错误而丢弃的条数
  std::uint64_t fallback_writes = 0;   ///< 降级交给兜底 Sink 的条数
  std::uint64_t flushes = 0;           ///< Flush 调用次数
  std::uint64_t archive_rolls = 0;     ///< 日志文件滚动次数
  std::uint64_t recovered_frames = 0;  ///< 启动时从 mmap 残留恢复的条数
  std::uint64_t io_errors = 0;         ///< 写归档/映射错误次数
  std::uint64_t archive_bytes = 0;     ///< 累计写入归档的字节数
};

/// 自研 mmap 环形缓冲日志插件（借鉴 xlog 思路，零 Mars 依赖）。
///
/// 内存映射文件布局：固定 4 KiB 头（magic/version/ring_size/write_pos/flushed_pos）
/// + `ring_bytes` 环形数据区。写入路径把二进制日志帧（长度 + FNV 校验 + 字段）写入环形
/// 缓冲并返回，不做磁盘 IO；后台线程或 `Flush()` 把未刷新的帧解析成文本行追加到
/// `<log_dir>/<name_prefix>_<yyyymmdd>_<seq>.log`，支持按大小/日期滚动与保留清理。
/// 进程异常退出后，下次 `Create()` 会扫描 mmap 中已写未刷的帧并恢复到归档文件。
/// 缓冲满/IO 失败时计数并按需降级到 `Options::fallback`，不阻塞业务、不改变业务错误码。
class UVPP_API MmapSink : public Sink {
 public:
  struct Options {
    std::string log_dir;    ///< 必填：归档文本日志目录
    std::string cache_dir;  ///< mmap 文件目录；空则使用 log_dir
    std::string name_prefix = "uvpp";
    Level level = Level::kTrace;                 ///< Sink 级最低级别（Logger 级别之外再过滤一层）
    std::vector<std::string> tag_prefixes;       ///< 空 = 全部；否则 tag 命中任一前缀才写入
    std::uint64_t ring_bytes = 1024 * 1024;      ///< 环形缓冲大小（最小 1 KiB）
    std::uint64_t max_file_bytes = 8 * 1024 * 1024;  ///< 单归档文件大小上限；0 不按大小切分
    std::uint32_t max_keep_files = 8;            ///< 保留最近文件数；0 不限
    std::uint32_t max_keep_days = 7;             ///< 保留天数；0 不限
    std::chrono::milliseconds flush_interval{500};  ///< 后台刷盘间隔；0 关闭后台线程，仅手动 Flush
    bool sync_flush = false;          ///< true：每次 Flush 后 msync 同步落盘
    bool prefault = true;             ///< true：Create 时预热环形区页表，避免首批写入触发大量缺页
    Sink* fallback = nullptr;         ///< 降级兜底 Sink（可选，不转移所有权）
    /// 平铺配额布局（v5.86+）：为 true 时归档文本不再用 `<name_prefix>_<date>_<seq>.log`，
    /// 而是委托 FlatFileSink 写入 `<module>.<process>.<yyyymmdd>.<seq>.log` 平铺文件，
    /// 并按 `quota_bytes` / `max_archives` 压缩归档（`max_keep_files` / `max_keep_days` 不再生效）。
    bool flat_layout = false;
    std::string module;         ///< 平铺模式模块名；空 = name_prefix
    std::string process;        ///< 平铺模式进程名；空 = 创建时的 ProcessName()
    std::uint64_t quota_bytes = 3u << 20;   ///< 平铺模式活跃 .log 总配额；0 = 不限
    bool compress_old = true;   ///< 平铺模式超配额压缩旧文件；false = 直接删除
    ArchiveFormat archive_format = ArchiveFormat::kZip;  ///< 平铺模式归档格式
    std::size_t max_archives = 0;  ///< 平铺模式归档保留上限；0 = 不限
    bool async_compress = true;    ///< 平铺模式异步压缩（同 FlatFileSink::Options）
  };

  static Result<std::unique_ptr<MmapSink>> Create(const Options& options);
  ~MmapSink() override;

  MmapSink(const MmapSink&) = delete;
  MmapSink& operator=(const MmapSink&) = delete;

  int Write(const Record& record) noexcept override;
  /// 同步把环形缓冲中尚未刷新的帧追加到归档文本文件；成功返回 0，IO 错误返回负值。
  int Flush() noexcept;
  /// 停止后台线程、最后一次 Flush 并解除映射；可重复调用。
  void Close() noexcept;
  MmapSinkStats stats() const noexcept;
  /// 平铺模式下底层 FlatFileSink 的统计；非平铺模式返回默认值。
  FlatFileSink::Stats flat_stats() const noexcept;
  bool uses_flat_layout() const noexcept;
  /// mmap 文件绝对/拼接路径（诊断用）。
  std::string mmap_path() const;
  static bool available() noexcept;

 private:
  struct Impl;
  explicit MmapSink(std::unique_ptr<Impl> impl) noexcept;
  std::unique_ptr<Impl> impl_;
};

}  // namespace log
}  // namespace uvpp

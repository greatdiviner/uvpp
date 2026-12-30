// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/observability/log_mmap.h>

#include <uv.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#if defined(UVPP_HAS_LOG_MMAP) && UVPP_HAS_LOG_MMAP

namespace uvpp {
namespace log {
namespace {

constexpr std::uint32_t kRingMagic = 0x55564C52u;  // "UVLR"
constexpr std::uint32_t kRingVersion = 1;
constexpr std::uint64_t kHeaderBytes = 4096;
constexpr std::uint32_t kFrameMagic = 0x46524D55u;  // "UVRF"
constexpr std::uint64_t kMinRingBytes = 1024;

struct RingHeader {
  std::uint32_t magic = 0;
  std::uint32_t version = 0;
  std::uint64_t ring_size = 0;
  std::uint64_t write_pos = 0;
  std::uint64_t flushed_pos = 0;
  std::uint64_t reserved = 0;
};

struct FrameHeader {
  std::uint32_t magic = 0;
  std::uint32_t payload_len = 0;
  std::uint32_t checksum = 0;
  std::uint32_t reserved = 0;
};

std::uint32_t Fnv32(const std::uint8_t* data, std::size_t size) noexcept {
  // 64-bit FNV-1a 按 8 字节字推进，再折叠为 32 位：相比逐字节 32 位 FNV
  // 把 76B 帧的 76 次依赖乘法降为约 10 次，且仍能可靠检出任意单字节损坏。
  std::uint64_t h = 1469598103934665603ULL;
  constexpr std::uint64_t kPrime = 1099511628211ULL;
  while (size >= 8) {
    std::uint64_t word = 0;
    std::memcpy(&word, data, sizeof(word));
    h ^= word;
    h *= kPrime;
    data += 8;
    size -= 8;
  }
  while (size-- > 0) {
    h ^= *data++;
    h *= kPrime;
  }
  return static_cast<std::uint32_t>(h ^ (h >> 32));
}

void AppendU16(std::vector<std::uint8_t>* out, std::uint16_t value) {
  out->push_back(static_cast<std::uint8_t>(value & 0xFF));
  out->push_back(static_cast<std::uint8_t>((value >> 8) & 0xFF));
}

void AppendU32(std::vector<std::uint8_t>* out, std::uint32_t value) {
  for (int i = 0; i < 4; ++i) out->push_back(static_cast<std::uint8_t>((value >> (i * 8)) & 0xFF));
}

void AppendU64(std::vector<std::uint8_t>* out, std::uint64_t value) {
  for (int i = 0; i < 8; ++i) out->push_back(static_cast<std::uint8_t>((value >> (i * 8)) & 0xFF));
}

std::uint16_t ReadU16(const std::uint8_t* p) noexcept {
  return static_cast<std::uint16_t>(p[0]) | static_cast<std::uint16_t>(p[1]) << 8;
}

std::uint32_t ReadU32(const std::uint8_t* p) noexcept {
  return static_cast<std::uint32_t>(p[0]) | static_cast<std::uint32_t>(p[1]) << 8 |
         static_cast<std::uint32_t>(p[2]) << 16 | static_cast<std::uint32_t>(p[3]) << 24;
}

std::uint64_t ReadU64(const std::uint8_t* p) noexcept {
  std::uint64_t value = 0;
  for (int i = 0; i < 8; ++i) value |= static_cast<std::uint64_t>(p[i]) << (i * 8);
  return value;
}

std::tm LocalTime(std::time_t value) noexcept {
  std::tm tm{};
#ifdef _WIN32
  localtime_s(&tm, &value);
#else
  localtime_r(&value, &tm);
#endif
  return tm;
}

std::string FormatTimestamp(std::uint64_t timestamp_ns) {
  const std::time_t seconds = static_cast<std::time_t>(timestamp_ns / 1000000000ULL);
  const unsigned millis = static_cast<unsigned>((timestamp_ns % 1000000000ULL) / 1000000ULL);
  const std::tm tm = LocalTime(seconds);
  char time_buf[32] = {};
  if (std::strftime(time_buf, sizeof(time_buf), "%Y-%m-%d %H:%M:%S", &tm) == 0) {
    std::strcpy(time_buf, "1970-01-01 00:00:00");
  }
  char out[48] = {};
  std::snprintf(out, sizeof(out), "%s.%03u", time_buf, millis);
  return std::string(out);
}

void AppendTimestampOut(std::string* out, std::uint64_t timestamp_ns) {
  // 连续日志通常落在同一秒：缓存秒级前缀，只拼毫秒，避免每条 frame 一次
  // localtime_r + strftime + snprintf。
  thread_local std::time_t cached_second = static_cast<std::time_t>(-1);
  thread_local char cached_prefix[32] = {};
  thread_local std::size_t cached_len = 0;
  const std::time_t seconds = static_cast<std::time_t>(timestamp_ns / 1000000000ULL);
  if (seconds != cached_second) {
    const std::tm tm = LocalTime(seconds);
    if (std::strftime(cached_prefix, sizeof(cached_prefix), "%Y-%m-%d %H:%M:%S", &tm) == 0) {
      std::strcpy(cached_prefix, "1970-01-01 00:00:00");
    }
    cached_len = std::strlen(cached_prefix);
    cached_second = seconds;
  }
  const unsigned millis = static_cast<unsigned>((timestamp_ns % 1000000000ULL) / 1000000ULL);
  char tail[5];
  tail[0] = '.';
  tail[1] = static_cast<char>('0' + (millis / 100) % 10);
  tail[2] = static_cast<char>('0' + (millis / 10) % 10);
  tail[3] = static_cast<char>('0' + millis % 10);
  tail[4] = '\0';
  out->append(cached_prefix, cached_len);
  out->append(tail, 4);
}

void AppendUIntOut(std::string* out, std::uint64_t value) {
  char buf[24];
  char* p = buf + sizeof(buf);
  do {
    *--p = static_cast<char>('0' + value % 10);
    value /= 10;
  } while (value != 0);
  out->append(p, static_cast<std::size_t>(buf + sizeof(buf) - p));
}

std::string TodayStamp() {
  const std::tm tm = LocalTime(std::time(nullptr));
  char buf[16] = {};
  std::strftime(buf, sizeof(buf), "%Y%m%d", &tm);
  return std::string(buf);
}

std::size_t WriteUIntChar(char* out, std::uint64_t value) noexcept {
  char tmp[24];
  char* end = tmp + sizeof(tmp);
  char* p = end;
  do {
    *--p = static_cast<char>('0' + value % 10);
    value /= 10;
  } while (value != 0);
  const std::size_t len = static_cast<std::size_t>(end - p);
  std::memcpy(out, p, len);
  return len;
}

std::size_t WriteTimestampChar(char* out, std::uint64_t timestamp_ns) noexcept {
  thread_local std::time_t cached_second = static_cast<std::time_t>(-1);
  thread_local char cached_prefix[32] = {};
  thread_local std::size_t cached_len = 0;
  const std::time_t seconds = static_cast<std::time_t>(timestamp_ns / 1000000000ULL);
  if (seconds != cached_second) {
    const std::tm tm = LocalTime(seconds);
    if (std::strftime(cached_prefix, sizeof(cached_prefix), "%Y-%m-%d %H:%M:%S", &tm) == 0) {
      std::strcpy(cached_prefix, "1970-01-01 00:00:00");
    }
    cached_len = std::strlen(cached_prefix);
    cached_second = seconds;
  }
  std::memcpy(out, cached_prefix, cached_len);
  const unsigned millis = static_cast<unsigned>((timestamp_ns % 1000000000ULL) / 1000000ULL);
  out[cached_len] = '.';
  out[cached_len + 1] = static_cast<char>('0' + (millis / 100) % 10);
  out[cached_len + 2] = static_cast<char>('0' + (millis / 10) % 10);
  out[cached_len + 3] = static_cast<char>('0' + millis % 10);
  return cached_len + 4;
}

// 把一帧格式化为文本行并追加到 out（每帧一次 append，避免多次小 append）。
void AppendFrameLine(std::string* out, std::uint8_t level_byte, std::uint64_t timestamp,
                     std::uint64_t tid, std::string_view tag, std::string_view message) {
  const int level_int = static_cast<int>(level_byte);
  const char* const level_name = LevelName(level_int <= 5 ? static_cast<Level>(level_int) : Level::kInfo);
  const std::size_t level_len = std::strlen(level_name);
  const std::size_t need = 1 + 23 + 2 + level_len + 6 + 20 + 2 + tag.size() + 2 + message.size() + 1;
  char stack_line[512];
  thread_local std::vector<char> heap_line;
  char* line = stack_line;
  if (need > sizeof(stack_line)) {
    heap_line.resize(need);
    line = heap_line.data();
  }
  char* p = line;
  *p++ = '[';
  p += WriteTimestampChar(p, timestamp);
  *p++ = ']';
  *p++ = '[';
  std::memcpy(p, level_name, level_len);
  p += level_len;
  *p++ = ']';
  *p++ = '[';
  static constexpr char kTidPrefix[] = "tid=";
  std::memcpy(p, kTidPrefix, 4);
  p += 4;
  p += WriteUIntChar(p, tid);
  *p++ = ']';
  *p++ = '[';
  if (!tag.empty()) {
    std::memcpy(p, tag.data(), tag.size());
    p += tag.size();
  }
  *p++ = ']';
  *p++ = ' ';
  if (!message.empty()) {
    std::memcpy(p, message.data(), message.size());
    p += message.size();
  }
  *p++ = '\n';
  out->append(line, static_cast<std::size_t>(p - line));
}

struct MappedFile {
  void* address = nullptr;
  std::uint64_t size = 0;
#ifdef _WIN32
  HANDLE file = INVALID_HANDLE_VALUE;
  HANDLE mapping = nullptr;
#else
  int fd = -1;
#endif

  int Open(const std::string& path, std::uint64_t total_size, bool* created) {
    std::error_code ec;
    *created = !std::filesystem::exists(path, ec);
#ifdef _WIN32
    const std::wstring wide(path.begin(), path.end());
    file = ::CreateFileW(wide.c_str(), GENERIC_READ | GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return UV_EIO;
    LARGE_INTEGER size;
    size.QuadPart = static_cast<LONGLONG>(total_size);
    if (!::SetFilePointerEx(file, size, nullptr, FILE_BEGIN) || !::SetEndOfFile(file)) {
      ::CloseHandle(file);
      file = INVALID_HANDLE_VALUE;
      return UV_EIO;
    }
    mapping = ::CreateFileMappingW(file, nullptr, PAGE_READWRITE,
                                   static_cast<DWORD>(total_size >> 32),
                                   static_cast<DWORD>(total_size & 0xFFFFFFFFu), nullptr);
    if (mapping == nullptr) {
      ::CloseHandle(file);
      file = INVALID_HANDLE_VALUE;
      return UV_EIO;
    }
    address = ::MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, static_cast<SIZE_T>(total_size));
    if (address == nullptr) {
      ::CloseHandle(mapping);
      ::CloseHandle(file);
      mapping = nullptr;
      file = INVALID_HANDLE_VALUE;
      return UV_EIO;
    }
#else
    fd = ::open(path.c_str(), O_RDWR | O_CREAT, 0644);
    if (fd < 0) return UV_EIO;
    if (::ftruncate(fd, static_cast<off_t>(total_size)) != 0) {
      ::close(fd);
      fd = -1;
      return UV_EIO;
    }
    address = ::mmap(nullptr, static_cast<std::size_t>(total_size), PROT_READ | PROT_WRITE,
                     MAP_SHARED, fd, 0);
    if (address == MAP_FAILED) {
      address = nullptr;
      ::close(fd);
      fd = -1;
      return UV_EIO;
    }
#endif
    size = total_size;
    return 0;
  }

  int Sync() noexcept {
    if (address == nullptr) return UV_EIO;
#ifdef _WIN32
    return ::FlushViewOfFile(address, static_cast<SIZE_T>(size)) ? 0 : UV_EIO;
#else
    return ::msync(address, static_cast<std::size_t>(size), MS_SYNC) == 0 ? 0 : UV_EIO;
#endif
  }

  void Close() noexcept {
    if (address != nullptr) {
#ifdef _WIN32
      ::UnmapViewOfFile(address);
#else
      ::munmap(address, static_cast<std::size_t>(size));
#endif
      address = nullptr;
    }
#ifdef _WIN32
    if (mapping != nullptr) {
      ::CloseHandle(mapping);
      mapping = nullptr;
    }
    if (file != INVALID_HANDLE_VALUE) {
      ::CloseHandle(file);
      file = INVALID_HANDLE_VALUE;
    }
#else
    if (fd >= 0) {
      ::close(fd);
      fd = -1;
    }
#endif
    size = 0;
  }
};

}  // namespace

struct MmapSink::Impl {
  Options options;
  MappedFile mapping;
  std::uint64_t ring_size = 0;
  std::string mmap_path;
  RingHeader header;

  std::mutex ring_mutex;
  bool closed = false;

  std::mutex flush_mutex;
  std::mutex archive_mutex;
  std::shared_ptr<FlatFileSink> flat_sink;  // 平铺布局时替代旧归档文件
  std::ofstream archive;
  std::filesystem::path current_archive_path;
  std::string current_date;
  std::uint64_t current_file_bytes = 0;
  std::uint64_t next_file_seq = 0;

  std::thread flusher;
  std::mutex cv_mutex;
  std::condition_variable cv;
  bool stop_requested = false;

  std::atomic<std::uint64_t> frames_enqueued{0};
  std::atomic<std::uint64_t> frames_flushed{0};
  std::atomic<std::uint64_t> frames_dropped_full{0};
  std::atomic<std::uint64_t> frames_dropped_io{0};
  std::atomic<std::uint64_t> fallback_writes{0};
  std::atomic<std::uint64_t> flushes{0};
  std::atomic<std::uint64_t> archive_rolls{0};
  std::atomic<std::uint64_t> recovered_frames{0};
  std::atomic<std::uint64_t> io_errors{0};
  std::atomic<std::uint64_t> archive_bytes{0};

  std::uint8_t* data() noexcept {
    return static_cast<std::uint8_t*>(mapping.address) + kHeaderBytes;
  }
  const std::uint8_t* data() const noexcept {
    return static_cast<const std::uint8_t*>(mapping.address) + kHeaderBytes;
  }

  void LoadHeader() {
    std::memcpy(&header, mapping.address, sizeof(header));
    const bool reset = header.magic != kRingMagic || header.version != kRingVersion ||
                       header.ring_size != ring_size || header.write_pos < header.flushed_pos ||
                       header.write_pos - header.flushed_pos > ring_size;
    if (reset) {
      header = RingHeader{};
      header.magic = kRingMagic;
      header.version = kRingVersion;
      header.ring_size = ring_size;
      StoreHeader();
    }
  }

  void StoreHeader() { std::memcpy(mapping.address, &header, sizeof(header)); }

  std::string ArchivePrefix() const { return options.name_prefix + "_"; }

  std::filesystem::path BuildArchivePath(const std::string& date) const {
    char suffix[32] = {};
    std::snprintf(suffix, sizeof(suffix), "_%06llu.log",
                  static_cast<unsigned long long>(next_file_seq));
    return std::filesystem::path(options.log_dir) /
           (options.name_prefix + "_" + date + suffix);
  }

  void CleanupArchives() {
    namespace fs = std::filesystem;
    std::error_code ec;
    struct Entry {
      fs::file_time_type time;
      fs::path path;
    };
    std::vector<Entry> entries;
    const std::string prefix = ArchivePrefix();
    fs::directory_iterator it(fs::path(options.log_dir), ec);
    if (!ec) {
      const fs::directory_iterator end;
      for (; it != end && !ec; it.increment(ec)) {
        std::error_code status_ec;
        if (!it->is_regular_file(status_ec)) continue;
        const std::string name = it->path().filename().string();
        if (name.rfind(prefix, 0) != 0 || it->path().extension() != ".log") continue;
        if (it->path() == current_archive_path) continue;
        std::error_code time_ec;
        const auto lwt = it->last_write_time(time_ec);
        if (time_ec) continue;
        entries.push_back(Entry{lwt, it->path()});
      }
    }
    std::sort(entries.begin(), entries.end(),
              [](const Entry& a, const Entry& b) { return a.time < b.time; });
    if (options.max_keep_days > 0) {
      const auto cutoff = fs::file_time_type::clock::now() -
                          std::chrono::hours(24LL * options.max_keep_days);
      auto keep_it = entries.begin();
      for (auto e = entries.begin(); e != entries.end(); ++e) {
        if (e->time < cutoff) {
          std::error_code remove_ec;
          fs::remove(e->path, remove_ec);
        } else {
          *keep_it++ = std::move(*e);
        }
      }
      entries.erase(keep_it, entries.end());
    }
    if (options.max_keep_files > 0) {
      const std::size_t allowed_others = options.max_keep_files > 0 ? options.max_keep_files - 1 : 0;
      while (entries.size() > allowed_others) {
        std::error_code remove_ec;
        fs::remove(entries.front().path, remove_ec);
        entries.erase(entries.begin());
      }
    }
  }

  int OpenArchive() {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::create_directories(options.log_dir, ec);
    if (ec) return UV_EIO;
    const std::string date = TodayStamp();
    if (next_file_seq == 0) {
      fs::directory_iterator it(fs::path(options.log_dir), ec);
      if (!ec) {
        const fs::directory_iterator end;
        const std::string prefix = ArchivePrefix();
        for (; it != end && !ec; it.increment(ec)) {
          std::error_code status_ec;
          if (!it->is_regular_file(status_ec)) continue;
          const std::string name = it->path().filename().string();
          if (name.rfind(prefix, 0) != 0 || it->path().extension() != ".log") continue;
          const auto dot = name.rfind(".log");
          const auto last_us = name.rfind('_', dot);
          if (last_us == std::string::npos || last_us + 1 >= dot) continue;
          std::uint64_t seq = 0;
          bool ok = true;
          for (std::size_t i = last_us + 1; i < dot; ++i) {
            if (name[i] < '0' || name[i] > '9') {
              ok = false;
              break;
            }
            seq = seq * 10 + static_cast<std::uint64_t>(name[i] - '0');
          }
          if (ok && seq >= next_file_seq) next_file_seq = seq + 1;
        }
      }
    }
    current_archive_path = BuildArchivePath(date);
    current_date = date;
    archive.open(current_archive_path, std::ios::binary | std::ios::app);
    if (!archive.is_open()) return UV_EIO;
    current_file_bytes = 0;
    std::error_code size_ec;
    const auto size = fs::file_size(current_archive_path, size_ec);
    if (!size_ec) current_file_bytes = static_cast<std::uint64_t>(size);
    CleanupArchives();
    return 0;
  }

  int RollArchive() {
    if (archive.is_open()) {
      archive.flush();
      archive.close();
    }
    ++next_file_seq;
    const int rc = OpenArchive();
    if (rc == 0) archive_rolls.fetch_add(1, std::memory_order_relaxed);
    return rc;
  }

  int AppendToArchive(const std::string& text, std::uint64_t frame_count) {
    if (text.empty()) return 0;
    std::lock_guard<std::mutex> archive_lock(archive_mutex);
    if (flat_sink != nullptr) {
      const std::uint64_t before_rolls = flat_sink->stats().rotated;
      const int rc = flat_sink->AppendText(text);
      const std::uint64_t after_rolls = flat_sink->stats().rotated;
      if (rc != 0) {
        io_errors.fetch_add(1, std::memory_order_relaxed);
        frames_dropped_io.fetch_add(frame_count, std::memory_order_relaxed);
        return rc;
      }
      archive_bytes.fetch_add(text.size(), std::memory_order_relaxed);
      if (after_rolls > before_rolls) {
        archive_rolls.fetch_add(after_rolls - before_rolls, std::memory_order_relaxed);
      }
      frames_flushed.fetch_add(frame_count, std::memory_order_relaxed);
      return 0;
    }
    const std::string date = TodayStamp();
    if (!archive.is_open()) {
      const int rc = OpenArchive();
      if (rc != 0) {
        io_errors.fetch_add(1, std::memory_order_relaxed);
        return rc;
      }
    } else if (date != current_date) {
      const int rc = RollArchive();
      if (rc != 0) {
        io_errors.fetch_add(1, std::memory_order_relaxed);
        return rc;
      }
    }
    // 绝大多数 Flush 的整批文本不会越过文件上限：一次 write 写完，避免逐行
    // find + write + 计数；只有超过上限时才走逐行精确滚动路径。
    if (options.max_file_bytes == 0 || current_file_bytes + text.size() <= options.max_file_bytes) {
      archive.write(text.data(), static_cast<std::streamsize>(text.size()));
      if (!archive.good()) {
        archive.clear();
        io_errors.fetch_add(1, std::memory_order_relaxed);
        frames_dropped_io.fetch_add(frame_count, std::memory_order_relaxed);
        return UV_EIO;
      }
      current_file_bytes += text.size();
      archive_bytes.fetch_add(text.size(), std::memory_order_relaxed);
      archive.flush();
      frames_flushed.fetch_add(frame_count, std::memory_order_relaxed);
      return 0;
    }
    // 按行写入并在每行前检查大小上限：一批待刷帧可能包含多行，若整批一次
    // write 就无法按 max_file_bytes 精确滚动。
    std::size_t offset = 0;
    while (offset < text.size()) {
      const std::size_t newline = text.find('\n', offset);
      const std::size_t end = newline == std::string::npos ? text.size() : newline + 1;
      const std::size_t length = end - offset;
      if (options.max_file_bytes > 0 && current_file_bytes > 0 &&
          current_file_bytes + length > options.max_file_bytes) {
        const int rc = RollArchive();
        if (rc != 0) {
          io_errors.fetch_add(1, std::memory_order_relaxed);
          frames_dropped_io.fetch_add(frame_count, std::memory_order_relaxed);
          return rc;
        }
      }
      archive.write(text.data() + offset, static_cast<std::streamsize>(length));
      if (!archive.good()) {
        archive.clear();
        io_errors.fetch_add(1, std::memory_order_relaxed);
        frames_dropped_io.fetch_add(frame_count, std::memory_order_relaxed);
        return UV_EIO;
      }
      current_file_bytes += length;
      archive_bytes.fetch_add(length, std::memory_order_relaxed);
      offset = end;
    }
    archive.flush();
    frames_flushed.fetch_add(frame_count, std::memory_order_relaxed);
    return 0;
  }

  std::pair<std::string, std::uint64_t> ParseFrames(const std::vector<std::uint8_t>& bytes) const {
    std::string out;
    out.reserve(bytes.size() * 2 + 64);
    std::uint64_t frames = 0;
    std::size_t offset = 0;
    while (offset + sizeof(FrameHeader) <= bytes.size()) {
      FrameHeader fh{};
      std::memcpy(&fh, bytes.data() + offset, sizeof(fh));
      if (fh.magic != kFrameMagic) break;
      const std::size_t payload_start = offset + sizeof(FrameHeader);
      if (fh.payload_len < 1 + 8 + 8 + 2 + 4 || payload_start + fh.payload_len > bytes.size()) break;
      const std::uint8_t* payload = bytes.data() + payload_start;
      if (Fnv32(payload, fh.payload_len) != fh.checksum) break;
      const std::uint8_t level = payload[0];
      const std::uint64_t timestamp = ReadU64(payload + 1);
      const std::uint64_t tid = ReadU64(payload + 9);
      const std::uint16_t tag_len = ReadU16(payload + 17);
      const std::uint32_t msg_len = ReadU32(payload + 19);
      const std::size_t fixed = 23;
      if (fixed + tag_len + msg_len != fh.payload_len) break;
      const std::string_view tag(reinterpret_cast<const char*>(payload + fixed), tag_len);
      const std::string_view message(reinterpret_cast<const char*>(payload + fixed + tag_len), msg_len);
      out += '[';
      AppendTimestampOut(&out, timestamp);
      out += "][";
      const int level_int = static_cast<int>(level);
      out += LevelName(level_int <= 5 ? static_cast<Level>(level_int) : Level::kInfo);
      out += "][tid=";
      AppendUIntOut(&out, tid);
      out += "][";
      out.append(tag.data(), tag.size());
      out += "] ";
      out.append(message.data(), message.size());
      out += '\n';
      ++frames;
      offset = payload_start + fh.payload_len;
    }
    return {out, frames};
  }

  std::vector<std::uint8_t> CopyPendingLocked(std::uint64_t* snapshot_write) const {
    *snapshot_write = header.write_pos;
    const std::uint64_t pending = header.write_pos - header.flushed_pos;
    std::vector<std::uint8_t> bytes;
    if (pending == 0) return bytes;
    bytes.resize(static_cast<std::size_t>(pending));
    std::uint64_t pos = header.flushed_pos;
    std::size_t copied = 0;
    while (copied < bytes.size()) {
      const std::uint64_t offset = pos % ring_size;
      const std::size_t chunk = static_cast<std::size_t>(
          std::min<std::uint64_t>(ring_size - offset, bytes.size() - copied));
      std::memcpy(bytes.data() + copied, data() + offset, chunk);
      copied += chunk;
      pos += chunk;
    }
    return bytes;
  }

  // 从环形缓冲读取一段连续字节（支持跨回绕），不整体复制待刷区域。
  void ReadRing(std::uint64_t pos, std::uint8_t* dst, std::size_t len) const noexcept {
    const std::uint8_t* ring = data();
    const std::uint64_t offset = pos % ring_size;
    const std::size_t first = static_cast<std::size_t>(
        std::min<std::uint64_t>(ring_size - offset, len));
    std::memcpy(dst, ring + offset, first);
    if (first < len) std::memcpy(dst + first, ring, len - first);
  }

  const std::uint8_t* RingSlice(std::uint64_t pos, std::size_t len,
                                std::vector<std::uint8_t>* scratch,
                                std::uint8_t* header_out) const noexcept {
    const std::uint8_t* ring = data();
    const std::uint64_t offset = pos % ring_size;
    if (offset + len <= ring_size) return ring + offset;
    scratch->resize(len);
    ReadRing(pos, scratch->data(), len);
    (void)header_out;
    return scratch->data();
  }

  // 调用方必须持有 flush_mutex；不检查 closed，供 Close 最后排空使用。
  int DrainPending() noexcept {
    std::uint64_t snapshot = 0;
    std::uint64_t start = 0;
    {
      std::lock_guard<std::mutex> ring_lock(ring_mutex);
      if (mapping.address == nullptr) return 0;
      snapshot = header.write_pos;
      start = header.flushed_pos;
    }
    const std::uint64_t pending = snapshot > start ? snapshot - start : 0;
    if (pending == 0) return 0;

    // 流式解析：直接在 mmap 环形区上校验并按 256 KiB 分块格式化写出，
    // 避免复制整段 pending（例如 15 MB）再构造整份输出字符串带来的多次大内存分配。
    std::string chunk;
    chunk.reserve(256 * 1024);
    std::uint64_t chunk_frames = 0;
    std::uint64_t consumed = 0;
    int rc = 0;
    std::vector<std::uint8_t> scratch;
    while (consumed + sizeof(FrameHeader) <= pending) {
      FrameHeader fh{};
      ReadRing(start + consumed, reinterpret_cast<std::uint8_t*>(&fh), sizeof(fh));
      if (fh.magic != kFrameMagic) break;
      const std::size_t payload_start = static_cast<std::size_t>(consumed + sizeof(FrameHeader));
      if (fh.payload_len < 23 || payload_start + fh.payload_len > pending) break;
      const std::uint8_t* payload = RingSlice(start + payload_start, fh.payload_len, &scratch, nullptr);
      if (Fnv32(payload, fh.payload_len) != fh.checksum) break;
      const std::uint8_t level = payload[0];
      const std::uint64_t timestamp = ReadU64(payload + 1);
      const std::uint64_t tid = ReadU64(payload + 9);
      const std::uint16_t tag_len = ReadU16(payload + 17);
      const std::uint32_t msg_len = ReadU32(payload + 19);
      const std::size_t fixed = 23;
      if (fixed + tag_len + msg_len != fh.payload_len) break;
      const std::string_view tag(reinterpret_cast<const char*>(payload + fixed), tag_len);
      const std::string_view message(reinterpret_cast<const char*>(payload + fixed + tag_len), msg_len);
      AppendFrameLine(&chunk, level, timestamp, tid, tag, message);
      ++chunk_frames;
      consumed = payload_start + fh.payload_len;
      if (chunk.size() >= 256 * 1024) {
        rc = AppendToArchive(chunk, chunk_frames);
        if (rc != 0) break;
        chunk.clear();
        chunk_frames = 0;
      }
    }
    if (rc == 0 && !chunk.empty()) rc = AppendToArchive(chunk, chunk_frames);
    if (rc != 0) return rc;
    {
      std::lock_guard<std::mutex> ring_lock(ring_mutex);
      if (header.flushed_pos < snapshot) header.flushed_pos = snapshot;
      StoreHeader();
    }
    if (options.sync_flush) {
      const int sync_rc = mapping.Sync();
      if (sync_rc != 0) {
        io_errors.fetch_add(1, std::memory_order_relaxed);
        return sync_rc;
      }
    }
    return 0;
  }

  int FlushInternal() noexcept {
    std::lock_guard<std::mutex> flush_lock(flush_mutex);
    {
      std::lock_guard<std::mutex> ring_lock(ring_mutex);
      if (closed) return UV_EBADF;
    }
    flushes.fetch_add(1, std::memory_order_relaxed);
    return DrainPending();
  }

  int RecoverPending() {
    std::lock_guard<std::mutex> lock(ring_mutex);
    if (header.write_pos == header.flushed_pos) return 0;
    std::uint64_t snapshot = 0;
    const auto bytes = CopyPendingLocked(&snapshot);
    const auto parsed = ParseFrames(bytes);
    const int rc = AppendToArchive(parsed.first, parsed.second);
    if (rc != 0) return rc;
    header.flushed_pos = snapshot;
    StoreHeader();
    recovered_frames.fetch_add(parsed.second, std::memory_order_relaxed);
    return 0;
  }

  int Drop(const Record& record, int code, bool full) noexcept {
    if (full) {
      frames_dropped_full.fetch_add(1, std::memory_order_relaxed);
    } else {
      frames_dropped_io.fetch_add(1, std::memory_order_relaxed);
    }
    if (options.fallback != nullptr) {
      fallback_writes.fetch_add(1, std::memory_order_relaxed);
      const int fallback_rc = options.fallback->Write(record);
      return fallback_rc != 0 ? fallback_rc : code;
    }
    return code;
  }

  void FlushLoop() {
    std::unique_lock<std::mutex> lock(cv_mutex);
    while (!stop_requested) {
      if (cv.wait_for(lock, options.flush_interval, [this]() { return stop_requested; })) break;
      lock.unlock();
      (void)FlushInternal();
      lock.lock();
    }
  }

  void StopThread() {
    {
      std::lock_guard<std::mutex> lock(cv_mutex);
      stop_requested = true;
    }
    cv.notify_all();
    if (flusher.joinable()) flusher.join();
  }
};

Result<std::unique_ptr<MmapSink>> MmapSink::Create(const Options& options) {
  if (options.log_dir.empty() || options.name_prefix.empty() ||
      options.ring_bytes < kMinRingBytes) {
    return uvpp::Error(UV_EINVAL);
  }
  auto impl = std::make_unique<Impl>();
  impl->options = options;
  if (impl->options.cache_dir.empty()) impl->options.cache_dir = impl->options.log_dir;
  impl->ring_size = options.ring_bytes;
  std::error_code ec;
  std::filesystem::create_directories(impl->options.log_dir, ec);
  if (ec) return uvpp::Error(UV_EIO);
  std::filesystem::create_directories(impl->options.cache_dir, ec);
  if (ec) return uvpp::Error(UV_EIO);
  impl->mmap_path = (std::filesystem::path(impl->options.cache_dir) /
                     (impl->options.name_prefix + ".mmap")).string();
  const std::uint64_t total = kHeaderBytes + impl->ring_size;
  bool created = false;
  const int open_rc = impl->mapping.Open(impl->mmap_path, total, &created);
  if (open_rc != 0) return uvpp::Error(open_rc);
  // 预热新建映射的环形数据区页表：首次写入新映射会逐页触发缺页，把这段一次性
  // 成本放到 Create（启动阶段），避免首批高吞吐日志写入被数千次缺页拖慢。
  // 仅在新建 mmap 文件时执行，已有文件可能包含上次崩溃未刷新的帧，不能清零。
  if (impl->options.prefault && created) {
    std::memset(impl->data(), 0, static_cast<std::size_t>(impl->ring_size));
  }
  impl->LoadHeader();
  int archive_rc = 0;
  if (impl->options.flat_layout) {
    FlatFileOptions fo;
    fo.directory = impl->options.log_dir;
    fo.module = impl->options.module.empty() ? impl->options.name_prefix : impl->options.module;
    fo.process = impl->options.process.empty() ? std::string(ProcessName()) : impl->options.process;
    fo.file_bytes = impl->options.max_file_bytes > 0
                        ? impl->options.max_file_bytes
                        : (impl->options.quota_bytes > 0 ? impl->options.quota_bytes : (8u << 20));
    fo.quota_bytes = impl->options.quota_bytes;
    fo.compress_old = impl->options.compress_old;
    fo.archive_format = impl->options.archive_format;
    fo.max_archives = impl->options.max_archives;
    fo.async_compress = impl->options.async_compress;
    auto flat = FlatFileSink::Create(std::move(fo));
    if (!flat) {
      impl->mapping.Close();
      return uvpp::Error(flat.error());
    }
    impl->flat_sink = *flat;
  } else {
    archive_rc = impl->OpenArchive();
    if (archive_rc != 0) {
      impl->mapping.Close();
      return uvpp::Error(archive_rc);
    }
  }
  const int recover_rc = impl->RecoverPending();
  if (recover_rc != 0) {
    impl->mapping.Close();
    return uvpp::Error(recover_rc);
  }
  if (options.sync_flush) (void)impl->mapping.Sync();
  if (options.flush_interval.count() > 0) {
    impl->flusher = std::thread([raw = impl.get()]() { raw->FlushLoop(); });
  }
  std::unique_ptr<MmapSink> sink(new MmapSink(std::move(impl)));
  return sink;
}

MmapSink::MmapSink(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

MmapSink::~MmapSink() { Close(); }

namespace {
bool MmapTagMatches(std::string_view tag, const std::vector<std::string>& prefixes) noexcept {
  if (prefixes.empty()) return true;
  for (const std::string& prefix : prefixes) {
    if (tag.size() >= prefix.size() && tag.substr(0, prefix.size()) == prefix) return true;
  }
  return false;
}
}  // namespace

int MmapSink::Write(const Record& record) noexcept {
  if (impl_ == nullptr) return UV_EINVAL;
  Impl& impl = *impl_;
  if (static_cast<int>(record.level) < static_cast<int>(impl.options.level)) return 0;
  const std::string_view tag = record.tag == nullptr ? std::string_view() : std::string_view(record.tag);
  if (!MmapTagMatches(tag, impl.options.tag_prefixes)) return 0;
  const std::string_view message = record.message;
  const std::size_t tag_len = tag.size() > 0xFFFFu ? 0xFFFFu : tag.size();
  if (message.size() > 0xFFFFFFFFu) return UV_EMSGSIZE;
  const std::size_t payload_size = 1 + 8 + 8 + 2 + 4 + tag_len + message.size();
  const std::size_t frame_size = sizeof(FrameHeader) + payload_size;
  // 短日志直接在栈上拼帧（无堆分配/无 vector 扩容检查），长日志回退 thread_local 缓冲。
  std::uint8_t stack_frame[512];
  thread_local std::vector<std::uint8_t> fallback_frame;
  std::uint8_t* frame = stack_frame;
  if (frame_size > sizeof(stack_frame)) {
    fallback_frame.resize(frame_size);
    frame = fallback_frame.data();
  }
  std::uint8_t* payload = frame + sizeof(FrameHeader);
  std::uint8_t* p = payload;
  *p++ = static_cast<std::uint8_t>(record.level);
  const std::uint64_t ts = record.timestamp_ns;
  for (int i = 0; i < 8; ++i) p[i] = static_cast<std::uint8_t>((ts >> (i * 8)) & 0xFF);
  p += 8;
  const std::uint64_t tid = record.thread_id;
  for (int i = 0; i < 8; ++i) p[i] = static_cast<std::uint8_t>((tid >> (i * 8)) & 0xFF);
  p += 8;
  p[0] = static_cast<std::uint8_t>(tag_len & 0xFF);
  p[1] = static_cast<std::uint8_t>((tag_len >> 8) & 0xFF);
  p += 2;
  const std::uint32_t msg_len32 = static_cast<std::uint32_t>(message.size());
  for (int i = 0; i < 4; ++i) p[i] = static_cast<std::uint8_t>((msg_len32 >> (i * 8)) & 0xFF);
  p += 4;
  if (tag_len != 0) std::memcpy(p, tag.data(), tag_len);
  p += tag_len;
  if (!message.empty()) std::memcpy(p, message.data(), message.size());
  FrameHeader fh;
  fh.magic = kFrameMagic;
  fh.payload_len = static_cast<std::uint32_t>(payload_size);
  fh.checksum = Fnv32(payload, payload_size);
  fh.reserved = 0;
  std::memcpy(frame, &fh, sizeof(fh));

  std::lock_guard<std::mutex> lock(impl.ring_mutex);
  if (impl.closed || impl.mapping.address == nullptr) {
    return impl.Drop(record, UV_EBADF, false);
  }
  const std::uint64_t pending = impl.header.write_pos - impl.header.flushed_pos;
  const std::uint64_t free_bytes = impl.ring_size > pending ? impl.ring_size - pending : 0;
  if (frame_size > free_bytes) {
    return impl.Drop(record, UV_ENOBUFS, true);
  }
  const std::uint64_t offset = impl.header.write_pos % impl.ring_size;
  const std::size_t first = static_cast<std::size_t>(
      std::min<std::uint64_t>(impl.ring_size - offset, frame_size));
  std::uint8_t* const ring = impl.data();
  std::memcpy(ring + offset, frame, first);
  if (first < frame_size) {
    std::memcpy(ring, frame + first, frame_size - first);
  }
  impl.header.write_pos += frame_size;
  impl.StoreHeader();
  impl.frames_enqueued.fetch_add(1, std::memory_order_relaxed);
  return 0;
}

int MmapSink::Flush() noexcept {
  if (impl_ == nullptr) return UV_EINVAL;
  return impl_->FlushInternal();
}

void MmapSink::Close() noexcept {
  if (impl_ == nullptr) return;
  Impl& impl = *impl_;
  impl.StopThread();
  std::lock_guard<std::mutex> flush_lock(impl.flush_mutex);
  {
    std::lock_guard<std::mutex> ring_lock(impl.ring_mutex);
    if (impl.closed) return;
    impl.closed = true;
  }
  (void)impl.DrainPending();
  {
    std::lock_guard<std::mutex> ring_lock(impl.ring_mutex);
    (void)impl.mapping.Sync();
    impl.mapping.Close();
  }
  {
    std::lock_guard<std::mutex> archive_lock(impl.archive_mutex);
    if (impl.archive.is_open()) {
      impl.archive.flush();
      impl.archive.close();
    }
  }
  if (impl.flat_sink != nullptr) impl.flat_sink->Close();
}

MmapSinkStats MmapSink::stats() const noexcept {
  MmapSinkStats out;
  if (impl_ == nullptr) return out;
  const Impl& impl = *impl_;
  out.frames_enqueued = impl.frames_enqueued.load(std::memory_order_relaxed);
  out.frames_flushed = impl.frames_flushed.load(std::memory_order_relaxed);
  out.frames_dropped_full = impl.frames_dropped_full.load(std::memory_order_relaxed);
  out.frames_dropped_io = impl.frames_dropped_io.load(std::memory_order_relaxed);
  out.fallback_writes = impl.fallback_writes.load(std::memory_order_relaxed);
  out.flushes = impl.flushes.load(std::memory_order_relaxed);
  out.archive_rolls = impl.archive_rolls.load(std::memory_order_relaxed);
  out.recovered_frames = impl.recovered_frames.load(std::memory_order_relaxed);
  out.io_errors = impl.io_errors.load(std::memory_order_relaxed);
  out.archive_bytes = impl.archive_bytes.load(std::memory_order_relaxed);
  return out;
}

FlatFileSink::Stats MmapSink::flat_stats() const noexcept {
  if (impl_ == nullptr || impl_->flat_sink == nullptr) return {};
  return impl_->flat_sink->stats();
}

bool MmapSink::uses_flat_layout() const noexcept {
  return impl_ != nullptr && impl_->flat_sink != nullptr;
}

std::string MmapSink::mmap_path() const { return impl_ == nullptr ? std::string() : impl_->mmap_path; }

bool MmapSink::available() noexcept { return true; }

}  // namespace log
}  // namespace uvpp

#else  // UVPP_HAS_LOG_MMAP disabled

namespace uvpp {
namespace log {
struct MmapSink::Impl {};
MmapSink::MmapSink(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
MmapSink::~MmapSink() = default;
Result<std::unique_ptr<MmapSink>> MmapSink::Create(const Options&) { return uvpp::Error(UV_ENOTSUP); }
int MmapSink::Write(const Record&) noexcept { return UV_ENOTSUP; }
int MmapSink::Flush() noexcept { return UV_ENOTSUP; }
void MmapSink::Close() noexcept {}
MmapSinkStats MmapSink::stats() const noexcept { return {}; }
FlatFileSink::Stats MmapSink::flat_stats() const noexcept { return {}; }
bool MmapSink::uses_flat_layout() const noexcept { return false; }
std::string MmapSink::mmap_path() const { return {}; }
bool MmapSink::available() noexcept { return false; }
}  // namespace log
}  // namespace uvpp

#endif

// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file redis_resp.h
/// @brief RESP2 编解码（header-only，不持有 socket，也不依赖 Loop）。
///
/// 分三块：
///  * `Command` — 一条命令就是一个 argv 列表，按 RESP2 数组 + bulk 编码成一段连续字节。
///    命令名（`Of` 的首个参数）自动转大写；其余参数零拷贝，靠 `std::string_view` 引用，
///    调用方必须保证这些字节活到 `Encode()` 完成。
///  * `Reply`   — 已解码的一条回复（状态 / 错误 / 整数 / bulk / nil / 数组 / nil 数组）。
///  * `Reader`  — 增量状态机：`Feed()` 喂字节，`Next()` 取一条完整回复。
///    **不按声明长度预分配**（`"$536870912\r\n" + 1 字节` 不得触发 512 MiB 分配），
///    所有上限先判后分配；每条合法帧的任意截断前缀都只会返回 0（数据不足）。
///
/// 解码不受 locale 影响：长度与整数都用 `std::from_chars` 解析，只接受规范十进制
/// （无 `+`、无前导零、负数只允许 `$-1`/`*-1`）。

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <initializer_list>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <uv.h>

#include <uvpp/core/buffer.h>
#include <uvpp/core/export.h>

namespace uvpp {
namespace store {
namespace redis {

// ---------------------------------------------------------------------------
// Command
// ---------------------------------------------------------------------------

/// 一条 Redis 命令（argv）。编码结果就是一段完整的 RESP2 字节流。
class UVPP_API Command {
 public:
  Command() = default;

  /// 首参数为命令名：非全大写时在内部转成大写（Redis 不区分大小写，但抓包对照与
  /// slowlog 聚合都受益于统一形态）。其余参数原样引用。
  static Command Of(std::initializer_list<std::string_view> argv);

  // 不可拷贝：`argv_` 里指向 `owned_` 元素（`ArgInt` 文本、大写后的命令名）的视图
  // 只有在本对象 / 被移动到的对象里才有效；拷贝会留下指向源对象内部的悬垂视图。
  // 移动不搬元素（std::deque 的移动保持元素地址），所以移动后视图仍指向本对象。
  Command(const Command&) = delete;
  Command& operator=(const Command&) = delete;
  Command(Command&&) noexcept = default;
  Command& operator=(Command&&) noexcept = default;

  /// 追加一个二进制安全参数（不查 `0x00`，长度用 `string_view::size()`）。
  Command& Arg(std::string_view bytes);
  /// 追加一个十进制整数参数（文本存在对象内部，随对象一起存活）。
  Command& ArgInt(std::int64_t value);

  std::size_t argc() const noexcept { return argv_.size(); }
  /// 第 |index| 个参数（0 为命令名）；越界返回空视图。
  std::string_view Arg(std::size_t index) const noexcept {
    return index < argv_.size() ? argv_[index] : std::string_view{};
  }
  /// 编码后的总字节数（`argc == 0` 时为 0）。
  std::size_t EncodedSize() const noexcept;
  /// 追加编码到 `out`。`argc == 0` 是调用方 bug：不写任何字节并返回 `UV_EINVAL`。
  int Encode(std::string& out) const;
  int Encode(ByteBuffer& out) const;

 private:
  template <class Put>
  int EncodeWith(Put&& put) const;

  std::vector<std::string_view> argv_;
  /// `std::deque`：元素地址稳定，`ArgInt` / 大写命令名追加后已有视图不会失效
  /// （`std::vector<std::string>` 扩容会搬走短字符串的 SSO 缓冲区）。
  std::deque<std::string> owned_;
};

// ---------------------------------------------------------------------------
// Reply
// ---------------------------------------------------------------------------

class Reader;

class UVPP_API Reply {
 public:
  enum class Type { kStatus, kError, kInteger, kBulk, kNil, kArray, kNilArray };

  Reply() = default;

  Type type() const noexcept { return type_; }
  /// `kStatus` / `kError` / `kBulk` 有效；其余类型返回空视图。
  std::string_view View() const noexcept;
  /// `kInteger` 有效；其余类型返回 0。
  std::int64_t AsInt() const noexcept { return int_; }
  /// `kArray` 有效；其余类型返回空 span。
  std::span<const Reply> Items() const noexcept {
    return type_ == Type::kArray ? std::span<const Reply>(items_) : std::span<const Reply>();
  }
  /// `kStatus` 且文本等于 `s`（大小写敏感）。
  bool Is(std::string_view s) const noexcept { return type_ == Type::kStatus && View() == s; }
  bool IsOk() const noexcept { return Is("OK"); }
  bool IsError() const noexcept { return type_ == Type::kError; }

  /// 测试替身（MemoryRedis 等）构造回复的公开工厂；线上解码仍只走 `Reader`。
  static Reply Status(std::string_view text) { return MakeText(Type::kStatus, std::string(text)); }
  static Reply Error(std::string_view text) { return MakeText(Type::kError, std::string(text)); }
  static Reply Integer(std::int64_t value) { return MakeInt(value); }
  static Reply Bulk(std::string_view bytes) { return MakeText(Type::kBulk, std::string(bytes)); }
  static Reply Nil() { return MakeNil(); }
  static Reply Array(std::vector<Reply> items) { return MakeArray(std::move(items)); }

 private:
  friend class Reader;
  static Reply MakeText(Type type, std::string text);
  static Reply MakeInt(std::int64_t value);
  static Reply MakeNil();
  static Reply MakeNilArray();
  static Reply MakeArray(std::vector<Reply> items);

  Type type_ = Type::kNil;
  std::string text_;
  std::int64_t int_ = 0;
  std::vector<Reply> items_;
};

// ---------------------------------------------------------------------------
// Reader
// ---------------------------------------------------------------------------

struct UVPP_API Limits {
  std::size_t max_bulk_bytes = 512u * 1024 * 1024;   ///< 单个 bulk 上限
  std::size_t max_array_items = 1u << 20;            ///< 单个数组元素上限
  std::size_t max_line_bytes = 64u * 1024;           ///< `+`/`-`/`:`/`$`/`*` 行上限
  std::size_t max_depth = 32;                        ///< 数组嵌套深度上限（顶层数组为 1）
  std::size_t max_reply_bytes = 512u * 1024 * 1024;  ///< 单条（顶层）回复累计字节
};

/// 增量 RESP2 解码器。
class UVPP_API Reader {
 public:
  explicit Reader(Limits limits = {}) : limits_(limits) {}

  /// 追加字节。返回 0 或粘性的负错误码（超上限 `UV_EMSGSIZE`）。
  /// 超过 `max_reply_bytes + max_line_bytes + 64 KiB` 仍未被 `Next()` 消费的字节会被拒绝——
  /// 那是「不换行也不成帧」的灌水，不该无限缓冲。
  int Feed(std::string_view bytes);

  /// 取出一条完整回复：
  ///   1  = 取到一条（`*out` 已填充）
  ///   0  = 数据不足，继续 `Feed()`
  ///   <0 = 协议/上限错误（`UV_EPROTO` / `UV_EMSGSIZE`），此后 `Next()` 持续返回同一错误
  int Next(Reply* out);

  /// 缓冲里是否还有未被消费的字节（帧结束后多出来的数据）。
  bool HasPending() const noexcept { return cursor_ < buffer_.size(); }

  /// 丢弃全部缓冲与解析状态（连接关闭/重连时调用）。
  void Reset();

 private:
  enum class State { kType, kLine, kIntLine, kBulkLen, kBulkBody, kArrayLen };
  enum class LineKind { kStatus, kError };
  struct Level {
    std::uint64_t remaining = 0;
    std::vector<Reply> items;
  };

  int ReadLine(std::string_view* line);
  int Deliver(Reply value, Reply* out);
  int Fail(int code);
  int NeedMore();
  void Compact();

  Limits limits_;
  std::string buffer_;
  std::size_t cursor_ = 0;
  State state_ = State::kType;
  LineKind line_kind_ = LineKind::kStatus;
  std::vector<Level> stack_;
  std::size_t reply_bytes_ = 0;
  std::uint64_t pending_len_ = 0;
  bool failed_ = false;
  int error_code_ = 0;
};

// ---------------------------------------------------------------------------
// Inline implementation
// ---------------------------------------------------------------------------

namespace detail {
inline void AppendDecimal(std::string* out, std::uint64_t value) {
  char buf[24];
  const auto result = std::to_chars(buf, buf + sizeof(buf), value);
  out->append(buf, static_cast<std::size_t>(result.ptr - buf));
}

/// 规范十进制：非空、全数字、无前导零（"0" 除外）、最多 19 位。
inline bool ParseUnsignedDecimal(std::string_view text, std::uint64_t* value) {
  if (text.empty() || text.size() > 19) return false;
  if (text.size() > 1 && text.front() == '0') return false;
  std::uint64_t parsed = 0;
  for (const char c : text) {
    if (c < '0' || c > '9') return false;
    parsed = parsed * 10 + static_cast<std::uint64_t>(c - '0');
  }
  *value = parsed;
  return true;
}

/// 有符号整数：可带前导 '-'；其余同 ParseUnsignedDecimal（无 '+'、无前导零）。
inline bool ParseSignedDecimal(std::string_view text, std::int64_t* value) {
  bool negative = false;
  if (!text.empty() && text.front() == '-') {
    negative = true;
    text.remove_prefix(1);
  }
  std::uint64_t magnitude = 0;
  if (!ParseUnsignedDecimal(text, &magnitude)) return false;
  if (!negative) {
    if (magnitude > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
      return false;
    }
    *value = static_cast<std::int64_t>(magnitude);
    return true;
  }
  const std::uint64_t min_magnitude =
      static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) + 1;
  if (magnitude > min_magnitude) return false;
  if (magnitude == min_magnitude) {
    *value = std::numeric_limits<std::int64_t>::min();
  } else {
    *value = -static_cast<std::int64_t>(magnitude);
  }
  return true;
}

inline bool NeedsUpper(std::string_view text) {
  for (const char c : text) {
    if (c >= 'a' && c <= 'z') return true;
  }
  return false;
}
}  // namespace detail

template <class Put>
int Command::EncodeWith(Put&& put) const {
  if (argv_.empty()) return UV_EINVAL;
  std::string head;
  head.push_back('*');
  detail::AppendDecimal(&head, static_cast<std::uint64_t>(argv_.size()));
  head.append("\r\n");
  put(std::string_view(head));
  for (const std::string_view arg : argv_) {
    char len_buf[24];
    len_buf[0] = '$';
    const auto result = std::to_chars(len_buf + 1, len_buf + sizeof(len_buf),
                                      static_cast<std::uint64_t>(arg.size()));
    std::size_t n = static_cast<std::size_t>(result.ptr - len_buf);
    len_buf[n++] = '\r';
    len_buf[n++] = '\n';
    put(std::string_view(len_buf, n));
    if (!arg.empty()) put(arg);
    put(std::string_view("\r\n", 2));
  }
  return 0;
}

inline Command Command::Of(std::initializer_list<std::string_view> argv) {
  Command command;
  bool first = true;
  for (const std::string_view arg : argv) {
    if (first && detail::NeedsUpper(arg)) {
      std::string upper(arg);
      for (char& c : upper) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
      }
      command.owned_.push_back(std::move(upper));
      command.argv_.push_back(command.owned_.back());
    } else {
      command.argv_.push_back(arg);
    }
    first = false;
  }
  return command;
}

inline Command& Command::Arg(std::string_view bytes) {
  argv_.push_back(bytes);
  return *this;
}

inline Command& Command::ArgInt(std::int64_t value) {
  char buf[24];
  const auto result = std::to_chars(buf, buf + sizeof(buf), value);
  owned_.emplace_back(buf, static_cast<std::size_t>(result.ptr - buf));
  argv_.push_back(owned_.back());
  return *this;
}

inline std::size_t Command::EncodedSize() const noexcept {
  if (argv_.empty()) return 0;
  const auto digits = [](std::size_t value) noexcept {
    std::size_t count = 1;
    while (value >= 10) {
      value /= 10;
      ++count;
    }
    return count;
  };
  // "*<argc>\r\n" + 每个 "$<len>\r\n<bytes>\r\n"；与实际 Encode() 逐字节一致。
  std::size_t total = 1 + digits(argv_.size()) + 2;
  for (const std::string_view arg : argv_) {
    total += 1 + digits(arg.size()) + 2 + arg.size() + 2;
  }
  return total;
}

inline int Command::Encode(std::string& out) const {
  return EncodeWith([&out](std::string_view bytes) { out.append(bytes.data(), bytes.size()); });
}

inline int Command::Encode(ByteBuffer& out) const {
  return EncodeWith([&out](std::string_view bytes) { out.Append(bytes); });
}

// ---------------------------------------------------------------------------
// Reply inline
// ---------------------------------------------------------------------------

inline std::string_view Reply::View() const noexcept {
  if (type_ == Type::kStatus || type_ == Type::kError || type_ == Type::kBulk) return text_;
  return {};
}

inline Reply Reply::MakeText(Type type, std::string text) {
  Reply reply;
  reply.type_ = type;
  reply.text_ = std::move(text);
  return reply;
}

inline Reply Reply::MakeInt(std::int64_t value) {
  Reply reply;
  reply.type_ = Type::kInteger;
  reply.int_ = value;
  return reply;
}

inline Reply Reply::MakeNil() {
  Reply reply;
  reply.type_ = Type::kNil;
  return reply;
}

inline Reply Reply::MakeNilArray() {
  Reply reply;
  reply.type_ = Type::kNilArray;
  return reply;
}

inline Reply Reply::MakeArray(std::vector<Reply> items) {
  Reply reply;
  reply.type_ = Type::kArray;
  reply.items_ = std::move(items);
  return reply;
}

// ---------------------------------------------------------------------------
// Reader inline
// ---------------------------------------------------------------------------

inline void Reader::Reset() {
  buffer_.clear();
  cursor_ = 0;
  state_ = State::kType;
  line_kind_ = LineKind::kStatus;
  stack_.clear();
  reply_bytes_ = 0;
  pending_len_ = 0;
  failed_ = false;
  error_code_ = 0;
}

inline int Reader::Fail(int code) {
  failed_ = true;
  error_code_ = code;
  return code;
}

inline void Reader::Compact() {
  if (cursor_ < 64u * 1024) return;
  if (cursor_ * 2 <= buffer_.size()) return;
  buffer_.erase(0, cursor_);
  cursor_ = 0;
}

inline int Reader::NeedMore() {
  Compact();
  return 0;
}

inline int Reader::Feed(std::string_view bytes) {
  if (failed_) return error_code_;
  buffer_.append(bytes.data(), bytes.size());
  const std::size_t pending = buffer_.size() - cursor_;
  // 允许在途的单条回复 + 单行 + 一小段后续帧；再多就是不成帧的灌水。
  if (pending > limits_.max_reply_bytes + limits_.max_line_bytes + 64u * 1024) {
    return Fail(UV_EMSGSIZE);
  }
  return 0;
}

inline int Reader::ReadLine(std::string_view* line) {
  const std::size_t available = buffer_.size() - cursor_;
  const std::size_t crlf = buffer_.find("\r\n", cursor_);
  if (crlf == std::string::npos) {
    if (available > limits_.max_line_bytes) return Fail(UV_EMSGSIZE);
    return 0;
  }
  const std::size_t len = crlf - cursor_;
  if (len > limits_.max_line_bytes) return Fail(UV_EMSGSIZE);
  const std::string_view candidate(buffer_.data() + cursor_, len);
  // 行内不得再出现裸 CR/LF（`\r\n` 是唯一终止符）。
  if (candidate.find('\r') != std::string_view::npos ||
      candidate.find('\n') != std::string_view::npos) {
    return Fail(UV_EPROTO);
  }
  if (reply_bytes_ + len + 2 > limits_.max_reply_bytes) return Fail(UV_EMSGSIZE);
  *line = candidate;
  cursor_ += len + 2;
  reply_bytes_ += len + 2;
  return 1;
}

inline int Reader::Deliver(Reply value, Reply* out) {
  state_ = State::kType;
  for (;;) {
    if (stack_.empty()) {
      *out = std::move(value);
      reply_bytes_ = 0;
      return 1;
    }
    Level& level = stack_.back();
    level.items.push_back(std::move(value));
    if (--level.remaining != 0) return 0;
    std::vector<Reply> items = std::move(level.items);
    stack_.pop_back();
    value = Reply::MakeArray(std::move(items));
  }
}

inline int Reader::Next(Reply* out) {
  if (out == nullptr) return UV_EINVAL;
  if (failed_) return error_code_;
  for (;;) {
    Compact();
    switch (state_) {
      case State::kType: {
        if (cursor_ >= buffer_.size()) return NeedMore();
        const char tag = buffer_[cursor_++];
        if (++reply_bytes_ > limits_.max_reply_bytes) return Fail(UV_EMSGSIZE);
        switch (tag) {
          case '+':
            line_kind_ = LineKind::kStatus;
            state_ = State::kLine;
            break;
          case '-':
            line_kind_ = LineKind::kError;
            state_ = State::kLine;
            break;
          case ':':
            state_ = State::kIntLine;
            break;
          case '$':
            state_ = State::kBulkLen;
            break;
          case '*':
            state_ = State::kArrayLen;
            break;
          default:
            return Fail(UV_EPROTO);
        }
        break;
      }
      case State::kLine: {
        std::string_view line;
        const int rc = ReadLine(&line);
        if (rc <= 0) return rc == 0 ? NeedMore() : rc;
        const Reply::Type type =
            line_kind_ == LineKind::kStatus ? Reply::Type::kStatus : Reply::Type::kError;
        const int delivered = Deliver(Reply::MakeText(type, std::string(line)), out);
        if (delivered != 0) return delivered;
        break;
      }
      case State::kIntLine: {
        std::string_view line;
        const int rc = ReadLine(&line);
        if (rc <= 0) return rc == 0 ? NeedMore() : rc;
        std::int64_t value = 0;
        if (!detail::ParseSignedDecimal(line, &value)) return Fail(UV_EPROTO);
        const int delivered = Deliver(Reply::MakeInt(value), out);
        if (delivered != 0) return delivered;
        break;
      }
      case State::kBulkLen: {
        std::string_view line;
        const int rc = ReadLine(&line);
        if (rc <= 0) return rc == 0 ? NeedMore() : rc;
        if (line == "-1") {
          const int delivered = Deliver(Reply::MakeNil(), out);
          if (delivered != 0) return delivered;
          break;
        }
        std::uint64_t length = 0;
        if (!detail::ParseUnsignedDecimal(line, &length)) return Fail(UV_EPROTO);
        if (length > limits_.max_bulk_bytes) return Fail(UV_EMSGSIZE);
        if (length + 2 > limits_.max_reply_bytes - reply_bytes_) return Fail(UV_EMSGSIZE);
        pending_len_ = length;
        state_ = State::kBulkBody;
        break;
      }
      case State::kBulkBody: {
        const std::size_t length = static_cast<std::size_t>(pending_len_);
        if (buffer_.size() - cursor_ < length + 2) return NeedMore();
        const char* data = buffer_.data() + cursor_;
        if (data[length] != '\r' || data[length + 1] != '\n') return Fail(UV_EPROTO);
        std::string body(data, length);
        cursor_ += length + 2;
        reply_bytes_ += length + 2;
        const int delivered = Deliver(Reply::MakeText(Reply::Type::kBulk, std::move(body)), out);
        if (delivered != 0) return delivered;
        break;
      }
      case State::kArrayLen: {
        std::string_view line;
        const int rc = ReadLine(&line);
        if (rc <= 0) return rc == 0 ? NeedMore() : rc;
        if (line == "-1") {
          const int delivered = Deliver(Reply::MakeNilArray(), out);
          if (delivered != 0) return delivered;
          break;
        }
        std::uint64_t count = 0;
        if (!detail::ParseUnsignedDecimal(line, &count)) return Fail(UV_EPROTO);
        if (count > limits_.max_array_items) return Fail(UV_EMSGSIZE);
        if (count == 0) {
          const int delivered = Deliver(Reply::MakeArray({}), out);
          if (delivered != 0) return delivered;
          break;
        }
        if (stack_.size() + 1 > limits_.max_depth) return Fail(UV_EPROTO);
        // 先判长度再入栈：绝不为 `*1048576` 预分配一百万个槽位。
        Level level;
        level.remaining = count;
        stack_.push_back(std::move(level));
        state_ = State::kType;
        break;
      }
    }
  }
}

}  // namespace redis
}  // namespace store
}  // namespace uvpp

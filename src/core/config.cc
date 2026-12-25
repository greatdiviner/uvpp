// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// 配置快照实现（v3.55）。SPDX-License-Identifier: MIT
#include <uvpp/core/config.h>
#include <uv.h>
#include <uvpp/core/error.h>
#include <uvpp/core/tlv.h>

#include <cctype>
#include <string>
#include <utility>

namespace uvpp {
namespace config {
namespace {

constexpr std::uint32_t kVersionTag = 1;
constexpr std::uint32_t kGrayTag = 2;
constexpr std::uint32_t kValueTag = 3;
constexpr std::size_t kChecksumBytes = 8;

void AppendLe64(std::string* out, std::uint64_t value) {
  for (int i = 0; i < 8; ++i) {
    out->push_back(static_cast<char>((value >> (8 * i)) & 0xff));
  }
}

std::uint64_t ReadLe64(std::string_view bytes) {
  std::uint64_t value = 0;
  for (int i = 0; i < 8; ++i) {
    value |= static_cast<std::uint64_t>(
                 static_cast<unsigned char>(bytes[static_cast<std::size_t>(i)]))
             << (8 * i);
  }
  return value;
}

bool ParseFieldUint(const tlv::Field& field, std::uint64_t* out) {
  auto one = tlv::Map::Parse(field.raw);
  if (!one) {
    return false;
  }
  auto value = one->GetUint(field.tag);
  if (!value) {
    return false;
  }
  *out = *value;
  return true;
}

class GrayParser {
 public:
  GrayParser(std::string_view text, const Attributes& attrs) : text_(text), attrs_(attrs) {}

  bool Evaluate() {
    const bool value = ParseOr();
    SkipSpace();
    return ok_ && pos_ == text_.size() && value;
  }

 private:
  void SkipSpace() {
    while (pos_ < text_.size() &&
           std::isspace(static_cast<unsigned char>(text_[pos_])) != 0) {
      ++pos_;
    }
  }

  bool Consume(char c) {
    SkipSpace();
    if (pos_ < text_.size() && text_[pos_] == c) {
      ++pos_;
      return true;
    }
    return false;
  }

  bool ConsumeOp(char first, char second) {
    const std::size_t save = pos_;
    if (!Consume(first)) {
      return false;
    }
    if (pos_ < text_.size() && text_[pos_] == second) {
      ++pos_;
      return true;
    }
    pos_ = save;
    return false;
  }

  bool ParseOr() {
    bool value = ParseAnd();
    while (ConsumeOp('|', '|')) {
      const bool rhs = ParseAnd();
      value = value || rhs;
    }
    // 单个 `|` 或 `&` 是语法错误：留下 ok_ = false，由 Evaluate 统一拒绝。
    SkipSpace();
    if (pos_ < text_.size() && (text_[pos_] == '|' || text_[pos_] == '&')) {
      ok_ = false;  // 走到这里说明不是合法的 `||`，而是单个运算符
    }
    return value;
  }

  bool ParseAnd() {
    bool value = ParsePrimary();
    while (ConsumeOp('&', '&')) {
      const bool rhs = ParsePrimary();
      value = value && rhs;
    }
    SkipSpace();
    if (pos_ < text_.size() && text_[pos_] == '&') {
      ok_ = false;  // 单个 `&`；`||` 留给上层 ParseOr
    }
    return value;
  }

  bool ParsePrimary() {
    SkipSpace();
    if (pos_ >= text_.size()) {
      ok_ = false;
      return false;
    }
    if (text_[pos_] == '(') {
      ++pos_;
      const bool value = ParseOr();
      if (!Consume(')')) {
        ok_ = false;
      }
      return value;
    }
    if (text_[pos_] == '!') {
      ++pos_;
      return !ParsePrimary();
    }
    if (text_[pos_] == '*') {
      ++pos_;
      return true;
    }

    const std::size_t start = pos_;
    while (pos_ < text_.size()) {
      const char c = text_[pos_];
      if (std::isspace(static_cast<unsigned char>(c)) != 0 || c == '(' || c == ')' ||
          c == '!' || c == '&' || c == '|' || c == '=') {
        break;
      }
      ++pos_;
    }
    if (pos_ == start) {
      ok_ = false;
      return false;
    }
    const std::string_view key = text_.substr(start, pos_ - start);
    SkipSpace();
    if (pos_ < text_.size() && text_[pos_] == '=') {
      ++pos_;
      SkipSpace();
      const std::size_t value_start = pos_;
      while (pos_ < text_.size()) {
        const char c = text_[pos_];
        if (std::isspace(static_cast<unsigned char>(c)) != 0 || c == '(' || c == ')' ||
            c == '!' || c == '&' || c == '|') {
          break;
        }
        ++pos_;
      }
      const std::string_view expected = text_.substr(value_start, pos_ - value_start);
      auto it = attrs_.find(std::string(key));
      return it != attrs_.end() && it->second == expected;
    }

    auto it = attrs_.find(std::string(key));
    if (it == attrs_.end()) {
      return false;
    }
    // 标签值为显式 false/0/no 时视为未开启，避免 `canary=0` 被裸 `canary` 误命中。
    const std::string& raw = it->second;
    return raw != "0" && raw != "false" && raw != "False" && raw != "false" && raw != "FALSE" &&
           raw != "no" && raw != "No" && raw != "NO";
  }

  std::string_view text_;
  const Attributes& attrs_;
  std::size_t pos_ = 0;
  bool ok_ = true;
};

}  // namespace

std::uint64_t Checksum64(std::string_view bytes) noexcept {
  std::uint64_t hash = 14695981039346656037ull;
  for (const char c : bytes) {
    hash ^= static_cast<unsigned char>(c);
    hash *= 1099511628211ull;
  }
  return hash;
}

bool MatchGray(std::string_view expression, const Attributes& attributes) {
  std::size_t begin = 0;
  std::size_t end = expression.size();
  while (begin < end && std::isspace(static_cast<unsigned char>(expression[begin])) != 0) {
    ++begin;
  }
  while (end > begin && std::isspace(static_cast<unsigned char>(expression[end - 1])) != 0) {
    --end;
  }
  const std::string_view trimmed = expression.substr(begin, end - begin);
  if (trimmed.empty() || trimmed == "*") {
    return true;
  }
  GrayParser parser(trimmed, attributes);
  return parser.Evaluate();
}

std::string Snapshot::EncodeBody() const {
  std::string body;
  tlv::Writer writer(&body);
  writer.WriteUint(kVersionTag, version);
  writer.WriteString(kGrayTag, gray);
  for (const auto& [key, value] : values) {
    std::string pair;
    pair.reserve(key.size() + 1 + value.size());
    pair.append(key);
    pair.push_back('\0');
    pair.append(value);
    writer.WriteBytes(kValueTag, pair);
  }
  return body;
}

std::string Snapshot::Serialize() const {
  std::string wire = EncodeBody();
  AppendLe64(&wire, Checksum64(wire));
  return wire;
}

Result<Snapshot> Snapshot::Parse(std::string_view wire) {
  if (wire.size() < kChecksumBytes) {
    return Error(UV_EPROTO);
  }
  const std::string_view body = wire.substr(0, wire.size() - kChecksumBytes);
  const std::uint64_t expected =
      ReadLe64(wire.substr(wire.size() - kChecksumBytes, kChecksumBytes));
  if (Checksum64(body) != expected) {
    return Error(UV_EPROTO);
  }
  auto map = tlv::Map::Parse(body, tlv::Limits{}, /*allow_repeated=*/true);
  if (!map) {
    return Error(map.error());
  }
  Snapshot snapshot;
  bool have_version = false;
  bool have_gray = false;
  for (const tlv::Field& field : map->fields()) {
    switch (field.tag) {
      case kVersionTag: {
        if (have_version) {
          return Error(UV_EPROTO);
        }
        std::uint64_t value = 0;
        if (!ParseFieldUint(field, &value)) {
          return Error(UV_EPROTO);
        }
        snapshot.version = value;
        have_version = true;
        break;
      }
      case kGrayTag: {
        if (have_gray) {
          return Error(UV_EPROTO);
        }
        snapshot.gray.assign(field.value.data(), field.value.size());
        have_gray = true;
        break;
      }
      case kValueTag: {
        const std::size_t nul = field.value.find('\0');
        if (nul == std::string_view::npos || nul == 0) {
          return Error(UV_EPROTO);
        }
        std::string key(field.value.substr(0, nul));
        std::string value(field.value.substr(nul + 1));
        if (!snapshot.values.emplace(std::move(key), std::move(value)).second) {
          return Error(UV_EPROTO);
        }
        break;
      }
      default:
        break;  // 未知字段忽略：新版快照可以被旧读取器安全加载（但不会解释它）
    }
  }
  if (!have_version) {
    return Error(UV_EPROTO);
  }
  return snapshot;
}

bool Snapshot::Matches(const Attributes& attributes) const {
  return gray.empty() || MatchGray(gray, attributes);
}

const std::string* Snapshot::Find(std::string_view key) const noexcept {
  auto it = values.find(std::string(key));
  return it == values.end() ? nullptr : &it->second;
}

std::shared_ptr<const Snapshot> SnapshotStore::Current() const noexcept {
  return std::atomic_load(&current_);
}

Result<std::shared_ptr<const Snapshot>> SnapshotStore::Apply(std::string_view wire) {
  auto parsed = Snapshot::Parse(wire);
  if (!parsed) {
    std::lock_guard<std::mutex> lock(mutex_);
    ++rejected_;
    return Error(parsed.error());
  }
  return Apply(std::make_shared<const Snapshot>(std::move(*parsed)));
}

Result<std::shared_ptr<const Snapshot>> SnapshotStore::Apply(
    std::shared_ptr<const Snapshot> next) {
  if (!next) {
    std::lock_guard<std::mutex> lock(mutex_);
    ++rejected_;
    return Error(UV_EINVAL);
  }
  std::lock_guard<std::mutex> lock(mutex_);
  const std::shared_ptr<const Snapshot> previous = std::atomic_load(&current_);
  if (previous && next->version <= previous->version) {
    ++rejected_;
    return Error(UV_EINVAL);
  }
  if (previous) {
    history_.push_back(previous);
  }
  std::atomic_store(&current_, next);
  ++applied_;
  return next;
}

Result<std::shared_ptr<const Snapshot>> SnapshotStore::Rollback() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (history_.empty()) {
    return Error(UV_ENOENT);
  }
  std::shared_ptr<const Snapshot> previous = history_.back();
  history_.pop_back();
  std::atomic_store(&current_, previous);
  ++applied_;
  return previous;
}

std::size_t SnapshotStore::HistoryDepth() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return history_.size();
}

std::uint64_t SnapshotStore::Applied() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return applied_;
}

std::uint64_t SnapshotStore::Rejected() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return rejected_;
}

}  // namespace config
}  // namespace uvpp

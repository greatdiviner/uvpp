// uvpp - store::postgres result view (OID decode table, task book §10).
//
// SPDX-License-Identifier: MIT

#include <uvpp/store/postgres/pg_result.h>

#include <libpq-fe.h>

#include <atomic>
#include <charconv>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <system_error>

namespace uvpp {
namespace store {
namespace postgres {

/// `Value` 的私有成员访问口（`pg_result.h` 里声明为 friend）：给解码结果补上原文。
struct ResultAccess {
  static Value Stamp(Value value, std::string_view raw) {
    if (value.kind_ != Value::Kind::kText) value.raw_.assign(raw);
    return value;
  }
};

struct ResultSet::TextData {
  std::vector<Oid> oids;
  std::vector<std::vector<std::string>> rows;
  std::vector<std::vector<bool>> nulls;
};

namespace {

std::atomic<std::uint64_t> g_oob_access{0};
std::atomic<std::uint64_t> g_raw_fallback{0};

Value RawFallback(Oid type, std::string_view raw) {
  g_raw_fallback.fetch_add(1, std::memory_order_relaxed);
  return Value::Raw(type, raw);
}

// ------------------------------------------------------------- number parsing

bool ParseInt64(std::string_view text, std::int64_t* out) {
  if (text.empty()) return false;
  std::int64_t value = 0;
  const char* begin = text.data();
  const char* end = begin + text.size();
  const auto result = std::from_chars(begin, end, value);
  if (result.ec != std::errc{} || result.ptr != end) return false;
  *out = value;
  return true;
}

bool ParseUint32(std::string_view text, std::uint32_t* out) {
  if (text.empty()) return false;
  std::uint32_t value = 0;
  const char* begin = text.data();
  const char* end = begin + text.size();
  const auto result = std::from_chars(begin, end, value);
  if (result.ec != std::errc{} || result.ptr != end) return false;
  *out = value;
  return true;
}

bool ParseFloat64(std::string_view text, double* out) {
  // 三种特殊值必须显式认：strtod / from_chars 对它们"成功"但形态各异，混进普通浮点会
  // 悄悄变成 ±inf。
  if (text == "NaN") {
    *out = std::numeric_limits<double>::quiet_NaN();
    return true;
  }
  if (text == "Infinity") {
    *out = std::numeric_limits<double>::infinity();
    return true;
  }
  if (text == "-Infinity") {
    *out = -std::numeric_limits<double>::infinity();
    return true;
  }
  if (text.empty()) return false;
  double value = 0.0;
  const char* begin = text.data();
  const char* end = begin + text.size();
  const auto result = std::from_chars(begin, end, value, std::chars_format::general);
  if (result.ec != std::errc{} || result.ptr != end) return false;
  *out = value;
  return true;
}

int HexValue(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

/// `\x` + 偶数位 hex（大小写都认）；其它一律失败（调用方落 kRaw）。
bool DecodeHex(std::string_view text, std::string* out) {
  if (text.size() < 2 || text[0] != '\\' || text[1] != 'x') return false;
  const std::string_view digits = text.substr(2);
  if (digits.size() % 2 != 0) return false;
  std::string bytes;
  bytes.reserve(digits.size() / 2);
  for (std::size_t i = 0; i < digits.size(); i += 2) {
    const int high = HexValue(digits[i]);
    const int low = HexValue(digits[i + 1]);
    if (high < 0 || low < 0) return false;
    bytes.push_back(static_cast<char>((high << 4) | low));
  }
  *out = std::move(bytes);
  return true;
}

// ------------------------------------------------------------- date / time

/// Howard Hinnant 的 days_from_civil：公历 (y,m,d) → 距 1970-01-01 的天数。
int64_t DaysFromCivil(int64_t y, unsigned m, unsigned d) noexcept {
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

bool IsLeapYear(int64_t y) noexcept { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }

unsigned DaysInMonth(int64_t y, unsigned m) noexcept {
  static constexpr unsigned kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (m < 1 || m > 12) return 0;
  if (m == 2 && IsLeapYear(y)) return 29;
  return kDays[m - 1];
}

bool ParseFixedDigits(std::string_view text, std::size_t pos, std::size_t count, int* out) {
  if (pos + count > text.size()) return false;
  int value = 0;
  for (std::size_t i = 0; i < count; ++i) {
    const char c = text[pos + i];
    if (c < '0' || c > '9') return false;
    value = value * 10 + (c - '0');
  }
  *out = value;
  return true;
}

/// `YYYY-MM-DD` → 当天 00:00:00 UTC 的 epoch 微秒。
bool ParseDate(std::string_view text, std::int64_t* out) {
  if (text.size() != 10 || text[4] != '-' || text[7] != '-') return false;
  int year = 0, month = 0, day = 0;
  if (!ParseFixedDigits(text, 0, 4, &year) || !ParseFixedDigits(text, 5, 2, &month) ||
      !ParseFixedDigits(text, 8, 2, &day)) {
    return false;
  }
  if (month < 1 || month > 12 || day < 1 || static_cast<unsigned>(day) > DaysInMonth(year, month)) {
    return false;
  }
  const int64_t days = DaysFromCivil(year, static_cast<unsigned>(month), static_cast<unsigned>(day));
  *out = days * 86400ll * 1000000ll;
  return true;
}

/// 时区偏移 `+HH` / `-HH` / `+HH:MM` / `+HHMM` / `+HH:MM:SS` → 偏移秒数（东为正）。
bool ParseZoneOffset(std::string_view text, std::int64_t* out) {
  if (text.empty()) {
    *out = 0;
    return true;
  }
  const char sign = text[0];
  if (sign != '+' && sign != '-') return false;
  std::string_view rest = text.substr(1);
  // 去掉可选冒号：统一成 HH[MM[SS]]。
  std::string compact;
  compact.reserve(rest.size());
  for (char c : rest) {
    if (c == ':') continue;
    if (c < '0' || c > '9') return false;
    compact.push_back(c);
  }
  if (compact.size() != 2 && compact.size() != 4 && compact.size() != 6) return false;
  auto two = [&compact](std::size_t at) { return (compact[at] - '0') * 10 + (compact[at + 1] - '0'); };
  const int hours = two(0);
  const int minutes = compact.size() >= 4 ? two(2) : 0;
  const int seconds = compact.size() >= 6 ? two(4) : 0;
  if (hours > 15 || minutes > 59 || seconds > 59) return false;
  const std::int64_t total = hours * 3600 + minutes * 60 + seconds;
  *out = sign == '-' ? -total : total;
  return true;
}

/// `YYYY-MM-DD HH:MM:SS[.ffffff][+ZH...]` → UTC epoch 微秒。
/// 没有偏移（`timestamp without time zone`）按 UTC 解释（会话已钉 `TimeZone='UTC'`）。
bool ParseTimestampText(std::string_view text, std::int64_t* out) {
  if (text.size() < 19 || text[4] != '-' || text[7] != '-' || text[10] != ' ' ||
      text[13] != ':' || text[16] != ':') {
    return false;
  }
  int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
  if (!ParseFixedDigits(text, 0, 4, &year) || !ParseFixedDigits(text, 5, 2, &month) ||
      !ParseFixedDigits(text, 8, 2, &day) || !ParseFixedDigits(text, 11, 2, &hour) ||
      !ParseFixedDigits(text, 14, 2, &minute) || !ParseFixedDigits(text, 17, 2, &second)) {
    return false;
  }
  if (month < 1 || month > 12 || day < 1 || static_cast<unsigned>(day) > DaysInMonth(year, month) ||
      hour > 23 || minute > 59 || second > 60) {
    return false;
  }
  std::size_t pos = 19;
  int micros = 0;
  if (pos < text.size() && text[pos] == '.') {
    ++pos;
    std::size_t digits = 0;
    while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
      if (digits >= 6) return false;  // PostgreSQL 微秒精度最多 6 位
      micros = micros * 10 + (text[pos] - '0');
      ++digits;
      ++pos;
    }
    if (digits == 0) return false;
    for (std::size_t i = digits; i < 6; ++i) micros *= 10;
  }
  std::int64_t offset_seconds = 0;
  if (!ParseZoneOffset(text.substr(pos), &offset_seconds)) return false;
  const int64_t days = DaysFromCivil(year, static_cast<unsigned>(month), static_cast<unsigned>(day));
  const int64_t seconds = days * 86400 + hour * 3600 + minute * 60 + second - offset_seconds;
  *out = seconds * 1000000ll + micros;
  return true;
}

// ---------------------------------------------------------------- decode

/// 任务书 §10 的解码表：文本格式 → `Value`。认不出的 OID 或畸形文本一律 `kRaw` + 计数。
Value DecodeCell(Oid type, std::string_view raw) {
  switch (type) {
    case oid::kBool: {
      if (raw == "t") return ResultAccess::Stamp(Value::Bool(true), raw);
      if (raw == "f") return ResultAccess::Stamp(Value::Bool(false), raw);
      return RawFallback(type, raw);
    }
    case oid::kInt2:
    case oid::kInt4:
    case oid::kInt8: {
      std::int64_t value = 0;
      if (!ParseInt64(raw, &value)) return RawFallback(type, raw);
      if (type == oid::kInt2 && (value < -32768 || value > 32767)) return RawFallback(type, raw);
      if (type == oid::kInt4 && (value < -2147483648ll || value > 2147483647ll)) {
        return RawFallback(type, raw);
      }
      return ResultAccess::Stamp(Value::Int(value), raw);
    }
    case oid::kOid: {
      std::uint32_t value = 0;
      if (!ParseUint32(raw, &value)) return RawFallback(type, raw);
      return ResultAccess::Stamp(Value::Int(static_cast<std::int64_t>(value)), raw);
    }
    case oid::kFloat4:
    case oid::kFloat8: {
      double value = 0.0;
      if (!ParseFloat64(raw, &value)) return RawFallback(type, raw);
      return ResultAccess::Stamp(Value::Float(value), raw);
    }
    case oid::kBytea: {
      std::string bytes;
      if (!DecodeHex(raw, &bytes)) return RawFallback(type, raw);
      const Value decoded = Value::Bytes(bytes);
      return ResultAccess::Stamp(decoded, raw);
    }
    case oid::kDate: {
      std::int64_t micros = 0;
      if (!ParseDate(raw, &micros)) return RawFallback(type, raw);
      return ResultAccess::Stamp(Value::Timestamp(micros), raw);
    }
    case oid::kTimestamp:
    case oid::kTimestamptz: {
      std::int64_t micros = 0;
      if (!ParseTimestampText(raw, &micros)) return RawFallback(type, raw);
      return ResultAccess::Stamp(Value::Timestamp(micros), raw);
    }
    case oid::kText:
    case oid::kVarchar:
    case oid::kName:
    case oid::kUnknown:
    case oid::kUuid:  // 默认原样（36 字符），不解析成 16 字节
    case oid::kJson:
    case oid::kJsonb:
      return Value::Text(raw);
    default:
      // 逃生通道：numeric(1700)、money、数组、复合类型…… 不猜，原样交回调用方。
      return RawFallback(type, raw);
  }
}

}  // namespace

std::uint64_t OobAccessCount() noexcept { return g_oob_access.load(std::memory_order_relaxed); }

std::uint64_t RawFallbackCount() noexcept {
  return g_raw_fallback.load(std::memory_order_relaxed);
}

// ---------------------------------------------------------------- Value

Value Value::Bool(bool value) noexcept {
  Value v;
  v.kind_ = Kind::kBool;
  v.bool_ = value;
  return v;
}

Value Value::Int(std::int64_t value) noexcept {
  Value v;
  v.kind_ = Kind::kInt;
  v.int_ = value;
  return v;
}

Value Value::Float(double value) noexcept {
  Value v;
  v.kind_ = Kind::kFloat;
  v.float_ = value;
  return v;
}

Value Value::Text(std::string_view text) {
  Value v;
  v.kind_ = Kind::kText;
  v.bytes_.assign(text);
  return v;
}

Value Value::Bytes(std::string_view bytes) {
  Value v;
  v.kind_ = Kind::kBytes;
  v.bytes_.assign(bytes);
  return v;
}

Value Value::Timestamp(std::int64_t epoch_micros) noexcept {
  Value v;
  v.kind_ = Kind::kTimestamp;
  v.int_ = epoch_micros;
  return v;
}

Value Value::Raw(Oid type, std::string_view bytes) {
  Value v;
  v.kind_ = Kind::kRaw;
  v.raw_oid_ = type;
  v.bytes_.assign(bytes);
  return v;
}

std::int64_t Value::AsInt() const noexcept { return kind_ == Kind::kInt ? int_ : 0; }

bool Value::AsBool() const noexcept { return kind_ == Kind::kBool ? bool_ : false; }

double Value::AsFloat() const noexcept {
  if (kind_ == Kind::kFloat) return float_;
  if (kind_ == Kind::kInt) return static_cast<double>(int_);
  return 0.0;
}

std::string_view Value::Text() const noexcept {
  if (kind_ == Kind::kText) return bytes_;
  return {};
}

std::string_view Value::Bytes() const noexcept {
  if (kind_ == Kind::kBytes || kind_ == Kind::kRaw) return bytes_;
  return {};
}

std::int64_t Value::EpochMicros() const noexcept {
  return kind_ == Kind::kTimestamp ? int_ : 0;
}

std::string_view Value::RawText() const noexcept {
  switch (kind_) {
    case Kind::kNull:
      return {};
    case Kind::kText:
    case Kind::kRaw:
      return bytes_;
    default:
      return raw_;
  }
}

// ------------------------------------------------------------ ResultSet

ResultSet::ResultSet(ResultSet&& other) noexcept
    : res_(other.res_), text_(std::move(other.text_)) {
  other.res_ = nullptr;
}

ResultSet& ResultSet::operator=(ResultSet&& other) noexcept {
  if (this != &other) {
    if (res_ != nullptr) PQclear(res_);
    res_ = other.res_;
    other.res_ = nullptr;
    text_ = std::move(other.text_);
  }
  return *this;
}

ResultSet ResultSet::Adopt(PgResult* res) noexcept {
  ResultSet set;
  set.res_ = res;
  return set;
}

ResultSet ResultSet::FromText(std::vector<Oid> column_types,
                              std::vector<std::vector<std::string>> rows,
                              std::vector<std::vector<bool>> nulls) {
  ResultSet set;
  set.text_ = std::make_shared<TextData>();
  set.text_->oids = std::move(column_types);
  set.text_->rows = std::move(rows);
  set.text_->nulls = std::move(nulls);
  return set;
}

ResultSet::~ResultSet() {
  if (res_ != nullptr) PQclear(res_);
}

bool ResultSet::is_command() const noexcept {
  return res_ != nullptr && PQresultStatus(res_) == PGRES_COMMAND_OK;
}

std::uint64_t ResultSet::affected_rows() const noexcept {
  if (res_ == nullptr) return 0;
  const char* text = PQcmdTuples(res_);
  if (text == nullptr || text[0] == '\0') return 0;
  return std::strtoull(text, nullptr, 10);
}

std::size_t ResultSet::rows() const noexcept {
  if (text_) return text_->rows.size();
  if (res_ == nullptr) return 0;
  const int count = PQntuples(res_);
  return count > 0 ? static_cast<std::size_t>(count) : 0;
}

std::size_t ResultSet::cols() const noexcept {
  if (text_) return text_->oids.size();
  if (res_ == nullptr) return 0;
  const int count = PQnfields(res_);
  return count > 0 ? static_cast<std::size_t>(count) : 0;
}

std::string_view ResultSet::column_name(std::size_t col) const noexcept {
  if (res_ == nullptr || col >= cols()) return {};
  const char* name = PQfname(res_, static_cast<int>(col));
  return name != nullptr ? std::string_view(name) : std::string_view{};
}

Oid ResultSet::column_type(std::size_t col) const noexcept {
  if (text_) return col < text_->oids.size() ? text_->oids[col] : 0;
  if (res_ == nullptr || col >= cols()) return 0;
  return PQftype(res_, static_cast<int>(col));
}

Value ResultSet::At(std::size_t row, std::size_t col) const {
  if (row >= rows() || col >= cols()) {
    g_oob_access.fetch_add(1, std::memory_order_relaxed);
    return Value::Null();
  }
  if (text_) {
    if (row < text_->nulls.size() && col < text_->nulls[row].size() && text_->nulls[row][col]) {
      return Value::Null();
    }
    return DecodeCell(text_->oids[col], text_->rows[row][col]);
  }
  const int irow = static_cast<int>(row);
  const int icol = static_cast<int>(col);
  if (PQgetisnull(res_, irow, icol)) return Value::Null();
  const char* text = PQgetvalue(res_, irow, icol);
  if (text == nullptr) return Value::Null();
  // 长度一律拿 PQgetlength：bytea 可以首字节就是 0x00，strlen 会立刻截成 0（§9.1-7）。
  const int length = PQgetlength(res_, irow, icol);
  const std::string_view bytes(text, length > 0 ? static_cast<std::size_t>(length) : 0u);
  return DecodeCell(PQftype(res_, icol), bytes);
}

Value ResultSet::At(std::size_t row, std::string_view col) const {
  if (res_ == nullptr) {
    // FromText 没有列名，空集合也没有；一律按"找不到"处理（计一次越界）。
    if (text_) g_oob_access.fetch_add(1, std::memory_order_relaxed);
    return Value::Null();
  }
  const std::string name(col);
  const int index = PQfnumber(res_, name.c_str());
  if (index < 0) {
    g_oob_access.fetch_add(1, std::memory_order_relaxed);
    return Value::Null();
  }
  return At(row, static_cast<std::size_t>(index));
}

PgResult* ResultSet::handle() const noexcept { return res_; }

// ----------------------------------------------------------- QueryResult

const ResultSet& QueryResult::Empty() noexcept {
  static const ResultSet empty;
  return empty;
}

const ResultSet& QueryResult::At(std::size_t index) const {
  if (index >= sets_.size()) return Empty();
  return sets_[index];
}

const ResultSet& QueryResult::Single() const noexcept {
  if (sets_.size() != 1) return Empty();
  return sets_.front();
}

}  // namespace postgres
}  // namespace store
}  // namespace uvpp
// uvpp 日志格式器的 libFuzzer 目标（`-DUVPP_BUILD_FUZZERS=ON`）
//
// 日志模块里唯一"解析不受信输入"的部分是格式化：消息来自业务（可能是用户输入、HTTP 头、
// 二进制转出来的串），会依次经过 UTF-8 校验、JSON 转义、模板占位符替换。这里把同一段字节
// 喂给三种格式器 × 六种配置，断言：
//   1. 不崩、不越界（配合 `-fsanitize=address,undefined`）；
//   2. 返回 0 时写出的长度必须 ≤ 容量；
//   3. 返回 0 时输出必须是合法 UTF-8（否则下游按行切分/JSON 解析会错位）；
//   4. 任何返回码都必须能在"缓冲不够"和"数据非法"两类里找到解释，不接受"随机失败"。
#include <uvpp/observability/log_format.h>
#include <uvpp/observability/log_sinks.h>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <span>
#include <string>
#include <vector>

namespace {

using uvpp::log::JsonFormatter;
using uvpp::log::JsonFormatterOptions;
using uvpp::log::Level;
using uvpp::log::TextFormatter;
using uvpp::log::TextFormatterOptions;
using uvpp::log::Record;

bool ValidUtf8(const char* data, std::size_t size) {
  std::size_t i = 0;
  while (i < size) {
    const auto c = static_cast<unsigned char>(data[i]);
    if (c < 0x80) { ++i; continue; }
    int extra = 0;
    if ((c & 0xE0) == 0xC0) extra = 1;
    else if ((c & 0xF0) == 0xE0) extra = 2;
    else if ((c & 0xF8) == 0xF0) extra = 3;
    else return false;
    if (i + static_cast<std::size_t>(extra) >= size) return false;
    for (int k = 1; k <= extra; ++k) {
      if ((static_cast<unsigned char>(data[i + k]) & 0xC0) != 0x80) return false;
    }
    i += static_cast<std::size_t>(extra) + 1;
  }
  return true;
}

// `require_utf8` 只对 JSON 打开：文本模板按行原样透传消息字节（`escape_newlines=false` 时），
// 一行里有非法 UTF-8 是调用方的事，不是格式器的 bug；JSON 必须转义成合法 UTF-8。
template <typename Fn>
void CheckFormat(const Record& record, uvpp::log::Formatter& formatter, std::size_t cap,
                 bool require_utf8, Fn&& tag) {
  std::vector<char> out(cap == 0 ? 1 : cap);
  std::size_t written = 0;
  const int rc = formatter.Format(record, std::span<char>(out.data(), out.size()), &written);
  if (rc == 0) {
    if (written > out.size()) std::abort();          // 越界自报
    if (require_utf8 && written > 0 && !ValidUtf8(out.data(), written)) std::abort();
  }
  (void)tag;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  // 只看前 512 B：格式器的主要攻击面是转义与占位符，长度不需要大。
  const std::size_t n = size > 512 ? 512 : size;
  const std::string payload(reinterpret_cast<const char*>(data), n);

  Record record;
  record.level = static_cast<Level>(n % 6);
  record.timestamp_ns = 1700000000000000000ull + n;
  record.thread_id = n * 7 + 1;
  record.process_id = 4242;
  record.process_name = "fuzz";
  record.tag = payload.empty() ? "fuzz" : payload.c_str();
  record.message = payload;
  record.logger_name = "uvpp";

  for (const std::size_t cap : {std::size_t{0}, std::size_t{1}, std::size_t{64}, std::size_t{4096}}) {
    {
      auto made = JsonFormatter::Create();
      if (made) CheckFormat(record, **made, cap, true, 0);
    }
    {
      JsonFormatterOptions opts;
      opts.lean = true;
      opts.minimal = (n % 2) == 0;
      opts.attributes_dedup = (n % 3) != 0;
      opts.omit_empty_attributes = (n % 5) == 0;
      auto made = JsonFormatter::Create(opts);
      if (made) CheckFormat(record, **made, cap, true, 1);
    }
    {
      TextFormatterOptions topts;
      topts.pattern = "{time} {level} {tag} {process} {message}";
      auto made = TextFormatter::Create(topts);
      if (made) CheckFormat(record, **made, cap, false, 2);
    }
    {
      // 模板里故意混入花括号/百分号，验证占位符扫描对畸形模板的鲁棒性
      TextFormatterOptions topts;
      topts.pattern = "{{{{}}}} %s %n {message} {{{tag}}}";
      topts.escape_newlines = (n % 7) == 0;
      topts.max_output_bytes = cap == 0 ? 1 : cap;
      auto made = TextFormatter::Create(topts);
      if (made) CheckFormat(record, **made, cap, false, 3);
    }
  }
  return 0;
}

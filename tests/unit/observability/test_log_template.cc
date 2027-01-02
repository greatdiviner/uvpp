// v5.3 日志模板、字段、上下文与多目的地测试。
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <filesystem>
#include <condition_variable>
#include <cstdio>
#include <unistd.h>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <uv.h>

#include <uvpp/observability/log.h>
#include <uvpp/core/go.h>
#include <uvpp/observability/log_format.h>
#include <uvpp/observability/log_sinks.h>
#include <uvpp/observability/trace.h>

#include "test_framework.h"

namespace {
// `MemorySink::records()` 返回快照拷贝：把"最后一条"取成一个值，
// 避免 `records().back().message` 这种"临时 vector 内的引用"（ASan: heap-use-after-free）。
inline uvpp::log::StoredRecord LastRecord(uvpp::log::MemorySink& sink) {
  auto snapshot = sink.records();
  return snapshot.empty() ? uvpp::log::StoredRecord{} : snapshot.back();
}


std::atomic<int> callback_count{0};
std::string callback_last;

using namespace uvpp;
using namespace uvpp::log;

Record SampleRecord() {
  Record r;
  r.level = Level::kWarn;
  r.timestamp_ns = 1700000000123456789ULL;  // 2023-11-14T22:13:20.123456789Z
  r.thread_id = 42;
  r.process_id = 777;
  r.tag = "net.kcp";
  r.message = "conv migrated";
  r.logger_name = "uvpp";
  r.service_name = "uvpp-node";
  r.env = "prod";
  r.host = "host-a";
  r.source = SourceLocation{"src/transport/kcp.cc", 42, "OnRead"};
  r.trace_id = *trace::TraceId::Parse("0123456789abcdef0123456789abcdef");
  r.span_id = "0123456789abcdef";
  r.parent_span_id = "fedcba9876543210";
  r.request_id = "req-7";
  r.node_id = "node-9";
  r.error_code = -110;
  return r;
}

std::shared_ptr<TextFormatter> MakeText(std::string pattern, bool redact = true,
                                        bool escape_newlines = false,
                                        TimestampPrecision precision = TimestampPrecision::kMilliseconds,
                                        std::size_t max_bytes = 4096) {
  TextFormatterOptions opts;
  opts.pattern = std::move(pattern);
  opts.timezone = TimeZone::kUtc;
  opts.precision = precision;
  opts.color = false;
  opts.redact_sensitive = redact;
  opts.escape_newlines = escape_newlines;
  opts.max_output_bytes = max_bytes;
  auto created = TextFormatter::Create(std::move(opts));
  CHECK_TRUE(static_cast<bool>(created));
  return *created;
}

std::string FormatText(const std::shared_ptr<TextFormatter>& formatter, const Record& record,
                       std::size_t buffer_size = 4096, int* rc_out = nullptr) {
  std::vector<char> buf(buffer_size);
  std::size_t written = 0;
  const int rc = formatter->Format(record, std::span<char>(buf.data(), buf.size()), &written);
  if (rc_out != nullptr) *rc_out = rc;
  if (rc != 0) return {};
  return std::string(buf.data(), written);
}

struct GateSink final : Sink {
  std::mutex mu;
  std::condition_variable cv;
  bool open = false;
  std::vector<std::string> lines;
  int Write(const Record& r) noexcept override {
    std::unique_lock<std::mutex> lock(mu);
    cv.wait(lock, [this] { return open; });
    lines.emplace_back(r.message);
    return 0;
  }
  void Release() {
    {
      std::lock_guard<std::mutex> lock(mu);
      open = true;
    }
    cv.notify_all();
  }
};

struct CaptureByteSink final : ByteSink {
  std::mutex mu;
  std::string bytes;
  int Write(std::string_view data) noexcept override {
    std::lock_guard<std::mutex> lock(mu);
    bytes.append(data.data(), data.size());
    return 0;
  }
  std::string Get() {
    std::lock_guard<std::mutex> lock(mu);
    return bytes;
  }
};

struct FailingSink final : Sink {
  int Write(const Record&) noexcept override { return UV_EIO; }
};

LogContext MakeContext(std::string request_id) {
  LogContext ctx;
  ctx.request_id = std::move(request_id);
  return ctx;
}

Task<void> ContextChild(std::string* seen_parent, std::string* seen_inside) {
  *seen_parent = CurrentContext().request_id;
  ContextScope child(MakeContext("child"));
  *seen_inside = CurrentContext().request_id;
  co_await SleepFor(std::chrono::milliseconds(1));
  *seen_inside += ":" + CurrentContext().request_id;
  co_return;
}

Task<void> ContextWorker(std::string id, std::vector<std::string>* seen,
                         std::chrono::milliseconds delay) {
  ContextScope scope(MakeContext(id));
  ScopedField field("worker", id);
  seen->push_back("start:" + CurrentContext().request_id);
  co_await SleepFor(delay);
  const std::string field_text =
      CurrentContext().fields.empty() ? std::string() : CurrentContext().fields.back().text;
  seen->push_back("after:" + CurrentContext().request_id + ":" + field_text);
  std::string child_parent;
  std::string child_inside;
  co_await ContextChild(&child_parent, &child_inside);
  seen->push_back("child=" + child_parent + "/" + child_inside);
  seen->push_back("end:" + CurrentContext().request_id + ":" +
                  std::to_string(CurrentContext().fields.size()));
  co_return;
}

std::string ReadFile(const std::string& path) {
  std::FILE* f = std::fopen(path.c_str(), "rb");
  if (f == nullptr) return {};
  std::string out;
  char buf[512];
  for (;;) {
    const std::size_t n = std::fread(buf, 1, sizeof(buf), f);
    out.append(buf, n);
    if (n < sizeof(buf)) break;
  }
  std::fclose(f);
  return out;
}

}  // namespace

UVPP_TEST(log_template, compile_validation_and_literal_braces) {
  auto ok = MakeText("{{literal}} {level} }}");
  const std::string out = FormatText(ok, SampleRecord());
  CHECK_EQ(out, std::string("{literal} WARN }"));

  TextFormatterOptions bad;
  bad.pattern = "{unclosed";
  CHECK_EQ(TextFormatter::Create(bad).error(), UV_EINVAL);
  bad.pattern = "{bad name}";
  CHECK_EQ(TextFormatter::Create(bad).error(), UV_EINVAL);
  bad.pattern = "{level:??}";
  CHECK_EQ(TextFormatter::Create(bad).error(), UV_EINVAL);
  bad.pattern = "{level:<}";
  CHECK_EQ(TextFormatter::Create(bad).error(), UV_EINVAL);
  bad.pattern = "{timestamp:rfc3339ms}";
  CHECK_TRUE(static_cast<bool>(TextFormatter::Create(bad)));
}

UVPP_TEST(log_template, text_fields_timestamp_and_alignment) {
  auto fmt = MakeText(
      "{timestamp:rfc3339ms} {level:<5}|{level_short}|{level:lower}|{severity_number} "
      "[{tag}] [{caller}] [{file}:{line}:{function}] [{tid}/{pid}] "
      "[{trace_id}/{trace_id:short}/{span_id}/{parent_span_id}/{request_id}/{node_id}] "
      "[{service}/{env}/{host}] [{error}] {message}");
  Record r = SampleRecord();
  const std::string out = FormatText(fmt, r);
  const std::string expected =
      "2023-11-14T22:13:20.123+00:00 WARN |W|warn|13 [net.kcp] [kcp.cc:42] "
      "[kcp.cc:42:OnRead] [42/777] "
      "[0123456789abcdef0123456789abcdef/89abcdef/0123456789abcdef/fedcba9876543210/req-7/node-9] "
      "[uvpp-node/prod/host-a] [-110] conv migrated";
  CHECK_EQ(out, expected);

  auto time_fmt = MakeText("{timestamp:%Y/%m/%d %H:%M:%S.%6f %z %j} | {timestamp:unix} | "
                           "{timestamp:unix_ms} | {timestamp:rfc3339us}");
  const std::string t = FormatText(time_fmt, r);
  CHECK_EQ(t, std::string("2023/11/14 22:13:20.123456 +0000 318 | 1700000000 | "
                          "1700000000123 | 2023-11-14T22:13:20.123456+00:00"));

  auto err_fmt = MakeText("{error}|{error:name}");
  CHECK_EQ(FormatText(err_fmt, r), std::string("-110|ETIMEDOUT"));

  // 对齐/大小写/截断/默认值。
  auto style = MakeText("[{level:>7}] [{level:upper}] [{tag:.4}] [{span_id}] [{request_id:-}] "
                        "[{missing:-}] [{trace_id:short}]");
  r.span_id = {};
  r.request_id = {};
  const std::string styled = FormatText(style, r);
  CHECK_EQ(styled, std::string("[   WARN] [WARN] [net.] [] [-] [-] [89abcdef]"));
}

UVPP_TEST(log_template, message_newlines_json_and_truncation) {
  Record r = SampleRecord();
  r.message = "line1\nline2\t\"x\"";
  auto plain = MakeText("{message}");
  CHECK_EQ(FormatText(plain, r), std::string("line1\nline2\t\"x\""));
  auto escaped = MakeText("{message}", true, true);
  CHECK_EQ(FormatText(escaped, r), std::string("line1\\nline2\t\"x\""));
  auto json_msg = MakeText("{message:json}");
  CHECK_EQ(FormatText(json_msg, r), std::string("line1\\nline2\\t\\\"x\\\""));

  auto small = MakeText("{message}", true, false, TimestampPrecision::kMilliseconds, 8);
  r.message = "你好世界abcdef";
  const std::string truncated = FormatText(small, r, 256);
  CHECK_TRUE(truncated.size() <= 8);
  // 截断处不能留下半个 UTF-8 字符（"你好" = 6 字节）。
  CHECK_EQ(truncated, std::string("你好"));
}

UVPP_TEST(log_template, json_formatter_escaping_fields_and_otel_mode) {
  Record r = SampleRecord();
  const std::string json_message = std::string("a\"b\\c\n") + "中文" + std::string(1, '\xFF');
  r.message = json_message;
  FieldValue fields[5];
  fields[0].key = "attempt";
  fields[0].kind = ValueKind::kInt;
  fields[0].i64 = 3;
  fields[0].text = "3";
  fields[1].key = "ok";
  fields[1].kind = ValueKind::kBool;
  fields[1].b = true;
  fields[2].key = "ratio";
  fields[2].kind = ValueKind::kDouble;
  fields[2].f64 = 0.5;
  fields[3].key = "authorization";
  fields[3].kind = ValueKind::kString;
  fields[3].text = "Bearer top-secret";
  fields[4].key = "tenant";
  fields[4].kind = ValueKind::kString;
  fields[4].text = "acme";
  r.fields = std::span<const FieldValue>(fields, 5);
  r.request_id = {};

  JsonFormatterOptions jopt;
  jopt.timezone = TimeZone::kUtc;
  jopt.precision = TimestampPrecision::kMilliseconds;
  auto jf = *JsonFormatter::Create(jopt);
  std::vector<char> buf(4096);
  std::size_t written = 0;
  CHECK_EQ(jf->Format(r, std::span<char>(buf.data(), buf.size()), &written), 0);
  const std::string json(buf.data(), written);
  CHECK_TRUE(json.find("\"timestamp\":\"2023-11-14T22:13:20.123+00:00\"") != std::string::npos);
  CHECK_TRUE(json.find("\"level\":\"WARN\"") != std::string::npos);
  CHECK_TRUE(json.find("\"severity_number\":13") != std::string::npos);
  CHECK_TRUE(json.find("\"message\":\"a\\\"b\\\\c\\n中文") != std::string::npos);
  CHECK_TRUE(json.find("\\uFFFD") == std::string::npos);  // 非法字节替换为 UTF-8 U+FFFD 字节，而非 \u 转义
  CHECK_TRUE(json.find("\xEF\xBF\xBD") != std::string::npos);
  CHECK_TRUE(json.find("\"trace_id\":\"0123456789abcdef0123456789abcdef\"") != std::string::npos);
  CHECK_TRUE(json.find("\"span_id\":\"0123456789abcdef\"") != std::string::npos);
  CHECK_TRUE(json.find("\"request_id\"") == std::string::npos);  // 空字段默认省略
  CHECK_TRUE(json.find("\"attempt\":3") != std::string::npos);
  CHECK_TRUE(json.find("\"ok\":true") != std::string::npos);
  CHECK_TRUE(json.find("\"ratio\":0.5") != std::string::npos);
  CHECK_TRUE(json.find("\"authorization\":\"***\"") != std::string::npos);
  CHECK_TRUE(json.find("top-secret") == std::string::npos);
  CHECK_TRUE(json.find('\n') == std::string::npos);

  JsonFormatterOptions oopt;
  oopt.timezone = TimeZone::kUtc;
  oopt.otel_fields = true;
  auto otel = *JsonFormatter::Create(oopt);
  CHECK_EQ(otel->Format(r, std::span<char>(buf.data(), buf.size()), &written), 0);
  const std::string oj(buf.data(), written);
  CHECK_TRUE(oj.find("\"severity_text\":\"WARN\"") != std::string::npos);
  CHECK_TRUE(oj.find("\"severity_number\":13") != std::string::npos);
  CHECK_TRUE(oj.find("\"body\":") != std::string::npos);
  CHECK_TRUE(oj.find("\"caller\":\"kcp.cc:42\"") != std::string::npos);
  CHECK_TRUE(oj.find("\"attributes\":{") != std::string::npos);

  // 精简模式：省略同进程/同日志器恒定的 pid/tid/process/logger，保留 tag 与其它字段。
  JsonFormatterOptions lopt;
  lopt.timezone = TimeZone::kUtc;
  lopt.lean = true;
  auto lean = *JsonFormatter::Create(lopt);
  CHECK_EQ(lean->Format(r, std::span<char>(buf.data(), buf.size()), &written), 0);
  const std::string lj(buf.data(), written);
  CHECK_TRUE(lj.find("\"pid\"") == std::string::npos);
  CHECK_TRUE(lj.find("\"tid\"") == std::string::npos);
  CHECK_TRUE(lj.find("\"process\"") == std::string::npos);
  CHECK_TRUE(lj.find("\"logger\"") == std::string::npos);
  CHECK_TRUE(lj.find("\"tag\":\"net.kcp\"") != std::string::npos);
  CHECK_TRUE(lj.find("\"level\":\"WARN\"") != std::string::npos);
  CHECK_TRUE(lj.find("\"attempt\":3") != std::string::npos);
  CHECK_TRUE(lj.find("\"authorization\":\"***\"") != std::string::npos);
  CHECK_TRUE(lj.size() < json.size());
  CHECK_TRUE(lj.find('\n') == std::string::npos);

  // 非精简模式仍带 pid/process/tid/logger。
  CHECK_TRUE(json.find("\"pid\":777") != std::string::npos);
  CHECK_TRUE(json.find("\"tid\":42") != std::string::npos);
  CHECK_TRUE(json.find("\"logger\":\"uvpp\"") != std::string::npos);

  // 小缓冲返回 ENOBUFS 而不是输出截断 JSON。
  std::vector<char> tiny(16);
  CHECK_EQ(jf->Format(r, std::span<char>(tiny.data(), tiny.size()), &written), UV_ENOBUFS);
}

UVPP_TEST(log_template, custom_kv_fields_redaction_and_default) {
  Record r = SampleRecord();
  FieldValue fields[4];
  fields[0].key = "order_id";
  fields[0].text = "o-1";
  fields[1].key = "token";
  fields[1].text = "tok-123";
  fields[2].key = "retries";
  fields[2].kind = ValueKind::kInt;
  fields[2].i64 = 2;
  fields[2].text = "2";
  fields[3].key = "tenant";
  fields[3].text = "acme";
  r.fields = std::span<const FieldValue>(fields, 4);

  auto fmt = MakeText("{order_id}|{kv:token}|{kv:retries}|{kv:tenant}|{kv}|{kv:json}|{missing:-}");
  const std::string out = FormatText(fmt, r);
  CHECK_EQ(out,
           std::string("o-1|***|2|acme|order_id=o-1 token=*** retries=2 tenant=acme|"
                       "{\"order_id\":\"o-1\",\"token\":\"***\",\"retries\":2,\"tenant\":\"acme\"}|-"));

  auto no_redact = MakeText("{token}|{kv:token}", false);
  CHECK_EQ(FormatText(no_redact, r), std::string("tok-123|tok-123"));
}

UVPP_TEST(log_template, context_scope_scoped_field_and_trace_span) {
  MemorySink memory;
  Logger logger(Level::kTrace, &memory);
  const auto trace_id = *trace::TraceId::Parse("00112233445566778899aabbccddeeff");
  const auto span = *trace::SpanId::Parse("0011223344556677");
  const auto parent = *trace::SpanId::Parse("8899aabbccddeeff");
  {
    trace::Scope old_trace_scope(trace_id);  // 旧 API 仍生效
    CHECK_TRUE(trace::Current() == trace_id);
  }
  {
    LogContext ctx;
    ctx.request_id = "req-ctx";
    ctx.node_id = "node-ctx";
    ctx.service_name = "svc";
    ctx.env = "test";
    ctx.logger_name = "biz";
    ContextScope scope(ctx);
    ScopedField f1("tenant", "acme");
    ScopedField f2("attempt", std::int64_t{3});
    {
      trace::SpanScope span_scope(trace_id, span, parent);
      CHECK_TRUE(trace::Current() == trace_id);
      CHECK_TRUE(trace::CurrentSpanContext().span == span);
      CHECK_TRUE(trace::CurrentSpanContext().parent == parent);
      UVPP_LOG_AT(logger, Level::kInfo, "order.pay", "paid");
    }
    // SpanScope 退出后 span 不再带出；request/tenant 仍在。
    logger.Info("order.pay", "after span");
  }
  CHECK_EQ(trace::Current().valid(), false);

  const auto records = memory.records();
  CHECK_EQ(records.size(), std::size_t{2});
  if (records.size() == 2) {
    const StoredRecord& r0 = records[0];
    CHECK_EQ(r0.trace_id.ToHex(), trace_id.ToHex());
    CHECK_EQ(r0.span_id, std::string("0011223344556677"));
    CHECK_EQ(r0.parent_span_id, std::string("8899aabbccddeeff"));
    CHECK_EQ(r0.request_id, std::string("req-ctx"));
    CHECK_EQ(r0.node_id, std::string("node-ctx"));
    CHECK_EQ(r0.service_name, std::string("svc"));
    CHECK_EQ(r0.env, std::string("test"));
    CHECK_EQ(r0.logger_name, std::string("biz"));
    CHECK_EQ(r0.file.find("test_log_template.cc") != std::string::npos, true);
    CHECK_TRUE(r0.line > 0);
    CHECK_TRUE(r0.function.find("context_scope_scoped_field_and_trace_span") != std::string::npos);
    bool found_tenant = false, found_attempt = false;
    for (const auto& f : r0.fields) {
      if (f.key == "tenant") {
        found_tenant = true;
        CHECK_EQ(f.text, std::string("acme"));
      }
      if (f.key == "attempt") {
        found_attempt = true;
        CHECK_TRUE(f.kind == ValueKind::kInt);
        CHECK_EQ(f.text, std::string("3"));
      }
    }
    CHECK_TRUE(found_tenant);
    CHECK_TRUE(found_attempt);

    CHECK_EQ(records[1].span_id, std::string());
    CHECK_EQ(records[1].request_id, std::string("req-ctx"));
  }
  // 退出全部作用域后上下文清空。
  CHECK_EQ(CurrentContext().request_id, std::string());
}

UVPP_TEST(log_template, source_toggle_and_legacy_calls_keep_empty_source) {
  MemorySink memory;
  Logger logger(Level::kInfo, &memory);
  logger.LogAt(Level::kInfo, "t", "m", SourceLocation{"a/b.cc", 9, "fn"});
  logger.Info("t", "legacy");
  logger.SetSourceEnabled(false);
  logger.LogAt(Level::kInfo, "t", "no-source", SourceLocation{"a/b.cc", 9, "fn"});
  const auto recs = memory.records();
  CHECK_EQ(recs.size(), std::size_t{3});
  if (recs.size() == 3) {
    CHECK_EQ(recs[0].file, std::string("a/b.cc"));
    CHECK_EQ(recs[0].line, 9u);
    CHECK_EQ(recs[1].file, std::string());
    CHECK_EQ(recs[2].file, std::string());
  }
}

UVPP_TEST(log_template, trace_span_id_and_traceparent) {
  auto t = trace::TraceId::Parse("0123456789abcdef0123456789abcdef");
  CHECK_TRUE(static_cast<bool>(t));
  auto bad = trace::TraceId::Parse("xyz");
  CHECK_FALSE(static_cast<bool>(bad));
  const auto span = *trace::SpanId::Parse("0123456789abcdef");
  CHECK_EQ(span.ToHex(), std::string("0123456789abcdef"));
  auto bad_span = trace::SpanId::Parse("0123456789abcdeg");
  CHECK_FALSE(static_cast<bool>(bad_span));

  const std::string tp = "00-0123456789abcdef0123456789abcdef-0123456789abcdef-01";
  auto parsed = trace::ParseTraceparent(tp);
  CHECK_TRUE(static_cast<bool>(parsed));
  if (parsed) {
    CHECK_TRUE(parsed->trace == *t);
    CHECK_TRUE(parsed->span == span);
    CHECK_EQ(static_cast<int>(parsed->flags), 1);
    CHECK_EQ(trace::FormatTraceparent(*parsed), tp);
  }
  CHECK_EQ(trace::ParseTraceparent("00-00000000000000000000000000000000-0123456789abcdef-01").error(), UV_EINVAL);
  CHECK_EQ(trace::ParseTraceparent("00-0123456789abcdef0123456789abcdef-0000000000000000-01").error(), UV_EINVAL);
  CHECK_EQ(trace::ParseTraceparent("00-0123456789abcdef0123456789abcdef-0123456789abcdef-zz").error(), UV_EINVAL);
  CHECK_EQ(trace::ParseTraceparent("bad").error(), UV_EINVAL);
  CHECK_EQ(trace::FormatTraceparent(trace::SpanContext{}), std::string());
}

UVPP_TEST(log_template, console_sink_pattern_json_and_filters) {
  std::FILE* tmp = std::tmpfile();
  CHECK_TRUE(tmp != nullptr);
  ConsoleSink::Options opts;
  opts.pattern = "{level:<5} [{tag}] [{trace_id}/{span_id}] [{caller}] {message}";
  opts.stream_override = tmp;
  opts.color = ColorMode::kNever;
  opts.tag_prefixes = {"net."};
  auto sink = *ConsoleSink::Create(opts);
  sink->Write(SampleRecord());  // 命中
  Record filtered = SampleRecord();
  filtered.tag = "web.http";
  sink->Write(filtered);  // tag 不匹配
  filtered.tag = "net.tcp";
  filtered.level = Level::kDebug;
  filtered.message = "no newline";
  sink->Write(filtered);
  sink->Flush();
  std::fseek(tmp, 0, SEEK_SET);
  std::string content;
  char buf[512];
  for (;;) {
    const std::size_t n = std::fread(buf, 1, sizeof(buf), tmp);
    content.append(buf, n);
    if (n < sizeof(buf)) break;
  }
  std::fclose(tmp);
  CHECK_EQ(content, std::string("WARN  [net.kcp] [0123456789abcdef0123456789abcdef/0123456789abcdef] [kcp.cc:42] conv migrated\n"
                                "DEBUG [net.tcp] [0123456789abcdef0123456789abcdef/0123456789abcdef] [kcp.cc:42] no newline\n"));
}

UVPP_TEST(log_template, json_minimal_matches_explicit_flags) {
  auto render = [](const JsonFormatterOptions& opt, const Record& r) {
    auto jf = JsonFormatter::Create(opt);
    CHECK_TRUE(jf);
    std::vector<char> buf(4096);
    std::size_t written = 0;
    if (!jf) return std::string();
    CHECK_EQ((*jf)->Format(r, std::span<char>(buf.data(), buf.size()), &written), 0);
    return std::string(buf.data(), written);
  };
  JsonFormatterOptions minimal;
  minimal.timezone = TimeZone::kUtc;
  minimal.minimal = true;

  JsonFormatterOptions explicit_flags;
  explicit_flags.timezone = TimeZone::kUtc;
  explicit_flags.lean = true;
  explicit_flags.omit_empty_attributes = true;
  explicit_flags.drop_deployment = true;
  explicit_flags.drop_caller = true;
  explicit_flags.drop_severity_number = true;
  explicit_flags.attributes_dedup = true;
  explicit_flags.short_keys = true;  // minimal 会连带打开 short_keys（7.24.9 起）

  // 1) 无结构化字段：走“缓存前缀 + message”整行快路径，必须与逐字段版逐字节相同。
  Record bare;
  bare.level = Level::kInfo;
  bare.timestamp_ns = 1700000000123456789ULL;
  bare.tag = "net.kcp";
  bare.message = "plain \"line\"\n";
  const std::string minimal_bare = render(minimal, bare);
  CHECK_EQ(minimal_bare, render(explicit_flags, bare));
  CHECK_TRUE(minimal_bare.find("\"g\":\"net.kcp\"") != std::string::npos);
  CHECK_TRUE(minimal_bare.find("\"l\":\"I\"") != std::string::npos);
  // 紧凑时间戳：ISO 8601 basic + UTC 的 Z（1700000000123456789 ns → 20231114T221320.123Z）。
  CHECK_TRUE(minimal_bare.find("\"t\":\"20231114T221320.123Z\"") != std::string::npos);
  CHECK_TRUE(minimal_bare.find("\"m\":\"plain") != std::string::npos);
  CHECK_TRUE(minimal_bare.find("\"severity_number\"") == std::string::npos);
  CHECK_TRUE(minimal_bare.find("\"attributes\"") == std::string::npos);
  CHECK_TRUE(minimal_bare.find("\"pid\"") == std::string::npos);
  CHECK_TRUE(minimal_bare.find("\"file\"") == std::string::npos);
  CHECK_TRUE(minimal_bare.find('\n') == std::string::npos);

  // 2) 带 trace/span/request/node/coroutine/error：回落通用路径，字段集仍是“外层一套 + fields”。
  Record rich = SampleRecord();
  const std::string minimal_rich = render(minimal, rich);
  CHECK_EQ(minimal_rich, render(explicit_flags, rich));
  CHECK_TRUE(minimal_rich.find("\"trace_id\":\"0123456789abcdef0123456789abcdef\"") !=
             std::string::npos);
  CHECK_TRUE(minimal_rich.find("\"request_id\":\"req-7\"") != std::string::npos);
  CHECK_TRUE(minimal_rich.find("\"node_id\":\"node-9\"") != std::string::npos);
  CHECK_TRUE(minimal_rich.find("\"error\":-110") != std::string::npos);
  CHECK_TRUE(minimal_rich.find("\"service\"") == std::string::npos);
  CHECK_TRUE(minimal_rich.find("\"host\"") == std::string::npos);
  CHECK_TRUE(minimal_rich.find("\"file\"") == std::string::npos);
  CHECK_TRUE(minimal_rich.find("\"severity_number\"") == std::string::npos);
  // 无结构化字段时 attributes 整体省略（不是输出空对象）。
  CHECK_TRUE(minimal_rich.find("\"attributes\"") == std::string::npos);

  // 3) 字节数：short_keys 的唯一目的就是省字节，必须真的省下来（同一条 bare 记录）。
  JsonFormatterOptions long_form = explicit_flags;
  long_form.short_keys = false;
  const std::string long_bare = render(long_form, bare);
  CHECK_TRUE(!long_bare.empty());
  CHECK_TRUE(minimal_bare.size() < long_bare.size());
  // 32 B 正文 + 7 B tag 的典型行：长键 121 B、短键 94 B（-22%），门槛设 15% 防回归。
  CHECK_TRUE(minimal_bare.size() * 100 <= long_bare.size() * 85);

  // 4) 多字段记录：minimal 与显式 flag 版同样逐字节一致。
  Record with_fields = SampleRecord();
  with_fields.trace_id = {};
  with_fields.span_id = {};
  with_fields.parent_span_id = {};
  FieldValue f0;
  f0.key = "attempt";
  f0.kind = ValueKind::kInt;
  f0.i64 = 3;
  with_fields.fields = std::span<const FieldValue>(&f0, 1);
  const std::string minimal_fields = render(minimal, with_fields);
  CHECK_EQ(minimal_fields, render(explicit_flags, with_fields));
  // attributes 只留真正的结构化字段：外层已输出的 tag/request_id/service 等不再重复。
  const std::size_t attrs = minimal_fields.find("\"a\":");
  CHECK_TRUE(attrs != std::string::npos);
  const std::string attrs_part = minimal_fields.substr(attrs);
  CHECK_TRUE(attrs_part.find("\"attempt\":3") != std::string::npos);
  CHECK_TRUE(attrs_part.find("\"request_id\"") == std::string::npos);
  CHECK_TRUE(attrs_part.find("\"tag\"") == std::string::npos);
  CHECK_TRUE(attrs_part.find("\"service\"") == std::string::npos);
}

UVPP_TEST(log_template, json_lean_sink_option) {
  namespace fs = std::filesystem;
  const std::string base = "/tmp/uvpp_log_lean_" + std::to_string(static_cast<long>(getpid()));
  std::error_code ec;
  fs::remove_all(base, ec);
  auto dump = [&](const std::string& sub, bool lean) {
    FileSink::Options opts;
    opts.directory = base + "/" + sub;
    opts.module = "lean";
    opts.process = "worker";
    opts.json = true;
    opts.json_lean = lean;
    opts.quota_bytes = 1024 * 1024;
    opts.compress_old = false;
    opts.file_bytes = 1024 * 1024;
    opts.flush_each = true;
    opts.ring_bytes = 4096;
    opts.flush_interval = std::chrono::milliseconds(0);
    auto created = FileSink::Create(opts);
    CHECK_TRUE(created);
    if (!created) return std::string();
    auto sink = *created;
    Record r;
    r.level = Level::kInfo;
    r.tag = "net.kcp";
    r.logger_name = "uvpp";
    r.message = "lean-check";
    CHECK_EQ(sink->Write(r), 0);
    sink->Flush();
    sink->Close();
    std::string out;
    for (const auto& entry : fs::directory_iterator(opts.directory)) {
      const std::string name = entry.path().filename().string();
      if (name.empty() || name[0] == '.') continue;
      out += ReadFile(entry.path());
    }
    return out;
  };
  const std::string full = dump("full", false);
  const std::string lean = dump("lean", true);
  CHECK_TRUE(full.find("\"pid\"") != std::string::npos);
  CHECK_TRUE(full.find("\"logger\"") != std::string::npos);
  CHECK_TRUE(full.find("\"tag\":\"net.kcp\"") != std::string::npos);
  CHECK_TRUE(lean.find("\"lean-check\"") != std::string::npos);
  CHECK_TRUE(lean.find("\"pid\"") == std::string::npos);
  CHECK_TRUE(lean.find("\"logger\"") == std::string::npos);
  CHECK_TRUE(lean.find("\"tid\"") == std::string::npos);
  CHECK_TRUE(lean.find("\"tag\":\"net.kcp\"") != std::string::npos);
  CHECK_TRUE(lean.size() < full.size());
  fs::remove_all(base, ec);
}

UVPP_TEST(log_template, file_sink_rotation_and_contents) {
  namespace fs = std::filesystem;
  const fs::path dir = "/tmp/uvpp_log_rotate_" + std::to_string(static_cast<long>(getpid()));
  std::error_code ec;
  fs::remove_all(dir, ec);
  FileSink::Options opts;
  opts.directory = dir.string();
  opts.module = "rotate";
  opts.process = "worker";
  opts.file_bytes = 40;
  opts.quota_bytes = 1024 * 1024;
  opts.compress_old = false;
  opts.pattern = "{level} {message}";
  opts.flush_each = true;
  opts.ring_bytes = 4096;
  opts.flush_interval = std::chrono::milliseconds(0);
  auto created = FileSink::Create(opts);
  CHECK_TRUE(created);
  if (!created) return;
  auto sink = *created;
  for (int i = 0; i < 6; ++i) {
    const std::string message = "line-" + std::to_string(i) + "-xxxxxxxxxxxxxxxx";
    Record r;
    r.level = Level::kInfo;
    r.tag = "file";
    r.message = message;
    CHECK_EQ(sink->Write(r), 0);
  }
  sink->Flush();
  const FileSink::Stats stats = sink->stats();
  CHECK_TRUE(stats.rotations >= 2);
  CHECK_EQ(stats.dropped, std::uint64_t{0});
  sink->Close();
  const std::string prefix = "rotate.worker.";
  std::size_t files = 0;
  bool saw_last = false;
  for (const auto& entry : fs::directory_iterator(dir)) {
    const std::string name = entry.path().filename().string();
    if (!name.empty() && name[0] == '.') continue;
    ++files;
    CHECK_TRUE(name.rfind(prefix, 0) == 0);
    CHECK_TRUE(name.size() > 4 && name.substr(name.size() - 4) == ".log");
    if (ReadFile(entry.path()).find("line-5-") != std::string::npos) saw_last = true;
  }
  CHECK_TRUE(files >= 3);
  CHECK_TRUE(saw_last);
  fs::remove_all(dir, ec);
  FileSink::Options bad;
  CHECK_EQ(FileSink::Create(bad).error(), UV_EINVAL);
}

UVPP_TEST(log_template, logger_configure_custom_destination_and_factory) {
  auto dest = std::make_shared<CaptureByteSink>();
  LoggerOptions cfg;
  cfg.min_level = Level::kDebug;
  cfg.pattern = "{level:<5} [{trace_id}/{span_id}] [{kv:order_id}] {message}";
  cfg.timezone = TimeZone::kUtc;
  cfg.destination = dest;
  Logger logger(Level::kInfo);
  CHECK_TRUE(static_cast<bool>(logger.Configure(cfg)));
  Record r = SampleRecord();
  FieldValue f;
  f.key = "order_id";
  f.text = "o-42";
  r.fields = std::span<const FieldValue>(&f, 1);
  CHECK_EQ(logger.LogWithFields(Level::kInfo, "cfg", "hello", r.fields), 0);
  CHECK_EQ(static_cast<int>(logger.level()), static_cast<int>(Level::kDebug));
  CHECK_EQ(logger.config().pattern, cfg.pattern);
  const std::string out = dest->Get();
  CHECK_EQ(out, std::string("INFO  [-/] [o-42] hello\n"));

  LoggerOptions bad;
  bad.pattern = "{unclosed";
  Logger logger2;
  CHECK_EQ(logger2.Configure(bad).error(), UV_EINVAL);
}

UVPP_TEST(log_template, presets_setup_and_add_sinks) {
  CHECK_EQ(std::string(PatternForPreset(Preset::kGlog)),
           std::string("{level_short}{timestamp:%m%d %H:%M:%S.%6f} {pid} {file}:{line}] {message}"));
  CHECK_TRUE(IsJsonPreset(Preset::kJson));
  CHECK_TRUE(IsJsonPreset(Preset::kOtelJson));
  CHECK_FALSE(IsJsonPreset(Preset::kConsole));
  for (Preset p : {Preset::kDefault, Preset::kConsole, Preset::kConsoleDetail, Preset::kGlog,
                   Preset::kLog4j}) {
    auto f = MakeText(PatternForPreset(p));
    CHECK_TRUE(!FormatText(f, SampleRecord()).empty());
  }

  // 极简 API：Setup → SetPattern → AddConsole(tmpfile) → ResetDefault。
  ResetDefault();
  CHECK_TRUE(static_cast<bool>(Setup(Preset::kConsoleDetail, Level::kDebug)));
  CHECK_EQ(static_cast<int>(Default().level()), static_cast<int>(Level::kDebug));
  CHECK_EQ(SetPattern("{unclosed").error(), UV_EINVAL);
  CHECK_TRUE(static_cast<bool>(SetPattern("{level} {message}")));

  std::FILE* tmp = std::tmpfile();
  CHECK_TRUE(tmp != nullptr);
  ConsoleSink::Options copts;
  copts.stream_override = tmp;
  copts.color = ColorMode::kNever;
  copts.pattern = "{level} {message}";
  CHECK_TRUE(static_cast<bool>(AddConsole(copts)));
  Default().Info("setup", "via setup");
  std::fflush(tmp);
  std::fseek(tmp, 0, SEEK_SET);
  std::string content;
  char buf[256];
  for (;;) {
    const std::size_t n = std::fread(buf, 1, sizeof(buf), tmp);
    content.append(buf, n);
    if (n < sizeof(buf)) break;
  }
  std::fclose(tmp);
  // Setup 的 console + 追加的 console 各输出一行。
  CHECK_TRUE(content.find("INFO via setup") != std::string::npos);
  CHECK_EQ(AddFile("", {}).error(), UV_EINVAL);
  ResetDefault();
  CHECK_TRUE(Default().sink() == nullptr);
}


UVPP_TEST(log_template, ergonomic_fields_printf_stream_and_throttling) {
  ResetDefault();
  auto sink = std::make_shared<MemorySink>();
  SetSink(sink);
  SetLevel(Level::kTrace);

  // 零样板结构化字段：成员重载 + 宏路径 + pair 兼容。
  Logger direct(Level::kTrace, sink.get());
  CHECK_EQ(direct.Info("net", "dial failed", Field("host", "127.0.0.1"),
                       Field("port", 443), Field("ok", true), Field("ratio", 0.5)),
           0);
  CHECK_EQ(sink->size(), std::size_t{1});
  {
    const auto records = sink->records();
    const StoredRecord& r = records[0];
    CHECK_EQ(r.fields.size(), std::size_t{4});
    CHECK_EQ(r.fields[0].key, std::string("host"));
    CHECK_EQ(r.fields[0].text, std::string("127.0.0.1"));
    CHECK_EQ(r.fields[1].key, std::string("port"));
    CHECK_EQ(static_cast<int>(r.fields[1].kind), static_cast<int>(ValueKind::kInt));
    CHECK_EQ(r.fields[1].i64, std::int64_t{443});
    CHECK_EQ(r.fields[2].b, true);
    CHECK_EQ(r.fields[3].f64, 0.5);
  }
  UVPP_LOG_INFO("net", "macro fields", Field("host", "example"), Field("attempt", 2),
                std::pair{"ok", false});
  {
    const auto records = sink->records();
    const StoredRecord& r = records.back();
    CHECK_EQ(r.message, std::string("macro fields"));
    CHECK_EQ(r.fields.size(), std::size_t{3});
    CHECK_EQ(r.fields[0].key, std::string("host"));
    CHECK_EQ(r.fields[1].i64, std::int64_t{2});
    CHECK_EQ(r.fields[2].b, false);
    CHECK_TRUE(!r.file.empty());
  }

  // printf 风格：常规行长栈缓冲格式化，且保留源码位置。
  UVPP_LOGF_INFO("fmt", "id=%d name=%s ok=%d", 42, "bob", 1);
  {
    const auto records = sink->records();
    const StoredRecord& r = records.back();
    CHECK_EQ(r.message, std::string("id=42 name=bob ok=1"));
    CHECK_EQ(static_cast<int>(r.level), static_cast<int>(Level::kInfo));
    CHECK_TRUE(!r.file.empty());
  }
  // 超长行自动扩容，不截断。
  std::string big(1500, 'x');
  UVPP_LOGF_WARN("fmt", "big=%s", big.c_str());
  CHECK_EQ(LastRecord(*sink).message.size(), std::size_t{1504});
  // 常见 printf 转换走无 locale 直写快路径，结果必须与标准格式化一致。
  UVPP_LOGF_INFO("fmt", "u=%u x=%x X=%X o=%o c=%c pct=%%", 4000000000u, 0x2au, 0x2au,
                 8u, 'Z');
  CHECK_EQ(LastRecord(*sink).message,
           std::string("u=4000000000 x=2a X=2A o=10 c=Z pct=%"));
  std::size_t szv = 12345;
  UVPP_LOGF_INFO("fmt", "zu=%zu lld=%lld", szv, -1234567890123LL);
  CHECK_EQ(LastRecord(*sink).message, std::string("zu=12345 lld=-1234567890123"));

  // 级别关闭时不执行格式化参数（懒求值）。
  int evaluated = 0;
  auto bump = [&]() -> int {
    ++evaluated;
    return 7;
  };
  SetLevel(Level::kInfo);
  UVPP_LOGF_DEBUG("fmt", "v=%d", bump());
  CHECK_EQ(evaluated, 0);

  // 流式写法：内联缓冲，支持常见标量、字符串与指针。
  UVPP_LOG_STREAM_INFO("stream") << "a=" << 3 << " b=" << true << " s="
                                 << std::string("ok") << " p="
                                 << static_cast<const void*>(nullptr);
  CHECK_EQ(LastRecord(*sink).message, std::string("a=3 b=true s=ok p=(null)"));
  UVPP_LOG_STREAM_INFO("stream") << "d=" << 0.5 << " p="
                                 << reinterpret_cast<const void*>(static_cast<std::uintptr_t>(0x2a));
  CHECK_EQ(LastRecord(*sink).message, std::string("d=0.5 p=0x2a"));

  // once / every_n 去重与采样。
  const std::size_t before_once = sink->size();
  for (int i = 0; i < 3; ++i) UVPP_LOG_ONCE_WARN("once", "only once", Field("k", 1));
  CHECK_EQ(sink->size(), before_once + 1);
  CHECK_EQ(LastRecord(*sink).fields.size(), std::size_t{1});

  const std::size_t before_every = sink->size();
  for (int i = 0; i < 10; ++i) UVPP_LOG_EVERY_N_INFO(3, "every", "tick");
  CHECK_EQ(sink->size(), before_every + 4);
  // 2 的幂走位掩码快路径；10 次序列 0..9 命中 0/4/8 共 3 次。
  const std::size_t before_every4 = sink->size();
  for (int i = 0; i < 10; ++i) UVPP_LOG_EVERY_N_INFO(4, "every4", "tick");
  CHECK_EQ(sink->size(), before_every4 + 3);

  // Flush 经由 Sink 虚接口转发（MemorySink 为 no-op，调用不改变记录）。
  Flush();

  ResetDefault();
  CHECK_TRUE(Default().sink() == nullptr);

  // Fatal 自动 Flush；被 Sink 过滤（Enabled=false）的 Fatal 不写也不 Flush。
  struct FlushProbeSink final : Sink {
    int Write(const Record&) noexcept override {
      ++written;
      return 0;
    }
    void Flush() noexcept override { ++flushes; }
    bool Enabled(Level, std::string_view tag) const noexcept override { return tag != "skip"; }
    int written = 0;
    int flushes = 0;
  };
  FlushProbeSink probe;
  Logger probe_logger(Level::kTrace, &probe);
  CHECK_EQ(probe_logger.Fatal("keep", "boom"), 0);
  CHECK_EQ(probe.written, 1);
  CHECK_EQ(probe.flushes, 1);
  CHECK_EQ(UVPP_LOG_AT(probe_logger, Level::kFatal, "keep2", "via macro"), 0);
  CHECK_EQ(probe.written, 2);
  CHECK_EQ(probe.flushes, 2);
  CHECK_EQ(probe_logger.Info("keep", "normal"), 0);
  CHECK_EQ(probe.written, 3);
  CHECK_EQ(probe.flushes, 2);
  CHECK_EQ(probe_logger.Fatal("skip", "filtered"), 0);
  CHECK_EQ(UVPP_LOG_AT(probe_logger, Level::kFatal, "skip", "filtered macro"), 0);
  CHECK_EQ(probe.written, 3);
  CHECK_EQ(probe.flushes, 2);
}

UVPP_TEST(log_template, coroutine_context_survives_suspend_and_isolation) {
  auto loop = Loop::Create();
  CHECK_TRUE(loop);
  if (!loop) return;
  std::vector<std::string> seen_a;
  std::vector<std::string> seen_b;
  UVPP_GO(loop.get(), ContextWorker("A", &seen_a, std::chrono::milliseconds(5)));
  UVPP_GO(loop.get(), ContextWorker("B", &seen_b, std::chrono::milliseconds(1)));
  CHECK_TRUE(loop->RunUntilIdle());
  CHECK_EQ(CurrentContext().request_id.empty(), true);
  CHECK_EQ(seen_a.size(), std::size_t{4});
  CHECK_EQ(seen_b.size(), std::size_t{4});
  if (seen_a.size() == 4 && seen_b.size() == 4) {
    CHECK_EQ(seen_a[0], std::string("start:A"));
    CHECK_EQ(seen_a[1], std::string("after:A:A"));
    CHECK_EQ(seen_a[2], std::string("child=A/child:child"));
    CHECK_EQ(seen_a[3], std::string("end:A:1"));
    CHECK_EQ(seen_b[0], std::string("start:B"));
    CHECK_EQ(seen_b[1], std::string("after:B:B"));
    CHECK_EQ(seen_b[2], std::string("child=B/child:child"));
    CHECK_EQ(seen_b[3], std::string("end:B:1"));
  }
}

UVPP_TEST(log_template, formatter_default_fast_matches_general_format) {
  TextFormatterOptions opt;
  opt.timezone = TimeZone::kUtc;
  opt.precision = TimestampPrecision::kMilliseconds;
  auto fast = TextFormatter::Create(opt);
  CHECK_TRUE(static_cast<bool>(fast));
  if (!fast) return;
  CHECK_TRUE((*fast)->HasDefaultFastFormat());
  const Record r = SampleRecord();
  char general_buf[512] = {};
  char fast_buf[512] = {};
  std::size_t general_len = 0;
  std::size_t fast_len = 0;
  CHECK_EQ((*fast)->Format(r, std::span<char>(general_buf, sizeof(general_buf)), &general_len), 0);
  CHECK_EQ((*fast)->FormatDefaultFast(r.level, r.timestamp_ns, r.tag, r.message,
                                      std::span<char>(fast_buf, sizeof(fast_buf)), &fast_len),
           0);
  CHECK_EQ(general_len, fast_len);
  CHECK_EQ(std::string_view(general_buf, general_len),
           std::string_view(fast_buf, fast_len));

  auto custom = MakeText("{level} {message}");
  CHECK_TRUE(!custom->HasDefaultFastFormat());
  auto json = JsonFormatter::Create();
  CHECK_TRUE(static_cast<bool>(json));
  if (json) CHECK_TRUE(!(*json)->HasDefaultFastFormat());
}

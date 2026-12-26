// Tests for store::redis's RESP2 decoder (Reader / Reply) and error classification,
// 任务书 §18.2 / §18.3. No Loop is created: the decoder is pure bytes in / values out.
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"

#include <uv.h>

#include <uvpp/store/redis/redis_error.h>
#include <uvpp/store/redis/redis_resp.h>

#include <cstdint>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

using uvpp::store::redis::Classify;
using uvpp::store::redis::ErrorKind;
using uvpp::store::redis::Limits;
using uvpp::store::redis::Reader;
using uvpp::store::redis::Reply;

constexpr Reply::Type kStatus = Reply::Type::kStatus;
constexpr Reply::Type kError = Reply::Type::kError;
constexpr Reply::Type kInteger = Reply::Type::kInteger;
constexpr Reply::Type kBulk = Reply::Type::kBulk;
constexpr Reply::Type kNil = Reply::Type::kNil;
constexpr Reply::Type kArray = Reply::Type::kArray;
constexpr Reply::Type kNilArray = Reply::Type::kNilArray;

/// 把一段完整字节喂给全新 Reader，返回 Next() 的结果并把回复写到 *out。
int DecodeOne(std::string_view bytes, Reply* out, Limits limits = {}) {
  Reader reader(limits);
  const int fed = reader.Feed(bytes);
  if (fed != 0) return fed;
  return reader.Next(out);
}

std::vector<std::string> ValidFrames() {
  return {
      "+OK\r\n",
      "-ERR something went wrong\r\n",
      ":42\r\n",
      ":-9223372036854775808\r\n",
      "$5\r\nhello\r\n",
      "$0\r\n\r\n",
      "$-1\r\n",
      "*-1\r\n",
      "*0\r\n",
      "*2\r\n$3\r\nfoo\r\n:7\r\n",
      "*2\r\n*1\r\n+A\r\n*2\r\n-ERR b\r\n$-1\r\n",
  };
}

// §18.2-1: 各类型往返；数组逐项保序。
UVPP_TEST(redis_resp, reply_types_roundtrip) {
  Reply reply;
  CHECK_EQ(DecodeOne("+OK\r\n", &reply), 1);
  CHECK_EQ(static_cast<int>(reply.type()), static_cast<int>(kStatus));
  CHECK(reply.IsOk());
  CHECK_EQ(reply.View(), std::string_view("OK"));

  CHECK_EQ(DecodeOne("-WRONGTYPE nope\r\n", &reply), 1);
  CHECK_EQ(static_cast<int>(reply.type()), static_cast<int>(kError));
  CHECK(reply.IsError());
  CHECK_EQ(reply.View(), std::string_view("WRONGTYPE nope"));

  CHECK_EQ(DecodeOne(":42\r\n", &reply), 1);
  CHECK_EQ(static_cast<int>(reply.type()), static_cast<int>(kInteger));
  CHECK_EQ(reply.AsInt(), std::int64_t{42});

  CHECK_EQ(DecodeOne(":-9223372036854775808\r\n", &reply), 1);
  CHECK_EQ(reply.AsInt(), std::int64_t{-9223372036854775807LL - 1});

  CHECK_EQ(DecodeOne("$5\r\nhello\r\n", &reply), 1);
  CHECK_EQ(static_cast<int>(reply.type()), static_cast<int>(kBulk));
  CHECK_EQ(reply.View(), std::string_view("hello"));

  CHECK_EQ(DecodeOne("*2\r\n$3\r\nfoo\r\n:7\r\n", &reply), 1);
  CHECK_EQ(static_cast<int>(reply.type()), static_cast<int>(kArray));
  CHECK_EQ(reply.Items().size(), std::size_t{2});
  CHECK_EQ(reply.Items()[0].View(), std::string_view("foo"));
  CHECK_EQ(reply.Items()[1].AsInt(), std::int64_t{7});
}

// §18.2-2 / §18.2-3: $0 与 $-1、*0 与 *-1 严格区分。
UVPP_TEST(redis_resp, empty_and_nil_are_distinct) {
  Reply empty_bulk;
  CHECK_EQ(DecodeOne("$0\r\n\r\n", &empty_bulk), 1);
  CHECK_EQ(static_cast<int>(empty_bulk.type()), static_cast<int>(kBulk));
  CHECK(empty_bulk.View().empty());

  Reply nil_bulk;
  CHECK_EQ(DecodeOne("$-1\r\n", &nil_bulk), 1);
  CHECK_EQ(static_cast<int>(nil_bulk.type()), static_cast<int>(kNil));
  CHECK(nil_bulk.View().empty());

  Reply empty_array;
  CHECK_EQ(DecodeOne("*0\r\n", &empty_array), 1);
  CHECK_EQ(static_cast<int>(empty_array.type()), static_cast<int>(kArray));
  CHECK_EQ(empty_array.Items().size(), std::size_t{0});

  Reply nil_array;
  CHECK_EQ(DecodeOne("*-1\r\n", &nil_array), 1);
  CHECK_EQ(static_cast<int>(nil_array.type()), static_cast<int>(kNilArray));
}

// §18.2-4: 每条合法帧的每个截断前缀都返回 0（数据不足），不报错、不产出。
UVPP_TEST(redis_resp, every_truncated_prefix_waits_for_more) {
  for (const std::string& frame : ValidFrames()) {
    for (std::size_t cut = 0; cut < frame.size(); ++cut) {
      Reader reader;
      CHECK_EQ(reader.Feed(std::string_view(frame).substr(0, cut)), 0);
      Reply reply;
      CHECK_EQ(reader.Next(&reply), 0);
    }
  }
  // HasPending 说的是「帧结束后还没消费的字节」：完整帧 + 1 字节脏数据时它为真。
  Reader reader;
  CHECK_EQ(reader.Feed("+OK\r\nX"), 0);
  Reply reply;
  CHECK_EQ(reader.Next(&reply), 1);
  CHECK(reader.HasPending());
}

// 逐字节喂入（每次 1 字节）与一次性喂入得到相同结果——真实 socket 的分片形态。
UVPP_TEST(redis_resp, byte_by_byte_feed_matches_whole_feed) {
  for (const std::string& frame : ValidFrames()) {
    Reader whole;
    CHECK_EQ(whole.Feed(frame), 0);
    Reply expected;
    CHECK_EQ(whole.Next(&expected), 1);

    Reader drip;
    Reply actual;
    int rc = 0;
    for (std::size_t i = 0; i < frame.size(); ++i) {
      CHECK_EQ(drip.Feed(std::string_view(frame).substr(i, 1)), 0);
      rc = drip.Next(&actual);
      if (i + 1 < frame.size()) {
        CHECK_EQ(rc, 0);
      }
    }
    CHECK_EQ(rc, 1);
    CHECK_EQ(static_cast<int>(actual.type()), static_cast<int>(expected.type()));
    CHECK_EQ(actual.View(), expected.View());
    CHECK_EQ(actual.AsInt(), expected.AsInt());
    CHECK_EQ(actual.Items().size(), expected.Items().size());
  }
}

// §18.2-5: 字节逐位翻转不越界、不崩（ASan 下由模块 harness 跑更多轮）。
UVPP_TEST(redis_resp, bit_flips_never_crash) {
  for (const std::string& frame : ValidFrames()) {
    for (std::size_t i = 0; i < frame.size(); ++i) {
      for (unsigned bit = 0; bit < 8; ++bit) {
        std::string mutated = frame;
        mutated[i] = static_cast<char>(static_cast<unsigned char>(mutated[i]) ^ (1u << bit));
        Reader reader;
        if (reader.Feed(mutated) != 0) continue;
        Reply reply;
        const int rc = reader.Next(&reply);
        CHECK(rc <= 1);  // 1 / 0 / 负错误码，三者皆可接受，崩溃不可接受
      }
    }
  }
}

// §18.2-6: 非规范长度字段全部 UV_EPROTO（-2 / + / 前导零 / 超 19 位）。
UVPP_TEST(redis_resp, malformed_lengths_are_protocol_errors) {
  const char* bulk_bad[] = {
      "$-2\r\n",  "$+3\r\n",   "$007\r\n", "$99999999999999999999\r\n",
      "$\r\n",    "$-0\r\n",   "$ 1\r\n",  "$1x\r\n",
  };
  for (const char* frame : bulk_bad) {
    Reply reply;
    CHECK_EQ(DecodeOne(frame, &reply), static_cast<int>(UV_EPROTO));
  }
  const char* array_bad[] = {"*-2\r\n", "*+2\r\n", "*00\r\n", "*\r\n"};
  for (const char* frame : array_bad) {
    Reader reader;
    CHECK_EQ(reader.Feed(frame), 0);
    Reply reply;
    CHECK_EQ(reader.Next(&reply), static_cast<int>(UV_EPROTO));
  }
  // `*` 后直接跟 `\r\n`（把 `*0` 写成空行）也是协议错。
  {
    Reply reply;
    CHECK_EQ(DecodeOne("*\r\n", &reply), static_cast<int>(UV_EPROTO));
  }
  // bulk 正文后的 CRLF 不匹配。
  {
    Reply reply;
    CHECK_EQ(DecodeOne("$3\r\nabcXY", &reply), static_cast<int>(UV_EPROTO));
  }
  // 未知类型字节。
  {
    Reply reply;
    CHECK_EQ(DecodeOne("?what\r\n", &reply), static_cast<int>(UV_EPROTO));
  }
  // 整数行非数字。
  {
    Reply reply;
    CHECK_EQ(DecodeOne(":12a\r\n", &reply), static_cast<int>(UV_EPROTO));
  }
}

// §18.2-7: 五类上限各自拒绝，且错误码正确。
UVPP_TEST(redis_resp, limits_are_enforced_before_allocating) {
  // max_bulk_bytes
  {
    Limits limits;
    limits.max_bulk_bytes = 4;
    Reply reply;
    CHECK_EQ(DecodeOne("$5\r\n12345\r\n", &reply, limits), static_cast<int>(UV_EMSGSIZE));
  }
  // max_array_items（只声明数量、不跟元素也必须立刻拒绝）
  {
    Limits limits;
    limits.max_array_items = 2;
    Reply reply;
    CHECK_EQ(DecodeOne("*3\r\n", &reply, limits), static_cast<int>(UV_EMSGSIZE));
  }
  // max_depth：32 层通过、33 层 UV_EPROTO。
  {
    std::string ok;
    for (int i = 0; i < 32; ++i) ok += "*1\r\n";
    ok += ":1\r\n";
    Reply reply;
    CHECK_EQ(DecodeOne(ok, &reply), 1);

    std::string too_deep;
    for (int i = 0; i < 33; ++i) too_deep += "*1\r\n";
    too_deep += ":1\r\n";
    Reader reader;
    CHECK_EQ(reader.Feed(too_deep), 0);
    CHECK_EQ(reader.Next(&reply), static_cast<int>(UV_EPROTO));
  }
  // max_line_bytes：无 CRLF 且超限、以及整行超限都拒绝。
  {
    Limits limits;
    limits.max_line_bytes = 8;
    Reply reply;
    CHECK_EQ(DecodeOne("+123456789", &reply, limits), static_cast<int>(UV_EMSGSIZE));
    CHECK_EQ(DecodeOne("+123456789\r\n", &reply, limits), static_cast<int>(UV_EMSGSIZE));
    CHECK_EQ(DecodeOne("+12345678\r\n", &reply, limits), 1);
  }
  // max_reply_bytes：数组累计超过总预算。
  {
    // 这一帧恰好 24 字节：上限 24 放行、上限 23 拒绝（判据是「超过」而不是「达到」）。
    Limits limits;
    limits.max_reply_bytes = 23;
    Reply reply;
    CHECK_EQ(DecodeOne("*2\r\n$4\r\nabcd\r\n$4\r\nefgh\r\n", &reply, limits),
             static_cast<int>(UV_EMSGSIZE));
    limits.max_reply_bytes = 24;
    CHECK_EQ(DecodeOne("*2\r\n$4\r\nabcd\r\n$4\r\nefgh\r\n", &reply, limits), 1);
  }
  // 失败后错误是粘性的：继续 Next 仍返回同一错误码。
  {
    Limits limits;
    limits.max_bulk_bytes = 1;
    Reader reader(limits);
    CHECK_EQ(reader.Feed("$2\r\n"), 0);
    Reply reply;
    CHECK_EQ(reader.Next(&reply), static_cast<int>(UV_EMSGSIZE));
    CHECK_EQ(reader.Next(&reply), static_cast<int>(UV_EMSGSIZE));
  }
}

// §18.2-8: 一次 Feed 两条回复 → Next 两次 1，第三次 0；HasPending 反映剩余。
UVPP_TEST(redis_resp, two_replies_in_one_feed) {
  Reader reader;
  CHECK_EQ(reader.Feed("+OK\r\n:7\r\n"), 0);
  Reply first;
  CHECK_EQ(reader.Next(&first), 1);
  CHECK(first.IsOk());
  CHECK(reader.HasPending());

  Reply second;
  CHECK_EQ(reader.Next(&second), 1);
  CHECK_EQ(second.AsInt(), std::int64_t{7});
  CHECK(!reader.HasPending());

  Reply none;
  CHECK_EQ(reader.Next(&none), 0);
}

// §18.2-9: 声明 512 MiB 的 bulk 只给 1 字节时，不得按声明长度预分配。
UVPP_TEST(redis_resp, huge_declared_bulk_does_not_allocate) {
  const auto rss_kb = []() -> long {
    std::ifstream status("/proc/self/status");
    std::string line;
    while (std::getline(status, line)) {
      if (line.rfind("VmRSS:", 0) == 0) {
        return std::stol(line.substr(6));
      }
    }
    return 0;
  };
  const long before = rss_kb();
  Limits limits;
  limits.max_bulk_bytes = 512u * 1024 * 1024;
  limits.max_reply_bytes = 600u * 1024 * 1024;
  Reader reader(limits);
  CHECK_EQ(reader.Feed("$536870912\r\nx"), 0);
  Reply reply;
  CHECK_EQ(reader.Next(&reply), 0);  // 差 536870911 字节：等待，不分配
  const long after = rss_kb();
  if (before > 0 && after > 0) {
    CHECK(after - before < 64 * 1024);  // 增长远小于 512 MiB
  }
  // 再喂 1 字节仍然只是等待。
  CHECK_EQ(reader.Feed("y"), 0);
  CHECK_EQ(reader.Next(&reply), 0);
}

// 二进制安全的 bulk：含 NUL 与 CRLF 的正文按长度读，不被内容截断。
UVPP_TEST(redis_resp, binary_safe_bulk) {
  std::string frame = "$6\r\n";
  frame.append("a\0b\r\nc", 6);
  frame += "\r\n";
  Reply reply;
  CHECK_EQ(DecodeOne(frame, &reply), 1);
  CHECK_EQ(static_cast<int>(reply.type()), static_cast<int>(kBulk));
  CHECK_EQ(reply.View().size(), std::size_t{6});
  CHECK_EQ(reply.View(), std::string_view(frame.data() + 4, 6));
}

// Reset() 丢弃半帧与粘性错误。
UVPP_TEST(redis_resp, reset_discards_partial_frame_and_error) {
  Limits limits;
  limits.max_bulk_bytes = 1;
  Reader reader(limits);
  CHECK_EQ(reader.Feed("$5\r\n"), 0);
  Reply reply;
  CHECK_EQ(reader.Next(&reply), static_cast<int>(UV_EMSGSIZE));
  reader.Reset();
  CHECK(!reader.HasPending());
  CHECK_EQ(reader.Feed("+PONG\r\n"), 0);
  CHECK_EQ(reader.Next(&reply), 1);
  CHECK(reply.Is("PONG"));
}

// ---------------------------------------------------------------------------
// §18.3 SQLSTATE 对应物：Redis 错误行分类
// ---------------------------------------------------------------------------

// §18.3-1 / §18.3-2: MOVED / ASK 解析出 slot 与 endpoint。
UVPP_TEST(redis_error, moved_and_ask_parse_slot_and_endpoint) {
  const auto moved = Classify("MOVED 3999 127.0.0.1:6381");
  CHECK_EQ(static_cast<int>(moved.kind), static_cast<int>(ErrorKind::kMoved));
  CHECK_EQ(static_cast<int>(moved.slot), 3999);
  CHECK_EQ(moved.endpoint, std::string("127.0.0.1:6381"));
  CHECK_EQ(moved.text, std::string("MOVED 3999 127.0.0.1:6381"));

  const auto ask = Classify("-ASK 0 [::1]:6379");
  CHECK_EQ(static_cast<int>(ask.kind), static_cast<int>(ErrorKind::kAsk));
  CHECK_EQ(static_cast<int>(ask.slot), 0);
  CHECK_EQ(ask.endpoint, std::string("[::1]:6379"));
  CHECK_EQ(ask.text, std::string("ASK 0 [::1]:6379"));  // 前导 '-' 被去掉
}

UVPP_TEST(redis_error, malformed_redirection_falls_back_to_generic) {
  for (const char* line : {"MOVED", "MOVED abc 127.0.0.1:1", "MOVED 16384 127.0.0.1:1",
                           "MOVED 007 127.0.0.1:1", "MOVED 12 ", "ASK 1", "ASK -1 host:1"}) {
    const auto error = Classify(line);
    CHECK_EQ(static_cast<int>(error.kind), static_cast<int>(ErrorKind::kGeneric));
    CHECK_EQ(static_cast<int>(error.slot), 0);
    CHECK(error.endpoint.empty());
    CHECK(!error.text.empty());
  }
}

// §18.3-3: 常见前缀逐一归类。
UVPP_TEST(redis_error, known_prefixes_classified) {
  struct Case {
    const char* line;
    ErrorKind kind;
  };
  const Case cases[] = {
      {"-WRONGTYPE Operation against a key", ErrorKind::kWrongType},
      {"-NOAUTH Authentication required.", ErrorKind::kAuth},
      {"-WRONGPASS invalid username-password pair", ErrorKind::kAuth},
      {"-NOPERM this user has no permissions", ErrorKind::kAuth},
      {"-OOM command not allowed when used memory", ErrorKind::kOom},
      {"-READONLY You can't write against a read only replica.", ErrorKind::kReadOnly},
      {"-TRYAGAIN Multiple keys request during rehashing", ErrorKind::kTryAgain},
      {"-CLUSTERDOWN The cluster is down", ErrorKind::kTryAgain},
      {"-CROSSSLOT Keys in request don't hash to the same slot", ErrorKind::kCrossSlot},
      {"-NOSCRIPT No matching script", ErrorKind::kNoScript},
      {"-BUSY Redis is busy running a script", ErrorKind::kBusy},
      {"-LOADING Redis is loading the dataset in memory", ErrorKind::kBusy},
      {"-ERR unknown command 'FOO', with args beginning with: ", ErrorKind::kUnknownCommand},
      {"-ERR unknown command 'FOO'", ErrorKind::kUnknownCommand},
  };
  for (const Case& item : cases) {
    const auto error = Classify(item.line);
    CHECK_EQ(static_cast<int>(error.kind), static_cast<int>(item.kind));
    CHECK(!error.text.empty());
    CHECK(error.text.front() != '-');
  }
}

// §18.3-4: 未知错误归 kGeneric，text 保留原文（去掉 '-'）。
UVPP_TEST(redis_error, unknown_text_is_generic_with_text_preserved) {
  const auto error = Classify("-ERR something completely new");
  CHECK_EQ(static_cast<int>(error.kind), static_cast<int>(ErrorKind::kGeneric));
  CHECK_EQ(error.text, std::string("ERR something completely new"));

  const auto empty = Classify("");
  CHECK_EQ(static_cast<int>(empty.kind), static_cast<int>(ErrorKind::kGeneric));
  CHECK(empty.text.empty());

  const auto dash_only = Classify("-");
  CHECK_EQ(static_cast<int>(dash_only.kind), static_cast<int>(ErrorKind::kGeneric));
  CHECK(dash_only.text.empty());
}

}  // namespace
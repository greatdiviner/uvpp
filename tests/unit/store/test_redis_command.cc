// Tests for store::redis::Command (RESP2 request encoding), 任务书 §18.1.
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"

#include <uv.h>

#include <uvpp/store/redis/redis_resp.h>

#include <cstdint>
#include <limits>
#include <string>

namespace {

using uvpp::ByteBuffer;
using uvpp::store::redis::Command;

// §18.1-1: SET k v 逐字节比对。
UVPP_TEST(redis_command, set_key_value_exact_bytes) {
  const Command command = Command::Of({"SET", "k", "v"});
  std::string encoded;
  CHECK_EQ(command.Encode(encoded), 0);
  CHECK_EQ(encoded, std::string("*3\r\n$3\r\nSET\r\n$1\r\nk\r\n$1\r\nv\r\n"));
  CHECK_EQ(command.argc(), std::size_t{3});
}

// §18.1-2: 空参数编码为 $0\r\n\r\n（不是 $-1）。
UVPP_TEST(redis_command, empty_argument_is_zero_length_bulk) {
  const Command command = Command::Of({"SET", "k", ""});
  std::string encoded;
  CHECK_EQ(command.Encode(encoded), 0);
  CHECK_EQ(encoded, std::string("*3\r\n$3\r\nSET\r\n$1\r\nk\r\n$0\r\n\r\n"));
}

// §18.1-3: 参数含 CRLF、NUL、UTF-8 时长度按字节计、正文原样写出。
UVPP_TEST(redis_command, binary_safe_arguments) {
  const std::string crlf = "a\r\nb";
  const std::string nul("x\0y", 3);
  const std::string utf8 = "中";
  CHECK_EQ(utf8.size(), std::size_t{3});

  Command command = Command::Of({"SET", crlf});
  command.Arg(nul);
  command.Arg(utf8);
  std::string encoded;
  CHECK_EQ(command.Encode(encoded), 0);

  std::string expected = "*4\r\n$3\r\nSET\r\n";
  expected += "$4\r\na\r\nb\r\n";
  expected += "$3\r\n";
  expected.append("x\0y", 3);
  expected += "\r\n";
  expected += "$3\r\n";
  expected += utf8;
  expected += "\r\n";
  CHECK_EQ(encoded, expected);
}

// §18.1-4: ArgInt 的十进制文本：无前导零、能表示 INT64_MIN/MAX。
UVPP_TEST(redis_command, arg_int_decimal_forms) {
  Command command = Command::Of({"EXPIRE", "k"});
  command.ArgInt(-1);
  std::string encoded;
  CHECK_EQ(command.Encode(encoded), 0);
  CHECK_EQ(encoded, std::string("*3\r\n$6\r\nEXPIRE\r\n$1\r\nk\r\n$2\r\n-1\r\n"));

  Command min = Command::Of({"EXPIRE", "k"});
  min.ArgInt(std::numeric_limits<std::int64_t>::min());
  std::string min_encoded;
  CHECK_EQ(min.Encode(min_encoded), 0);
  // 20 个字符（含负号）→ $20，不是 $-20。
  CHECK(min_encoded.find("$20\r\n-9223372036854775808\r\n") != std::string::npos);

  Command max = Command::Of({"EXPIRE", "k"});
  max.ArgInt(std::numeric_limits<std::int64_t>::max());
  max.ArgInt(0);
  std::string max_encoded;
  CHECK_EQ(max.Encode(max_encoded), 0);
  CHECK(max_encoded.find("$19\r\n9223372036854775807\r\n") != std::string::npos);
  CHECK(max_encoded.find("$1\r\n0\r\n") != std::string::npos);
}

// §18.1-5: EncodedSize() 与实际编码长度一致（多组尺寸覆盖十进制位数变化）。
UVPP_TEST(redis_command, encoded_size_matches_actual) {
  auto check = [](const Command& command) {
    std::string encoded;
    CHECK_EQ(command.Encode(encoded), 0);
    CHECK_EQ(command.EncodedSize(), encoded.size());
  };

  check(Command::Of({"PING"}));
  check(Command::Of({"GET", "abc"}));
  check(Command::Of({"SET", std::string(9, 'v')}));

  const std::string ten(10, 'a');
  const std::string nine(9, 'b');
  Command sized = Command::Of({"SET", ten});
  sized.Arg(nine);
  check(sized);
  // 显式边界：10 字节与 9 字节的长度文本位数不同。
  std::string encoded;
  CHECK_EQ(sized.Encode(encoded), 0);
  CHECK(encoded.find("$10\r\n") != std::string::npos);
  CHECK(encoded.find("$9\r\n") != std::string::npos);
}

// §18.1-6: argc == 0 返回 UV_EINVAL，且不写任何字节。
UVPP_TEST(redis_command, empty_command_rejected) {
  const Command empty;
  CHECK_EQ(empty.argc(), std::size_t{0});
  CHECK_EQ(empty.EncodedSize(), std::size_t{0});
  std::string out = "prefix";
  CHECK_EQ(empty.Encode(out), static_cast<int>(UV_EINVAL));
  CHECK_EQ(out, std::string("prefix"));
  ByteBuffer buffer;
  CHECK_EQ(empty.Encode(buffer), static_cast<int>(UV_EINVAL));
  CHECK_EQ(buffer.Size(), std::size_t{0});
}

// 裁决项（PLAN-REDIS §2）：命令名转大写只作用于 Of 的首个参数；其余参数原样。
UVPP_TEST(redis_command, command_name_uppercased_other_args_untouched) {
  const Command command = Command::Of({"set", "Key"});
  std::string encoded;
  CHECK_EQ(command.Encode(encoded), 0);
  CHECK_EQ(encoded, std::string("*2\r\n$3\r\nSET\r\n$3\r\nKey\r\n"));
}

// ByteBuffer 与 std::string 两条编码路径逐字节一致（管道一次 WriteV 用前者）。
UVPP_TEST(redis_command, byte_buffer_matches_string) {
  Command command = Command::Of({"HSET", "k", "f"});
  command.ArgInt(42);
  std::string text;
  CHECK_EQ(command.Encode(text), 0);
  ByteBuffer buffer;
  CHECK_EQ(command.Encode(buffer), 0);
  CHECK_EQ(buffer.Size(), text.size());
  CHECK_EQ(std::string(buffer.View()), text);
}

}  // namespace
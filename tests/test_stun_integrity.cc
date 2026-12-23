// MESSAGE-INTEGRITY 与主备重传：RFC 5769 的逐字节样例、编码/验签往返、
// 以及真实 loopback 上的"打死主服务器再换备"。
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::LoopThread;
using uvpp::Task;
using uvpp::stun::Client;
using uvpp::stun::FailoverOptions;
using uvpp::stun::FailoverReply;
using uvpp::stun::IntegrityAlgorithm;
using uvpp::stun::IntegrityKey;
using uvpp::stun::Message;
using uvpp::stun::MessageType;
using uvpp::stun::Responder;
using uvpp::stun::ResponderSpec;
using uvpp::stun::Server;
using uvpp::stun::TransactionId;

TransactionId Transaction(std::uint8_t seed) {
  TransactionId id{};
  for (std::size_t i = 0; i < id.size(); ++i) {
    id[i] = static_cast<std::uint8_t>(seed + i);
  }
  return id;
}

template <class T>
int ErrorOf(const uvpp::Result<T>& result) {
  return result.has_value() ? 0 : result.error();
}

#if defined(UVPP_HAS_TLS)

/// 十六进制转字节（忽略所有非十六进制字符）。写向量时比 `\x` 转义好核对。
std::string FromHex(std::string_view hex) {
  std::string out;
  int high = -1;
  for (char c : hex) {
    int value = -1;
    if (c >= '0' && c <= '9') {
      value = c - '0';
    } else if (c >= 'a' && c <= 'f') {
      value = c - 'a' + 10;
    } else if (c >= 'A' && c <= 'F') {
      value = c - 'A' + 10;
    } else {
      continue;
    }
    if (high < 0) {
      high = value;
    } else {
      out.push_back(static_cast<char>((high << 4) | value));
      high = -1;
    }
  }
  return out;
}

/// RFC 5769 §2.1 的样例请求（含 SOFTWARE 的填充空格与 USERNAME 的 3 字节填充）。
/// 密码是短凭证 "VOkJxbRl1RmTxUk/WvJxBt"。
constexpr std::string_view kRfc5769Request =
    "00 01 00 58 21 12 a4 42 b7 e7 a7 01 bc 34 d6 86 fa 87 df ae"
    "80 22 00 10 53 54 55 4e 20 74 65 73 74 20 63 6c 69 65 6e 74"
    "00 24 00 04 6e 00 01 ff"
    "80 29 00 08 93 2f f9 b1 51 26 3b 36"
    "00 06 00 09 65 76 74 6a 3a 68 36 76 59 20 20 20"
    "00 08 00 14 9a ea a7 0c bf d8 cb 56 78 1e f2 b5 b2 d3 f2 49 c1 b5 71 a2"
    "80 28 00 04 e5 7a 3b cf";

constexpr std::string_view kRfc5769Password = "VOkJxbRl1RmTxUk/WvJxBt";

/// RFC 5769 §2.4 的长期凭证样例请求：用户名是 "マトリックス" 的 UTF-8，
/// realm "example.org"，口令 "TheMatrIX"（SASLprep 之后的形态）。
constexpr std::string_view kRfc5769LongTermRequest =
    "00 01 00 60 21 12 a4 42 78 ad 34 33 c6 ad 72 c0 29 da 41 2e"
    "00 06 00 12 e3 83 9e e3 83 88 e3 83 aa e3 83 83 e3 82 af e3 82 b9 00 00"
    "00 15 00 1c 66 2f 2f 34 39 39 6b 39 35 34 64 36 4f 4c 33 34 6f 4c 39 46"
    "53 54 76 79 36 34 73 41"
    "00 14 00 0b 65 78 61 6d 70 6c 65 2e 6f 72 67 00"
    "00 08 00 14 f6 70 24 65 6d d6 4a 3e 02 b8 e0 71 2e 85 c9 a2 8c a8 96 66";

/// 取 `Result<T>` 的值（不要写 `*f()`：临时 Result 会立刻析构）。
template <class T>
T Take(uvpp::Result<T> result) {
  CHECK_TRUE(static_cast<bool>(result));
  return result.has_value() ? std::move(*result) : T{};
}

/// 独立实现的 CRC-32（逐位，不用表），用来交叉验证库里的查表版本。
std::uint32_t BitwiseCrc32(std::string_view bytes) {
  std::uint32_t crc = 0xFFFFFFFFU;
  for (char byte : bytes) {
    crc ^= static_cast<std::uint8_t>(byte);
    for (int bit = 0; bit < 8; ++bit) {
      crc = (crc & 1U) != 0U ? (crc >> 1) ^ 0xEDB88320U : crc >> 1;
    }
  }
  return crc ^ 0xFFFFFFFFU;
}

// ---------------------------------------------------------------------------
// 1. RFC 5769 的样例请求必须验得过（这是唯一能证明 HMAC 输入拼对了的证据）
// ---------------------------------------------------------------------------
UVPP_TEST(stun_integrity, rfc5769_request_verifies_with_the_short_term_password) {
  const std::string wire = FromHex(kRfc5769Request);
  CHECK_EQ(wire.size(), static_cast<std::size_t>(108));

  // 先确认它本身是一条能解出来的报文（不是一堆看起来对的字节）。
  const Message decoded = Take(Message::Decode(wire));
  CHECK_EQ(static_cast<int>(decoded.type()), static_cast<int>(MessageType::kBindingRequest));
  CHECK_TRUE(decoded.has_message_integrity());
  const auto software = decoded.software();  // 先落地：optional 临时量一取址就悬垂
  CHECK_TRUE(software.has_value());
  CHECK_EQ(*software, std::string("STUN test client"));

  const IntegrityAlgorithm algorithm =
      Take(uvpp::stun::VerifyIntegrity(wire, kRfc5769Password));
  CHECK_EQ(static_cast<int>(algorithm), static_cast<int>(IntegrityAlgorithm::kSha1));
}

// ---------------------------------------------------------------------------
// 2. 改一个字节就必须验不过（且是"不匹配"而不是"畸形"）
// ---------------------------------------------------------------------------
UVPP_TEST(stun_integrity, tampering_with_a_covered_byte_fails_verification) {
  std::string wire = FromHex(kRfc5769Request);
  wire[26] = static_cast<char>(wire[26] ^ 0x01);  // SOFTWARE 值里的一个字节
  CHECK_EQ(ErrorOf(uvpp::stun::VerifyIntegrity(wire, kRfc5769Password)), UV_EACCES);

  // 摘要自己被动过也是 UV_EACCES。
  std::string broken = FromHex(kRfc5769Request);
  broken[96] = static_cast<char>(broken[96] ^ 0xFF);  // MI 值里的一字节
  CHECK_EQ(ErrorOf(uvpp::stun::VerifyIntegrity(broken, kRfc5769Password)), UV_EACCES);

  // 密码错了也是 UV_EACCES（不能因为"结构没问题"就放过）。
  CHECK_EQ(ErrorOf(uvpp::stun::VerifyIntegrity(FromHex(kRfc5769Request), "wrong password")),
           UV_EACCES);
}

// ---------------------------------------------------------------------------
// 3. 长期凭证：MD5(username:realm:password) 拼出的密钥必须验得过 §2.4 的向量
// ---------------------------------------------------------------------------
UVPP_TEST(stun_integrity, long_term_credentials_use_md5_of_the_triple) {
  // 用户名 "マトリックス" 的 UTF-8 字节（不用 \u，避免依赖编译器编码）。
  const std::string username = FromHex("e3 83 9e e3 83 88 e3 83 aa e3 83 83 e3 82 af e3 82 b9");
  const std::string secret =
      Take(uvpp::stun::LongTermSecret(username, "example.org", "TheMatrIX"));
  CHECK_EQ(secret.size(), static_cast<std::size_t>(16));  // 二进制，不是 hex

  const std::string wire = FromHex(kRfc5769LongTermRequest);
  const IntegrityAlgorithm algorithm = Take(uvpp::stun::VerifyIntegrity(wire, secret));
  CHECK_EQ(static_cast<int>(algorithm), static_cast<int>(IntegrityAlgorithm::kSha1));

  // 同一个用户名/口令、但 realm 变了，密钥必须变（realm 参与 MD5 输入）。
  const std::string other = Take(uvpp::stun::LongTermSecret(username, "example.com", "TheMatrIX"));
  CHECK_TRUE(other != secret);

  // 空用户名/空 realm 没有意义，直接拒。
  CHECK_EQ(ErrorOf(uvpp::stun::LongTermSecret("", "example.org", "x")), UV_EINVAL);
  CHECK_EQ(ErrorOf(uvpp::stun::LongTermSecret("user", "", "x")), UV_EINVAL);
}

// ---------------------------------------------------------------------------
// 4. 自建报文：签名 → 验签往返（SHA-1 / SHA-256 各一轮）
// ---------------------------------------------------------------------------
UVPP_TEST(stun_integrity, sign_and_verify_round_trip_for_both_algorithms) {
  for (const IntegrityAlgorithm algorithm :
       {IntegrityAlgorithm::kSha1, IntegrityAlgorithm::kSha256}) {
    Message request(MessageType::kBindingRequest, Transaction(0x31));
    request.SetSoftware("uvpp-test");
    request.SetRawAttribute(static_cast<std::uint16_t>(uvpp::stun::Attribute::kUsername), "alice");
    CHECK_TRUE(!request.has_message_integrity());

    const IntegrityKey key{"s3cr3t", algorithm};
    const std::string wire = Take(request.EncodeWithIntegrity(key));
    CHECK_EQ(wire.size() % 4, static_cast<std::size_t>(0));

    const IntegrityAlgorithm verified = Take(uvpp::stun::VerifyIntegrity(wire, key.secret));
    CHECK_EQ(static_cast<int>(verified), static_cast<int>(algorithm));

    // EncodeWithIntegrity 不修改原对象：原报文仍然"未签名"。
    CHECK_TRUE(!request.has_message_integrity());

    // SetMessageIntegrity 改的是 this，之后 Encode() 直接可用。
    Message signed_copy = request;
    CHECK_TRUE(static_cast<bool>(signed_copy.SetMessageIntegrity(key)));
    CHECK_TRUE(signed_copy.has_message_integrity());
    const std::string again = signed_copy.Encode();
    CHECK_EQ(again, wire);

    // 重复签名不会叠加：还是只有一个 MI 属性，内容也不变。
    CHECK_TRUE(static_cast<bool>(signed_copy.SetMessageIntegrity(key)));
    CHECK_EQ(signed_copy.Encode(), wire);

    // Remove 之后就验不出来了（UV_ENOENT，而不是 EACCES）。
    signed_copy.Remove(uvpp::stun::Attribute::kMessageIntegrity);
    signed_copy.Remove(uvpp::stun::Attribute::kMessageIntegritySha256);
    CHECK_TRUE(!signed_copy.has_message_integrity());
    CHECK_EQ(ErrorOf(uvpp::stun::VerifyIntegrity(signed_copy.Encode(), key.secret)),
             UV_ENOENT);
  }
}

// ---------------------------------------------------------------------------
// 5. FINGERPRINT 必须被重算并留在最后（否则中继/防火墙会丢包）
// ---------------------------------------------------------------------------
UVPP_TEST(stun_integrity, fingerprint_is_recomputed_and_stays_last) {
  Message request(MessageType::kBindingRequest, Transaction(0x42));
  request.SetSoftware("uvpp-test");
  // 先塞一个假指纹：签名时必须被替换，而不是被当成"已有指纹"留着。
  request.SetRawAttribute(static_cast<std::uint16_t>(uvpp::stun::Attribute::kFingerprint),
                          std::string(4, '\x7f'));

  const IntegrityKey key{"s3cr3t", IntegrityAlgorithm::kSha1};
  const std::string wire = Take(request.EncodeWithIntegrity(key));

  // 最后一个属性是 FINGERPRINT：长度字段 + 4 正好落在报文末尾。
  const std::size_t fp_end = wire.size();
  const std::uint16_t last_type = static_cast<std::uint16_t>(
      (static_cast<std::uint8_t>(wire[fp_end - 8]) << 8) | static_cast<std::uint8_t>(wire[fp_end - 7]));
  CHECK_EQ(last_type, static_cast<std::uint16_t>(uvpp::stun::Attribute::kFingerprint));

  // 指纹 = CRC32(头 + 到 FINGERPRINT 之前的字节) ^ 0x5354554e，头里的 length 含这 8 字节。
  std::string covered = wire.substr(0, fp_end - 8);
  const std::size_t length = covered.size() - 20 + 8;
  covered[2] = static_cast<char>((length >> 8) & 0xFF);
  covered[3] = static_cast<char>(length & 0xFF);
  const std::uint32_t expected = BitwiseCrc32(covered) ^ 0x5354554E;
  const std::uint32_t actual = (static_cast<std::uint32_t>(static_cast<std::uint8_t>(wire[fp_end - 4])) << 24) |
                               (static_cast<std::uint32_t>(static_cast<std::uint8_t>(wire[fp_end - 3])) << 16) |
                               (static_cast<std::uint32_t>(static_cast<std::uint8_t>(wire[fp_end - 2])) << 8) |
                               static_cast<std::uint32_t>(static_cast<std::uint8_t>(wire[fp_end - 1]));
  CHECK_EQ(actual, expected);

  // 指纹不影响 MI 校验：MI 的覆盖范围到它自己为止。
  CHECK_EQ(static_cast<int>(Take(uvpp::stun::VerifyIntegrity(wire, key.secret))),
           static_cast<int>(IntegrityAlgorithm::kSha1));
}

// ---------------------------------------------------------------------------
// 6. 错误码：畸形 / 没有 MI / 空密钥
// ---------------------------------------------------------------------------
UVPP_TEST(stun_integrity, malformed_inputs_report_the_right_errors) {
  const IntegrityKey key{"s3cr3t", IntegrityAlgorithm::kSha1};

  // 太短。
  CHECK_EQ(ErrorOf(uvpp::stun::VerifyIntegrity(std::string(12, '\0'), key.secret)), UV_EPROTO);
  // 魔数不对。
  std::string bad_cookie = FromHex(kRfc5769Request);
  bad_cookie[4] = 0x00;
  CHECK_EQ(ErrorOf(uvpp::stun::VerifyIntegrity(bad_cookie, key.secret)), UV_EPROTO);
  // 长度字段超出实际字节。
  std::string truncated = FromHex(kRfc5769Request);
  truncated.resize(60);
  CHECK_EQ(ErrorOf(uvpp::stun::VerifyIntegrity(truncated, key.secret)), UV_EPROTO);
  // 摘要长度不对（把 20 改成 19）：还是畸形。
  std::string short_digest = FromHex(kRfc5769Request);
  short_digest[78] = 0;
  short_digest[79] = static_cast<char>(19);
  CHECK_EQ(ErrorOf(uvpp::stun::VerifyIntegrity(short_digest, key.secret)), UV_EPROTO);

  // 一条没有 MI 的正常报文：UV_ENOENT。
  Message plain(MessageType::kBindingRequest, Transaction(0x11));
  plain.SetSoftware("uvpp-test");
  CHECK_EQ(ErrorOf(uvpp::stun::VerifyIntegrity(plain.Encode(), key.secret)), UV_ENOENT);

  // 空密钥是调用方错误，不是报文错误。
  Message signed_message(MessageType::kBindingRequest, Transaction(0x12));
  const auto empty_key = signed_message.SetMessageIntegrity(IntegrityKey{"", IntegrityAlgorithm::kSha1});
  CHECK_TRUE(!empty_key);
  CHECK_EQ(empty_key.error(), UV_EINVAL);
}

#endif  // UVPP_HAS_TLS

// ---------------------------------------------------------------------------
// 7. 主备重传：主服务器是死端口，备服务器答话
// ---------------------------------------------------------------------------
UVPP_TEST(stun_integrity, failover_skips_a_dead_primary) {
  LoopThread thread("uvpp.stun.failover");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<Responder> responder;
  Endpoint backup = Endpoint::LoopbackIpv4(0);
  thread.RunInLoopSync([&]() {
    ResponderSpec spec;
    spec.primary.bind = Endpoint::LoopbackIpv4(0);
    auto listened = Responder::Listen(thread.loop(), spec);
    if (!listened) return;
    responder = *listened;
    backup = responder->spec().primary.bind;
  });
  CHECK_TRUE(responder != nullptr);
  CHECK_TRUE(backup.valid());

  std::shared_ptr<Client> client;
  thread.RunInLoopSync([&]() {
    auto created = Client::Create(thread.loop());
    if (created) client = *created;
  });
  CHECK_TRUE(client != nullptr);

  std::vector<Endpoint> servers{Endpoint::LoopbackIpv4(1), backup};  // 端口 1 没人听
  Message request(MessageType::kBindingRequest, Transaction(0x66));

  uvpp_test::Cell<int> status{-1};
  uvpp_test::Guarded<FailoverReply> answer;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](Client* probe, std::vector<Endpoint> targets, Message message,
                              uvpp_test::Guarded<FailoverReply>* out,
                              uvpp_test::Cell<int>* result) -> Task<void> {
      FailoverOptions options;
      options.initial_rto = 30ms;
      options.attempts_per_server = 2;   // 主服务器上打两次再走
      options.backoff = 2.0;
      options.max_rto = 60ms;
      auto reply = co_await probe->ExchangeAny(targets, message, options);
      if (reply) {
        out->with([&](FailoverReply& slot) { slot = std::move(*reply); });
        *result = 0;
      } else {
        *result = reply.error();
      }
    }(client.get(), std::move(servers), std::move(request), &answer, &status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 10s));
  CHECK_EQ(status.get(), 0);

  const FailoverReply reply = answer.with([](const FailoverReply& slot) { return slot; });
  CHECK_EQ(reply.server_index, static_cast<std::size_t>(1));  // 换到了备服务器
  CHECK_EQ(reply.attempt, 1);   // 换服务器后 RTO 从头开始，备服务器第一发就答
  CHECK_EQ(reply.rto.count(), 30);
  CHECK_TRUE(reply.server.port() == backup.port());
  CHECK_EQ(static_cast<int>(reply.reply.message.type()),
           static_cast<int>(MessageType::kBindingSuccess));

  thread.RunInLoopSync([&]() {
    if (responder) responder->Close();
  });
  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// 7b. 同一服务器上重传：RTO 必须翻倍（不是每次都从头 30 ms）
// ---------------------------------------------------------------------------
UVPP_TEST(stun_integrity, failover_retransmits_with_exponential_backoff) {
  LoopThread thread("uvpp.stun.backoff");
  CHECK_EQ(thread.Start(), 0);

  // 一个"第一次装死、第二次答话"的服务器：只有真的重传了才会拿到应答。
  std::shared_ptr<uvpp::Udp> deaf;
  Endpoint address = Endpoint::LoopbackIpv4(0);
  auto seen = std::make_shared<int>(0);
  thread.RunInLoopSync([&]() {
    int error = 0;
    deaf = uvpp::Udp::Create(thread.loop(), &error);
    if (!deaf) return;
    if (deaf->Bind(Endpoint::LoopbackIpv4(0)) != 0) return;
    address = deaf->Local();
    uvpp::Udp* raw = deaf.get();
    deaf->RecvStart([raw, seen](int status, const Endpoint& from, std::string_view data) {
      if (status != 0) return;
      if (++(*seen) < 2) return;  // 第一发丢掉
      auto decoded = uvpp::stun::Message::Decode(data);
      if (!decoded) return;
      uvpp::stun::Message answer(MessageType::kBindingSuccess, decoded->transaction());
      answer.SetXorMappedAddress(from);
      raw->TrySend(from, answer.Encode());
    });
  });
  CHECK_TRUE(deaf != nullptr);
  CHECK_TRUE(address.valid());

  std::shared_ptr<Client> client;
  thread.RunInLoopSync([&]() {
    auto created = Client::Create(thread.loop());
    if (created) client = *created;
  });
  CHECK_TRUE(client != nullptr);

  Message request(MessageType::kBindingRequest, Transaction(0x5a));
  uvpp_test::Cell<int> status{-1};
  uvpp_test::Guarded<FailoverReply> answer;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](Client* probe, Endpoint target, Message message,
                              uvpp_test::Guarded<FailoverReply>* out,
                              uvpp_test::Cell<int>* result) -> Task<void> {
      FailoverOptions options;
      options.initial_rto = 30ms;
      options.attempts_per_server = 3;
      options.backoff = 2.0;
      options.max_rto = 100ms;
      auto reply = co_await probe->ExchangeAny({target}, message, options);
      if (reply) {
        out->with([&](FailoverReply& slot) { slot = std::move(*reply); });
        *result = 0;
      } else {
        *result = reply.error();
      }
    }(client.get(), address, std::move(request), &answer, &status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 10s));
  CHECK_EQ(status.get(), 0);

  const FailoverReply reply = answer.with([](const FailoverReply& slot) { return slot; });
  CHECK_EQ(reply.server_index, static_cast<std::size_t>(0));
  CHECK_EQ(reply.attempt, 2);        // 第二次发送
  CHECK_EQ(reply.rto.count(), 60);   // 30 ms × 2
  CHECK_EQ(*seen, 2);

  thread.RunInLoopSync([&]() {
    if (deaf) deaf->Close();
  });
  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// 8. 主备全死：报 UV_ETIMEDOUT，而不是空应答
// ---------------------------------------------------------------------------
UVPP_TEST(stun_integrity, failover_reports_a_timeout_when_everything_is_dead) {
  LoopThread thread("uvpp.stun.failover.dead");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<Client> client;
  thread.RunInLoopSync([&]() {
    auto created = Client::Create(thread.loop());
    if (created) client = *created;
  });
  CHECK_TRUE(client != nullptr);

  std::vector<Endpoint> servers{Endpoint::LoopbackIpv4(1), Endpoint::LoopbackIpv4(2)};
  Message request(MessageType::kBindingRequest, Transaction(0x77));

  uvpp_test::Cell<int> status{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](Client* probe, std::vector<Endpoint> targets, Message message,
                              uvpp_test::Cell<int>* result) -> Task<void> {
      FailoverOptions options;
      options.initial_rto = 20ms;
      options.attempts_per_server = 1;
      options.max_rto = 20ms;
      auto reply = co_await probe->ExchangeAny(targets, message, options);
      *result = reply ? 0 : reply.error();
    }(client.get(), std::move(servers), std::move(request), &status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 10s));
  CHECK_EQ(status.get(), UV_ETIMEDOUT);

  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// 9. 参数校验：空列表、零 RTO、零重传次数都是调用方错误
// ---------------------------------------------------------------------------
UVPP_TEST(stun_integrity, failover_rejects_nonsense_options) {
  LoopThread thread("uvpp.stun.failover.bad");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<Client> client;
  thread.RunInLoopSync([&]() {
    auto created = Client::Create(thread.loop());
    if (created) client = *created;
  });
  CHECK_TRUE(client != nullptr);

  Message request(MessageType::kBindingRequest, Transaction(0x78));
  uvpp_test::Cell<int> status{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](Client* probe, Message message,
                              uvpp_test::Cell<int>* result) -> Task<void> {
      FailoverOptions no_attempts;
      no_attempts.attempts_per_server = 0;
      auto first = co_await probe->ExchangeAny({}, message);
      if (!first && first.error() == UV_EINVAL) {
        auto second = co_await probe->ExchangeAny({Endpoint::LoopbackIpv4(1)}, message, no_attempts);
        *result = second ? 0 : second.error();
      } else {
        *result = first ? 0 : first.error();
      }
    }(client.get(), std::move(request), &status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 10s));
  CHECK_EQ(status.get(), UV_EINVAL);

  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// 10. 没编 OpenSSL 时，整个能力显式不可用（而不是"算出一个错的值"）
// ---------------------------------------------------------------------------
UVPP_TEST(stun_integrity, integrity_is_unavailable_without_tls) {
#if defined(UVPP_HAS_TLS)
  CHECK_TRUE(true);  // 本构型编了 OpenSSL：可用性由上面 9 条覆盖
#else
  const IntegrityKey key{"s3cr3t", IntegrityAlgorithm::kSha1};
  Message request(MessageType::kBindingRequest, Transaction(0x21));
  CHECK_EQ(request.SetMessageIntegrity(key).error(), UV_ENOTSUP);
  CHECK_EQ(ErrorOf(request.EncodeWithIntegrity(key)), UV_ENOTSUP);
  CHECK_EQ(ErrorOf(uvpp::stun::VerifyIntegrity(std::string(108, '\0'), key.secret)), UV_ENOTSUP);
  CHECK_EQ(ErrorOf(uvpp::stun::LongTermSecret("user", "realm", "password")), UV_ENOTSUP);
#endif
}

}  // namespace

// NAT-PMP and PCP: the bytes each client puts on the socket, and how it reads what a
// gateway sends back - exercised against a fake gateway on loopback.
//
// A real gateway speaking RFC 6886 or RFC 6887 cannot be assumed to exist in CI (and
// the ones that do exist answer differently), so the server half here is a plain UDP
// socket that asserts the request layout and replies with hand-built bytes. Same
// reason `stun::Responder` exists: a client half nobody can test is a client half
// nobody trusts.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::CancelSource;
using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::Task;
using uvpp::Udp;

/// A UDP socket standing in for a gateway: every datagram goes through |reply|, and a
/// true return value means "answer with this".
class FakeGateway {
 public:
  using Reply = std::function<bool(std::string_view request, std::string* response)>;

  bool Start(LoopThread& thread, Reply reply) {
    bool started = false;
    thread.RunInLoopSync([&]() {
      int rc = 0;
      auto socket = Udp::Create(thread.loop(), &rc);
      if (!socket) {
        return;
      }
      if (socket->Bind(Endpoint::LoopbackIpv4(0)) < 0) {
        return;
      }
      reply_ = std::move(reply);
      socket_ = socket;
      local_ = socket->Local();
      const int listening =
          socket->RecvStart([this](int status, const Endpoint& from, std::string_view data) {
            if (status != 0) {
              return;
            }
            requests_.fetch_add(1, std::memory_order_relaxed);
            std::string response;
            if (!reply_ || !reply_(data, &response)) {
              return;
            }
            if (socket_->SendTo(from, response) >= 0) {
              answered_.fetch_add(1, std::memory_order_relaxed);
            }
          });
      started = listening >= 0;
    });
    return started;
  }

  void Stop(LoopThread& thread) {
    thread.RunInLoopSync([this]() {
      if (socket_) {
        socket_->RecvStop();
        socket_->Close();
        socket_.reset();
      }
    });
  }

  Endpoint local() const { return local_; }
  std::size_t requests() const { return requests_.load(std::memory_order_relaxed); }
  std::size_t answered() const { return answered_.load(std::memory_order_relaxed); }

 private:
  std::shared_ptr<Udp> socket_;
  Endpoint local_;
  Reply reply_;
  std::atomic<std::size_t> requests_{0};
  std::atomic<std::size_t> answered_{0};
};

unsigned char Byte(std::string_view data, std::size_t offset) {
  return static_cast<unsigned char>(data[offset]);
}

void AppendU16(std::string& out, std::uint16_t value) {
  out.push_back(static_cast<char>((value >> 8) & 0xFF));
  out.push_back(static_cast<char>(value & 0xFF));
}

void AppendU32(std::string& out, std::uint32_t value) {
  out.push_back(static_cast<char>((value >> 24) & 0xFF));
  out.push_back(static_cast<char>((value >> 16) & 0xFF));
  out.push_back(static_cast<char>((value >> 8) & 0xFF));
  out.push_back(static_cast<char>(value & 0xFF));
}

std::uint32_t ReadU32(std::string_view data, std::size_t offset) {
  return (static_cast<std::uint32_t>(Byte(data, offset)) << 24) |
         (static_cast<std::uint32_t>(Byte(data, offset + 1)) << 16) |
         (static_cast<std::uint32_t>(Byte(data, offset + 2)) << 8) |
         static_cast<std::uint32_t>(Byte(data, offset + 3));
}

/// A NAT-PMP reply: version, opcode|0x80, result, epoch, then |tail|.
std::string PmpReply(unsigned char opcode, std::uint16_t result, std::string_view tail) {
  std::string out;
  out.push_back('\0');
  out.push_back(static_cast<char>(opcode | 0x80));
  AppendU16(out, result);
  AppendU32(out, 1234);  // seconds since the gateway booted
  out.append(tail);
  return out;
}

std::string Ipv4Tail(std::uint8_t a, std::uint8_t b, std::uint8_t c, std::uint8_t d) {
  std::string out;
  out.push_back(static_cast<char>(a));
  out.push_back(static_cast<char>(b));
  out.push_back(static_cast<char>(c));
  out.push_back(static_cast<char>(d));
  return out;
}

/// A PCP MAP reply around |nonce| and the client address echoed from |request|.
std::string PcpReply(std::string_view request, std::string_view nonce, std::uint8_t result,
                     std::uint32_t lifetime, std::uint16_t internal_port,
                     std::uint16_t external_port, bool with_external) {
  std::string out;
  out.push_back(2);
  out.push_back(static_cast<char>(0x80 | 1));  // R = 1, opcode = MAP
  out.push_back(0);
  out.push_back(static_cast<char>(result));
  AppendU32(out, lifetime);
  out.append(request.substr(8, 16));  // client IP, echoed
  out.append(nonce);
  out.push_back(17);  // UDP
  out.append(3, '\0');
  AppendU16(out, internal_port);
  AppendU16(out, external_port);
  std::string external(16, '\0');
  if (with_external) {
    external[10] = static_cast<char>(0xFF);
    external[11] = static_cast<char>(0xFF);
    external[12] = static_cast<char>(198);
    external[13] = static_cast<char>(51);
    external[14] = static_cast<char>(100);
    external[15] = static_cast<char>(9);
  }
  out.append(external);
  return out;
}

/// Runs one coroutine to completion and returns its recorded status.
template <class Start>
int RunOnLoop(LoopThread& thread, Start start, uvpp_test::Cell<int>* status) {
  thread.RunInLoopSync([&]() { start(thread.loop(), status); });
  if (!uvpp_test::WaitFor([&] { return status->get() != -1; }, 15s)) {
    return -9999;  // the coroutine never finished; fail loudly rather than hang
  }
  return status->get();
}

}  // namespace

UVPP_TEST(nat, pmp_reports_the_external_address) {
  LoopThread thread("uvpp.nat.pmp.address");
  CHECK_EQ(thread.Start(), 0);

  FakeGateway gateway;
  CHECK_TRUE(gateway.Start(thread, [](std::string_view request, std::string* response) {
    // The address query is two bytes: version 0, opcode 0.
    CHECK_EQ(request.size(), std::size_t{2});
    CHECK_EQ(Byte(request, 0), 0u);
    CHECK_EQ(Byte(request, 1), 0u);
    *response = PmpReply(0x00, 0, Ipv4Tail(203, 0, 113, 7));
    return true;
  }));

  std::shared_ptr<uvpp::nat::Pmp> mapper;
  thread.RunInLoopSync([&]() {
    uvpp::nat::PmpOptions options;
    options.gateway = gateway.local();
    options.initial_timeout = 50ms;
    options.attempts = 3;
    auto created = uvpp::nat::Pmp::Create(thread.loop(), options);
    if (created) {
      mapper = *created;
    }
  });
  CHECK_TRUE(mapper != nullptr);
  CHECK_EQ(mapper->gateway().port(), gateway.local().port());

  uvpp_test::Guarded<Endpoint> address;
  uvpp_test::Cell<int> status{-1};
  CHECK_EQ(RunOnLoop(
               thread,
               [&](Loop* loop, uvpp_test::Cell<int>* result) {
                 UVPP_GO(loop, [](uvpp::nat::Pmp* pmp, uvpp_test::Guarded<Endpoint>* out,
                                  uvpp_test::Cell<int>* done) -> Task<void> {
                   auto answer = co_await pmp->ExternalAddress();
                   if (!answer) {
                     *done = answer.error();
                     co_return;
                   }
                   const Endpoint seen = *answer;
                   out->with([&](Endpoint& slot) { slot = seen; });
                   *done = 0;
                 }(mapper.get(), &address, result));
               },
               &status),
           0);

  // A public address, not a host:port pair: the gateway has one port and it is not
  // this one, so the port stays zero.
  const Endpoint seen = address.with([](const Endpoint& slot) { return slot; });
  CHECK_EQ(seen.ToString(), std::string("203.0.113.7:0"));

  thread.RunInLoopSync([&]() { mapper.reset(); });
  gateway.Stop(thread);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(nat, pmp_map_and_delete_carry_the_right_fields) {
  LoopThread thread("uvpp.nat.pmp.map");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<unsigned> seen_opcode{0};
  FakeGateway gateway;
  CHECK_TRUE(gateway.Start(thread, [&](std::string_view request, std::string* response) {
    CHECK_EQ(request.size(), std::size_t{12});
    CHECK_EQ(Byte(request, 0), 0u);  // version
    const unsigned char opcode = Byte(request, 1);
    seen_opcode.store(opcode);
    CHECK_EQ(Byte(request, 2), 0u);  // reserved
    CHECK_EQ(Byte(request, 3), 0u);
    CHECK_EQ(Byte(request, 4), 0xCAu);  // internal port 51820 = 0xCA6C
    CHECK_EQ(Byte(request, 5), 0x6Cu);
    CHECK_EQ(Byte(request, 6), 0u);  // suggested external port: "you pick"
    CHECK_EQ(Byte(request, 7), 0u);
    const std::uint32_t lifetime = ReadU32(request, 8);

    std::string tail;
    AppendU16(tail, 51820);  // the internal port is echoed back
    if (lifetime == 0) {
      AppendU16(tail, 0);  // deleted: no external port
      AppendU32(tail, 0);
    } else {
      CHECK_EQ(lifetime, 3600u);
      AppendU16(tail, 40000);
      AppendU32(tail, 3600);
    }
    *response = PmpReply(opcode, 0, tail);
    return true;
  }));

  std::shared_ptr<uvpp::nat::Pmp> mapper;
  thread.RunInLoopSync([&]() {
    uvpp::nat::PmpOptions options;
    options.gateway = gateway.local();
    options.initial_timeout = 50ms;
    options.attempts = 3;
    auto created = uvpp::nat::Pmp::Create(thread.loop(), options);
    if (created) {
      mapper = *created;
    }
  });
  CHECK_TRUE(mapper != nullptr);

  uvpp_test::Guarded<uvpp::nat::Mapping> mapping;
  uvpp_test::Cell<int> status{-1};
  CHECK_EQ(RunOnLoop(
               thread,
               [&](Loop* loop, uvpp_test::Cell<int>* result) {
                 UVPP_GO(loop, [](uvpp::nat::Pmp* pmp, uvpp_test::Guarded<uvpp::nat::Mapping>* out,
                                  uvpp_test::Cell<int>* done) -> Task<void> {
                   uvpp::nat::MappingRequest request;
                   request.protocol = uvpp::nat::Protocol::kUdp;
                   request.internal_port = 51820;
                   request.lifetime_seconds = 3600;
                   auto answer = co_await pmp->Map(request);
                   if (!answer) {
                     *done = answer.error();
                     co_return;
                   }
                   out->with([&](uvpp::nat::Mapping& slot) { slot = *answer; });
                   *done = 0;
                 }(mapper.get(), &mapping, result));
               },
               &status),
           0);

  CHECK_EQ(seen_opcode.load(), 1u);  // UDP is opcode 1 on the wire
  CHECK_EQ(gateway.requests(), std::size_t{1});
  const uvpp::nat::Mapping granted = mapping.with([](const uvpp::nat::Mapping& slot) {
    return slot;
  });
  CHECK_TRUE(granted.active());
  CHECK_EQ(granted.internal_port, std::uint16_t{51820});
  CHECK_EQ(granted.external_port, std::uint16_t{40000});
  CHECK_EQ(granted.lifetime_seconds, 3600u);
  // NAT-PMP never returns the external address in a mapping reply; inventing one here
  // would be worse than leaving it empty.
  CHECK_FALSE(granted.external_address.valid());

  uvpp_test::Cell<int> unmap_status{-1};
  CHECK_EQ(RunOnLoop(
               thread,
               [&](Loop* loop, uvpp_test::Cell<int>* result) {
                 UVPP_GO(loop, [](uvpp::nat::Pmp* pmp, uvpp_test::Guarded<uvpp::nat::Mapping>* out,
                                  uvpp_test::Cell<int>* done) -> Task<void> {
                   auto answer = co_await pmp->Unmap(uvpp::nat::Protocol::kUdp, 51820);
                   if (!answer) {
                     *done = answer.error();
                     co_return;
                   }
                   out->with([&](uvpp::nat::Mapping& slot) { slot = *answer; });
                   *done = 0;
                 }(mapper.get(), &mapping, result));
               },
               &unmap_status),
           0);

  const uvpp::nat::Mapping removed = mapping.with([](const uvpp::nat::Mapping& slot) {
    return slot;
  });
  CHECK_FALSE(removed.active());
  CHECK_EQ(removed.external_port, std::uint16_t{0});
  CHECK_EQ(gateway.answered(), std::size_t{2});

  thread.RunInLoopSync([&]() { mapper.reset(); });
  gateway.Stop(thread);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(nat, pmp_refusal_becomes_errno) {
  LoopThread thread("uvpp.nat.pmp.refused");
  CHECK_EQ(thread.Start(), 0);

  FakeGateway gateway;
  CHECK_TRUE(gateway.Start(thread, [](std::string_view request, std::string* response) {
    CHECK_EQ(request.size(), std::size_t{12});
    std::string tail;
    AppendU16(tail, 51820);
    AppendU16(tail, 0);
    AppendU32(tail, 0);
    *response = PmpReply(Byte(request, 1), 2 /* not authorized */, tail);
    return true;
  }));

  std::shared_ptr<uvpp::nat::Pmp> mapper;
  thread.RunInLoopSync([&]() {
    uvpp::nat::PmpOptions options;
    options.gateway = gateway.local();
    options.initial_timeout = 50ms;
    options.attempts = 2;
    auto created = uvpp::nat::Pmp::Create(thread.loop(), options);
    if (created) {
      mapper = *created;
    }
  });
  CHECK_TRUE(mapper != nullptr);

  uvpp_test::Cell<int> status{-1};
  const int rc = RunOnLoop(
      thread,
      [&](Loop* loop, uvpp_test::Cell<int>* result) {
        UVPP_GO(loop, [](uvpp::nat::Pmp* pmp, uvpp_test::Cell<int>* done) -> Task<void> {
          uvpp::nat::MappingRequest request;
          request.internal_port = 51820;
          auto answer = co_await pmp->Map(request);
          *done = answer ? 0 : answer.error();
        }(mapper.get(), result));
      },
      &status);
  // "Refused" is an answer, not a timeout: the caller learns to try another route
  // instead of waiting two minutes for a retry that will also be refused.
  CHECK_EQ(rc, UV_EACCES);

  thread.RunInLoopSync([&]() { mapper.reset(); });
  gateway.Stop(thread);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(nat, pmp_ignores_a_reply_about_another_port) {
  LoopThread thread("uvpp.nat.pmp.mismatch");
  CHECK_EQ(thread.Start(), 0);

  FakeGateway gateway;
  CHECK_TRUE(gateway.Start(thread, [](std::string_view request, std::string* response) {
    // Echoes a *different* internal port: a reply to a request this client never made.
    std::string tail;
    AppendU16(tail, 1111);
    AppendU16(tail, 2222);
    AppendU32(tail, 3600);
    *response = PmpReply(Byte(request, 1), 0, tail);
    return true;
  }));

  std::shared_ptr<uvpp::nat::Pmp> mapper;
  thread.RunInLoopSync([&]() {
    uvpp::nat::PmpOptions options;
    options.gateway = gateway.local();
    options.initial_timeout = 20ms;
    options.attempts = 2;
    auto created = uvpp::nat::Pmp::Create(thread.loop(), options);
    if (created) {
      mapper = *created;
    }
  });
  CHECK_TRUE(mapper != nullptr);

  uvpp_test::Cell<int> status{-1};
  const int rc = RunOnLoop(
      thread,
      [&](Loop* loop, uvpp_test::Cell<int>* result) {
        UVPP_GO(loop, [](uvpp::nat::Pmp* pmp, uvpp_test::Cell<int>* done) -> Task<void> {
          uvpp::nat::MappingRequest request;
          request.internal_port = 51820;
          auto answer = co_await pmp->Map(request);
          *done = answer ? 0 : answer.error();
        }(mapper.get(), result));
      },
      &status);
  // Believing it would hand the caller somebody else's mapping; timing out is the
  // honest outcome.
  CHECK_EQ(rc, UV_ETIMEDOUT);
  CHECK_EQ(gateway.requests(), std::size_t{2});  // attempts = 2, then give up
  CHECK_EQ(gateway.answered(), std::size_t{2});  // it did answer - the client refused it

  thread.RunInLoopSync([&]() { mapper.reset(); });
  gateway.Stop(thread);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(nat, pmp_retransmits_then_times_out) {
  LoopThread thread("uvpp.nat.pmp.retransmit");
  CHECK_EQ(thread.Start(), 0);

  FakeGateway silent;  // bound and counting, never answering
  CHECK_TRUE(silent.Start(thread, [](std::string_view, std::string*) { return false; }));

  std::shared_ptr<uvpp::nat::Pmp> mapper;
  thread.RunInLoopSync([&]() {
    uvpp::nat::PmpOptions options;
    options.gateway = silent.local();
    options.initial_timeout = 10ms;
    options.attempts = 3;
    auto created = uvpp::nat::Pmp::Create(thread.loop(), options);
    if (created) {
      mapper = *created;
    }
  });
  CHECK_TRUE(mapper != nullptr);

  const auto started = std::chrono::steady_clock::now();
  uvpp_test::Cell<int> status{-1};
  const int rc = RunOnLoop(
      thread,
      [&](Loop* loop, uvpp_test::Cell<int>* result) {
        UVPP_GO(loop, [](uvpp::nat::Pmp* pmp, uvpp_test::Cell<int>* done) -> Task<void> {
          auto answer = co_await pmp->ExternalAddress();
          *done = answer ? 0 : answer.error();
        }(mapper.get(), result));
      },
      &status);
  const auto elapsed = std::chrono::steady_clock::now() - started;

  CHECK_EQ(rc, UV_ETIMEDOUT);
  CHECK_EQ(silent.requests(), std::size_t{3});
  // 10 + 20 + 40ms of waiting is the RFC 6886 §3.1 doubling with a test-sized first
  // interval; much less would mean the doubling is not happening.
  CHECK_TRUE(elapsed >= 50ms);

  thread.RunInLoopSync([&]() { mapper.reset(); });
  silent.Stop(thread);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(nat, pmp_cancel_stops_the_retry_loop) {
  LoopThread thread("uvpp.nat.pmp.cancel");
  CHECK_EQ(thread.Start(), 0);

  FakeGateway silent;
  CHECK_TRUE(silent.Start(thread, [](std::string_view, std::string*) { return false; }));

  std::shared_ptr<uvpp::nat::Pmp> mapper;
  std::shared_ptr<CancelSource> cancel;
  thread.RunInLoopSync([&]() {
    uvpp::nat::PmpOptions options;
    options.gateway = silent.local();
    options.initial_timeout = 5s;  // only the cancel can end this wait
    options.attempts = 3;
    auto created = uvpp::nat::Pmp::Create(thread.loop(), options);
    if (created) {
      mapper = *created;
    }
    cancel = std::make_shared<CancelSource>(thread.loop());
  });
  CHECK_TRUE(mapper != nullptr);
  CHECK_TRUE(cancel != nullptr);

  uvpp_test::Cell<int> status{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](uvpp::nat::Pmp* pmp, uvpp::CancelToken token,
                              uvpp_test::Cell<int>* done) -> Task<void> {
      auto answer = co_await pmp->ExternalAddress(token);
      *done = answer ? 0 : answer.error();
    }(mapper.get(), cancel->Token(), &status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return silent.requests() >= 1; }, 5s));
  thread.RunInLoopSync([&]() { cancel->Cancel(); });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 5s));
  CHECK_EQ(status.get(), UV_ECANCELED);

  thread.RunInLoopSync([&]() {
    mapper.reset();
    cancel.reset();
  });
  silent.Stop(thread);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(nat, pcp_map_reads_the_assigned_address) {
  LoopThread thread("uvpp.nat.pcp.map");
  CHECK_EQ(thread.Start(), 0);

  std::string seen_nonce;
  FakeGateway gateway;
  CHECK_TRUE(gateway.Start(thread, [&](std::string_view request, std::string* response) {
    CHECK_EQ(request.size(), std::size_t{60});
    CHECK_EQ(Byte(request, 0), 2u);  // version 2
    CHECK_EQ(Byte(request, 1), 1u);  // R = 0, opcode = MAP
    CHECK_EQ(Byte(request, 2), 0u);
    CHECK_EQ(Byte(request, 3), 0u);
    CHECK_EQ(ReadU32(request, 4), 3600u);  // requested lifetime
    // Client IP: IPv4-mapped IPv6 for a v4 client - ::ffff:127.0.0.1.
    CHECK_EQ(Byte(request, 8 + 10), 0xFFu);
    CHECK_EQ(Byte(request, 8 + 11), 0xFFu);
    CHECK_EQ(Byte(request, 8 + 12), 127u);

    seen_nonce.assign(request.data() + 24, 12);
    CHECK_EQ(Byte(request, 36), 17u);   // protocol: UDP
    CHECK_EQ(Byte(request, 40), 0xCAu); // internal port 51820
    CHECK_EQ(Byte(request, 41), 0x6Cu);

    *response = PcpReply(request, seen_nonce, 0, 1800, 51820, 40000, true);
    return true;
  }));

  std::shared_ptr<uvpp::nat::Pcp> mapper;
  thread.RunInLoopSync([&]() {
    uvpp::nat::PcpOptions options;
    options.gateway = gateway.local();
    options.initial_timeout = 30ms;
    options.attempts = 3;
    auto created = uvpp::nat::Pcp::Create(thread.loop(), options);
    if (created) {
      mapper = *created;
    }
  });
  CHECK_TRUE(mapper != nullptr);

  uvpp_test::Guarded<uvpp::nat::Mapping> mapping;
  uvpp_test::Cell<int> status{-1};
  CHECK_EQ(RunOnLoop(
               thread,
               [&](Loop* loop, uvpp_test::Cell<int>* result) {
                 UVPP_GO(loop, [](uvpp::nat::Pcp* pmp, uvpp_test::Guarded<uvpp::nat::Mapping>* out,
                                  uvpp_test::Cell<int>* done) -> Task<void> {
                   uvpp::nat::MappingRequest request;
                   request.internal_port = 51820;
                   request.lifetime_seconds = 3600;
                   auto answer = co_await pmp->Map(request);
                   if (!answer) {
                     *done = answer.error();
                     co_return;
                   }
                   out->with([&](uvpp::nat::Mapping& slot) { slot = *answer; });
                   *done = 0;
                 }(mapper.get(), &mapping, result));
               },
               &status),
           0);

  const uvpp::nat::Mapping granted = mapping.with([](const uvpp::nat::Mapping& slot) {
    return slot;
  });
  CHECK_EQ(granted.external_port, std::uint16_t{40000});
  CHECK_EQ(granted.internal_port, std::uint16_t{51820});
  CHECK_EQ(granted.lifetime_seconds, 1800u);  // the gateway granted less than asked
  // PCP does return the address, which is the one thing NAT-PMP cannot.
  CHECK_EQ(granted.external_address.ToString(), std::string("198.51.100.9:40000"));
  CHECK_EQ(gateway.requests(), std::size_t{1});

  thread.RunInLoopSync([&]() { mapper.reset(); });
  gateway.Stop(thread);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(nat, pcp_ignores_a_reply_with_another_nonce) {
  LoopThread thread("uvpp.nat.pcp.nonce");
  CHECK_EQ(thread.Start(), 0);

  FakeGateway gateway;
  CHECK_TRUE(gateway.Start(thread, [](std::string_view request, std::string* response) {
    // Right version, right opcode, right client address - wrong nonce. A client that
    // only checks the header would believe this; it must not.
    *response = PcpReply(request, std::string(12, '\x5A'), 0, 3600, 51820, 40000, true);
    return true;
  }));

  std::shared_ptr<uvpp::nat::Pcp> mapper;
  thread.RunInLoopSync([&]() {
    uvpp::nat::PcpOptions options;
    options.gateway = gateway.local();
    options.initial_timeout = 15ms;
    options.attempts = 2;
    auto created = uvpp::nat::Pcp::Create(thread.loop(), options);
    if (created) {
      mapper = *created;
    }
  });
  CHECK_TRUE(mapper != nullptr);

  uvpp_test::Cell<int> status{-1};
  const int rc = RunOnLoop(
      thread,
      [&](Loop* loop, uvpp_test::Cell<int>* result) {
        UVPP_GO(loop, [](uvpp::nat::Pcp* pmp, uvpp_test::Cell<int>* done) -> Task<void> {
          uvpp::nat::MappingRequest request;
          request.internal_port = 51820;
          auto answer = co_await pmp->Map(request);
          *done = answer ? 0 : answer.error();
        }(mapper.get(), result));
      },
      &status);
  CHECK_EQ(rc, UV_ETIMEDOUT);

  thread.RunInLoopSync([&]() { mapper.reset(); });
  gateway.Stop(thread);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(nat, pcp_result_codes_become_errno) {
  LoopThread thread("uvpp.nat.pcp.errors");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> seen{0};
  FakeGateway gateway;
  CHECK_TRUE(gateway.Start(thread, [&](std::string_view request, std::string* response) {
    const std::uint8_t result =
        seen.fetch_add(1) == 0 ? 8 /* NO_RESOURCES */ : 12 /* ADDRESS_MISMATCH */;
    *response = PcpReply(request, request.substr(24, 12), result, 0, 51820, 0, false);
    return true;
  }));

  std::shared_ptr<uvpp::nat::Pcp> mapper;
  thread.RunInLoopSync([&]() {
    uvpp::nat::PcpOptions options;
    options.gateway = gateway.local();
    options.initial_timeout = 50ms;
    options.attempts = 2;
    auto created = uvpp::nat::Pcp::Create(thread.loop(), options);
    if (created) {
      mapper = *created;
    }
  });
  CHECK_TRUE(mapper != nullptr);

  for (const int expected : {UV_ENOSPC, UV_EADDRNOTAVAIL}) {
    uvpp_test::Cell<int> status{-1};
    const int rc = RunOnLoop(
        thread,
        [&](Loop* loop, uvpp_test::Cell<int>* result) {
          UVPP_GO(loop, [](uvpp::nat::Pcp* pmp, uvpp_test::Cell<int>* done) -> Task<void> {
            uvpp::nat::MappingRequest request;
            request.internal_port = 51820;
            auto answer = co_await pmp->Map(request);
            *done = answer ? 0 : answer.error();
          }(mapper.get(), result));
        },
        &status);
    CHECK_EQ(rc, expected);
  }

  thread.RunInLoopSync([&]() { mapper.reset(); });
  gateway.Stop(thread);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(nat, pcp_rejects_an_ipv6_gateway_clearly) {
  LoopThread thread("uvpp.nat.pcp.v6");
  CHECK_EQ(thread.Start(), 0);
  int rc = 0;
  thread.RunInLoopSync([&]() {
    uvpp::nat::PcpOptions options;
    options.gateway = Endpoint::LoopbackIpv6(5351);
    auto created = uvpp::nat::Pcp::Create(thread.loop(), options);
    rc = created ? 0 : created.error();
  });
  // A pinhole needs an IPv6 address to put in it; saying so beats half working.
  CHECK_EQ(rc, UV_ENOTSUP);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(nat, default_gateway_lookup_is_consistent) {
  // Either this host has an IPv4 default route and the answer is a usable IPv4
  // address, or it genuinely has none and says so. A half-filled struct or an IPv6
  // gateway would be a bug that only shows up on someone else's laptop.
  uvpp::Result<uvpp::DefaultGateway> found = uvpp::FindDefaultGatewayIpv4();
  if (!found) {
    CHECK_TRUE(found.error() < 0);
    return;
  }
  CHECK_TRUE((*found).gateway.valid());
  CHECK_EQ((*found).gateway.family(), AF_INET);
  CHECK_FALSE((*found).gateway.ToString().empty());

#if !defined(_WIN32)
  // Linux and macOS both know which interface owns the route; Windows reports an
  // index instead of a name, which is why this half is platform-guarded.
  CHECK_FALSE((*found).interface_name.empty());
#endif
}

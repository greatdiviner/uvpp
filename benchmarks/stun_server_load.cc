// uvpp - stun::Service load check (PLAN-PCDN-SERVICES S7 "5 万 pps" instrument).
//
//   uvpp_bench_stun_server [--workers N] [--seconds S] [--sockets M] [--burst B]
//
// Starts a loopback stun::Service on `workers` threads (0 = hardware_concurrency),
// then one client loop thread with M sockets firing B Binding requests each per
// timer tick (1 ms), cycling transaction ids. Responder dedup is turned off: this
// measures the parse + answer path, not the retransmission cache.
//
// Reported:
//   offered /s    requests the client tried to send
//   replies /s    Binding responses received by the client
//   service /s    server-side `answered` counter (== stun_binding_total)
//   rate_limited  admission drops (0 unless raised by --pps)
// Exit code is 0 regardless of throughput: this is a report, not a gate.
//
// SPDX-License-Identifier: MIT

#include <uvpp/uvpp.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::LoopThread;
using uvpp::Result;
using uvpp::Timer;
using uvpp::Udp;
using uvpp::stun::Message;
using uvpp::stun::MessageType;
using uvpp::stun::ResponderSpec;
using uvpp::stun::Service;
using uvpp::stun::ServiceOptions;
using uvpp::stun::ServiceStats;
using uvpp::stun::TransactionId;

TransactionId MakeTransaction(std::uint32_t counter) {
  TransactionId id{};
  for (std::size_t i = 0; i < 4; ++i) {
    id[i] = static_cast<std::uint8_t>((counter >> (8 * i)) & 0xFFu);
  }
  return id;
}

struct Args {
  unsigned workers = 0;
  double seconds = 3.0;
  unsigned sockets = 4;
  unsigned burst = 32;  // per socket per 1 ms tick
  double per_source_pps = 0.0;  // 0 = service default (2000), negative = disabled
};

Args ParseArgs(int argc, char** argv) {
  Args args;
  for (int i = 1; i + 1 < argc; i += 2) {
    const char* key = argv[i];
    const char* value = argv[i + 1];
    if (std::strcmp(key, "--workers") == 0) {
      args.workers = static_cast<unsigned>(std::strtoul(value, nullptr, 10));
    } else if (std::strcmp(key, "--seconds") == 0) {
      args.seconds = std::strtod(value, nullptr);
    } else if (std::strcmp(key, "--sockets") == 0) {
      args.sockets = static_cast<unsigned>(std::strtoul(value, nullptr, 10));
    } else if (std::strcmp(key, "--burst") == 0) {
      args.burst = static_cast<unsigned>(std::strtoul(value, nullptr, 10));
    } else if (std::strcmp(key, "--per-source-pps") == 0) {
      args.per_source_pps = std::strtod(value, nullptr);
    }
  }
  if (args.sockets == 0) args.sockets = 1;
  if (args.burst == 0) args.burst = 1;
  if (args.seconds <= 0.0) args.seconds = 1.0;
  return args;
}

}  // namespace

int main(int argc, char** argv) {
  const Args args = ParseArgs(argc, argv);

  ResponderSpec spec;
  spec.primary.bind = Endpoint::LoopbackIpv4(0);

  ServiceOptions options;
  options.workers = args.workers;
  options.responder.dedup = false;
  if (args.per_source_pps != 0.0) {
    options.responder.per_source_pps = args.per_source_pps;
    options.responder.per_source_burst = args.per_source_pps > 0 ? args.per_source_pps * 2 : 0.0;
  }

  Result<std::shared_ptr<Service>> created = Service::Listen(spec, options);
  if (!created) {
    std::fprintf(stderr, "stun service listen failed: %d\n", created.error());
    return 1;
  }
  std::shared_ptr<Service> service = *created;
  const Endpoint target = service->spec().primary.bind;

  LoopThread client_thread("uvpp.stun.load.client");
  if (client_thread.Start() != 0) {
    std::fprintf(stderr, "client loop start failed\n");
    return 1;
  }

  std::vector<std::shared_ptr<Udp>> sockets;
  std::shared_ptr<Timer> timer;
  std::atomic<std::uint64_t> offered{0};
  std::atomic<std::uint64_t> received{0};
  std::atomic<std::uint64_t> send_errors{0};
  std::atomic<std::uint32_t> tx_counter{0};

  const bool client_ok = client_thread.RunInLoopSync([&]() {
    for (unsigned i = 0; i < args.sockets; ++i) {
      int rc = 0;
      auto sock = Udp::Create(client_thread.loop(), &rc);
      if (!sock || sock->Bind(Endpoint::LoopbackIpv4(0)) < 0) {
        return;
      }
      sock->RecvStart([&received](int status, const Endpoint&, std::string_view) {
        if (status == 0) received.fetch_add(1, std::memory_order_relaxed);
      });
      sockets.push_back(std::move(sock));
    }
    int rc = 0;
    timer = Timer::Create(client_thread.loop(), &rc);
    if (!timer) {
      return;
    }
    timer->Start(1ms, 1ms, [&]() {
      for (auto& sock : sockets) {
        for (unsigned b = 0; b < args.burst; ++b) {
          const std::uint32_t seq = tx_counter.fetch_add(1, std::memory_order_relaxed);
          Message request(MessageType::kBindingRequest, MakeTransaction(seq));
          const std::string wire = request.Encode();
          const int rc = sock->TrySend(target, wire);
          if (rc >= 0) {
            offered.fetch_add(1, std::memory_order_relaxed);
          } else {
            send_errors.fetch_add(1, std::memory_order_relaxed);
          }
        }
      }
    });
  });
  if (!client_ok) {
    std::fprintf(stderr, "client setup failed\n");
    return 1;
  }

  std::this_thread::sleep_for(std::chrono::duration<double>(args.seconds));

  client_thread.RunInLoopSync([&]() {
    if (timer) timer->Stop();
    for (auto& sock : sockets) {
      if (sock) sock->RecvStop();
    }
  });
  const ServiceStats stats = service->stats();
  // Let the last datagrams drain before reading the reply counter.
  std::this_thread::sleep_for(50ms);
  const std::uint64_t replies = received.load();

  client_thread.Stop();
  client_thread.Join();
  service->Close();

  const double seconds = args.seconds;
  std::printf("stun_service load: workers=%u sockets=%u burst=%u/socket/ms duration=%.1fs\n",
              stats.workers, args.sockets, args.burst, seconds);
  std::printf("  offered      %10llu  (%8.0f /s)\n",
              static_cast<unsigned long long>(offered.load()),
              static_cast<double>(offered.load()) / seconds);
  std::printf("  replies      %10llu  (%8.0f /s)\n", static_cast<unsigned long long>(replies),
              static_cast<double>(replies) / seconds);
  std::printf("  service answered %10llu  (%8.0f /s)\n",
              static_cast<unsigned long long>(stats.answered),
              static_cast<double>(stats.answered) / seconds);
  std::printf("  rate_limited %10llu  malformed %llu  send_errors %llu\n",
              static_cast<unsigned long long>(stats.rate_limited),
              static_cast<unsigned long long>(stats.malformed),
              static_cast<unsigned long long>(send_errors.load()));
  return 0;
}
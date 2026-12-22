// Ask the local gateway to open a port: NAT-PMP first, then PCP.
//
//     uvpp_example_nat_map                # who is my gateway, what does it say about me
//     uvpp_example_nat_map --map udp:51820 [--gateway 192.168.1.1]
//
// Without `--map` the example only *reads*: NAT-PMP has a "what is my external
// address" opcode, and that is the one request that changes nothing on the gateway.
// With `--map` it asks for a mapping with a short lifetime, prints what was granted,
// and removes it again - an example that leaves a hole open on the user's router is a
// bad example.
//
// A gateway that does not speak either protocol is a normal outcome, not an error:
// the example says so and exits 0.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

#include <uvpp/uvpp.h>

using namespace std::chrono_literals;

namespace {

bool WaitFor(const std::function<bool()>& predicate, std::chrono::seconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!predicate()) {
    if (std::chrono::steady_clock::now() > deadline) {
      return false;
    }
    uv_sleep(5);
  }
  return true;
}

const char* ProtocolName(uvpp::nat::Protocol protocol) {
  return protocol == uvpp::nat::Protocol::kTcp ? "tcp" : "udp";
}

bool ParseProtocol(const char* text, uvpp::nat::Protocol* out) {
  if (std::strcmp(text, "udp") == 0) {
    *out = uvpp::nat::Protocol::kUdp;
    return true;
  }
  if (std::strcmp(text, "tcp") == 0) {
    *out = uvpp::nat::Protocol::kTcp;
    return true;
  }
  return false;
}

/// A three-second attention span: a real deployment would use the RFC schedule, but
/// an example that takes two minutes to report "your router does not do this" is a
/// bad example.
uvpp::nat::PmpOptions QuickPmp() {
  uvpp::nat::PmpOptions options;
  options.initial_timeout = 200ms;
  options.attempts = 3;
  return options;
}

uvpp::nat::PcpOptions QuickPcp() {
  uvpp::nat::PcpOptions options;
  options.initial_timeout = 200ms;
  options.attempts = 3;
  return options;
}

/// Runs |body| on the loop and waits for it, returning the status it recorded.
template <class Body>
int RunAndWait(uvpp::LoopThread& thread, Body body) {
  std::atomic<int> status{-1};
  thread.RunInLoopSync([&]() { body(thread.loop(), &status); });
  if (!WaitFor([&] { return status.load() != -1; }, 30s)) {
    return -9999;
  }
  return status.load();
}

}  // namespace

int main(int argc, char** argv) {
  std::string gateway_text;
  std::string mapping_text;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--gateway") == 0 && i + 1 < argc) {
      gateway_text = argv[++i];
    } else if (std::strcmp(argv[i], "--map") == 0 && i + 1 < argc) {
      mapping_text = argv[++i];
    } else {
      std::fprintf(stderr, "usage: %s [--gateway host[:port]] [--map udp|tcp:port]\n", argv[0]);
      return 1;
    }
  }

  uvpp::nat::Protocol protocol = uvpp::nat::Protocol::kUdp;
  std::uint16_t internal_port = 0;
  if (!mapping_text.empty()) {
    const std::size_t colon = mapping_text.find(':');
    if (colon == std::string::npos || !ParseProtocol(mapping_text.substr(0, colon).c_str(),
                                                     &protocol)) {
      std::fprintf(stderr, "--map wants udp:PORT or tcp:PORT\n");
      return 1;
    }
    internal_port = static_cast<std::uint16_t>(std::atoi(mapping_text.c_str() + colon + 1));
    if (internal_port == 0) {
      std::fprintf(stderr, "--map needs a port\n");
      return 1;
    }
  }

  uvpp::LoopThread thread("uvpp.example.nat");
  if (thread.Start() != 0) {
    std::fprintf(stderr, "loop thread failed\n");
    return 1;
  }

  uvpp::Endpoint gateway;
  std::string interface_name;
  if (!gateway_text.empty()) {
    gateway = uvpp::Endpoint::FromString(gateway_text.c_str(), 5351);
    if (!gateway.valid()) {
      std::fprintf(stderr, "cannot parse %s\n", gateway_text.c_str());
      return 1;
    }
  } else {
    uvpp::Result<uvpp::DefaultGateway> found = uvpp::FindDefaultGatewayIpv4();
    if (!found) {
      std::printf("no IPv4 default route (%s) - nothing to ask\n",
                  uvpp::StrError(found.error()).c_str());
      thread.Stop();
      thread.Join();
      return 0;
    }
    gateway = (*found).gateway;
    interface_name = (*found).interface_name;
  }

  // --- NAT-PMP: the read-only half -------------------------------------------

  std::shared_ptr<uvpp::nat::Pmp> pmp;
  uvpp::nat::PmpOptions pmp_options = QuickPmp();
  pmp_options.gateway = gateway;
  thread.RunInLoopSync([&]() {
    auto created = uvpp::nat::Pmp::Create(thread.loop(), pmp_options);
    if (created) {
      pmp = *created;
    }
  });

  // What the mapper resolved is what gets printed: an address read from the routing
  // table carries no port until `Create` fills in the protocol's well-known one.
  const uvpp::Endpoint resolved = pmp != nullptr ? pmp->gateway() : gateway;
  std::printf("gateway: %s%s%s\n", resolved.ToString().c_str(),
              gateway_text.empty() ? " (from the routing table)" : " (given)",
              interface_name.empty() ? "" : (" on " + interface_name).c_str());

  if (pmp == nullptr) {
    std::printf("nat-pmp: cannot open a socket to the gateway\n");
  } else {
    std::mutex guard;
    std::string address;
    const int status = RunAndWait(thread, [&](uvpp::Loop* loop, std::atomic<int>* out) {
      UVPP_GO(loop, [](uvpp::nat::Pmp* mapper, std::atomic<int>* done, std::mutex* lock,
                       std::string* text) -> uvpp::Task<void> {
        auto answer = co_await mapper->ExternalAddress();
        if (!answer) {
          done->store(answer.error());
          co_return;
        }
        {
          std::lock_guard<std::mutex> held(*lock);
          *text = (*answer).ToString();
        }
        done->store(0);
      }(pmp.get(), out, &guard, &address));
    });
    std::lock_guard<std::mutex> held(guard);
    if (status == 0) {
      std::printf("nat-pmp: external address %s\n", address.c_str());
    } else if (status == UV_ENOTSUP) {
      std::printf("nat-pmp: the gateway does not speak NAT-PMP\n");
    } else if (status == UV_ETIMEDOUT) {
      std::printf("nat-pmp: no answer from the gateway (it does not speak NAT-PMP)\n");
    } else {
      std::printf("nat-pmp: %s\n", uvpp::StrError(status).c_str());
    }
  }

  // --- PCP: the mapping half -------------------------------------------------

  std::shared_ptr<uvpp::nat::Pcp> pcp;

  if (internal_port != 0) {
    uvpp::nat::PcpOptions pcp_options = QuickPcp();
    pcp_options.gateway = gateway;
    thread.RunInLoopSync([&]() {
      auto created = uvpp::nat::Pcp::Create(thread.loop(), pcp_options);
      if (created) {
        pcp = *created;
      }
    });

    if (pcp == nullptr) {
      std::printf("pcp: cannot open a socket to the gateway\n");
    } else {
      uvpp::nat::MappingRequest request;
      request.protocol = protocol;
      request.internal_port = internal_port;
      request.lifetime_seconds = 60;  // short on purpose; removed below

      uvpp::nat::Mapping granted;
      std::mutex guard;
      const int mapped = RunAndWait(thread, [&](uvpp::Loop* loop, std::atomic<int>* out) {
        UVPP_GO(loop, [](uvpp::nat::Pcp* mapper, uvpp::nat::MappingRequest ask,
                         std::atomic<int>* done, std::mutex* lock,
                         uvpp::nat::Mapping* result) -> uvpp::Task<void> {
          auto answer = co_await mapper->Map(ask);
          if (!answer) {
            done->store(answer.error());
            co_return;
          }
          {
            std::lock_guard<std::mutex> held(*lock);
            *result = *answer;
          }
          done->store(0);
        }(pcp.get(), request, out, &guard, &granted));
      });

      if (mapped != 0) {
        std::printf("pcp: no mapping (%s)\n", uvpp::StrError(mapped).c_str());
      } else {
        std::printf("pcp: %s %u -> %s port %u for %us\n", ProtocolName(protocol),
                    static_cast<unsigned>(internal_port), granted.external_address.ToString().c_str(),
                    static_cast<unsigned>(granted.external_port),
                    static_cast<unsigned>(granted.lifetime_seconds));

        // Leave the router as we found it.
        const int removed = RunAndWait(thread, [&](uvpp::Loop* loop, std::atomic<int>* out) {
          UVPP_GO(loop, [](uvpp::nat::Pcp* mapper, uvpp::nat::Protocol which,
                           std::uint16_t port, std::atomic<int>* done) -> uvpp::Task<void> {
            auto answer = co_await mapper->Unmap(which, port);
            done->store(answer ? 0 : answer.error());
          }(pcp.get(), protocol, internal_port, out));
        });
        std::printf("pcp: mapping removed (%s)\n",
                    removed == 0 ? "ok" : uvpp::StrError(removed).c_str());
      }
    }
  } else {
    std::printf("pcp: no address query exists in PCP - pass --map udp:PORT to try a mapping\n");
  }

  // Both mappers own a socket on the loop: close them on the loop, not after it stopped.
  thread.RunInLoopSync([&]() {
    pmp.reset();
    pcp.reset();
  });
  thread.Stop();
  thread.Join();
  return 0;
}

// Discover what NAT a host sits behind: the four probes of RFC 5780, run against a
// responder started in the same process.
//
//     uvpp_example_stun_probe [server:port]
//
// Without an argument the example brings up its own 2x2 responder on loopback (which
// has no NAT, so the answer is "endpoint independent" on both axes - the point is
// that the two halves agree). With an argument it probes that server, which needs
// the same two-IP/two-port layout to classify anything.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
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

const char* MappingName(uvpp::stun::Mapping mapping) {
  switch (mapping) {
    case uvpp::stun::Mapping::kEndpointIndependent:
      return "endpoint independent";
    case uvpp::stun::Mapping::kAddressDependent:
      return "address dependent";
    case uvpp::stun::Mapping::kAddressAndPortDependent:
      return "address and port dependent";
    case uvpp::stun::Mapping::kUnknown:
      break;
  }
  return "unknown";
}

const char* FilteringName(uvpp::stun::Filtering filtering) {
  switch (filtering) {
    case uvpp::stun::Filtering::kEndpointIndependent:
      return "endpoint independent";
    case uvpp::stun::Filtering::kAddressDependent:
      return "address dependent";
    case uvpp::stun::Filtering::kAddressAndPortDependent:
      return "address and port dependent";
    case uvpp::stun::Filtering::kUnknown:
      break;
  }
  return "unknown";
}

/// The classic 2x2: 127.0.0.1:P, 127.0.0.2:P, 127.0.0.2:P2. Same port on the first
/// two, so the port cannot be `:0` - scan for one that binds.
std::shared_ptr<uvpp::stun::Responder> StartLoopbackResponder(uvpp::Loop* loop,
                                                             uvpp::stun::Server* server) {
  for (unsigned port = 43310; port < 43360; ++port) {
    uvpp::stun::ResponderSpec spec;
    const std::string primary = "127.0.0.1:" + std::to_string(port);
    const std::string alternate_ip = "127.0.0.2:" + std::to_string(port);
    spec.primary.bind = uvpp::Endpoint::FromString(primary.c_str());
    spec.alternate_ip.bind = uvpp::Endpoint::FromString(alternate_ip.c_str());
    spec.alternate_port.bind = uvpp::Endpoint::FromString("127.0.0.2:0");
    auto listened = uvpp::stun::Responder::Listen(loop, spec);
    if (!listened) {
      continue;
    }
    const uvpp::stun::ResponderSpec& bound = (*listened)->spec();
    server->primary = bound.primary.bind;
    server->alternate_ip = bound.alternate_ip.bind;
    server->alternate_port = bound.alternate_port.bind;
    return *listened;
  }
  return nullptr;
}

}  // namespace

int main(int argc, char** argv) {
  uvpp::LoopThread thread("uvpp.example.stun");
  if (thread.Start() != 0) {
    std::fprintf(stderr, "loop thread failed\n");
    return 1;
  }

  std::shared_ptr<uvpp::stun::Responder> responder;
  uvpp::stun::Server server;
  if (argc > 1) {
    server.primary = uvpp::Endpoint::FromString(argv[1]);
    if (!server.primary.valid()) {
      std::fprintf(stderr, "cannot parse %s\n", argv[1]);
      return 1;
    }
  } else {
    thread.RunInLoopSync([&]() {
      responder = StartLoopbackResponder(thread.loop(), &server);
    });
    if (!responder) {
      std::fprintf(stderr, "cannot bind a loopback responder\n");
      return 1;
    }
    std::printf("responder: %s / %s / %s\n", server.primary.ToString().c_str(),
                server.alternate_ip.ToString().c_str(),
                server.alternate_port.ToString().c_str());
  }

  std::shared_ptr<uvpp::stun::Client> client;
  thread.RunInLoopSync([&]() {
    auto created = uvpp::stun::Client::Create(thread.loop(), {.timeout = 500ms, .attempts = 2});
    if (created) {
      client = *created;
    }
  });
  if (!client) {
    std::fprintf(stderr, "cannot create the client\n");
    return 1;
  }

  std::atomic<int> status{-1};
  std::atomic<int> mapping{static_cast<int>(uvpp::stun::Mapping::kUnknown)};
  std::atomic<int> filtering{static_cast<int>(uvpp::stun::Filtering::kUnknown)};
  std::mutex guard;
  std::string reflexive;

  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](uvpp::stun::Client* probe, uvpp::stun::Server target,
                              std::atomic<int>* st, std::atomic<int>* map,
                              std::atomic<int>* filter, std::mutex* lock,
                              std::string* seen) -> uvpp::Task<void> {
      auto behavior = co_await probe->Discover(target);
      if (!behavior) {
        st->store(behavior.error());
        co_return;
      }
      map->store(static_cast<int>(behavior->mapping));
      filter->store(static_cast<int>(behavior->filtering));
      {
        std::lock_guard<std::mutex> held(*lock);
        *seen = behavior->reflexive.ToString();
      }
      st->store(0);
    }(client.get(), server, &status, &mapping, &filtering, &guard, &reflexive));
  });

  const bool done = WaitFor([&] { return status.load() != -1; }, 30s);
  {
    std::lock_guard<std::mutex> held(guard);
    if (!done) {
      std::printf("discovery did not finish\n");
    } else if (status.load() != 0) {
      std::printf("discovery failed: %s\n", uvpp::StrError(status.load()).c_str());
    } else {
      std::printf("reflexive address: %s\n", reflexive.c_str());
      std::printf("mapping:   %s\n", MappingName(static_cast<uvpp::stun::Mapping>(mapping.load())));
      std::printf("filtering: %s\n",
                  FilteringName(static_cast<uvpp::stun::Filtering>(filtering.load())));
    }
    if (responder != nullptr) {
      std::printf("responder answered %zu of %zu requests\n", responder->answered(),
                  responder->requests());
    }
  }

  thread.RunInLoopSync([&]() {
    if (responder != nullptr) {
      responder->Close();
    }
  });
  thread.Stop();
  thread.Join();
  return (done && status.load() == 0) ? 0 : 1;
}

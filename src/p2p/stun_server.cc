// uvpp - multi-worker STUN service (PLAN-PCDN-SERVICES S7).
//
// SPDX-License-Identifier: MIT

#include <uvpp/p2p/stun_server.h>

#include <algorithm>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <uvpp/core/loop_thread.h>

namespace uvpp {
namespace stun {

namespace {

ServiceStats Sum(const std::vector<std::shared_ptr<Responder>>& responders) {
  ServiceStats out;
  out.workers = static_cast<unsigned>(responders.size());
  for (const auto& responder : responders) {
    if (!responder) {
      continue;
    }
    out.requests += responder->requests();
    out.answered += responder->answered();
    out.answered_ipv4 += responder->answered_ipv4();
    out.answered_ipv6 += responder->answered_ipv6();
    out.malformed += responder->malformed();
    out.rate_limited += responder->rate_limited();
    out.unauthorized += responder->unauthorized();
  }
  return out;
}

}  // namespace

ServiceOptions::ServiceOptions() noexcept {
  responder.per_source_pps = 2000.0;
  responder.per_source_burst = 4000.0;
  responder.global_pps = 0.0;
}

struct Service::Impl {
  std::vector<std::unique_ptr<LoopThread>> threads;
  std::vector<std::shared_ptr<Responder>> responders;
  ResponderSpec bound_spec;
  bool closed = false;
  ServiceStats final_stats;
  mutable std::mutex mutex;
};

Service::Service(std::shared_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

Service::~Service() { Close(); }

Result<std::shared_ptr<Service>> Service::Listen(const ResponderSpec& spec,
                                                 ServiceOptions options) {
  if (!spec.primary.valid()) {
    return Error(UV_EINVAL);
  }

  unsigned workers = options.workers;
  if (workers == 0) {
    workers = std::thread::hardware_concurrency();
    if (workers == 0) {
      workers = 1;
    }
  }
  workers = std::clamp(workers, 1u, 64u);
#if defined(_WIN32)
  // No SO_REUSEPORT: two sockets cannot share 0.0.0.0:3478 reliably.
  if (workers > 1) {
    return Error(UV_ENOTSUP);
  }
#endif
  if (workers > 1) {
    options.responder.reuse_addr = true;
  }

  auto impl = std::make_shared<Impl>();

  // Teardown of whatever was already started when a later worker fails.
  auto rollback = [&impl]() {
    for (std::size_t i = 0; i < impl->responders.size(); ++i) {
      auto& thread = *impl->threads[i];
      auto responder = impl->responders[i];
      if (thread.loop() != nullptr) {
        thread.RunInLoopSync([responder]() { responder->Close(); });
      }
    }
    for (auto& thread : impl->threads) {
      thread->Stop();
      thread->Join();
    }
    impl->responders.clear();
    impl->threads.clear();
  };

  ResponderSpec current = spec;
  for (unsigned i = 0; i < workers; ++i) {
    auto thread = std::make_unique<LoopThread>("uvpp-stun-" + std::to_string(i));
    int rc = thread->Start();
    if (rc != 0) {
      rollback();
      return Error(rc);
    }
    LoopThread* raw_thread = thread.get();
    impl->threads.push_back(std::move(thread));

    std::optional<Result<std::shared_ptr<Responder>>> created;
    const bool ran = raw_thread->RunInLoopSync([&]() {
      created.emplace(Responder::Listen(raw_thread->loop(), current, options.responder));
    });
    if (!ran || !created.has_value() || !created->has_value()) {
      const int error = !ran ? UV_ETIMEDOUT : (created.has_value() ? created->error() : UV_EIO);
      rollback();
      return Error(error);
    }

    impl->responders.push_back(created->value());
    if (i == 0) {
      // Later workers reuse what the first one actually bound (fills `:0` ports
      // and the auto-derived A:P2 coordinate), so every worker shares the port.
      current = impl->responders[0]->spec();
      impl->bound_spec = current;
    }
  }

  return std::shared_ptr<Service>(new Service(std::move(impl)));
}

void Service::Close() noexcept {
  if (!impl_) {
    return;
  }
  std::vector<std::unique_ptr<LoopThread>> threads;
  std::vector<std::shared_ptr<Responder>> responders;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->closed) {
      return;
    }
    impl_->closed = true;
    impl_->final_stats = Sum(impl_->responders);
    threads.swap(impl_->threads);
    responders.swap(impl_->responders);
  }

  // Stop receiving on each loop thread first; only then may the threads exit.
  for (std::size_t i = 0; i < responders.size(); ++i) {
    auto& thread = *threads[i];
    auto responder = responders[i];
    if (thread.loop() != nullptr) {
      thread.RunInLoopSync([responder]() { responder->Close(); });
    }
  }
  for (auto& thread : threads) {
    thread->Stop();
    thread->Join();
  }
  // Responders are dropped here, after their loop threads are gone: the sockets
  // were already closed on the loop, so the destructor touches no libuv handle.
  responders.clear();
  threads.clear();
}

bool Service::closed() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->closed;
}

const ResponderSpec& Service::spec() const noexcept { return impl_->bound_spec; }

unsigned Service::workers() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->closed ? impl_->final_stats.workers
                       : static_cast<unsigned>(impl_->responders.size());
}

ServiceStats Service::stats() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  if (impl_->closed) {
    return impl_->final_stats;
  }
  return Sum(impl_->responders);
}

std::string Service::PrometheusMetrics() const {
  const ServiceStats s = stats();
  std::string out;
  out.reserve(512);
  out += "# HELP stun_binding_total Binding responses sent, by mapped address family.\n";
  out += "# TYPE stun_binding_total counter\n";
  out += "stun_binding_total{mapped_family=\"ipv4\",behavior=\"unknown\"} " +
         std::to_string(s.answered_ipv4) + "\n";
  out += "stun_binding_total{mapped_family=\"ipv6\",behavior=\"unknown\"} " +
         std::to_string(s.answered_ipv6) + "\n";
  out += "# TYPE stun_requests_total counter\n";
  out += "stun_requests_total " + std::to_string(s.requests) + "\n";
  out += "# TYPE stun_malformed_total counter\n";
  out += "stun_malformed_total " + std::to_string(s.malformed) + "\n";
  out += "# TYPE stun_rate_limited_total counter\n";
  out += "stun_rate_limited_total " + std::to_string(s.rate_limited) + "\n";
  out += "# TYPE stun_unauthorized_total counter\n";
  out += "stun_unauthorized_total " + std::to_string(s.unauthorized) + "\n";
  return out;
}

}  // namespace stun
}  // namespace uvpp
// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT
//
// Apple resolver backend: CFHost.
//
// CFHost is the async wrapper over mDNSResponder, the same daemon that answers
// getaddrinfo()/res_query() on macOS and iOS. So this is a genuine asynchronous
// OS API - results come back by callback, no thread of ours blocks on the
// lookup - and it still honours /etc/hosts, the scoped resolver configuration
// and .local (Bonjour) names, because it *is* the system resolver.
//
// CFHost reports on the run loop it was scheduled on, hence the one pump thread
// per loop (idle unless a query is in flight). CFHost is not thread-safe, so
// everything that touches a CFHostRef - start, cancel, release - happens on that
// pump thread; other threads only flip flags and wake it up.
//
// CFHost has no "port" input: uvpp's service string is used as the numeric port
// of the returned addresses, and a non-numeric service name is ignored.

#include <uvpp/platform/detail/resolve_backend.h>

#if defined(__APPLE__)

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <CFNetwork/CFNetwork.h>
#include <CoreFoundation/CoreFoundation.h>

#include <uvpp/core/detail/handle_core.h>

namespace uvpp {
namespace detail {
namespace {

bool FillAddress(const sockaddr* sa, unsigned short port, Address* address) {
  if (sa == nullptr) {
    return false;
  }
  char buffer[INET6_ADDRSTRLEN] = {0};
  if (sa->sa_family == AF_INET) {
    const auto* in4 = reinterpret_cast<const sockaddr_in*>(sa);
    if (::inet_ntop(AF_INET, &in4->sin_addr, buffer, sizeof(buffer)) == nullptr) {
      return false;
    }
    address->family = AF_INET;
    address->port = port != 0 ? port : ntohs(in4->sin_port);
  } else if (sa->sa_family == AF_INET6) {
    const auto* in6 = reinterpret_cast<const sockaddr_in6*>(sa);
    if (::inet_ntop(AF_INET6, &in6->sin6_addr, buffer, sizeof(buffer)) == nullptr) {
      return false;
    }
    address->family = AF_INET6;
    address->port = port != 0 ? port : ntohs(in6->sin6_port);
  } else {
    return false;
  }
  address->ip = buffer;
  return true;
}

unsigned short ParseNumericService(const std::string& service) {
  if (service.empty()) {
    return 0;
  }
  char* end = nullptr;
  const long value = std::strtol(service.c_str(), &end, 10);
  if (end == nullptr || *end != '\0' || value <= 0 || value > 65535) {
    return 0;
  }
  return static_cast<unsigned short>(value);
}

}  // namespace

class AppleResolverBackend;

/// One in-flight CFHost resolution. Lives from Submit() until the CFHost
/// callback fired (or until teardown gives up on it).
struct AppleLookup {
  CFHostRef host = nullptr;
  std::shared_ptr<ResolveJob> job;
  AppleResolverBackend* backend = nullptr;
  unsigned short port = 0;
  int family = AF_UNSPEC;
  int socktype = 0;
  std::atomic<bool> finished{false};
  std::atomic<bool> cancel_requested{false};
};

class AppleResolverBackend final : public ResolverBackend {
 public:
  explicit AppleResolverBackend(Loop* /*loop*/) {}
  ~AppleResolverBackend() override { Stop(); }

  bool Start() override;
  void Submit(std::shared_ptr<ResolveJob> job, const ResolveOptions& options) override;
  void Stop() override;
  ResolveKind kind() const noexcept override { return ResolveKind::kNativeAsync; }

 private:
  static void OnHostInfo(CFHostRef host, CFHostInfoType type, const CFStreamError* error, void* info);

  void Pump();
  void StartLookup(AppleLookup* lookup);
  void CancelLookup(AppleLookup* lookup);
  void Finish(AppleLookup* lookup, int status, CFArrayRef addresses);
  void CancelJob(ResolveJob* job);
  std::size_t Outstanding() const;

  std::thread thread_;
  CFRunLoopRef runloop_ = nullptr;  ///< pump thread only, valid until it exits
  std::atomic<std::size_t> outstanding_{0};

  mutable std::mutex mutex_;
  std::condition_variable wake_;
  bool runloop_ready_ = false;
  std::vector<AppleLookup*> queued_;   ///< submitted, CFHost not started yet
  std::vector<AppleLookup*> cancels_;  ///< cancel requested, to be applied
  std::vector<AppleLookup*> live_;     ///< submitted and not completed yet
  bool stopping_ = false;
  bool started_ = false;
};

bool AppleResolverBackend::Start() {
  if (started_) {
    return true;
  }
  std::unique_lock<std::mutex> lock(mutex_);
  stopping_ = false;
  runloop_ready_ = false;
  thread_ = std::thread(&AppleResolverBackend::Pump, this);
  wake_.wait_for(lock, std::chrono::seconds(2), [this]() { return runloop_ready_; });
  started_ = runloop_ready_;
  if (!started_) {
    stopping_ = true;
    lock.unlock();
    wake_.notify_all();
    if (thread_.joinable()) {
      thread_.join();
    }
  }
  return started_;
}

void AppleResolverBackend::Pump() {
  SetCurrentThreadName("uvpp.dns");
  {
    std::lock_guard<std::mutex> lock(mutex_);
    runloop_ = CFRunLoopGetCurrent();
    CFRetain(runloop_);
    runloop_ready_ = true;
  }
  wake_.notify_all();

  for (;;) {
    std::vector<AppleLookup*> batch;
    std::vector<AppleLookup*> cancels;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      wake_.wait_for(lock, std::chrono::milliseconds(50),
                     [this]() { return stopping_ || !queued_.empty() || !cancels_.empty(); });
      if (stopping_ && queued_.empty() && cancels_.empty()) {
        break;
      }
      batch.swap(queued_);
      cancels.swap(cancels_);
    }

    for (AppleLookup* lookup : batch) {
      StartLookup(lookup);
    }
    for (AppleLookup* lookup : cancels) {
      CancelLookup(lookup);
    }

    // CFHost delivers its callbacks only while a run loop of this thread runs,
    // so pump it while anything is still in flight.
    if (Outstanding() > 0) {
      CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, true);
    }
  }

  CFRelease(runloop_);
  runloop_ = nullptr;
}

std::size_t AppleResolverBackend::Outstanding() const {
  return outstanding_.load(std::memory_order_relaxed);
}

void AppleResolverBackend::StartLookup(AppleLookup* lookup) {
  if (lookup->finished.load(std::memory_order_acquire)) {
    return;
  }

  CFStringRef name = CFStringCreateWithCString(kCFAllocatorDefault, lookup->job->host.c_str(),
                                               kCFStringEncodingUTF8);
  if (name == nullptr) {
    Finish(lookup, UV_EAI_NONAME, nullptr);
    return;
  }
  lookup->host = CFHostCreateWithName(kCFAllocatorDefault, name);
  CFRelease(name);
  if (lookup->host == nullptr) {
    Finish(lookup, UV_EAI_FAIL, nullptr);
    return;
  }

  CFHostClientContext context;
  std::memset(&context, 0, sizeof(context));
  context.version = 0;
  context.info = lookup;

  if (!CFHostSetClient(lookup->host, &AppleResolverBackend::OnHostInfo, &context)) {
    Finish(lookup, UV_EAI_FAIL, nullptr);
    return;
  }
  CFHostScheduleWithRunLoop(lookup->host, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);

  CFStreamError error;
  std::memset(&error, 0, sizeof(error));
  if (!CFHostStartInfoResolution(lookup->host, kCFHostAddresses, &error)) {
    Finish(lookup, UV_EAI_FAIL, nullptr);
    return;
  }

  // A cancel may have arrived while the lookup was still queued.
  if (lookup->cancel_requested.load(std::memory_order_acquire)) {
    CFHostCancelInfoResolution(lookup->host, kCFHostAddresses);
  }
}

void AppleResolverBackend::CancelLookup(AppleLookup* lookup) {
  if (lookup->finished.load(std::memory_order_acquire)) {
    return;
  }
  if (lookup->host == nullptr) {
    // Never reached CFHost: finish it right here, we are on the pump thread.
    Finish(lookup, UV_ECANCELED, nullptr);
    return;
  }
  // Cancels the query; CFHost then reports the (cancelled) outcome through
  // OnHostInfo, which turns it into UV_ECANCELED.
  CFHostCancelInfoResolution(lookup->host, kCFHostAddresses);
}

void AppleResolverBackend::OnHostInfo(CFHostRef host, CFHostInfoType type,
                                      const CFStreamError* error, void* info) {
  (void)host;
  auto* lookup = static_cast<AppleLookup*>(info);
  if (lookup == nullptr || lookup->backend == nullptr || type != kCFHostAddresses) {
    return;
  }

  int status = 0;
  CFArrayRef addresses = nullptr;
  if (lookup->cancel_requested.load(std::memory_order_acquire)) {
    status = UV_ECANCELED;
  } else if (error != nullptr && error->domain != 0) {
    status = (error->error == TRY_AGAIN || error->error == EAI_AGAIN) ? UV_EAI_AGAIN
                                                                     : UV_EAI_NONAME;
  } else {
    Boolean resolved = false;
    addresses = CFHostGetAddressing(lookup->host, &resolved);
    if (!resolved || addresses == nullptr) {
      status = UV_EAI_NONAME;
    }
  }

  lookup->backend->Finish(lookup, status, status == 0 ? addresses : nullptr);
}

void AppleResolverBackend::Finish(AppleLookup* lookup, int status, CFArrayRef addresses) {
  if (lookup->finished.exchange(true)) {
    return;
  }

  std::vector<Address> parsed;
  if (status == 0 && addresses != nullptr) {
    const CFIndex count = CFArrayGetCount(addresses);
    parsed.reserve(static_cast<std::size_t>(count));
    for (CFIndex i = 0; i < count; ++i) {
      auto* data = static_cast<CFDataRef>(CFArrayGetValueAtIndex(addresses, i));
      if (data == nullptr) {
        continue;
      }
      const UInt8* bytes = CFDataGetBytePtr(data);
      const CFIndex length = CFDataGetLength(data);
      if (bytes == nullptr || length <= 0) {
        continue;
      }
      Address address;
      if (!FillAddress(reinterpret_cast<const sockaddr*>(bytes), lookup->port, &address)) {
        continue;
      }
      if (lookup->family != AF_UNSPEC && address.family != lookup->family) {
        continue;
      }
      // CFHost yields addresses suitable for connect(); echo the requested
      // socket type so callers can filter uniformly.
      address.socktype = lookup->socktype;
      parsed.push_back(std::move(address));
    }
    if (parsed.empty()) {
      status = UV_EAI_NONAME;  // resolved, but nothing matched the requested family
    }
  }

  if (lookup->host != nullptr) {
    CFHostSetClient(lookup->host, nullptr, nullptr);
    CFHostUnscheduleFromRunLoop(lookup->host, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
    CFRelease(lookup->host);
    lookup->host = nullptr;
  }

  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto erase = [lookup](std::vector<AppleLookup*>& list) {
      auto it = std::find(list.begin(), list.end(), lookup);
      if (it != list.end()) {
        list.erase(it);
      }
    };
    erase(queued_);
    erase(cancels_);
    erase(live_);
  }
  outstanding_.fetch_sub(1, std::memory_order_relaxed);

  lookup->job->Complete(status, std::move(parsed));
  delete lookup;

  wake_.notify_all();
}

void AppleResolverBackend::Submit(std::shared_ptr<ResolveJob> job, const ResolveOptions& options) {
  auto* lookup = new AppleLookup();
  lookup->backend = this;
  lookup->job = job;
  lookup->port = ParseNumericService(options.service);
  lookup->family = options.family;
  lookup->socktype = options.socktype;

  bool stopping = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stopping = stopping_;
    if (!stopping) {
      live_.push_back(lookup);
      queued_.push_back(lookup);
    }
  }
  if (stopping) {
    delete lookup;
    job->CompleteCancelled();
    return;
  }

  outstanding_.fetch_add(1, std::memory_order_relaxed);
  job->SetCancelHook([this](ResolveJob* target) { CancelJob(target); });
  wake_.notify_all();
}

void AppleResolverBackend::CancelJob(ResolveJob* job) {
  AppleLookup* lookup = nullptr;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (AppleLookup* entry : live_) {
      if (entry->job.get() == job) {
        lookup = entry;
        break;
      }
    }
    if (lookup == nullptr || lookup->finished.load(std::memory_order_acquire)) {
      return;
    }
    lookup->cancel_requested.store(true, std::memory_order_release);
    cancels_.push_back(lookup);
  }
  // Applied by the pump thread, which owns every CFHostRef.
  wake_.notify_all();
}

void AppleResolverBackend::Stop() {
  if (!started_) {
    return;
  }
  // Ask the pump thread itself to cancel everything: CFHostRefs must only be
  // touched there.
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stopping_ = true;
    for (AppleLookup* lookup : live_) {
      lookup->cancel_requested.store(true, std::memory_order_release);
      cancels_.push_back(lookup);
    }
  }
  wake_.notify_all();

  // Bounded wait: a cancelled CFHost resolution reports back almost at once, so
  // the pump usually closes everything out before the join.
  {
    std::unique_lock<std::mutex> lock(mutex_);
    wake_.wait_for(lock, std::chrono::milliseconds(1500), [this]() { return live_.empty(); });
  }

  if (thread_.joinable()) {
    thread_.join();
  }

  // Fallback for whatever never reported back: the pump is gone, so this is now
  // the only thread touching those CFHostRefs. They are released without the
  // run loop (it no longer exists), and completed as cancelled.
  std::vector<AppleLookup*> abandoned;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    abandoned.swap(live_);
    queued_.clear();
    cancels_.clear();
  }
  for (AppleLookup* lookup : abandoned) {
    lookup->backend = nullptr;
    if (lookup->finished.exchange(true)) {
      continue;
    }
    if (lookup->host != nullptr) {
      CFHostSetClient(lookup->host, nullptr, nullptr);
      CFRelease(lookup->host);
      lookup->host = nullptr;
    }
    lookup->job->SetCancelHook(nullptr);
    lookup->job->CompleteCancelled();
    delete lookup;
  }

  outstanding_.store(0, std::memory_order_relaxed);
  started_ = false;
}

std::unique_ptr<ResolverBackend> CreateResolverBackend(Loop* loop) {
  return std::unique_ptr<ResolverBackend>(new AppleResolverBackend(loop));
}

}  // namespace detail
}  // namespace uvpp

#endif  // defined(__APPLE__)

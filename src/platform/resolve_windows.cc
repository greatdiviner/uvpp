// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT
//
// Windows resolver backend: GetAddrInfoExW() with a completion routine.
//
// This is the real asynchronous resolver of the platform ("DNS Client" service),
// not a blocking getaddrinfo() on a thread pool: while a query is in flight no
// thread of ours is blocked, only the single completion pump thread stays in an
// alertable wait.
//
// Why a pump thread at all? Completion routines are APCs and an APC is always
// delivered to the thread that issued the call, and only while that thread sits
// in an alertable wait. libuv's loop thread never enters an alertable wait, so
// the call has to be issued from (and completed on) a thread we control. That is
// one thread per loop, for all queries, idle when nothing is in flight.

#include <uvpp/platform/detail/resolve_backend.h>

#if defined(_WIN32)

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <windows.h>
#include <ws2tcpip.h>

#include <uvpp/core/detail/handle_core.h>

namespace uvpp {
namespace detail {
namespace {

int MapWin32Status(DWORD error) {
  switch (error) {
    case 0:
      return 0;
    case ERROR_CANCELLED:
      return UV_ECANCELED;
    case WSAHOST_NOT_FOUND:  // 11001, "no such host"
    case WSANO_DATA:         // 11004, "valid name, no data of the requested type"
      return UV_EAI_NONAME;
    case WSATRY_AGAIN:       // 11002, "temporary failure"
      return UV_EAI_AGAIN;
    case WSAEAFNOSUPPORT:
      return UV_EAI_FAMILY;
    case WSAEINVAL:
      return UV_EAI_BADFLAGS;
    case WSAENOBUFS:
      return UV_EAI_MEMORY;
    default:
      return UV_EAI_FAIL;
  }
}

std::wstring Utf8ToWide(const std::string& text) {
  if (text.empty()) {
    return std::wstring();
  }
  const int size = ::MultiByteToWideChar(CP_UTF8, 0, text.data(),
                                         static_cast<int>(text.size()), nullptr, 0);
  if (size <= 0) {
    return std::wstring();
  }
  std::wstring wide(static_cast<std::size_t>(size), L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), &wide[0], size);
  return wide;
}

/// Fills |address| from a sockaddr; numeric formatting only, no DNS involved.
bool FillAddress(const sockaddr* sa, Address* address) {
  if (sa == nullptr) {
    return false;
  }
  char host[NI_MAXHOST] = {0};
  char service[NI_MAXSERV] = {0};
  const int rc = ::getnameinfo(sa, static_cast<socklen_t>(sa->sa_family == AF_INET
                                                              ? sizeof(sockaddr_in)
                                                              : sizeof(sockaddr_in6)),
                               host, sizeof(host), service, sizeof(service),
                               NI_NUMERICHOST | NI_NUMERICSERV);
  if (rc != 0) {
    return false;
  }
  address->family = sa->sa_family;
  address->ip = host;
  address->port = static_cast<unsigned short>(std::strtoul(service, nullptr, 10));
  return true;
}

}  // namespace

class WinResolverBackend;

/// One in-flight GetAddrInfoExW() call. Heap allocated, freed only after the
/// completion routine ran (or deliberately leaked if the OS never answers).
struct WinLookup {
  OVERLAPPED ov{};  ///< must stay the first member: the APC casts it back
  PADDRINFOEXW result = nullptr;
  HANDLE cancel_handle = nullptr;
  ADDRINFOEXW hints{};
  timeval timeout{};
  std::wstring host;
  std::wstring service;
  std::shared_ptr<ResolveJob> job;
  WinResolverBackend* backend = nullptr;
  bool issued = false;
  std::atomic<bool> cancel_requested{false};
  std::atomic<bool> finished{false};
};

class WinResolverBackend final : public ResolverBackend {
 public:
  explicit WinResolverBackend(Loop* /*loop*/) {}
  ~WinResolverBackend() override { Stop(); }

  bool Start() override;
  void Submit(std::shared_ptr<ResolveJob> job, const ResolveOptions& options) override;
  void Stop() override;
  ResolveKind kind() const noexcept override { return ResolveKind::kNativeAsync; }

 private:
  static void CALLBACK OnCompletionRoutine(DWORD error, DWORD bytes, LPOVERLAPPED overlapped);

  void Pump();
  void Issue(WinLookup* lookup);
  void Finish(WinLookup* lookup, int status);
  void CancelJob(ResolveJob* job);
  void CancelLookup(WinLookup* lookup);

  std::thread pump_;
  HANDLE queue_event_ = nullptr;  ///< auto reset: new lookups to issue
  HANDLE stop_event_ = nullptr;   ///< manual reset: leave the pump

  std::mutex mutex_;
  std::condition_variable idle_;
  std::vector<WinLookup*> queued_;
  std::unordered_map<const ResolveJob*, WinLookup*> live_;
  std::atomic<std::size_t> outstanding_{0};
  std::atomic<bool> stopping_{false};
  bool started_ = false;
};

bool WinResolverBackend::Start() {
  if (started_) {
    return true;
  }
  queue_event_ = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
  stop_event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (queue_event_ == nullptr || stop_event_ == nullptr) {
    if (queue_event_ != nullptr) {
      ::CloseHandle(queue_event_);
      queue_event_ = nullptr;
    }
    if (stop_event_ != nullptr) {
      ::CloseHandle(stop_event_);
      stop_event_ = nullptr;
    }
    return false;
  }

  stopping_.store(false, std::memory_order_release);
  pump_ = std::thread(&WinResolverBackend::Pump, this);
  started_ = true;
  return true;
}

void WinResolverBackend::Pump() {
  SetCurrentThreadName("uvpp.dns");
  HANDLE handles[2] = {stop_event_, queue_event_};
  for (;;) {
    // Alertable: this is what lets the completion routines run. They execute
    // before WaitForMultipleObjectsEx() returns WAIT_IO_COMPLETION.
    const DWORD result = ::WaitForMultipleObjectsEx(2, handles, FALSE, INFINITE, TRUE);
    if (result == WAIT_OBJECT_0) {
      break;  // stop requested
    }
    if (result == WAIT_OBJECT_0 + 1) {
      std::vector<WinLookup*> batch;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        batch.swap(queued_);
      }
      for (WinLookup* lookup : batch) {
        Issue(lookup);
      }
      continue;
    }
    if (result == WAIT_IO_COMPLETION) {
      continue;  // an APC ran, keep waiting
    }
    break;  // WAIT_FAILED or abandoned
  }
}

void WinResolverBackend::Issue(WinLookup* lookup) {
  // Cancelled between "handed to the pump" and "issued": never bother the OS.
  if (lookup->cancel_requested.load(std::memory_order_acquire)) {
    Finish(lookup, UV_ECANCELED);
    return;
  }

  // GetAddrInfoExW() with an OVERLAPPED either completes synchronously (returns
  // 0, in which case *no* completion routine follows) or returns
  // WSA_IO_PENDING and calls the completion routine later.
  // dwNameSpace 0 (NS_ALL) lets the DNS client service pick the namespace.
  const int rc = ::GetAddrInfoExW(
      lookup->host.c_str(), lookup->service.empty() ? nullptr : lookup->service.c_str(), 0,
      nullptr, &lookup->hints, &lookup->result,
      (lookup->timeout.tv_sec > 0 || lookup->timeout.tv_usec > 0) ? &lookup->timeout : nullptr,
      &lookup->ov, &WinResolverBackend::OnCompletionRoutine, &lookup->cancel_handle);

  if (rc == WSA_IO_PENDING) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      // Publishes cancel_handle to the cancelling threads as well.
      lookup->issued = true;
    }
    // A cancel may have arrived while the call was being issued; then the
    // cancellation flag was already set and no one else will act on it.
    if (lookup->cancel_requested.load(std::memory_order_acquire) &&
        lookup->cancel_handle != nullptr) {
      HANDLE handle = lookup->cancel_handle;
      ::GetAddrInfoExCancel(&handle);
    }
    return;
  }
  if (rc == 0) {
    Finish(lookup, 0);  // completed on the spot, no APC will follow
    return;
  }
  Finish(lookup, MapWin32Status(static_cast<DWORD>(rc)));
}

void CALLBACK WinResolverBackend::OnCompletionRoutine(DWORD error, DWORD /*bytes*/,
                                                      LPOVERLAPPED overlapped) {
  if (overlapped == nullptr) {
    return;
  }
  auto* lookup = reinterpret_cast<WinLookup*>(overlapped);
  if (lookup->backend == nullptr) {
    // The backend was torn down while this query was still in flight; the record
    // is intentionally leaked so the OS can finish writing into it.
    return;
  }
  lookup->backend->Finish(lookup, MapWin32Status(error));
}

void WinResolverBackend::Finish(WinLookup* lookup, int status) {
  if (lookup->finished.exchange(true)) {
    return;
  }

  std::vector<Address> addresses;
  if (status == 0 && lookup->result != nullptr) {
    for (PADDRINFOEXW it = lookup->result; it != nullptr; it = it->ai_next) {
      Address address;
      address.socktype = it->ai_socktype;
      address.protocol = it->ai_protocol;
      if (it->ai_addr != nullptr && FillAddress(it->ai_addr, &address)) {
        addresses.push_back(std::move(address));
      }
    }
    ::FreeAddrInfoExW(lookup->result);
    lookup->result = nullptr;
  }

  {
    std::lock_guard<std::mutex> lock(mutex_);
    live_.erase(lookup->job.get());
  }
  outstanding_.fetch_sub(1, std::memory_order_relaxed);

  lookup->job->Complete(status, std::move(addresses));
  delete lookup;

  idle_.notify_all();
}

void WinResolverBackend::Submit(std::shared_ptr<ResolveJob> job, const ResolveOptions& options) {
  auto* lookup = new WinLookup();
  lookup->backend = this;
  lookup->job = job;
  lookup->host = Utf8ToWide(job->host);
  lookup->service = Utf8ToWide(options.service);
  lookup->hints.ai_family = options.family;
  lookup->hints.ai_socktype = options.socktype;
  lookup->hints.ai_protocol = options.protocol;
  lookup->hints.ai_flags = options.numeric_host ? AI_NUMERICHOST : 0;
  if (options.timeout.count() > 0) {
    lookup->timeout.tv_sec = static_cast<long>(options.timeout.count() / 1000);
    lookup->timeout.tv_usec = static_cast<long>((options.timeout.count() % 1000) * 1000);
  }

  if (lookup->host.empty()) {
    Finish(lookup, UV_EAI_NONAME);
    return;
  }

  bool stopping = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stopping = stopping_.load(std::memory_order_acquire);
    if (!stopping) {
      live_[job.get()] = lookup;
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
  ::SetEvent(queue_event_);
}

void WinResolverBackend::CancelJob(ResolveJob* job) {
  WinLookup* lookup = nullptr;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = live_.find(job);
    if (it != live_.end()) {
      lookup = it->second;
    }
  }
  if (lookup != nullptr) {
    CancelLookup(lookup);
  }
}

void WinResolverBackend::CancelLookup(WinLookup* lookup) {
  if (lookup->finished.load(std::memory_order_acquire)) {
    return;
  }
  // Set first: Issue() checks it, which closes the "cancel raced with issuing"
  // window (the lookup may have been swapped out of queued_ already).
  lookup->cancel_requested.store(true, std::memory_order_release);

  bool was_queued = false;
  HANDLE cancel_handle = nullptr;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = std::find(queued_.begin(), queued_.end(), lookup);
    if (it != queued_.end()) {
      queued_.erase(it);
      was_queued = true;
    } else if (lookup->issued && lookup->cancel_handle != nullptr) {
      cancel_handle = lookup->cancel_handle;
    }
  }

  if (was_queued) {
    // Never reached the OS: complete it here instead of waiting for a pump slot.
    Finish(lookup, UV_ECANCELED);
    return;
  }
  if (cancel_handle != nullptr) {
    // Cancels the pending query; the completion routine then reports
    // ERROR_CANCELLED and Finish() delivers UV_ECANCELED.
    ::GetAddrInfoExCancel(&cancel_handle);
  }
}

void WinResolverBackend::Stop() {
  if (!started_) {
    return;
  }
  stopping_.store(true, std::memory_order_release);

  // 1. Stop the pump from picking up new work, then cancel everything pending.
  std::vector<WinLookup*> pending;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    pending.reserve(live_.size());
    for (auto& entry : live_) {
      pending.push_back(entry.second);
    }
  }
  for (WinLookup* lookup : pending) {
    CancelLookup(lookup);
  }

  // 2. Give the APCs a chance to arrive. A cancelled GetAddrInfoExW() completes
  //    immediately, so this normally returns right away.
  {
    std::unique_lock<std::mutex> lock(mutex_);
    idle_.wait_for(lock, std::chrono::seconds(2), [this]() { return live_.empty(); });
  }

  // 3. Stop and join the pump.
  ::SetEvent(stop_event_);
  if (pump_.joinable()) {
    pump_.join();
  }

  // 4. Whatever is still around will never be completed by us. Detach it so a
  //    late APC turns into a no-op, deliver the cancellation, and leak the
  //    record on purpose: the DNS client may still write into its OVERLAPPED.
  std::vector<WinLookup*> abandoned;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& entry : live_) {
      entry.second->finished.store(true, std::memory_order_release);
      entry.second->backend = nullptr;  // a late APC becomes a no-op
      abandoned.push_back(entry.second);
    }
    live_.clear();
    queued_.clear();
  }
  for (WinLookup* lookup : abandoned) {
    lookup->job->SetCancelHook(nullptr);
    lookup->job->CompleteCancelled();
    // no delete: see above
  }

  if (queue_event_ != nullptr) {
    ::CloseHandle(queue_event_);
    queue_event_ = nullptr;
  }
  if (stop_event_ != nullptr) {
    ::CloseHandle(stop_event_);
    stop_event_ = nullptr;
  }
  outstanding_.store(0, std::memory_order_relaxed);
  started_ = false;
}

std::unique_ptr<ResolverBackend> CreateResolverBackend(Loop* loop) {
  return std::unique_ptr<ResolverBackend>(new WinResolverBackend(loop));
}

}  // namespace detail
}  // namespace uvpp

#endif  // defined(_WIN32)

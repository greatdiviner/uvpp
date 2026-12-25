// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/transport/path_set.h>

#include <uvpp/core/export.h>
#include <uvpp/core/go.h>
#include <uvpp/transport/transport_router.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <utility>

namespace uvpp {
namespace transport {

const char* PathHealthName(PathHealth health) noexcept {
  switch (health) {
    case PathHealth::kUnknown: return "unknown";
    case PathHealth::kHealthy: return "healthy";
    case PathHealth::kDegraded: return "degraded";
    case PathHealth::kFailed: return "failed";
  }
  return "unknown";
}

const char* SwitchReasonName(SwitchReason reason) noexcept {
  switch (reason) {
    case SwitchReason::kNone: return "none";
    case SwitchReason::kInitial: return "initial";
    case SwitchReason::kDegraded: return "degraded";
    case SwitchReason::kFailed: return "failed";
    case SwitchReason::kBetterScore: return "better_score";
  }
  return "none";
}

namespace {

struct ProbeRound {
  std::vector<PathMetrics> metrics;
  std::vector<int> errors;
  std::size_t remaining = 0;
  Event done;
};

std::string DefaultPathName(const PathCandidate& candidate) {
  if (!candidate.name.empty()) {
    return candidate.name;
  }
  return std::string(KindName(candidate.kind)) + ":" + candidate.endpoint.ToString();
}

}  // namespace

struct PathSet::Impl {
  Loop* loop = nullptr;
  PathSetOptions options;
  std::vector<PathSnapshot> paths;
  std::optional<PathSelection> selection;
  PathSetStats stats;
  bool evaluating = false;
  bool closed = false;
  PathId next_id = 1;

  PathSnapshot* Find(PathId id) {
    for (auto& p : paths) {
      if (p.candidate.id == id) {
        return &p;
      }
    }
    return nullptr;
  }

  const PathSnapshot* Find(PathId id) const {
    for (const auto& p : paths) {
      if (p.candidate.id == id) {
        return &p;
      }
    }
    return nullptr;
  }

  void Apply(PathSnapshot& snapshot, const PathMetrics& incoming) {
    PathMetrics m = incoming;
    if (m.loss_rate < 0.0) m.loss_rate = 0.0;
    if (m.loss_rate > 1.0) m.loss_rate = 1.0;
    if (m.rtt_ms < 0.0) m.rtt_ms = 0.0;
    if (m.bandwidth_mbps < 0.0) m.bandwidth_mbps = 0.0;
    snapshot.metrics = m;
    if (m.reachable) {
      snapshot.consecutive_failures = 0;
      const bool bad = m.loss_rate > options.max_loss_rate ||
                       m.rtt_ms > options.max_rtt_ms ||
                       m.bandwidth_mbps < options.min_bandwidth_mbps;
      snapshot.health = bad ? PathHealth::kDegraded : PathHealth::kHealthy;
    } else {
      if (snapshot.consecutive_failures != std::numeric_limits<std::uint32_t>::max()) {
        ++snapshot.consecutive_failures;
      }
      const std::uint32_t threshold = std::max<std::uint32_t>(1, options.max_consecutive_failures);
      snapshot.health = snapshot.consecutive_failures >= threshold ? PathHealth::kFailed
                                                                  : PathHealth::kDegraded;
    }
    const double score = m.rtt_ms * options.rtt_weight +
                         m.loss_rate * 1000.0 * options.loss_weight +
                         snapshot.candidate.cost * options.cost_weight -
                         m.bandwidth_mbps * options.bandwidth_weight;
    snapshot.score = score;
  }

  PathSelection RecomputeSelection() {
    PathSelection sel;
    sel.previous = selection ? selection->primary : 0;

    std::vector<PathSnapshot*> viable;
    for (auto& p : paths) {
      if (p.metrics.reachable && p.health != PathHealth::kFailed) {
        viable.push_back(&p);
      }
    }
    std::sort(viable.begin(), viable.end(), [](const PathSnapshot* a, const PathSnapshot* b) {
      const int ta = a->health == PathHealth::kHealthy ? 0 : 1;
      const int tb = b->health == PathHealth::kHealthy ? 0 : 1;
      if (ta != tb) return ta < tb;
      if (a->score != b->score) return a->score < b->score;
      return a->candidate.id < b->candidate.id;
    });

    if (viable.empty()) {
      sel.primary = 0;
      sel.switched = sel.previous != 0;
      sel.reason = sel.previous != 0 ? SwitchReason::kFailed
                                     : (selection ? SwitchReason::kNone : SwitchReason::kInitial);
      selection = sel;
      if (sel.switched) {
        ++stats.switches;
      }
      if (sel.primary != sel.previous && options.on_switch) {
        options.on_switch(PathSwitchEvent{sel.previous, sel.primary, sel.reason});
      }
      return sel;
    }

    const PathSnapshot* previous = Find(sel.previous);
    const bool previous_viable =
        previous != nullptr && previous->metrics.reachable && previous->health != PathHealth::kFailed;
    PathId chosen = viable.front()->candidate.id;
    if (!options.auto_switch && previous_viable && sel.previous != 0) {
      chosen = sel.previous;
    }

    if (sel.previous == 0) {
      sel.reason = selection ? SwitchReason::kNone : SwitchReason::kInitial;
    } else if (chosen != sel.previous) {
      if (!previous_viable) {
        sel.reason = previous != nullptr && previous->health == PathHealth::kDegraded
                         ? SwitchReason::kDegraded
                         : SwitchReason::kFailed;
      } else if (previous->health == PathHealth::kDegraded) {
        sel.reason = SwitchReason::kDegraded;
      } else {
        sel.reason = SwitchReason::kBetterScore;
      }
    } else {
      sel.reason = SwitchReason::kNone;
    }

    sel.primary = chosen;
    sel.switched = sel.previous != 0 && chosen != sel.previous;
    for (const PathSnapshot* p : viable) {
      if (p->candidate.id != chosen) {
        sel.backups.push_back(p->candidate.id);
      }
    }
    const bool primary_changed = sel.primary != sel.previous;
    selection = sel;
    if (sel.switched) {
      ++stats.switches;
    }
    if (primary_changed && options.on_switch) {
      options.on_switch(PathSwitchEvent{sel.previous, sel.primary, sel.reason});
    }
    return sel;
  }

  Task<Result<PathMetrics>> RunProbe(const PathCandidate& candidate, CancelToken token) {
    if (options.probe) {
      co_return co_await options.probe(candidate, token);
    }
    if (!candidate.endpoint.valid()) {
      PathMetrics m;
      m.reachable = false;
      m.status = UV_EINVAL;
      co_return m;
    }
    transport::Options router_options;
    router_options.routes = {Route{candidate.kind, candidate.endpoint}};
    router_options.fallback = false;
    router_options.connect_timeout = options.probe_timeout;
    auto router = Router::Create(loop, router_options);
    if (!router) {
      PathMetrics m;
      m.reachable = false;
      m.status = router.error();
      co_return m;
    }
    const auto started = std::chrono::steady_clock::now();
    auto dialed = co_await (*router)->Dial(candidate.endpoint, token);
    const double elapsed_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    PathMetrics m;
    if (!dialed) {
      m.reachable = false;
      m.status = dialed.error();
      co_return m;
    }
    if (dialed->stream) {
      dialed->stream->Close();
    }
    m.reachable = true;
    m.rtt_ms = elapsed_ms;
    m.loss_rate = 0.0;
    m.bandwidth_mbps = 0.0;
    m.status = 0;
    co_return m;
  }

  Task<void> ProbeOne(std::shared_ptr<PathSet> self, PathCandidate candidate, std::size_t index,
                      std::shared_ptr<ProbeRound> round, CancelToken token) {
    auto result = co_await self->impl_->RunProbe(candidate, token);
    if (result) {
      round->metrics[index] = *result;
      round->errors[index] = 0;
    } else {
      PathMetrics m;
      m.reachable = false;
      m.status = result.error();
      round->metrics[index] = m;
      round->errors[index] = result.error();
    }
    if (round->remaining > 0) {
      --round->remaining;
    }
    if (round->remaining == 0) {
      round->done.Set();
    }
  }
};

PathSet::PathSet(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
PathSet::~PathSet() = default;

Result<std::shared_ptr<PathSet>> PathSet::Create(Loop* loop, PathSetOptions options) {
  if (loop == nullptr) {
    return Error(UV_EINVAL);
  }
  auto impl = std::make_unique<Impl>();
  impl->loop = loop;
  impl->options = std::move(options);
  if (impl->options.max_consecutive_failures == 0) {
    impl->options.max_consecutive_failures = 1;
  }
  return std::shared_ptr<PathSet>(new PathSet(std::move(impl)));
}

Result<PathId> PathSet::AddPath(PathCandidate candidate) {
  if (impl_->closed) return Error(UV_EBADF);
  if (candidate.id == 0) {
    candidate.id = impl_->next_id++;
    while (impl_->Find(candidate.id) != nullptr) {
      candidate.id = impl_->next_id++;
    }
  } else if (impl_->Find(candidate.id) != nullptr) {
    return Error(UV_EEXIST);
  }
  if (candidate.name.empty()) {
    candidate.name = DefaultPathName(candidate);
  }
  PathSnapshot snapshot;
  snapshot.candidate = candidate;
  impl_->paths.push_back(std::move(snapshot));
  return candidate.id;
}

bool PathSet::RemovePath(PathId id) {
  if (impl_->closed) return false;
  auto it = std::find_if(impl_->paths.begin(), impl_->paths.end(),
                         [id](const PathSnapshot& p) { return p.candidate.id == id; });
  if (it == impl_->paths.end()) return false;
  impl_->paths.erase(it);
  if (impl_->selection) {
    impl_->RecomputeSelection();
  }
  return true;
}

void PathSet::Clear() {
  impl_->paths.clear();
  impl_->selection.reset();
}

std::vector<PathSnapshot> PathSet::snapshot() const { return impl_->paths; }

Result<PathSnapshot> PathSet::Get(PathId id) const {
  const auto* p = impl_->Find(id);
  if (p == nullptr) return Error(UV_ENOENT);
  return *p;
}

Task<Result<PathSelection>> PathSet::Evaluate(CancelToken token) {
  auto self = shared_from_this();
  if (impl_->closed) co_return Error(UV_EBADF);
  if (impl_->evaluating) co_return Error(UV_EALREADY);
  if (impl_->paths.empty()) co_return Error(UV_ENOENT);
  impl_->evaluating = true;
  auto reset_flag = MakeDefer([self] { self->impl_->evaluating = false; });

  std::vector<PathCandidate> candidates;
  std::vector<PathId> ids;
  candidates.reserve(impl_->paths.size());
  ids.reserve(impl_->paths.size());
  for (const auto& p : impl_->paths) {
    candidates.push_back(p.candidate);
    ids.push_back(p.candidate.id);
  }
  auto round = std::make_shared<ProbeRound>();
  round->metrics.resize(candidates.size());
  round->errors.assign(candidates.size(), 0);
  round->remaining = candidates.size();

  Deadline deadline(impl_->loop, impl_->options.probe_timeout, token);
  const CancelToken probe_token = deadline.Token();
  for (std::size_t i = 0; i < candidates.size(); ++i) {
    ++impl_->stats.probes;
    UVPP_GO(impl_->loop, impl_->ProbeOne(self, candidates[i], i, round, probe_token));
  }
  auto waited = co_await round->done.Wait(probe_token);
  if (!waited) {
    if (token.cancelled()) co_return Error(UV_ECANCELED);
    co_return Error(UV_ETIMEDOUT);
  }
  if (token.cancelled()) co_return Error(UV_ECANCELED);

  for (std::size_t i = 0; i < candidates.size(); ++i) {
    PathSnapshot* snapshot = impl_->Find(ids[i]);
    if (snapshot == nullptr) continue;  // removed while probing
    const bool reachable = round->errors[i] == 0 && round->metrics[i].reachable;
    if (!reachable) {
      ++impl_->stats.probe_failures;
    }
    impl_->Apply(*snapshot, round->metrics[i]);
  }
  ++impl_->stats.evaluations;
  co_return impl_->RecomputeSelection();
}

Result<PathSelection> PathSet::Report(PathId id, PathMetrics metrics) {
  if (impl_->closed) return Error(UV_EBADF);
  PathSnapshot* snapshot = impl_->Find(id);
  if (snapshot == nullptr) return Error(UV_ENOENT);
  ++impl_->stats.reports;
  impl_->Apply(*snapshot, metrics);
  return impl_->RecomputeSelection();
}

PathId PathSet::primary() const noexcept {
  return impl_->selection ? impl_->selection->primary : 0;
}

std::optional<PathSelection> PathSet::selection() const { return impl_->selection; }
const PathSetOptions& PathSet::options() const noexcept { return impl_->options; }
PathSetStats PathSet::stats() const { return impl_->stats; }
Loop* PathSet::loop() const noexcept { return impl_->loop; }

void PathSet::Close() {
  impl_->closed = true;
  impl_->evaluating = false;
  impl_->selection.reset();
}

// ---------------------------------------------------------------------------
// PathStream
// ---------------------------------------------------------------------------

struct PathStream::Impl {
  Loop* loop = nullptr;
  std::shared_ptr<Stream> active;
  std::uint64_t generation = 1;
  std::vector<std::shared_ptr<CancelSource>> operations;
  std::shared_ptr<ByteBufferPool> pool;
  bool closed = false;

  std::shared_ptr<CancelSource> BeginOperation(CancelToken token) {
    std::shared_ptr<CancelSource> source;
    if (token.valid()) {
      source = std::make_shared<CancelSource>(CancelSource::Derived(token, loop));
    } else {
      source = std::make_shared<CancelSource>(loop);
    }
    operations.push_back(source);
    return source;
  }

  void EndOperation(const std::shared_ptr<CancelSource>& source) {
    auto it = std::find(operations.begin(), operations.end(), source);
    if (it != operations.end()) {
      operations.erase(it);
    }
  }

  void CancelOperations() {
    auto pending = std::move(operations);
    operations.clear();
    for (auto& source : pending) {
      source->Cancel(UV_ECANCELED);
    }
  }
};

PathStream::PathStream(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
PathStream::~PathStream() {
  if (impl_) {
    Close();
  }
}

Result<std::shared_ptr<PathStream>> PathStream::Create(Loop* loop, std::shared_ptr<Stream> initial) {
  if (loop == nullptr || !initial) {
    return Error(UV_EINVAL);
  }
  if (initial->loop() != nullptr && initial->loop() != loop) {
    return Error(UV_EINVAL);
  }
  auto impl = std::make_unique<Impl>();
  impl->loop = loop;
  impl->active = std::move(initial);
  return std::shared_ptr<PathStream>(new PathStream(std::move(impl)));
}

Result<void> PathStream::SwitchTo(std::shared_ptr<Stream> next) {
  if (impl_->closed) return Error(UV_EBADF);
  if (!next) return Error(UV_EINVAL);
  if (next->loop() != nullptr && next->loop() != impl_->loop) return Error(UV_EINVAL);
  auto old = impl_->active;
  if (old.get() == next.get()) return Result<void>{};
  impl_->active = std::move(next);
  ++impl_->generation;
  if (impl_->pool) {
    impl_->active->SetWritePool(impl_->pool);
  }
  impl_->CancelOperations();
  if (old) {
    old->Close();
  }
  return Result<void>{};
}

std::shared_ptr<Stream> PathStream::current() const noexcept { return impl_->active; }
std::uint64_t PathStream::generation() const noexcept { return impl_->generation; }
Loop* PathStream::loop() const noexcept { return impl_->loop; }
bool PathStream::IsOpen() const noexcept {
  return !impl_->closed && impl_->active && impl_->active->IsOpen();
}

std::string PathStream::LocalName() const {
  auto current = impl_->active;
  return current ? current->LocalName() : std::string();
}

std::string PathStream::PeerName() const {
  auto current = impl_->active;
  return current ? current->PeerName() : std::string();
}

Endpoint PathStream::local_endpoint() const {
  auto current = impl_->active;
  return current ? current->local_endpoint() : Endpoint{};
}

Endpoint PathStream::peer_endpoint() const {
  auto current = impl_->active;
  return current ? current->peer_endpoint() : Endpoint{};
}

Task<Result<std::string>> PathStream::ReadChunk(CancelToken token) {
  for (;;) {
    if (impl_->closed) co_return Error(UV_EOF);
    auto current = impl_->active;
    if (!current) co_return Error(UV_ENOTCONN);
    const std::uint64_t generation = impl_->generation;
    auto operation = impl_->BeginOperation(token);
    auto cleanup = MakeDefer([this, &operation] { impl_->EndOperation(operation); });
    auto result = co_await current->Read(operation->Token());
    if (!result && !token.cancelled() && !impl_->closed && impl_->generation != generation) {
      cleanup.Dismiss();
      impl_->EndOperation(operation);
      continue;
    }
    co_return result;
  }
}

Task<Result<std::size_t>> PathStream::WriteV(std::span<const std::string_view> parts,
                                             CancelToken token) {
  for (;;) {
    if (impl_->closed) co_return Error(UV_EPIPE);
    auto current = impl_->active;
    if (!current) co_return Error(UV_ENOTCONN);
    const std::uint64_t generation = impl_->generation;
    auto operation = impl_->BeginOperation(token);
    auto cleanup = MakeDefer([this, &operation] { impl_->EndOperation(operation); });
    auto result = co_await current->WriteV(parts, operation->Token());
    if (!result && !token.cancelled() && !impl_->closed && impl_->generation != generation) {
      cleanup.Dismiss();
      impl_->EndOperation(operation);
      continue;
    }
    co_return result;
  }
}

Task<Result<std::size_t>> PathStream::WriteShared(std::shared_ptr<const ByteBuffer> owner,
                                                  std::string_view slice, CancelToken token) {
  for (;;) {
    if (impl_->closed) co_return Error(UV_EPIPE);
    auto current = impl_->active;
    if (!current) co_return Error(UV_ENOTCONN);
    const std::uint64_t generation = impl_->generation;
    auto operation = impl_->BeginOperation(token);
    auto cleanup = MakeDefer([this, &operation] { impl_->EndOperation(operation); });
    auto result = co_await current->WriteShared(owner, slice, operation->Token());
    if (!result && !token.cancelled() && !impl_->closed && impl_->generation != generation) {
      cleanup.Dismiss();
      impl_->EndOperation(operation);
      continue;
    }
    co_return result;
  }
}

std::size_t PathStream::WriteQueueSize() const noexcept {
  auto current = impl_->active;
  return current ? current->WriteQueueSize() : 0;
}

Task<Result<void>> PathStream::Drain(std::size_t low, CancelToken token) {
  for (;;) {
    if (impl_->closed) co_return Result<void>{};
    auto current = impl_->active;
    if (!current) co_return Error(UV_ENOTCONN);
    const std::uint64_t generation = impl_->generation;
    auto operation = impl_->BeginOperation(token);
    auto cleanup = MakeDefer([this, &operation] { impl_->EndOperation(operation); });
    auto result = co_await current->Drain(low, operation->Token());
    if (!result && !token.cancelled() && !impl_->closed && impl_->generation != generation) {
      cleanup.Dismiss();
      impl_->EndOperation(operation);
      continue;
    }
    co_return result;
  }
}

void PathStream::SetWritePool(std::shared_ptr<ByteBufferPool> pool) {
  impl_->pool = std::move(pool);
  if (impl_->active) {
    impl_->active->SetWritePool(impl_->pool);
  }
}

Task<Result<void>> PathStream::Shutdown(CancelToken token) {
  for (;;) {
    if (impl_->closed) co_return Error(UV_EBADF);
    auto current = impl_->active;
    if (!current) co_return Error(UV_ENOTCONN);
    const std::uint64_t generation = impl_->generation;
    auto operation = impl_->BeginOperation(token);
    auto cleanup = MakeDefer([this, &operation] { impl_->EndOperation(operation); });
    auto result = co_await current->Shutdown(operation->Token());
    if (!result && !token.cancelled() && !impl_->closed && impl_->generation != generation) {
      cleanup.Dismiss();
      impl_->EndOperation(operation);
      continue;
    }
    co_return result;
  }
}

Task<Result<void>> PathStream::WaitClosed(CancelToken token) {
  for (;;) {
    auto current = impl_->active;
    if (!current) co_return Result<void>{};
    const std::uint64_t generation = impl_->generation;
    auto operation = impl_->BeginOperation(token);
    auto cleanup = MakeDefer([this, &operation] { impl_->EndOperation(operation); });
    auto result = co_await current->WaitClosed(operation->Token());
    if (!result && !token.cancelled() && !impl_->closed && impl_->generation != generation) {
      cleanup.Dismiss();
      impl_->EndOperation(operation);
      continue;
    }
    co_return result;
  }
}

void PathStream::Close() noexcept {
  if (!impl_ || impl_->closed) return;
  impl_->closed = true;
  auto old = impl_->active;
  impl_->active.reset();
  ++impl_->generation;
  impl_->CancelOperations();
  if (old) {
    old->Close();
  }
}

}  // namespace transport
}  // namespace uvpp

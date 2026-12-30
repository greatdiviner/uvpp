// v3.73 opt-in plugins: Discovery, Tap, Channel, RPC.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/core/loop_thread.h>
#include <uvpp/core/mock_stream.h>
#include <uvpp/p2p/p2p_mux.h>
#include <uvpp/uvpp.h>
#include <uvpp/transport/tcp_stream.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;
using uvpp::CancelToken;
using uvpp::Result;
using uvpp::Task;

namespace {

struct ScriptOut {
  std::atomic<int> done{0};
  std::atomic<int> step{0};
  std::atomic<int> code{0};
};

#define SCRIPT_FAIL(out, n)                         \
  do {                                              \
    (out)->step.store(n, std::memory_order_release);\
    (out)->done.store(1, std::memory_order_release);\
    co_return;                                      \
  } while (false)

template <class T>
Task<void> AcceptOne(std::shared_ptr<T> listener, std::shared_ptr<uvpp::Stream>* out,
                     std::atomic<int>* done) {
  auto accepted = co_await listener->Accept();
  if (accepted) {
    *out = *accepted;
  }
  done->store(1, std::memory_order_release);
}

Task<Result<std::string>> EchoSlow(std::string_view method, std::string_view payload,
                                   uvpp::CancelToken token) {
  (void)method;
  const auto delay = payload == "b" ? 15ms : 5ms;
  auto slept = co_await uvpp::SleepFor(delay, token);
  if (!slept) {
    co_return uvpp::Error(slept.error() != 0 ? slept.error() : UV_ECANCELED);
  }
  co_return std::string(payload);
}

struct NotifyState {
  std::atomic<int> count{0};
  uvpp_test::Text last;
};

Task<Result<void>> NoteHandler(NotifyState* state, std::string_view method,
                               std::string_view payload) {
  (void)method;
  state->last.assign(payload.data(), payload.size());
  state->count.fetch_add(1, std::memory_order_release);
  co_return uvpp::Result<void>{};
}

struct SlowState {
  std::atomic<int> started{0};
  std::atomic<int> cancelled{0};
  uvpp_test::Cell<int> cancel_code{0};
};

Task<Result<std::string>> SlowHandler(SlowState* state, std::string_view method,
                                      std::string_view payload, uvpp::CancelToken token) {
  (void)method;
  (void)payload;
  state->started.fetch_add(1, std::memory_order_release);
  auto slept = co_await uvpp::SleepFor(10s, token);
  if (!slept) {
    state->cancel_code = slept.error() != 0 ? slept.error() : UV_ECANCELED;
    state->cancelled.fetch_add(1, std::memory_order_release);
    co_return uvpp::Error(slept.error() != 0 ? slept.error() : UV_ECANCELED);
  }
  co_return std::string("late");
}

Task<void> CallOne(std::shared_ptr<uvpp::rpc::Client> client, std::string method,
                   std::string payload, uvpp::rpc::CallOptions options, std::string* result,
                   std::atomic<int>* status, std::atomic<int>* done) {
  auto called = co_await client->Call(method, payload, std::move(options));
  if (called) {
    *result = *called;
    status->store(0, std::memory_order_release);
  } else {
    status->store(called.error(), std::memory_order_release);
  }
  done->fetch_add(1, std::memory_order_release);
}

Task<void> RunServerStatus(std::shared_ptr<uvpp::rpc::Server> server, std::atomic<int>* done,
                           std::atomic<int>* status) {
  auto ran = co_await server->Run();
  status->store(ran ? 0 : ran.error(), std::memory_order_release);
  done->store(1, std::memory_order_release);
}

}  // namespace

#if defined(UVPP_HAS_DISCOVERY) && UVPP_HAS_DISCOVERY

namespace {

using uvpp::transport::CallbackNodeProvider;
using uvpp::transport::ConnectionTag;
using uvpp::transport::Discovery;
using uvpp::transport::DiscoveryNode;
using uvpp::transport::DiscoveryOptions;
using uvpp::transport::Kind;
using uvpp::transport::StaticNodeProvider;

Task<void> DiscoveryScript(std::shared_ptr<Discovery> discovery,
                           std::vector<DiscoveryNode>* nodes, bool* fail_next,
                           std::atomic<int>* observed, std::atomic<std::uint64_t>* last_version,
                           ScriptOut* out) {
  discovery->OnChange([&](const std::shared_ptr<const uvpp::transport::DiscoverySnapshot>& snap) {
    observed->fetch_add(1, std::memory_order_release);
    last_version->store(snap->version, std::memory_order_release);
  });
  auto first = co_await discovery->Refresh();
  if (!first || (*first)->version != 1 || (*first)->nodes.size() != 2) SCRIPT_FAIL(out, 1);
  if ((*first)->Find("a") == nullptr || (*first)->Find("missing") != nullptr) SCRIPT_FAIL(out, 2);
  if (observed->load() != 1 || discovery->stats().published_snapshots != 1) SCRIPT_FAIL(out, 3);

  auto same = co_await discovery->Refresh();
  if (!same || (*same)->version != 1 || observed->load() != 1) SCRIPT_FAIL(out, 4);
  if (discovery->stats().unchanged_snapshots != 1) SCRIPT_FAIL(out, 5);

  DiscoveryNode extra;
  extra.id = "c";
  extra.address = "10.0.0.3";
  extra.port = 9000;
  extra.transport = Kind::kKcp;
  extra.tag = ConnectionTag::kServerToServer;
  extra.zone = "z2";
  nodes->push_back(extra);
  auto changed = co_await discovery->Refresh();
  if (!changed || (*changed)->version != 2 || (*changed)->nodes.size() != 3 || observed->load() != 2) {
    SCRIPT_FAIL(out, 6);
  }

  // Invalid provider output (duplicate id) keeps the last good snapshot.
  nodes->push_back((*nodes)[0]);
  auto duplicate = co_await discovery->Refresh();
  if (duplicate || duplicate.error() != UV_EPROTO) SCRIPT_FAIL(out, 7);
  if (discovery->snapshot()->version != 2 || discovery->snapshot()->nodes.size() != 3) {
    SCRIPT_FAIL(out, 8);
  }

  nodes->clear();
  auto empty = co_await discovery->Refresh();
  if (empty || empty.error() != UV_ENOENT) SCRIPT_FAIL(out, 9);
  if (discovery->snapshot()->version != 2) SCRIPT_FAIL(out, 10);

  *fail_next = true;
  auto failed = co_await discovery->Refresh();
  if (failed || failed.error() != UV_EIO) SCRIPT_FAIL(out, 11);
  if (discovery->stats().consecutive_failures != 3) SCRIPT_FAIL(out, 12);
  *fail_next = false;
  nodes->assign({extra});
  auto recovered = co_await discovery->Refresh();
  if (!recovered || (*recovered)->version != 3 || discovery->stats().consecutive_failures != 0) {
    SCRIPT_FAIL(out, 13);
  }

  uvpp::CancelSource cancelled(uvpp::Loop::Current());
  cancelled.Cancel();
  const auto refreshes_before = discovery->stats().refreshes;
  auto pre = co_await discovery->Refresh(cancelled.Token());
  if (pre || pre.error() != UV_ECANCELED) SCRIPT_FAIL(out, 14);
  if (discovery->stats().refreshes != refreshes_before ||
      discovery->stats().refresh_failures != 1) {
    SCRIPT_FAIL(out, 15);
  }

  // reject_empty=false publishes an empty snapshot as version 1.
  auto empty_provider = StaticNodeProvider::Create({});
  DiscoveryOptions relax;
  relax.reject_empty = false;
  auto relaxed = Discovery::Create(empty_provider, relax);
  if (!relaxed) SCRIPT_FAIL(out, 16);
  auto empty_ok = co_await (*relaxed)->Refresh();
  if (!empty_ok || (*empty_ok)->version != 1 || !(*empty_ok)->empty()) SCRIPT_FAIL(out, 17);

  out->step.store(100, std::memory_order_release);
  out->done.store(1, std::memory_order_release);
}

}  // namespace

UVPP_TEST(plugins, discovery_refresh_version_validation_observers_and_cancel) {
  CHECK_EQ(Discovery::Create(nullptr).error(), UV_EINVAL);
  DiscoveryOptions bad;
  bad.max_nodes = 0;
  CHECK_EQ(Discovery::Create(StaticNodeProvider::Create({}), bad).error(), UV_EINVAL);
  CHECK_EQ(CallbackNodeProvider::Create("x", {}).error(), UV_EINVAL);

  std::vector<DiscoveryNode> nodes;
  DiscoveryNode a;
  a.id = "a";
  a.address = "10.0.0.1";
  a.port = 7001;
  a.tag = ConnectionTag::kServerToServer;
  DiscoveryNode b;
  b.id = "b";
  b.address = "10.0.0.2";
  b.port = 7002;
  b.transport = Kind::kWs;
  b.tag = ConnectionTag::kServerToServer;
  nodes = {a, b};
  bool fail_next = false;
  auto provider = CallbackNodeProvider::Create(
      "config-centre", [&](uvpp::CancelToken) -> uvpp::Task<uvpp::Result<std::vector<DiscoveryNode>>> {
        if (fail_next) {
          co_return uvpp::Error(UV_EIO);
        }
        co_return uvpp::Result<std::vector<DiscoveryNode>>(nodes);
      });
  CHECK_TRUE(provider.has_value());
  if (!provider) return;
  auto discovery = Discovery::Create(*provider);
  CHECK_TRUE(discovery.has_value());
  if (!discovery) return;
  CHECK_EQ((*discovery)->OnChange({}).error(), UV_EINVAL);
  CHECK_EQ((*discovery)->provider()->name(), std::string("config-centre"));
  CHECK_EQ((*discovery)->snapshot()->version, 0u);
  CHECK_TRUE((*discovery)->snapshot()->empty());

  uvpp::LoopThread thread("uvpp.plugins.discovery");
  CHECK_EQ(thread.Start(), 0);
  std::atomic<int> observed{0};
  std::atomic<std::uint64_t> last_version{0};
  ScriptOut out;
  UVPP_GO(thread.loop(), DiscoveryScript(*discovery, &nodes, &fail_next, &observed,
                                               &last_version, &out));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.step.load(), 100);
  CHECK_EQ(last_version.load(), 3u);
  thread.Stop();
  thread.Join();
}

#if defined(UVPP_HAS_DNS) && UVPP_HAS_DNS
namespace {

Task<void> DnsDiscoveryScript(uvpp::Resolver* resolver, ScriptOut* out) {
  using uvpp::transport::DnsNodeProvider;
  DnsNodeProvider::Options options;
  options.host = "localhost";
  options.port = 5353;
  options.tag = ConnectionTag::kServerToServer;
  options.zone = "local";
  auto provider = DnsNodeProvider::Create(resolver, nullptr, options);
  if (!provider) SCRIPT_FAIL(out, 1);
  auto discovery = Discovery::Create(*provider);
  if (!discovery) SCRIPT_FAIL(out, 2);
  auto snap = co_await (*discovery)->Refresh();
  if (!snap || (*snap)->empty()) SCRIPT_FAIL(out, 3);
  for (const auto& node : (*snap)->nodes) {
    if (node.address.empty() || node.port != 5353 || node.tag != ConnectionTag::kServerToServer ||
        node.zone != "local" || node.transport != Kind::kTcp) {
      SCRIPT_FAIL(out, 4);
    }
  }
  out->step.store(100, std::memory_order_release);
  out->done.store(1, std::memory_order_release);
}

}  // namespace

UVPP_TEST(plugins, discovery_dns_provider_resolves_localhost) {
  using uvpp::transport::DnsNodeProvider;
  DnsNodeProvider::Options bad;
  CHECK_EQ(DnsNodeProvider::Create(nullptr, nullptr, bad).error(), UV_EINVAL);
  DnsNodeProvider::Options bad_family;
  bad_family.host = "localhost";
  bad_family.family = 12345;
  uvpp::LoopThread thread("uvpp.plugins.dns");
  CHECK_EQ(thread.Start(), 0);
  std::shared_ptr<uvpp::Resolver> resolver;
  ScriptOut out;
  thread.RunInLoopSync([&]() {
    resolver = uvpp::Resolver::Create(thread.loop());
    if (!resolver) {
      out.step = 90;
      out.done = 1;
      return;
    }
    CHECK_EQ(DnsNodeProvider::Create(resolver.get(), nullptr, bad_family).error(), UV_EINVAL);
    UVPP_GO(thread.loop(), DnsDiscoveryScript(resolver.get(), &out));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.step.load(), 100);
  thread.Stop();
  thread.Join();
}
#endif  // UVPP_HAS_DNS

#endif  // UVPP_HAS_DISCOVERY

#if defined(UVPP_HAS_TAP) && UVPP_HAS_TAP

namespace {

using uvpp::tap::Direction;
using uvpp::tap::Event;
using uvpp::tap::Tap;
using TapOptions = uvpp::tap::Options;

Task<void> TapScript(std::vector<Event>* events, uvpp_test::Cell<int>* tagged, ScriptOut* out) {
  auto wire = uvpp::MockStream::CreatePair(uvpp::Loop::Current());
  TapOptions options;
  options.enabled = false;
  options.sample_every = 2;
  options.max_capture_bytes = 4;
  options.context.tag = uvpp::transport::ConnectionTag::kServerToServer;
  auto wrapped = Tap::Wrap(wire.client, [&](const Event& event) { events->push_back(event); }, options);
  if (!wrapped) SCRIPT_FAIL(out, 1);
  auto tap = *wrapped;
  if (tap->enabled()) SCRIPT_FAIL(out, 2);

  // Disabled tap: pure pass-through and zero captures.
  auto w0 = co_await tap->Write("hello");
  if (!w0 || *w0 != 5) SCRIPT_FAIL(out, 3);
  auto r0 = co_await wire.server->ReadExactly(5);
  if (!r0 || *r0 != "hello" || !events->empty() || tap->stats().events_seen != 0) SCRIPT_FAIL(out, 4);

  tap->SetEnabled(true);
  auto w1 = co_await tap->Write("hello");
  if (!w1 || *w1 != 5) SCRIPT_FAIL(out, 5);
  auto read1 = co_await wire.server->ReadExactly(5);
  if (!read1 || *read1 != "hello") SCRIPT_FAIL(out, 6);
  auto w2 = co_await tap->Write("xy");
  if (!w2 || *w2 != 2) SCRIPT_FAIL(out, 7);
  auto read2 = co_await wire.server->ReadExactly(2);
  if (!read2 || *read2 != "xy") SCRIPT_FAIL(out, 8);
  // Inbound chunk: third event is sampled, then suppressed by the 4-byte budget.
  auto feed = co_await wire.server->Write("abcdef");
  if (!feed || *feed != 6) SCRIPT_FAIL(out, 9);
  auto inbound = co_await tap->Read();
  if (!inbound || *inbound != "abcdef") SCRIPT_FAIL(out, 10);

  const auto stats = tap->stats();
  if (stats.events_seen != 3 || stats.captured_events != 1 || stats.captured_bytes != 4 ||
      stats.sampled_out != 1 || stats.suppressed_events != 1 || stats.truncated_events != 1) {
    SCRIPT_FAIL(out, 11);
  }
  if (events->size() != 1 || events->front().direction != Direction::kOutbound ||
      events->front().data != "hell" || !events->front().truncated ||
      events->front().context.tag != uvpp::transport::ConnectionTag::kServerToServer ||
      events->front().sequence != 1) {
    SCRIPT_FAIL(out, 12);
  }

  // Errors pass through unchanged and do not produce events.
  wire.client->FailNextRead(UV_EIO);
  auto failed = co_await tap->Read();
  if (failed || failed.error() != UV_EIO || tap->stats().events_seen != 3) SCRIPT_FAIL(out, 13);
  wire.client->FailNextWrite(UV_EPIPE);
  auto failed_write = co_await tap->Write("z");
  if (failed_write || failed_write.error() != UV_EPIPE) SCRIPT_FAIL(out, 14);

  // Tag filter: mismatching context captures nothing but still forwards data.
  auto wire2 = uvpp::MockStream::CreatePair(uvpp::Loop::Current());
  TapOptions filtered_opts;
  filtered_opts.enabled = true;
  filtered_opts.filter_by_tag = true;
  filtered_opts.required_tag = uvpp::transport::ConnectionTag::kServerToServer;
  filtered_opts.context.tag = uvpp::transport::ConnectionTag::kClient;
  int filtered_sink = 0;
  auto filtered = Tap::Wrap(
      wire2.client, [&](const Event&) { ++filtered_sink; }, filtered_opts);
  if (!filtered) SCRIPT_FAIL(out, 15);
  auto fw = co_await (*filtered)->Write("tagged");
  auto fr = co_await wire2.server->ReadExactly(6);
  if (!fw || !fr || *fr != "tagged" || filtered_sink != 0) SCRIPT_FAIL(out, 16);
  if ((*filtered)->stats().tag_filtered != 1 || (*filtered)->stats().captured_events != 0) {
    SCRIPT_FAIL(out, 17);
  }

  // Validation: null stream, empty sink, and sample_every=0 are rejected.
  if (Tap::Wrap(nullptr, [](const Event&) {}).has_value()) SCRIPT_FAIL(out, 18);
  if (Tap::Wrap(wire.client, nullptr).has_value()) SCRIPT_FAIL(out, 19);
  TapOptions zero_every;
  zero_every.sample_every = 0;
  if (Tap::Wrap(wire.client, [](const Event&) {}, zero_every).has_value()) SCRIPT_FAIL(out, 20);
  *tagged = filtered_sink;
  out->step.store(100, std::memory_order_release);
  out->done.store(1, std::memory_order_release);
}

}  // namespace

UVPP_TEST(plugins, tap_pass_through_sampling_budget_errors_and_tag_filter) {
  std::vector<Event> events;
  uvpp_test::Cell<int> tagged{-1};
  uvpp::LoopThread thread("uvpp.plugins.tap");
  CHECK_EQ(thread.Start(), 0);
  ScriptOut out;
  UVPP_GO(thread.loop(), TapScript(&events, &tagged, &out));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.step.load(), 100);
  thread.Stop();
  thread.Join();
}

#endif  // UVPP_HAS_TAP

#if defined(UVPP_HAS_SIGNAL_CHANNEL) && UVPP_HAS_SIGNAL_CHANNEL

namespace {

using uvpp::channel::ChannelKind;
using uvpp::channel::ChannelKindName;
using uvpp::channel::ChannelOptions;
using uvpp::channel::DatagramChannel;
using uvpp::channel::StreamChannel;

Task<void> StreamChannelScript(ScriptOut* out) {
  auto wire = uvpp::MockStream::CreatePair(uvpp::Loop::Current());
  ChannelOptions options;
  options.kind = ChannelKind::kReliableStream;
  options.max_message_bytes = 16;
  auto a_created = StreamChannel::Create(wire.client, options);
  auto b_created = StreamChannel::Create(wire.server, options);
  if (!a_created || !b_created) SCRIPT_FAIL(out, 1);
  auto a = *a_created;
  auto b = *b_created;

  auto sent = co_await a->Send("one");
  if (!sent) SCRIPT_FAIL(out, 2);
  auto got = co_await b->Receive();
  if (!got || *got != "one") SCRIPT_FAIL(out, 3);
  auto empty = co_await a->Send("");
  if (!empty) SCRIPT_FAIL(out, 4);
  auto got_empty = co_await b->Receive();
  if (!got_empty || !got_empty->empty()) SCRIPT_FAIL(out, 5);
  auto oversized = co_await a->Send(std::string(17, 'x'));
  if (oversized || oversized.error() != UV_EMSGSIZE) SCRIPT_FAIL(out, 6);

  uvpp::CancelSource cancelled(uvpp::Loop::Current());
  cancelled.Cancel();
  auto pre = co_await b->Receive(cancelled.Token());
  if (pre || pre.error() != UV_ECANCELED) SCRIPT_FAIL(out, 7);

  // Raw peer writes 4-byte prefix claiming 2 GiB: receiver rejects before body.
  const char raw[4] = {static_cast<char>(0x7f), 0, 0, 1};
  auto w = co_await wire.client->Write(std::string_view(raw, 4));
  if (!w) SCRIPT_FAIL(out, 8);
  auto malformed = co_await b->Receive();
  if (malformed || malformed.error() != UV_EMSGSIZE || b->stats().protocol_errors != 1) {
    SCRIPT_FAIL(out, 9);
  }
  if (b->stats().messages_received != 2 || b->stats().bytes_received != 3) SCRIPT_FAIL(out, 10);
  if (a->stats().messages_sent != 2 || a->stats().bytes_sent != 3) SCRIPT_FAIL(out, 11);

  a->Close();
  if (a->IsOpen()) SCRIPT_FAIL(out, 12);
  auto closed_send = co_await a->Send("x");
  if (closed_send || closed_send.error() != UV_EPIPE) SCRIPT_FAIL(out, 13);
  auto closed_recv = co_await a->Receive();
  if (closed_recv || closed_recv.error() != UV_EOF) SCRIPT_FAIL(out, 14);

  // Multiplexed kind over a plain stream (same framing contract).
  auto wire2 = uvpp::MockStream::CreatePair(uvpp::Loop::Current());
  ChannelOptions mux_opts;
  mux_opts.kind = ChannelKind::kMultiplexed;
  auto m1 = StreamChannel::Create(wire2.client, mux_opts);
  auto m2 = StreamChannel::Create(wire2.server, mux_opts);
  if (!m1 || !m2) SCRIPT_FAIL(out, 15);
  if ((*m1)->kind() != ChannelKind::kMultiplexed ||
      std::string(ChannelKindName((*m1)->kind())) != "multiplexed") {
    SCRIPT_FAIL(out, 16);
  }
  auto ms = co_await (*m1)->Send("muxed");
  auto mr = co_await (*m2)->Receive();
  if (!ms || !mr || *mr != "muxed") SCRIPT_FAIL(out, 17);

  // Invalid construction options.
  ChannelOptions bad_kind;
  bad_kind.kind = ChannelKind::kDatagram;
  if (StreamChannel::Create(wire.client, bad_kind).has_value()) SCRIPT_FAIL(out, 18);
  ChannelOptions zero_len;
  zero_len.max_message_bytes = 0;
  if (StreamChannel::Create(wire.client, zero_len).has_value()) SCRIPT_FAIL(out, 19);

  out->step.store(100, std::memory_order_release);
  out->done.store(1, std::memory_order_release);
}

Task<void> DatagramChannelScript(ScriptOut* out) {
  auto* loop = uvpp::Loop::Current();
  int error = 0;
  auto ua = uvpp::Udp::Create(loop, &error);
  auto ub = uvpp::Udp::Create(loop, &error);
  if (!ua || !ub) SCRIPT_FAIL(out, 1);
  if (ua->Bind(uvpp::Endpoint::LoopbackIpv4(0)) < 0) SCRIPT_FAIL(out, 2);
  if (ub->Bind(uvpp::Endpoint::LoopbackIpv4(0)) < 0) SCRIPT_FAIL(out, 3);
  const auto addr_a = ua->Local();
  const auto addr_b = ub->Local();
  if (ua->Connect(addr_b) < 0) SCRIPT_FAIL(out, 4);
  if (ub->Connect(addr_a) < 0) SCRIPT_FAIL(out, 5);
  ChannelOptions options;
  options.max_message_bytes = 16;
  options.queue_depth = 1;
  auto ca_created = DatagramChannel::Create(loop, ua, options);
  auto cb_created = DatagramChannel::Create(loop, ub, options);
  if (!ca_created || !cb_created) SCRIPT_FAIL(out, 6);
  auto ca = *ca_created;
  auto cb = *cb_created;
  if (ca->kind() != ChannelKind::kDatagram ||
      std::string(ChannelKindName(ca->kind())) != "datagram") {
    SCRIPT_FAIL(out, 7);
  }

  auto sent = co_await ca->Send("dgram");
  if (!sent) SCRIPT_FAIL(out, 8);
  auto got = co_await cb->Receive();
  if (!got || *got != "dgram") SCRIPT_FAIL(out, 9);
  auto big = co_await ca->Send(std::string(17, 'x'));
  if (big || big.error() != UV_EMSGSIZE) SCRIPT_FAIL(out, 10);

  // Burst into a queue_depth=1 inbox: newer datagrams are dropped and counted.
  auto s1 = co_await ca->Send("a");
  auto s2 = co_await ca->Send("b");
  auto s3 = co_await ca->Send("c");
  if (!s1 || !s2 || !s3) SCRIPT_FAIL(out, 11);
  co_await uvpp::SleepFor(25ms);
  if (cb->stats().dropped_messages == 0) SCRIPT_FAIL(out, 12);
  cb->Close();
  auto after_close = co_await cb->Receive();
  if (after_close || after_close.error() != UV_EOF) SCRIPT_FAIL(out, 13);
  ca->Close();
  if (ca->IsOpen()) SCRIPT_FAIL(out, 15);
  auto closed_send = co_await ca->Send("z");
  if (closed_send || closed_send.error() != UV_EPIPE) SCRIPT_FAIL(out, 14);

  out->step.store(100, std::memory_order_release);
  out->done.store(1, std::memory_order_release);
}

}  // namespace

UVPP_TEST(plugins, channel_stream_framing_limits_errors_and_multiplexed) {
  uvpp::LoopThread thread("uvpp.plugins.channel.stream");
  CHECK_EQ(thread.Start(), 0);
  ScriptOut out;
  UVPP_GO(thread.loop(), StreamChannelScript(&out));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.step.load(), 100);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(plugins, channel_datagram_udp_send_receive_drop_and_close) {
  uvpp::LoopThread thread("uvpp.plugins.channel.datagram");
  CHECK_EQ(thread.Start(), 0);
  ScriptOut out;
  UVPP_GO(thread.loop(), DatagramChannelScript(&out));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.step.load(), 100);
  thread.Stop();
  thread.Join();
}

#endif  // UVPP_HAS_SIGNAL_CHANNEL

#if defined(UVPP_HAS_RPC) && UVPP_HAS_RPC

namespace {

using uvpp::rpc::CallOptions;
using uvpp::rpc::Client;
using uvpp::rpc::EncodeFrame;
using uvpp::rpc::EncodedFrameSize;
using uvpp::rpc::Frame;
using uvpp::rpc::MessageType;
using uvpp::rpc::ReadFrame;
using uvpp::rpc::Server;

std::string RpcHeader(const char* magic, std::uint8_t type, std::uint8_t flags, std::uint64_t id,
                      std::uint32_t method_len, std::uint32_t payload_len) {
  std::string header(24, '\0');
  std::memcpy(header.data(), magic, 4);
  header[4] = static_cast<char>(type);
  header[5] = static_cast<char>(flags);
  for (int i = 0; i < 8; ++i) {
    header[8 + i] = static_cast<char>((id >> (56 - 8 * i)) & 0xff);
  }
  header[16] = static_cast<char>((method_len >> 24) & 0xff);
  header[17] = static_cast<char>((method_len >> 16) & 0xff);
  header[18] = static_cast<char>((method_len >> 8) & 0xff);
  header[19] = static_cast<char>(method_len & 0xff);
  header[20] = static_cast<char>((payload_len >> 24) & 0xff);
  header[21] = static_cast<char>((payload_len >> 16) & 0xff);
  header[22] = static_cast<char>((payload_len >> 8) & 0xff);
  header[23] = static_cast<char>(payload_len & 0xff);
  return header;
}

Task<void> RpcFrameScript(ScriptOut* out) {
  auto wire = uvpp::MockStream::CreatePair(uvpp::Loop::Current());

  Frame req;
  req.type = MessageType::kRequest;
  req.id = 7;
  req.method = "echo";
  req.payload = "hi";
  std::string raw;
  auto encoded = EncodeFrame(req, &raw, 1024);
  if (!encoded || EncodedFrameSize(req) != raw.size() || raw.size() != 30) SCRIPT_FAIL(out, 1);
  wire.server->Feed(raw);
  auto decoded = co_await ReadFrame(*wire.server, 1024);
  if (!decoded || decoded->type != MessageType::kRequest || decoded->id != 7 ||
      decoded->method != "echo" || decoded->payload != "hi" || decoded->status != 0) {
    SCRIPT_FAIL(out, 2);
  }

  Frame resp;
  resp.type = MessageType::kResponse;
  resp.id = 7;
  resp.status = -5;
  resp.payload = "err";
  auto re = EncodeFrame(resp, &raw, 1024);
  if (!re) SCRIPT_FAIL(out, 3);
  wire.server->Feed(raw);
  auto rd = co_await ReadFrame(*wire.server, 1024);
  if (!rd || rd->type != MessageType::kResponse || rd->status != -5 || rd->payload != "err" ||
      !rd->method.empty()) {
    SCRIPT_FAIL(out, 4);
  }

  Frame notify;
  notify.type = MessageType::kNotify;
  notify.id = 9;
  notify.method = "note";
  notify.payload = "p";
  if (!EncodeFrame(notify, &raw, 1024)) SCRIPT_FAIL(out, 5);
  wire.server->Feed(raw);
  auto rn = co_await ReadFrame(*wire.server, 1024);
  if (!rn || rn->type != MessageType::kNotify || rn->id != 9 || rn->method != "note" ||
      rn->payload != "p") {
    SCRIPT_FAIL(out, 6);
  }

  Frame cancel;
  cancel.type = MessageType::kCancel;
  cancel.id = 7;
  if (!EncodeFrame(cancel, &raw, 1024)) SCRIPT_FAIL(out, 7);
  wire.server->Feed(raw);
  auto rc = co_await ReadFrame(*wire.server, 1024);
  if (!rc || rc->type != MessageType::kCancel || rc->id != 7) SCRIPT_FAIL(out, 8);

  // Encode validation.
  std::string tmp;
  Frame bad_req;
  bad_req.type = MessageType::kRequest;
  bad_req.id = 1;
  if (EncodeFrame(bad_req, &tmp).error() != UV_EINVAL) SCRIPT_FAIL(out, 9);
  Frame bad_resp;
  bad_resp.type = MessageType::kResponse;
  bad_resp.method = "x";
  if (EncodeFrame(bad_resp, &tmp).error() != UV_EINVAL) SCRIPT_FAIL(out, 10);
  Frame bad_cancel;
  bad_cancel.type = MessageType::kCancel;
  bad_cancel.payload = "x";
  if (EncodeFrame(bad_cancel, &tmp).error() != UV_EINVAL) SCRIPT_FAIL(out, 11);
  if (EncodeFrame(req, &tmp, 16).error() != UV_EINVAL) SCRIPT_FAIL(out, 12);
  if (EncodeFrame(req, &tmp, 29).error() != UV_EMSGSIZE) SCRIPT_FAIL(out, 13);
  if (EncodeFrame(req, nullptr, 1024).error() != UV_EINVAL) SCRIPT_FAIL(out, 14);
  if ((co_await ReadFrame(*wire.server, 16)).error() != UV_EINVAL) SCRIPT_FAIL(out, 15);

  // Malformed frames: bad magic, unknown type, nonzero flags, reserved zero checks.
  wire.server->Feed(RpcHeader("BAD!", 1, 0, 1, 1, 0));
  if ((co_await ReadFrame(*wire.server, 1024)).error() != UV_EPROTO) SCRIPT_FAIL(out, 16);
  wire.server->Feed(RpcHeader("UVR1", 9, 0, 1, 1, 0));
  if ((co_await ReadFrame(*wire.server, 1024)).error() != UV_EPROTO) SCRIPT_FAIL(out, 17);
  wire.server->Feed(RpcHeader("UVR1", 1, 1, 1, 1, 0));
  if ((co_await ReadFrame(*wire.server, 1024)).error() != UV_EPROTO) SCRIPT_FAIL(out, 18);
  wire.server->Feed(RpcHeader("UVR1", 1, 0, 1, 0, 0));
  if ((co_await ReadFrame(*wire.server, 1024)).error() != UV_EPROTO) SCRIPT_FAIL(out, 19);
  wire.server->Feed(RpcHeader("UVR1", 1, 0, 0, 1, 0));
  if ((co_await ReadFrame(*wire.server, 1024)).error() != UV_EPROTO) SCRIPT_FAIL(out, 20);
  wire.server->Feed(RpcHeader("UVR1", 2, 0, 1, 0, 3));
  if ((co_await ReadFrame(*wire.server, 1024)).error() != UV_EPROTO) SCRIPT_FAIL(out, 21);
  wire.server->Feed(RpcHeader("UVR1", 1, 0, 1, 5000, 0));
  if ((co_await ReadFrame(*wire.server, 1024)).error() != UV_EMSGSIZE) SCRIPT_FAIL(out, 22);
  wire.server->Feed(RpcHeader("UVR1", 4, 0, 1, 0, 1));
  if ((co_await ReadFrame(*wire.server, 1024)).error() != UV_EPROTO) SCRIPT_FAIL(out, 23);
  wire.server->Feed(RpcHeader("UVR1", 4, 0, 0, 0, 0));
  if ((co_await ReadFrame(*wire.server, 1024)).error() != UV_EPROTO) SCRIPT_FAIL(out, 24);

  out->step.store(100, std::memory_order_release);
  out->done.store(1, std::memory_order_release);
}

Task<void> TcpUnaryScript(ScriptOut* out, NotifyState* notes) {
  auto* loop = uvpp::Loop::Current();
  auto listener_res = uvpp::TcpListener::Listen(loop, uvpp::Endpoint::LoopbackIpv4(0));
  if (!listener_res) SCRIPT_FAIL(out, 1);
  auto listener = *listener_res;
  const auto target = listener->local_endpoint();
  std::shared_ptr<uvpp::Stream> server_stream;
  std::atomic<int> accepted{0};
  UVPP_GO(loop, AcceptOne(listener, &server_stream, &accepted));
  int e = 0;
  auto sock = uvpp::Tcp::Create(loop, &e);
  if (!sock) SCRIPT_FAIL(out, 2);
  auto connected = co_await uvpp::ConnectTo(sock.get(), target);
  if (!connected) SCRIPT_FAIL(out, 3);
  auto client_stream = uvpp::TcpStream::Create(sock);
  for (int i = 0; i < 2000 && accepted.load() == 0; ++i) co_await uvpp::SleepFor(1ms);
  if (accepted.load() == 0 || !server_stream) SCRIPT_FAIL(out, 4);

  auto server_res = Server::Create(server_stream);
  if (!server_res) SCRIPT_FAIL(out, 5);
  auto server = *server_res;
  if (server->On("", [](std::string_view, std::string_view, uvpp::CancelToken)
                     -> uvpp::Task<uvpp::Result<std::string>> {
        co_return uvpp::Error(UV_EINVAL);
      }).error() != UV_EINVAL) {
    SCRIPT_FAIL(out, 6);
  }
  if (!server->On("echo", [](std::string_view, std::string_view payload,
                             uvpp::CancelToken token) { return EchoSlow("echo", payload, token); })) {
    SCRIPT_FAIL(out, 7);
  }
  if (server->On("echo", [](std::string_view, std::string_view payload,
                            uvpp::CancelToken token) { return EchoSlow("echo", payload, token); })
          .error() != UV_EEXIST) {
    SCRIPT_FAIL(out, 8);
  }
  if (!server->OnNotify("note", [notes](std::string_view m, std::string_view p) {
        return NoteHandler(notes, m, p);
      })) {
    SCRIPT_FAIL(out, 9);
  }
  if (server->OnNotify("note", [notes](std::string_view m, std::string_view p) {
        return NoteHandler(notes, m, p);
      }).error() != UV_EEXIST) {
    SCRIPT_FAIL(out, 10);
  }
  std::atomic<int> server_done{0};
  std::atomic<int> server_status{-1};
  UVPP_GO(loop, RunServerStatus(server, &server_done, &server_status));

  auto client_res = Client::Create(client_stream);
  if (!client_res) SCRIPT_FAIL(out, 11);
  auto client = *client_res;

  auto echo = co_await client->Call("echo", "hello");
  if (!echo || *echo != "hello") SCRIPT_FAIL(out, 12);
  auto missing = co_await client->Call("missing", "x");
  if (missing || missing.error() != UV_ENOENT) SCRIPT_FAIL(out, 13);

  // Three concurrent calls answered by id (delays make them finish out of order).
  const char* payloads[3] = {"a", "b", "c"};
  std::string results[3];
  std::atomic<int> statuses[3];
  for (int i = 0; i < 3; ++i) statuses[i].store(-1);
  std::atomic<int> calls_done{0};
  for (int i = 0; i < 3; ++i) {
    CallOptions options;
    UVPP_GO(loop, CallOne(client, "echo", payloads[i], options, &results[i], &statuses[i],
                                &calls_done));
  }
  for (int i = 0; i < 2000 && calls_done.load() < 3; ++i) co_await uvpp::SleepFor(1ms);
  if (calls_done.load() != 3) SCRIPT_FAIL(out, 14);
  for (int i = 0; i < 3; ++i) {
    if (statuses[i].load() != 0 || results[i] != payloads[i]) SCRIPT_FAIL(out, 15 + i);
  }

  auto notified = co_await client->Notify("note", "n1");
  if (!notified) SCRIPT_FAIL(out, 18);
  for (int i = 0; i < 1000 && notes->count.load() == 0; ++i) co_await uvpp::SleepFor(1ms);
  if (notes->count.load() != 1 || std::string(notes->last.str()) != "n1") SCRIPT_FAIL(out, 19);
  if (client->stats().calls_completed != 4 || client->stats().notifications_sent != 1) {
    SCRIPT_FAIL(out, 20);
  }

  client->Close();
  auto closed = co_await client->WaitClosed();
  if (!closed) SCRIPT_FAIL(out, 21);
  for (int i = 0; i < 1000 && server_done.load() == 0; ++i) co_await uvpp::SleepFor(1ms);
  if (server_done.load() == 0) server->Close();
  for (int i = 0; i < 1000 && server_done.load() == 0; ++i) co_await uvpp::SleepFor(1ms);
  if (server_done.load() != 1) SCRIPT_FAIL(out, 22);
  if (server_status.load() != 0) SCRIPT_FAIL(out, 23);
  if (server->stats().responses_sent != 5 || server->stats().handler_errors != 1) {
    SCRIPT_FAIL(out, 24);
  }
  listener->Close();

  out->step.store(100, std::memory_order_release);
  out->done.store(1, std::memory_order_release);
}

Task<void> TcpCancelScript(ScriptOut* out, SlowState* slow) {
  auto* loop = uvpp::Loop::Current();
  auto listener_res = uvpp::TcpListener::Listen(loop, uvpp::Endpoint::LoopbackIpv4(0));
  if (!listener_res) SCRIPT_FAIL(out, 1);
  auto listener = *listener_res;
  std::shared_ptr<uvpp::Stream> server_stream;
  std::atomic<int> accepted{0};
  UVPP_GO(loop, AcceptOne(listener, &server_stream, &accepted));
  int e = 0;
  auto sock = uvpp::Tcp::Create(loop, &e);
  if (!sock) SCRIPT_FAIL(out, 2);
  auto connected = co_await uvpp::ConnectTo(sock.get(), listener->local_endpoint());
  if (!connected) SCRIPT_FAIL(out, 3);
  auto client_stream = uvpp::TcpStream::Create(sock);
  for (int i = 0; i < 2000 && accepted.load() == 0; ++i) co_await uvpp::SleepFor(1ms);
  if (accepted.load() == 0 || !server_stream) SCRIPT_FAIL(out, 4);

  auto server = Server::Create(server_stream);
  auto client = Client::Create(client_stream);
  if (!server || !client) SCRIPT_FAIL(out, 5);
  if (!(*server)->On("slow", [slow](std::string_view m, std::string_view p, uvpp::CancelToken t) {
        return SlowHandler(slow, m, p, t);
      })) {
    SCRIPT_FAIL(out, 6);
  }
  if (!(*server)->On("quick", [](std::string_view, std::string_view,
                                 uvpp::CancelToken) -> uvpp::Task<uvpp::Result<std::string>> {
        co_return std::string("ok");
      })) {
    SCRIPT_FAIL(out, 7);
  }
  std::atomic<int> server_done{0};
  std::atomic<int> server_status{-1};
  UVPP_GO(loop, RunServerStatus(*server, &server_done, &server_status));

  CallOptions timeout_opts;
  timeout_opts.timeout = 30ms;
  auto timed_out = co_await (*client)->Call("slow", "", timeout_opts);
  if (timed_out || timed_out.error() != UV_ETIMEDOUT) SCRIPT_FAIL(out, 8);
  for (int i = 0; i < 1000 && slow->cancelled.load() == 0; ++i) co_await uvpp::SleepFor(1ms);
  if (slow->cancelled.load() != 1) SCRIPT_FAIL(out, 9);
  if (slow->cancel_code.get() != UV_ECANCELED) SCRIPT_FAIL(out, 10);

  uvpp::CancelSource cancel(loop);
  CallOptions cancel_opts;
  cancel_opts.token = cancel.Token();
  std::string cancel_result;
  std::atomic<int> cancel_status{-1};
  std::atomic<int> cancel_done{0};
  UVPP_GO(loop, CallOne(*client, "slow", "", cancel_opts, &cancel_result, &cancel_status,
                              &cancel_done));
  for (int i = 0; i < 1000 && slow->started.load() < 2; ++i) co_await uvpp::SleepFor(1ms);
  if (slow->started.load() < 2) SCRIPT_FAIL(out, 11);
  cancel.Cancel();
  for (int i = 0; i < 1000 && cancel_done.load() == 0; ++i) co_await uvpp::SleepFor(1ms);
  if (cancel_done.load() != 1 || cancel_status.load() != UV_ECANCELED) SCRIPT_FAIL(out, 12);
  for (int i = 0; i < 1000 && slow->cancelled.load() < 2; ++i) co_await uvpp::SleepFor(1ms);
  if (slow->cancelled.load() != 2) SCRIPT_FAIL(out, 13);
  if ((*client)->stats().cancel_frames_sent != 2 || (*client)->stats().calls_cancelled != 2) {
    SCRIPT_FAIL(out, 14);
  }
  if ((*server)->stats().cancels_received != 2) SCRIPT_FAIL(out, 15);

  // Connection remains usable after both cancellation paths.
  auto quick = co_await (*client)->Call("quick", "");
  if (!quick || *quick != "ok") SCRIPT_FAIL(out, 16);

  (*client)->Close();
  auto closed = co_await (*client)->WaitClosed();
  if (!closed) SCRIPT_FAIL(out, 17);
  for (int i = 0; i < 1000 && server_done.load() == 0; ++i) co_await uvpp::SleepFor(1ms);
  if (server_done.load() == 0) (*server)->Close();
  for (int i = 0; i < 1000 && server_done.load() == 0; ++i) co_await uvpp::SleepFor(1ms);
  if (server_done.load() != 1) SCRIPT_FAIL(out, 18);
  listener->Close();

  out->step.store(100, std::memory_order_release);
  out->done.store(1, std::memory_order_release);
}

#if defined(UVPP_HAS_TRANSPORT_ADAPTERS) && UVPP_HAS_TRANSPORT_ADAPTERS
struct P2pPumpState {
  std::deque<std::vector<std::byte>> to_a;
  std::deque<std::vector<std::byte>> to_b;
  std::shared_ptr<uvpp::transport::StreamAdapter> a;
  std::shared_ptr<uvpp::transport::StreamAdapter> b;
  std::atomic<bool> stop{false};
};

Task<void> P2pPump(P2pPumpState* state, std::atomic<int>* done) {
  while (!state->stop.load(std::memory_order_acquire)) {
    for (int round = 0; round < 8; ++round) {
      bool moved = false;
      while (!state->to_b.empty()) {
        auto datagram = std::move(state->to_b.front());
        state->to_b.pop_front();
        (void)state->b->OnDatagram(datagram);
        moved = true;
      }
      while (!state->to_a.empty()) {
        auto datagram = std::move(state->to_a.front());
        state->to_a.pop_front();
        (void)state->a->OnDatagram(datagram);
        moved = true;
      }
      if (!moved) break;
    }
    co_await uvpp::SleepFor(1ms);
  }
  done->store(1, std::memory_order_release);
}

Task<void> P2pRpcScript(ScriptOut* out, SlowState* slow) {
  auto* loop = uvpp::Loop::Current();
  uvpp::p2p::MuxOptions oa;
  oa.role = uvpp::p2p::Role::kClient;
  uvpp::p2p::MuxOptions ob;
  ob.role = uvpp::p2p::Role::kServer;
  auto mux_a = std::make_shared<uvpp::p2p::Mux>(oa);
  auto mux_b = std::make_shared<uvpp::p2p::Mux>(ob);
  auto opened = mux_a->Open();
  if (!opened) SCRIPT_FAIL(out, 1);
  while (mux_a->HasOutbound()) {
    auto datagram = mux_a->NextOutbound();
    if (!mux_b->OnDatagram(datagram)) SCRIPT_FAIL(out, 2);
  }
  auto accepted = mux_b->Accept();
  if (!accepted) SCRIPT_FAIL(out, 3);

  P2pPumpState state;
  auto send_a = [&state](std::span<const std::byte> datagram) -> uvpp::Result<void> {
    state.to_b.emplace_back(datagram.begin(), datagram.end());
    return uvpp::Result<void>{};
  };
  auto send_b = [&state](std::span<const std::byte> datagram) -> uvpp::Result<void> {
    state.to_a.emplace_back(datagram.begin(), datagram.end());
    return uvpp::Result<void>{};
  };
  auto a = uvpp::transport::StreamAdapter::Create(mux_a, *opened, loop, send_a);
  auto b = uvpp::transport::StreamAdapter::Create(mux_b, *accepted, loop, send_b);
  if (!a || !b) SCRIPT_FAIL(out, 4);
  state.a = *a;
  state.b = *b;
  std::atomic<int> pump_done{0};
  UVPP_GO(loop, P2pPump(&state, &pump_done));

  auto server = Server::Create(state.b);
  auto client = Client::Create(state.a);
  if (!server || !client) SCRIPT_FAIL(out, 5);
  if (!(*server)->On("echo", [](std::string_view m, std::string_view p, uvpp::CancelToken t) {
        return EchoSlow(m, p, t);
      })) {
    SCRIPT_FAIL(out, 6);
  }
  if (!(*server)->On("slow", [slow](std::string_view m, std::string_view p, uvpp::CancelToken t) {
        return SlowHandler(slow, m, p, t);
      })) {
    SCRIPT_FAIL(out, 7);
  }
  std::atomic<int> server_done{0};
  std::atomic<int> server_status{-1};
  UVPP_GO(loop, RunServerStatus(*server, &server_done, &server_status));

  auto echo = co_await (*client)->Call("echo", "p2p");
  if (!echo || *echo != "p2p") SCRIPT_FAIL(out, 8);
  CallOptions timeout_opts;
  timeout_opts.timeout = 30ms;
  auto timed_out = co_await (*client)->Call("slow", "", timeout_opts);
  if (timed_out || timed_out.error() != UV_ETIMEDOUT) SCRIPT_FAIL(out, 9);
  for (int i = 0; i < 1000 && slow->cancelled.load() == 0; ++i) co_await uvpp::SleepFor(1ms);
  if (slow->cancelled.load() != 1) SCRIPT_FAIL(out, 10);
  if ((*server)->stats().cancels_received != 1) SCRIPT_FAIL(out, 11);
  if ((*client)->stats().calls_completed != 1 || (*client)->stats().calls_cancelled != 1) {
    SCRIPT_FAIL(out, 12);
  }

  (*client)->Close();
  auto closed = co_await (*client)->WaitClosed();
  if (!closed) SCRIPT_FAIL(out, 13);
  for (int i = 0; i < 1000 && server_done.load() == 0; ++i) co_await uvpp::SleepFor(1ms);
  if (server_done.load() == 0) (*server)->Close();
  for (int i = 0; i < 1000 && server_done.load() == 0; ++i) co_await uvpp::SleepFor(1ms);
  if (server_done.load() != 1) SCRIPT_FAIL(out, 14);

  state.stop.store(true, std::memory_order_release);
  for (int i = 0; i < 1000 && pump_done.load() == 0; ++i) co_await uvpp::SleepFor(1ms);
  if (pump_done.load() != 1) SCRIPT_FAIL(out, 15);

  out->step.store(100, std::memory_order_release);
  out->done.store(1, std::memory_order_release);
}
#endif  // UVPP_HAS_TRANSPORT_ADAPTERS

}  // namespace

UVPP_TEST(plugins, rpc_frame_codec_roundtrip_and_malformed_rejection) {
  uvpp::LoopThread thread("uvpp.plugins.rpc.frame");
  CHECK_EQ(thread.Start(), 0);
  ScriptOut out;
  UVPP_GO(thread.loop(), RpcFrameScript(&out));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.step.load(), 100);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(plugins, rpc_tcp_unary_notify_concurrent_and_unknown_method) {
  uvpp::LoopThread thread("uvpp.plugins.rpc.tcp");
  CHECK_EQ(thread.Start(), 0);
  NotifyState notes;
  ScriptOut out;
  UVPP_GO(thread.loop(), TcpUnaryScript(&out, &notes));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return out.done.load() == 1; }, 8s));
  CHECK_EQ(out.step.load(), 100);
  CHECK_EQ(std::string(notes.last.str()), std::string("n1"));
  thread.Stop();
  thread.Join();
}

UVPP_TEST(plugins, rpc_tcp_timeout_and_cancel_propagate_to_slow_handler) {
  uvpp::LoopThread thread("uvpp.plugins.rpc.cancel");
  CHECK_EQ(thread.Start(), 0);
  SlowState slow;
  ScriptOut out;
  UVPP_GO(thread.loop(), TcpCancelScript(&out, &slow));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return out.done.load() == 1; }, 8s));
  CHECK_EQ(out.step.load(), 100);
  CHECK_EQ(slow.started.load(), 2);
  CHECK_EQ(slow.cancelled.load(), 2);
  thread.Stop();
  thread.Join();
}

#if defined(UVPP_HAS_TRANSPORT_ADAPTERS) && UVPP_HAS_TRANSPORT_ADAPTERS
UVPP_TEST(plugins, rpc_p2p_mux_stream_echo_and_cancel_propagation) {
  uvpp::LoopThread thread("uvpp.plugins.rpc.p2p");
  CHECK_EQ(thread.Start(), 0);
  SlowState slow;
  ScriptOut out;
  UVPP_GO(thread.loop(), P2pRpcScript(&out, &slow));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return out.done.load() == 1; }, 8s));
  CHECK_EQ(out.step.load(), 100);
  CHECK_EQ(slow.cancelled.load(), 1);
  thread.Stop();
  thread.Join();
}
#endif  // UVPP_HAS_TRANSPORT_ADAPTERS

#endif  // UVPP_HAS_RPC

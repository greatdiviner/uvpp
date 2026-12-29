// ngtcp2 backend: a full QUIC handshake, bidirectional stream data and a
// migration probe with **no socket anywhere** - two backends feed each other
// through the same callbacks the shared UdpMainSocket uses.
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"
#include "test_tls_certificate.h"

#if defined(UVPP_HAS_NGTCP2) && UVPP_HAS_NGTCP2 && defined(UVPP_HAS_TLS) && UVPP_HAS_TLS

#include <uvpp/p2p/ngtcp2_backend.h>

#include <unistd.h>

#include <cstdio>
#include <fstream>
#include <string>

using namespace uvpp;
using namespace uvpp::p2p;

namespace {

/// A throwaway PEM pair on disk: ngtcp2 takes certificate *paths*, not PEM
/// buffers, and the embedded test certificate keeps the suite hermetic otherwise.
class PemPair {
 public:
  PemPair() {
    char base[96];
    std::snprintf(base, sizeof(base), "/tmp/uvpp-ngtcp2-%d", static_cast<int>(::getpid()));
    cert_ = std::string(base) + "-cert.pem";
    key_ = std::string(base) + "-key.pem";
    std::ofstream(cert_) << uvpp_test::kTestCertificatePem;
    std::ofstream(key_) << uvpp_test::kTestPrivateKeyPem;
  }
  ~PemPair() {
    std::remove(cert_.c_str());
    std::remove(key_.c_str());
  }
  const std::string& cert() const { return cert_; }
  const std::string& key() const { return key_; }

 private:
  std::string cert_;
  std::string key_;
};

struct Pair {
  std::shared_ptr<P2pNgtcp2Backend> client;
  std::shared_ptr<P2pNgtcp2Backend> server;
  Endpoint client_ep;
  Endpoint server_ep;
  std::size_t largest_outer = 0;   ///< max inner datagram seen on the wire
  std::uint64_t datagrams = 0;
  int send_errors = 0;
};

/// Wires two backends the way the shared socket does: whatever one emits is fed
/// to the other with the sender's endpoint as `from`, and nothing else exists.
bool OpenPair(Pair* pair, const PemPair& pem, std::uint16_t client_port,
              std::uint16_t server_port, std::size_t cap = 0) {
  pair->client_ep = Endpoint::LoopbackIpv4(client_port);
  pair->server_ep = Endpoint::LoopbackIpv4(server_port);

  P2pNgtcp2Options copt;
  copt.alpn = "uvpp";
  copt.local = pair->client_ep;
  auto client = P2pNgtcp2Backend::Create(nullptr, copt);
  if (!client) return false;

  P2pNgtcp2Options sopt;
  sopt.alpn = "uvpp";
  sopt.cert_file = pem.cert();
  sopt.key_file = pem.key();
  sopt.local = pair->server_ep;
  auto server = P2pNgtcp2Backend::Create(nullptr, sopt);
  if (!server) return false;

  pair->client = *client;
  pair->server = *server;

  Pair* p = pair;
  P2pQuicBackendContext cc;
  cc.peer = p->server_ep;
  cc.alpn = "uvpp";
  cc.max_datagram_bytes = cap == 0 ? kP2pQuicMaxDatagramBytes : cap;
  cc.send = [p](const Endpoint&, std::span<const std::uint8_t> datagram) {
    ++p->datagrams;
    if (datagram.size() > p->largest_outer) p->largest_outer = datagram.size();
    const int rc = p->server->FeedDatagram(p->client_ep, datagram);
    if (rc != 0) ++p->send_errors;
    return 0;
  };
  if (!pair->client->Attach(std::move(cc))) return false;

  P2pQuicBackendContext sc;
  sc.peer = p->client_ep;
  sc.alpn = "uvpp";
  sc.max_datagram_bytes = cap == 0 ? kP2pQuicMaxDatagramBytes : cap;
  sc.send = [p](const Endpoint&, std::span<const std::uint8_t> datagram) {
    ++p->datagrams;
    if (datagram.size() > p->largest_outer) p->largest_outer = datagram.size();
    const int rc = p->client->FeedDatagram(p->server_ep, datagram);
    if (rc != 0) ++p->send_errors;
    return 0;
  };
  if (!pair->server->Attach(std::move(sc))) return false;
  return true;
}

/// Runs a Task to completion.  Everything in this file either completes inline
/// or parks on data that is already queued, so a plain resume loop is enough -
/// with a cap, so a genuine park fails the test instead of hanging the suite.
template <class T>
bool Drive(Task<T> task, T* out, int max_resumes = 256) {
  using promise_type = typename Task<T>::promise_type;
  auto handle = task.release();
  if (!handle) return false;
  int resumes = 0;
  while (!handle.promise().done && resumes++ < max_resumes) handle.resume();
  const bool finished = handle.promise().done;
  if (finished && !std::is_void_v<T> && handle.promise().result) {
    *out = std::move(*handle.promise().result);
  }
  detail::FrameOpsFor<promise_type>::Release(handle);
  return finished;
}

/// Settles both sides: ngtcp2 queues ACKs and timers, and each side only
/// drains them when pumped.
void Settle(Pair* pair, int rounds = 8) {
  for (int i = 0; i < rounds; ++i) {
    pair->client->Pump();
    pair->server->Pump();
  }
}

struct ReadOutcome {
  std::string data;
  int error = 0;
};

Task<ReadOutcome> ReadAll(std::shared_ptr<Stream> stream) {
  ReadOutcome out;
  auto chunk = co_await ReadFrom(stream.get());
  if (chunk) {
    out.data = std::move(*chunk);
  } else {
    out.error = chunk.error();
  }
  co_return out;
}

}  // namespace

UVPP_TEST(ngtcp2_backend, handshake_and_bidirectional_stream_over_no_socket) {
  PemPair pem;
  Pair pair;
  CHECK(OpenPair(&pair, pem, 41001, 41002));

  auto connected = pair.client->Connect(pair.server_ep);
  {
    Result<void> connected_result;
    CHECK(Drive(std::move(connected), &connected_result));
    CHECK(connected_result.has_value());
  }
  Settle(&pair, 16);

  CHECK(pair.client->ready());
  CHECK(pair.server->ready());
  CHECK_EQ(pair.client->negotiated_alpn(), std::string("uvpp"));
  CHECK(pair.client->stats().tls13_verified);
  CHECK(pair.server->stats().tls13_verified);
  CHECK_EQ(pair.send_errors, 0);

  // The whole point of the cap: nothing ngtcp2 emits may exceed what the
  // adapter announced, or the 2-byte prefix pushes it past the path.
  CHECK_GE(kP2pQuicMaxDatagramBytes, pair.largest_outer);
  CHECK_GE(pair.datagrams, static_cast<std::uint64_t>(1));

  // Client -> server on stream 0.
  CHECK_EQ(pair.client->QueueStreamData(0, "ping", false), 0);
  Settle(&pair, 4);
  CHECK(pair.server->stream() != nullptr);
  auto server_stream = std::dynamic_pointer_cast<P2pNgtcp2Stream>(pair.server->stream());
  CHECK(server_stream != nullptr);
  if (server_stream) CHECK_EQ(server_stream->ReadableSize(), static_cast<std::size_t>(4));

  ReadOutcome inbound;
  {
    auto read = ReadAll(pair.server->stream());
    CHECK(Drive(std::move(read), &inbound));
  }
 CHECK_EQ(inbound.error, 0);
  CHECK_EQ(inbound.data, std::string("ping"));

  // Server -> client on the same stream id, which is what a proxy or a duplex
  // protocol does.
  CHECK_EQ(pair.server->QueueStreamData(0, "pong!", false), 0);
  Settle(&pair, 4);
  CHECK(pair.client->stream() != nullptr);
  ReadOutcome reply;
  {
    auto read = ReadAll(pair.client->stream());
    CHECK(Drive(std::move(read), &reply));
  }
  CHECK_EQ(reply.error, 0);
  CHECK_EQ(reply.data, std::string("pong!"));

  pair.client->Close();
  pair.server->Close();
}

UVPP_TEST(ngtcp2_backend, bulk_transfer_past_the_initial_flow_control_window) {
  PemPair pem;
  Pair pair;
  CHECK(OpenPair(&pair, pem, 41031, 41032));

  auto connected = pair.client->Connect(pair.server_ep);
  Result<void> connected_result;
  CHECK(Drive(std::move(connected), &connected_result));
  CHECK(connected_result.has_value());
  Settle(&pair, 16);
  CHECK(pair.client->ready());

  // 1 MiB is four times the 256 KiB per-stream window the transport parameters
  // announce, and equal to the connection window.  Without handing credit back
  // as each chunk is delivered the peer stops after the first window and the
  // rest of a bulk transfer never arrives.
  constexpr std::size_t kChunk = 16 * 1024;
  constexpr std::size_t kTotal = 1024 * 1024;
  const std::string chunk(kChunk, 'a');
  std::size_t queued = 0;
  std::string got;
  int idle = 0;
  while (got.size() < kTotal && idle < 4000) {
    if (queued < kTotal && pair.client->QueueStreamData(0, chunk, false) == 0) queued += kChunk;
    pair.client->Pump();
    pair.server->Pump();
    auto server_stream = std::dynamic_pointer_cast<P2pNgtcp2Stream>(pair.server->stream());
    if (server_stream != nullptr && server_stream->ReadableSize() != 0) {
      ReadOutcome out;
      auto read = ReadAll(pair.server->stream());
      CHECK(Drive(std::move(read), &out));
      CHECK_EQ(out.error, 0);
      got += out.data;
      idle = 0;
    } else {
      ++idle;
    }
  }
  CHECK_EQ(queued, kTotal);
  CHECK_EQ(got.size(), kTotal);

  pair.client->Close();
  pair.server->Close();
}

UVPP_TEST(ngtcp2_backend, cap_below_the_rfc_floor_fails_closed) {
  PemPair pem;
  Pair pair;
  // 1198 was the old shim arithmetic; a stack that MUST pad an Initial to 1200
  // cannot honour it, so Attach refuses instead of pretending.
  const bool opened = OpenPair(&pair, pem, 41011, 41012, kP2pQuicMaxDatagramBytes - 2);
  CHECK(!opened);
}

UVPP_TEST(ngtcp2_backend, migration_probe_leaves_the_connection_usable) {
  PemPair pem;
  Pair pair;
  CHECK(OpenPair(&pair, pem, 41021, 41022));

  auto connected = pair.client->Connect(pair.server_ep);
  Result<void> connected_result;
  CHECK(Drive(std::move(connected), &connected_result));
  CHECK(connected_result.has_value());
  Settle(&pair, 16);
  CHECK(pair.client->ready());

  const Endpoint moved = Endpoint::LoopbackIpv4(41023);
  auto migrating = pair.client->Migrate(moved);
  Result<void> migrated;
  CHECK(Drive(std::move(migrating), &migrated));

  CHECK(migrated.has_value());
  CHECK_EQ(pair.client->stats().path_challenges_sent, static_cast<std::uint64_t>(1));
  CHECK(pair.client->peer_endpoint() == moved);

  pair.client->Rollback();
  Settle(&pair, 4);
  CHECK(pair.client->peer_endpoint() == pair.server_ep);

  pair.client->Close();
  pair.server->Close();
}

#endif  // UVPP_HAS_NGTCP2 && UVPP_HAS_TLS

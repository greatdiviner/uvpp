// Dial the same business message through transport::Router (TCP fallback to KCP).
//
// SPDX-License-Identifier: MIT

#include <cstdio>
#include <memory>
#include <string>

#include <uvpp/uvpp.h>

namespace {

using namespace std::chrono_literals;

uvpp::Task<void> EchoLine(std::shared_ptr<uvpp::Stream> stream) {
  for (;;) {
    auto line = co_await stream->ReadUntil("\n", 4096);
    if (!line) co_return;
    auto written = co_await stream->Write(*line);
    if (!written) co_return;
  }
}

uvpp::Task<void> Run(uvpp::Loop* loop) {
  std::shared_ptr<uvpp::tcp::Server> tcp_server;
  auto listened = uvpp::tcp::Server::Listen(loop, uvpp::Endpoint::LoopbackIpv4(0), EchoLine);
  if (!listened) {
    std::printf("tcp listen failed: %s\n", uvpp::StrError(listened.error()).c_str());
    loop->Stop();
    co_return;
  }
  tcp_server = *listened;
  const unsigned short port = tcp_server->local_endpoint().port();
  UVPP_GO(loop, tcp_server->Serve());

  uvpp::transport::Options options;
  options.connect_timeout = 2s;
  options.fallback = true;
  auto router_result = uvpp::transport::Router::Create(loop, options);
  if (!router_result) {
    std::printf("router create failed: %s\n", uvpp::StrError(router_result.error()).c_str());
    loop->Stop();
    co_return;
  }
  auto router = *router_result;
  const uvpp::Endpoint target = uvpp::Endpoint::LoopbackIpv4(port);
  auto dialed = co_await router->Dial(
      {uvpp::transport::Route{uvpp::transport::Kind::kTcp, target}}, uvpp::CancelToken{});
  if (!dialed) {
    std::printf("dial failed: %s\n", uvpp::StrError(dialed.error()).c_str());
    loop->Stop();
    co_return;
  }
  auto written = co_await dialed->stream->Write("router fallback\n");
  auto line = co_await dialed->stream->ReadUntil("\n", 4096);
  if (written && line) {
    std::printf("route=%s reply=%s", dialed->trail.c_str(), line->c_str());
  }
  dialed->stream->Close();
  tcp_server->Close();
  loop->Stop();
}

}  // namespace

int main() {
  uvpp::LoopThread thread("uvpp.example.router_fallback");
  if (thread.Start() != 0) return 1;
  UVPP_GO(thread.loop(), Run(thread.loop()));
  thread.Join();
  return 0;
}

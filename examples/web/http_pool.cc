// uvpp::http::Pool + net::PathMtu 演示（v3.59）。
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <iostream>
#include <string>
#include <thread>

#include <uvpp/uvpp.h>

using namespace std::chrono_literals;

struct Outcome {
  std::atomic<int> done{0};
  int status = 0;
  bool reused = false;
  int warmed = -1;
};

uvpp::Task<void> WarmAndGet(uvpp::http::Pool* pool, const std::string& url, Outcome* out) {
  auto warmed = co_await pool->Prewarm(url, 1);
  out->warmed = warmed ? static_cast<int>(*warmed) : warmed.error();
  auto response = co_await pool->Get(url);
  if (response) {
    out->status = response->head.status;
    out->reused = response->reused;
  }
  out->done.store(1);
}

uvpp::Task<void> ServeServer(std::shared_ptr<uvpp::http::Server> server) {
  co_await server->Serve();
}

int main() {
  uvpp::LoopThread thread("uvpp.example.http_pool");
  if (thread.Start() != 0) return 1;
  std::shared_ptr<uvpp::http::Server> server;
  unsigned short port = 0;
  thread.RunInLoopSync([&]() {
    auto listened = uvpp::http::Server::Listen(thread.loop(), uvpp::Endpoint::LoopbackIpv4(0),
                                               uvpp::http::ServerOptions{});
    if (!listened) return;
    server = *listened;
    port = server->local_endpoint().port();
    server->OnGet("/ping", [](uvpp::http::RequestContext& ctx) -> uvpp::Task<void> {
      co_await ctx.Respond(200, "pong");
    });
    UVPP_GO(thread.loop(), ServeServer(server));
  });
  if (!server) {
    thread.Stop();
    thread.Join();
    return 1;
  }
  uvpp::http::PoolOptions options;
  options.max_per_origin = 2;
  options.max_total = 4;
  std::shared_ptr<uvpp::http::Pool> pool;
  thread.RunInLoopSync([&]() {
    auto created = uvpp::http::Pool::Create(thread.loop(), options);
    if (created) pool = *created;
  });
  if (!pool) {
    thread.RunInLoopSync([&]() { server->Close(); });
    thread.Stop();
    thread.Join();
    return 1;
  }
  const std::string url = "http://127.0.0.1:" + std::to_string(port) + "/ping";
  Outcome out;
  UVPP_GO(thread.loop(), WarmAndGet(pool.get(), url, &out));
  for (int i = 0; i < 500 && out.done.load() == 0; ++i) {
    std::this_thread::sleep_for(10ms);
  }
  const auto stats = pool->stats();
  std::cout << "pool status=" << out.status << " reused=" << (out.reused ? 1 : 0)
            << " prewarm=" << stats.prewarm_dials
            << " new_connections=" << stats.new_connections << "\n";

  uvpp::net::PathMtuOptions mtu_options;
  mtu_options.initial_mtu = 1500;
  mtu_options.step = 20;
  auto mtu_created = uvpp::net::PathMtu::Create(mtu_options);
  bool mtu_ok = false;
  if (mtu_created) {
    auto& mtu = *mtu_created;
    mtu.OnProbeResult(1500, false);
    mtu.OnProbeResult(1480, false);
    mtu.OnProbeResult(1460, false);
    mtu.OnProbeResult(1440, false);
    mtu.OnProbeResult(1420, true);
    mtu_ok = mtu.current_mtu() == 1420 && mtu.converged();
    std::cout << "path_mtu current=" << mtu.current_mtu()
              << " fallback_steps=" << mtu.stats().fallback_steps << "\n";
  }
  thread.RunInLoopSync([&]() {
    pool->CloseIdle();
    server->Close();
  });
  thread.Stop();
  thread.Join();
  return (out.status == 200 && out.reused && out.warmed == 1 && mtu_ok) ? 0 : 1;
}

# uvpp 目录映射表（v6.0.0）

> 本表由目录重构生成：旧 `include/uvpp/<name>.h` 直接迁移到模块目录，**不保留旧路径兼容**。
> 下游升级时按表把 `#include <旧路径>` 替换为 `#include <新路径>`；`uvpp/uvpp.h` 与 `uvpp/version.h` 路径不变。

## 公共头旧路径 -> 新路径

| 旧 include | 新 include |
| --- | --- |
| `<uvpp/async.h>` | `<uvpp/core/async.h>` |
| `<uvpp/bandwidth_estimator.h>` | `<uvpp/resilience/bandwidth_estimator.h>` |
| `<uvpp/block.h>` | `<uvpp/pcdn/block.h>` |
| `<uvpp/buffer.h>` | `<uvpp/core/buffer.h>` |
| `<uvpp/cache.h>` | `<uvpp/core/cache.h>` |
| `<uvpp/cancel.h>` | `<uvpp/core/cancel.h>` |
| `<uvpp/circuit_breaker.h>` | `<uvpp/resilience/circuit_breaker.h>` |
| `<uvpp/clock.h>` | `<uvpp/core/clock.h>` |
| `<uvpp/codec.h>` | `<uvpp/core/codec.h>` |
| `<uvpp/combinators.h>` | `<uvpp/core/combinators.h>` |
| `<uvpp/compress.h>` | `<uvpp/web/compress.h>` |
| `<uvpp/config.h>` | `<uvpp/core/config.h>` |
| `<uvpp/connection_state.h>` | `<uvpp/transport/connection_state.h>` |
| `<uvpp/context.h>` | `<uvpp/core/context.h>` |
| `<uvpp/coro_io.h>` | `<uvpp/core/coro_io.h>` |
| `<uvpp/datagram.h>` | `<uvpp/transport/datagram.h>` |
| `<uvpp/deploy_task.h>` | `<uvpp/pcdn/deploy_task.h>` |
| `<uvpp/detail/accept_slot.h>` | `<uvpp/transport/detail/accept_slot.h>` |
| `<uvpp/detail/endian.h>` | `<uvpp/core/detail/endian.h>` |
| `<uvpp/detail/handle_core.h>` | `<uvpp/core/detail/handle_core.h>` |
| `<uvpp/detail/loop_child.h>` | `<uvpp/core/detail/loop_child.h>` |
| `<uvpp/detail/resolve_backend.h>` | `<uvpp/platform/detail/resolve_backend.h>` |
| `<uvpp/detail/resolve_job.h>` | `<uvpp/platform/detail/resolve_job.h>` |
| `<uvpp/detail/signal_slot.h>` | `<uvpp/core/detail/signal_slot.h>` |
| `<uvpp/detail/stream_state.h>` | `<uvpp/core/detail/stream_state.h>` |
| `<uvpp/dialer.h>` | `<uvpp/transport/dialer.h>` |
| `<uvpp/discovery.h>` | `<uvpp/signaling/discovery.h>` |
| `<uvpp/dns.h>` | `<uvpp/platform/dns.h>` |
| `<uvpp/dtls.h>` | `<uvpp/transport/dtls.h>` |
| `<uvpp/endpoint.h>` | `<uvpp/core/endpoint.h>` |
| `<uvpp/error.h>` | `<uvpp/core/error.h>` |
| `<uvpp/export.h>` | `<uvpp/core/export.h>` |
| `<uvpp/fec.h>` | `<uvpp/resilience/fec.h>` |
| `<uvpp/filter.h>` | `<uvpp/web/filter.h>` |
| `<uvpp/fs.h>` | `<uvpp/platform/fs.h>` |
| `<uvpp/go.h>` | `<uvpp/core/go.h>` |
| `<uvpp/handle.h>` | `<uvpp/core/handle.h>` |
| `<uvpp/hash.h>` | `<uvpp/core/hash.h>` |
| `<uvpp/heat.h>` | `<uvpp/pcdn/heat.h>` |
| `<uvpp/http.h>` | `<uvpp/web/http.h>` |
| `<uvpp/http_client.h>` | `<uvpp/web/http_client.h>` |
| `<uvpp/http_content.h>` | `<uvpp/web/http_content.h>` |
| `<uvpp/http_pool.h>` | `<uvpp/web/http_pool.h>` |
| `<uvpp/http_server.h>` | `<uvpp/web/http_server.h>` |
| `<uvpp/http_service.h>` | `<uvpp/web/http_service.h>` |
| `<uvpp/ice.h>` | `<uvpp/p2p/ice.h>` |
| `<uvpp/interface.h>` | `<uvpp/platform/interface.h>` |
| `<uvpp/kcp.h>` | `<uvpp/transport/kcp.h>` |
| `<uvpp/kcp_auth.h>` | `<uvpp/transport/kcp_auth.h>` |
| `<uvpp/kcp_migration.h>` | `<uvpp/transport/kcp_migration.h>` |
| `<uvpp/kcp_stream.h>` | `<uvpp/transport/kcp_stream.h>` |
| `<uvpp/kcp_session.h>` | `<uvpp/transport/kcp_session.h>` |
| `<uvpp/log.h>` | `<uvpp/observability/log.h>` |
| `<uvpp/log_mmap.h>` | `<uvpp/observability/log_mmap.h>` |
| `<uvpp/loop.h>` | `<uvpp/core/loop.h>` |
| `<uvpp/loop_pool.h>` | `<uvpp/core/loop_pool.h>` |
| `<uvpp/loop_thread.h>` | `<uvpp/core/loop_thread.h>` |
| `<uvpp/metric_sink.h>` | `<uvpp/observability/metric_sink.h>` |
| `<uvpp/metrics.h>` | `<uvpp/observability/metrics.h>` |
| `<uvpp/mock_stream.h>` | `<uvpp/core/mock_stream.h>` |
| `<uvpp/nat.h>` | `<uvpp/p2p/nat.h>` |
| `<uvpp/os.h>` | `<uvpp/platform/os.h>` |
| `<uvpp/p2p.h>` | `<uvpp/p2p/p2p.h>` |
| `<uvpp/p2p_crypto.h>` | `<uvpp/p2p/p2p_crypto.h>` |
| `<uvpp/p2p_kcp.h>` | `<uvpp/p2p/p2p_kcp.h>` |
| `<uvpp/p2p_metrics.h>` | `<uvpp/p2p/p2p_metrics.h>` |
| `<uvpp/p2p_mux.h>` | `<uvpp/p2p/p2p_mux.h>` |
| `<uvpp/p2p_negotiate.h>` | `<uvpp/p2p/p2p_negotiate.h>` |
| `<uvpp/p2p_path.h>` | `<uvpp/p2p/p2p_path.h>` |
| `<uvpp/p2p_scenario_metrics.h>` | `<uvpp/p2p/p2p_scenario_metrics.h>` |
| `<uvpp/p2p_signaling_wire.h>` | `<uvpp/p2p/p2p_signaling_wire.h>` |
| `<uvpp/p2p_socket_group.h>` | `<uvpp/p2p/p2p_socket_group.h>` |
| `<uvpp/p2p_transport.h>` | `<uvpp/p2p/p2p_transport.h>` |
| `<uvpp/p2p_udp.h>` | `<uvpp/p2p/p2p_udp.h>` |
| `<uvpp/p2p_wire.h>` | `<uvpp/p2p/p2p_wire.h>` |
| `<uvpp/path_mtu.h>` | `<uvpp/transport/path_mtu.h>` |
| `<uvpp/pcdn_scheduler.h>` | `<uvpp/pcdn/pcdn_scheduler.h>` |
| `<uvpp/pcdn_server.h>` | `<uvpp/pcdn/pcdn_server.h>` |
| `<uvpp/phases.h>` | `<uvpp/core/phases.h>` |
| `<uvpp/piece.h>` | `<uvpp/pcdn/piece.h>` |
| `<uvpp/pipe.h>` | `<uvpp/transport/pipe.h>` |
| `<uvpp/poll.h>` | `<uvpp/core/poll.h>` |
| `<uvpp/probe.h>` | `<uvpp/resilience/probe.h>` |
| `<uvpp/process.h>` | `<uvpp/platform/process.h>` |
| `<uvpp/quality.h>` | `<uvpp/resilience/quality.h>` |
| `<uvpp/quic.h>` | `<uvpp/transport/quic.h>` |
| `<uvpp/random.h>` | `<uvpp/platform/random.h>` |
| `<uvpp/rate_limit.h>` | `<uvpp/resilience/rate_limit.h>` |
| `<uvpp/resolve.h>` | `<uvpp/platform/resolve.h>` |
| `<uvpp/resource.h>` | `<uvpp/pcdn/resource.h>` |
| `<uvpp/result.h>` | `<uvpp/core/result.h>` |
| `<uvpp/rpc.h>` | `<uvpp/rpc/rpc.h>` |
| `<uvpp/select.h>` | `<uvpp/core/select.h>` |
| `<uvpp/service.h>` | `<uvpp/transport/service.h>` |
| `<uvpp/signal.h>` | `<uvpp/core/signal.h>` |
| `<uvpp/signal_channel.h>` | `<uvpp/signaling/signal_channel.h>` |
| `<uvpp/signaling.h>` | `<uvpp/signaling/signaling.h>` |
| `<uvpp/signaling_catalog.h>` | `<uvpp/signaling/signaling_catalog.h>` |
| `<uvpp/signaling_negotiate.h>` | `<uvpp/signaling/signaling_negotiate.h>` |
| `<uvpp/signaling_ops.h>` | `<uvpp/signaling/signaling_ops.h>` |
| `<uvpp/signaling_policy.h>` | `<uvpp/signaling/signaling_policy.h>` |
| `<uvpp/signaling_query.h>` | `<uvpp/signaling/signaling_query.h>` |
| `<uvpp/signaling_router.h>` | `<uvpp/signaling/signaling_router.h>` |
| `<uvpp/signaling_transport.h>` | `<uvpp/signaling/signaling_transport.h>` |
| `<uvpp/socket_options.h>` | `<uvpp/platform/socket_options.h>` |
| `<uvpp/stall.h>` | `<uvpp/core/stall.h>` |
| `<uvpp/stream.h>` | `<uvpp/core/stream.h>` |
| `<uvpp/stream_client.h>` | `<uvpp/transport/stream_client.h>` |
| `<uvpp/stream_server.h>` | `<uvpp/transport/stream_server.h>` |
| `<uvpp/stun.h>` | `<uvpp/p2p/stun.h>` |
| `<uvpp/tap.h>` | `<uvpp/resilience/tap.h>` |
| `<uvpp/task.h>` | `<uvpp/core/task.h>` |
| `<uvpp/tcp.h>` | `<uvpp/transport/tcp.h>` |
| `<uvpp/throttle.h>` | `<uvpp/resilience/throttle.h>` |
| `<uvpp/timer.h>` | `<uvpp/core/timer.h>` |
| `<uvpp/tls.h>` | `<uvpp/transport/tls.h>` |
| `<uvpp/tlv.h>` | `<uvpp/core/tlv.h>` |
| `<uvpp/trace.h>` | `<uvpp/observability/trace.h>` |
| `<uvpp/transfer.h>` | `<uvpp/pcdn/transfer.h>` |
| `<uvpp/transfer/piece_source.h>` | `<uvpp/pcdn/transfer/piece_source.h>` |
| `<uvpp/transfer/range.h>` | `<uvpp/pcdn/transfer/range.h>` |
| `<uvpp/transport.h>` | `<uvpp/transport.h>` |
| `<uvpp/transport_router.h>` | `<uvpp/transport/transport_router.h>` |
| `<uvpp/transports.h>` | `<uvpp/transport/transports.h>` |
| `<uvpp/turn.h>` | `<uvpp/p2p/turn.h>` |
| `<uvpp/udp.h>` | `<uvpp/transport/udp.h>` |
| `<uvpp/url.h>` | `<uvpp/platform/url.h>` |
| `<uvpp/util.h>` | `<uvpp/core/util.h>` |
| `<uvpp/websocket.h>` | `<uvpp/web/websocket.h>` |
| `<uvpp/work.h>` | `<uvpp/core/work.h>` |
| `<uvpp/ws_client.h>` | `<uvpp/web/ws_client.h>` |

## 已有子目录头（路径保留）

| include | 所属模块 |
| --- | --- |
| `<uvpp/transport/access_policy.h>` | `transport` |
| `<uvpp/transport/address.h>` | `transport` |
| `<uvpp/transport/capabilities.h>` | `transport` |
| `<uvpp/transport/connection_state.h>` | `transport` |
| `<uvpp/transport/context.h>` | `transport` |
| `<uvpp/transport/datagram.h>` | `transport` |
| `<uvpp/transport/dialer.h>` | `transport` |
| `<uvpp/transport/dtls.h>` | `transport` |
| `<uvpp/transport/kcp.h>` | `transport` |
| `<uvpp/transport/kcp_auth.h>` | `transport` |
| `<uvpp/transport/kcp_migration.h>` | `transport` |
| `<uvpp/transport/kcp_stream.h>` | `transport` |
| `<uvpp/transport/kcp_session.h>` | `transport` |
| `<uvpp/transport/kind.h>` | `transport` |
| `<uvpp/transport/manager.h>` | `transport` |
| `<uvpp/transport/metrics.h>` | `transport` |
| `<uvpp/transport/migration.h>` | `transport` |
| `<uvpp/transport/node.h>` | `transport` |
| `<uvpp/transport/path_mtu.h>` | `transport` |
| `<uvpp/transport/path_set.h>` | `transport` |
| `<uvpp/transport/pipe.h>` | `transport` |
| `<uvpp/transport/pipe_stream.h>` | `transport` |
| `<uvpp/transport/qos_policy.h>` | `transport` |
| `<uvpp/transport/security_profile.h>` | `transport` |
| `<uvpp/transport/service.h>` | `transport` |
| `<uvpp/transport/stream_adapter.h>` | `transport` |
| `<uvpp/transport/stream_client.h>` | `transport` |
| `<uvpp/transport/stream_server.h>` | `transport` |
| `<uvpp/transport/tcp.h>` | `transport` |
| `<uvpp/transport/tcp_stream.h>` | `transport` |
| `<uvpp/transport/tls.h>` | `transport` |
| `<uvpp/transport/transport_router.h>` | `transport` |
| `<uvpp/transport/transports.h>` | `transport` |
| `<uvpp/transport/udp.h>` | `transport` |

## 源码归属（src/）

| 模块 | 源文件 |
| --- | --- |
| `core` | `src/core/async.cc`, `src/core/buffer.cc`, `src/core/cancel.cc`, `src/core/clock.cc`, `src/core/codec.cc`, `src/core/config.cc`, `src/core/coro_io.cc`, `src/core/detail/sha1_internal.h`, `src/core/endpoint.cc`, `src/core/error.cc`, `src/core/handle.cc`, `src/core/hash.cc`, `src/core/loop.cc`, `src/core/loop_pool.cc`, `src/core/loop_thread.cc`, `src/core/mock_stream.cc`, `src/core/phases.cc`, `src/core/poll.cc`, `src/core/signal.cc`, `src/core/stall.cc`, `src/core/stream.cc`, `src/core/task.cc`, `src/core/timer.cc`, `src/core/tlv.cc`, `src/core/util.cc`, `src/core/version.cc`, `src/core/work.cc` |
| `platform` | `src/platform/dns.cc`, `src/platform/fs.cc`, `src/platform/interface.cc`, `src/platform/os.cc`, `src/platform/process.cc`, `src/platform/random.cc`, `src/platform/resolve.cc`, `src/platform/resolve_apple.cc`, `src/platform/resolve_threadpool.cc`, `src/platform/resolve_windows.cc`, `src/platform/socket_options.cc`, `src/platform/url.cc` |
| `transport` | `src/transport/access_policy.cc`, `src/transport/address.cc`, `src/transport/capabilities.cc`, `src/transport/connection_state.cc`, `src/transport/context.cc`, `src/transport/datagram.cc`, `src/transport/dialer.cc`, `src/transport/dtls.cc`, `src/transport/kcp.cc`, `src/transport/kcp_migration.cc`, `src/transport/kcp_stream.cc`, `src/transport/kcp_conv.cc`, `src/transport/kcp_frame.cc`, `src/transport/kcp_handshake.cc`, `src/transport/kcp_session.cc`, `src/transport/kcp_wire.cc`, `src/transport/kind.cc`, `src/transport/manager.cc`, `src/transport/metrics.cc`, `src/transport/migration.cc`, `src/transport/node.cc`, `src/transport/path_mtu.cc`, `src/transport/path_set.cc`, `src/transport/pipe.cc`, `src/transport/qos_policy.cc`, `src/transport/quic.cc`, `src/transport/security_profile.cc`, `src/transport/service.cc`, `src/transport/stream_adapter.cc`, `src/transport/connect_awaiters.cc`, `src/transport/stream_adapters.cc`, `src/transport/stream_client.cc`, `src/transport/stream_server.cc`, `src/transport/tcp.cc`, `src/transport/tls.cc`, `src/transport/transport_router.cc`, `src/transport/udp.cc` |
| `web` | `src/web/compress.cc`, `src/web/detail/filter_internal.h`, `src/web/filter.cc`, `src/web/filter_crypto.cc`, `src/web/filter_deflate.cc`, `src/web/http.cc`, `src/web/http_client.cc`, `src/web/http_content.cc`, `src/web/http_pool.cc`, `src/web/http_server.cc`, `src/web/http_service.cc`, `src/web/websocket.cc`, `src/web/ws_client.cc` |
| `p2p` | `src/p2p/ice.cc`, `src/p2p/ip_capability.cc`, `src/p2p/nat_discovery.cc`, `src/p2p/nat_gateway.cc`, `src/p2p/nat_http.cc`, `src/p2p/nat_upnp.cc`, `src/p2p/nat.cc`, `src/p2p/port_mapper.cc`, `src/p2p/p2p.cc`, `src/p2p/p2p_crypto.cc`, `src/p2p/p2p_kcp.cc`, `src/p2p/p2p_negotiate.cc`, `src/p2p/p2p_path.cc`, `src/p2p/p2p_scenario_metrics.cc`, `src/p2p/p2p_signaling_wire.cc`, `src/p2p/p2p_socket_group.cc`, `src/p2p/p2p_transport.cc`, `src/p2p/p2p_udp.cc`, `src/p2p/p2p_wire.cc`, `src/p2p/stun.cc`, `src/p2p/turn.cc` |
| `signaling` | `src/signaling/detail/signaling_internal.h`, `src/signaling/discovery.cc`, `src/signaling/signal_channel.cc`, `src/signaling/signaling.cc`, `src/signaling/signaling_catalog.cc`, `src/signaling/signaling_negotiate.cc`, `src/signaling/signaling_ops.cc`, `src/signaling/signaling_policy.cc`, `src/signaling/signaling_query.cc`, `src/signaling/signaling_router.cc`, `src/signaling/signaling_transport.cc` |
| `pcdn` | `src/pcdn/block.cc`, `src/pcdn/resource.cc`, `src/pcdn/transfer/piece_source.cc`, `src/pcdn/transfer/range.cc` |
| `resilience` | `src/resilience/bandwidth_estimator.cc`, `src/resilience/fec.cc`, `src/resilience/probe.cc`, `src/resilience/quality.cc`, `src/resilience/rate_limit.cc`, `src/resilience/tap.cc`, `src/resilience/throttle.cc` |
| `observability` | `src/observability/log.cc`, `src/observability/log_format.cc`, `src/observability/log_sinks.cc`, `src/observability/log_mmap.cc`, `src/observability/metrics.cc`, `src/observability/trace.cc` |
| `rpc` | `src/rpc/rpc.cc` |

## 测试与示例

- 单元测试：`tests/unit/<module>/`；跨模块 `tests/integration/`；夹具 `tests/support/`；安装消费者 `tests/package-consumer/`。

- 示例：`examples/<module>/`（54 个，按模块归位）。

- 旧路径转发头：**无**；`include/uvpp/` 根目录仅保留 `uvpp.h`、`version.h`。


## 模块 umbrella 头（v5.1.0）

`include/uvpp/` 根目录新增十个模块伞头，路径与模块同名；它们只聚合本模块公共头，不改变
旧平铺路径的迁移结论（旧 `<uvpp/<name>.h>` 仍不提供转发头）：

| 模块 umbrella | 等价于包含 |
| --- | --- |
| `<uvpp/core.h>` | `include/uvpp/core/*.h`（含新增 `store.h`） |
| `<uvpp/platform.h>` | `include/uvpp/platform/*.h` |
| `<uvpp/transport.h>` | `include/uvpp/transport/*.h` |
| `<uvpp/web.h>` | `include/uvpp/web/*.h` |
| `<uvpp/p2p.h>` | `include/uvpp/p2p/*.h` |
| `<uvpp/signaling.h>` | `include/uvpp/signaling/*.h` |
| `<uvpp/pcdn.h>` | `include/uvpp/pcdn/*.h`（含 `pcdn/transfer/*.h`） |
| `<uvpp/resilience.h>` | `include/uvpp/resilience/*.h` |
| `<uvpp/observability.h>` | `include/uvpp/observability/*.h` |
| `<uvpp/rpc.h>` | `include/uvpp/rpc/*.h` |

注意区分：根目录 `<uvpp/transport.h>` 是 `transport` 模块伞头，而
`<uvpp/transport.h>` 是模块伞头；`<uvpp/p2p.h>` 与 `<uvpp/p2p/p2p.h>` 同理。

> v6.0.0 起删除了 `uvpp/transport/transport.h` 与 `transport_{address,context,manager,node}.h` 五个转发头，请直接包含 `<uvpp/transport/address.h>`、`<uvpp/transport/context.h>`、`<uvpp/transport/manager.h>`、`<uvpp/transport/node.h>`、`<uvpp/transport/kind.h>` 等具体头。
>
> v6.0.0 公共头结构整理：
> - `Endpoint` 从 `transport` 迁入 core：`<uvpp/core/endpoint.h>` / `src/core/endpoint.cc`，反转 core → transport 依赖。
> - `TcpStream` / `TcpListener` 与 `ConnectTo` / `Accept` 协程 awaiter 移入 `<uvpp/transport/tcp_stream.h>`；`PipeStream` / `PipeListener` 与 `ConnectPipe` 移入 `<uvpp/transport/pipe_stream.h>`；实现分别位于 `src/transport/stream_adapters.cc` 与 `src/transport/connect_awaiters.cc`，`core/stream.h`、`core/coro_io.h` 不再反向依赖 transport。
> - `signaling::discovery.h` 的 `Discovery*` / `NodeProvider` 归位到 `uvpp::signaling`；`uvpp::transport::*` 旧名保留为 `using` 兼容别名。
> - 巨无霸头 `signaling/signaling.h`、`core/go.h`、`core/cache.h` 按领域拆分，原文件保留为聚合伞头。
> - 公共类型统一 PascalCase、选项结构统一 `*Options`、模块前缀去重；6.0.0 的 `[[deprecated("use New")]]` 旧名别名已在 7.0.0 全部删除。
`<uvpp/uvpp.h>` 现在只包含这十个模块伞头与 `<uvpp/version.h>`。
`scripts/ci/check_layers.py` 允许根目录存在上述伞头，并继续检查跨模块依赖方向。

## v5.2.0 新增公共头

| 头文件 | 说明 |
| --- | --- |
| `<uvpp/core/util/codec.h>` | 统一二进制编解码工具 `uvpp::util::codec`（经 `<uvpp/core.h>` 收录；内部细节头在 `include/uvpp/core/detail/codec/`，非独立 API 承诺） |


## v5.20.0 双时钟（PLAN-CLOCK）

- `include/uvpp/core/clock.h`：`ClockType`、`uvpp::clock::{uptime_ns, continuous_ns, now_ns, Capabilities, SetSourceForTest}`；`MonotonicNanos()` 委托 uptime。
- `src/core/clock.cc`：POSIX / Darwin / Windows 平台时钟适配与降级诊断（公共头不引入平台头，core 零新增依赖）。
- `include/uvpp/core/timer.h` + `src/core/timer.cc`：`Timer::Options` / `Start(..., ClockType)` / `clock()`，continuous 截止时间注册表与 `PollContinuousTimers` 补偿。
- `include/uvpp/core/loop.h` + `src/core/loop.cc`：`RunAfter/RunEvery(..., ClockType)` 重载、`MakeTimer(ClockType)` 与内部 unref `uv_prepare_t`（每次 libuv 迭代开始的连续定时器检查，不计入 `OpenHandleCount`）。

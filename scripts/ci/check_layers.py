#!/usr/bin/env python3
"""Validate uvpp module layout: include paths exist and dependency directions hold.

Usage: python3 scripts/ci/check_layers.py [--report]
Default exits non-zero on any violation; --report prints violations but exits 0.
"""
from __future__ import annotations
import argparse, re, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
MODULES = {
    'core': [
        'async', 'buffer', 'cache', 'cache/arc', 'cache/common', 'cache/fifo',
        'cache/frequency_sketch', 'cache/lfu', 'cache/lru', 'cache/slru', 'cache/wtenylfu',
        'cancel', 'clock', 'codec', 'combinators', 'config', 'context', 'coro_io',
        'detail/codec/container', 'detail/codec/primitive', 'detail/codec/primitive_c',
        'detail/codec/reader', 'detail/codec/writer', 'detail/endian', 'detail/frame_pool',
        'detail/handle_core', 'detail/loop_child', 'detail/sha256_accel', 'detail/sha256_scalar',
        'detail/signal_slot', 'detail/stream_state', 'endpoint', 'error', 'export', 'go',
        'go/channel', 'go/detail', 'go/sync', 'go/ticker', 'handle', 'hash', 'loop', 'loop_pool',
        'loop_thread', 'mock_stream', 'phases', 'poll', 'result', 'select', 'signal', 'stall',
        'store', 'stream', 'task', 'timer', 'tlv', 'util', 'util/codec', 'work',
    ],
    'platform': [
        'detail/resolve_backend', 'detail/resolve_job', 'dns', 'fs', 'interface', 'os', 'process',
        'random', 'resolve', 'socket_options', 'url',
    ],
    'transport': [
        'access_policy', 'address', 'capabilities', 'connection_state', 'context', 'datagram',
        'detail/accept_slot', 'dialer', 'dtls', 'kcp', 'kcp_auth', 'kcp_migration', 'kcp_stream',
        'kcp_conv', 'kcp_frame', 'kcp_handshake', 'kcp_session', 'kcp_wire', 'kind', 'manager', 'metrics', 'migration', 'node', 'path_mtu', 'path_set',
        'pipe', 'pipe_stream', 'qos_policy', 'security_profile', 'service', 'stream_adapter',
        'stream_client', 'stream_server', 'tcp', 'tcp_stream', 'tls', 'transport_router',
        'transports', 'udp',
    ],
    'web': [
        'compress', 'filter', 'http', 'http_client', 'http_content', 'http_pool', 'http_server',
        'http_service', 'websocket', 'ws_client',
    ],
    'p2p': [
        'ice', 'ip_capability', 'nat', 'nat_discovery', 'nat_gateway', 'nat_upnp',
        'ngtcp2_backend', 'p2p', 'p2p_crypto', 'p2p_kcp', 'p2p_metrics', 'p2p_mux',
        'p2p_negotiate', 'p2p_path', 'p2p_scenario_metrics', 'p2p_signaling_wire',
        'p2p_socket_group', 'p2p_transport', 'p2p_udp', 'p2p_wire', 'picoquic_backend',
        'port_mapper', 'stun', 'stun_server', 'turn',
    ],
    'signaling': [
        'access_drain',
        'access', 'access_session', 'auth', 'client', 'discovery', 'endpoint_list', 'protocol',
        'push_delivery', 'reliability', 'guard', 'tenant_dispatch', 'room_service', 'room_directory', 'room_remote', 'push_node_link', 'kick_channel', 'uvppd_daemon', 'server', 'service', 'signal_channel', 'signaling', 'signaling_catalog',
        'signaling_cluster', 'signaling_negotiate', 'signaling_ops', 'signaling_policy',
        'signaling_query', 'signaling_race', 'signaling_router', 'signaling_transport',
        'signaling_wire', 'signaling_wire_proto', 'signaling_wss', 'store', 'redis_media',
        'guard_async', 'session_route',
    ],
    'pcdn': [
        'block', 'cache_source', 'deploy_dispatcher', 'deploy_task', 'heat', 'pcdn_scheduler',
        'pcdn_server', 'piece', 'resource', 'resource/catalog', 'resource/data_plane',
        'resource/deploy', 'resource/deploy_wire_proto', 'resource/downloader', 'resource/file_id',
        'resource/heat_aggregate', 'resource/heat_pg_rollup', 'resource/heat_redis_staging',
        'resource/heat_wire_proto', 'resource/index_pg_store', 'resource/index_redis_cache',
        'resource/index_service', 'resource/layout', 'resource/observability', 'resource/pg_port',
        'resource/planner', 'resource/query', 'resource/redis_executor', 'resource/redis_index',
        'resource/resource_codec', 'resource/resource_protocol', 'resource/rollout',
        'resource/security', 'resource/wire_proto', 'task_pg_store', 'task_redis_queue',
        'transfer', 'transfer/piece_source', 'transfer/range',
    ],
    'resilience': [
        'bandwidth_estimator', 'circuit_breaker', 'fec', 'probe', 'quality', 'rate_limit', 'tap',
        'throttle',
    ],
    'observability': [
        'log', 'log_format', 'log_route', 'log_sinks', 'metric_sink', 'metrics', 'trace',
    ],
    'rpc': [
        'rpc', 'rpc_envelope',
    ],
    'registry': [
        'event', 'lease', 'node_info', 'node_provider', 'options', 'redis_store', 'registry',
        'store', 'wire_proto',
    ],
    'config': [
        'config', 'options', 'pg_store', 'redis_cache', 'wire_proto',
    ],
    'store': [
        'postgres/pg_client', 'postgres/pg_connection', 'postgres/pg_error', 'postgres/pg_param',
        'postgres/pg_pool', 'postgres/pg_result', 'postgres/pg_timeout', 'redis/redis_client',
        'redis/redis_connection', 'redis/redis_error', 'redis/redis_pool', 'redis/redis_resp',
        'redis/redis_subscriber', 'redis/redis_timeout',
    ],
    'integrations': [
        'consul_client', 'es_client', 'http_error', 'json_scan', 'pb', 'prom_remote_write',
        's3_client', 'sigv4', 'snappy',
    ],
    'proto': [
        'envelope', 'registry',
    ],
}
ROOT_ALLOWED = {"uvpp.h", "version.h", "features.h"} | {f"{m}.h" for m in MODULES}
ROOT_UMBRELLAS = {f"{m}.h": m for m in MODULES}
# `features.h` is a root *contract* header (like version.h): it declares the
# feature switches every module gates on, so any module and any umbrella may
# include it without creating a real dependency edge.
ROOT_CONTRACT = {"features.h", "version.h"}
DEPENDENCIES = {
    "core": set(),
    "platform": {"core"},
    "observability": {"core"},
    "transport": {"core", "platform"},
    "resilience": {"core", "platform", "transport"},
    "web": {"core", "platform", "transport"},
    # rpc.h 的 payload 定为 uvpp.v1.Envelope（PLAN-PROTOBUF P5）。
    "rpc": {"core", "transport", "proto"},
    "p2p": {"core", "platform", "transport", "resilience"},
    # signaling 对外帧收敛为 uvpp.v1.Envelope（PLAN-PROTOBUF P5）。
    "signaling": {"core", "platform", "transport", "p2p", "web", "store", "proto"},
    # pcdn 的资源索引值编码桥用生成码（PLAN-PROTOBUF P3a）。
    "pcdn": {"core", "platform", "transport", "p2p", "signaling", "store", "proto"},
    # registry/config 的 wire_proto 桥用生成码编解码自己的值（PLAN-PROTOBUF P2）。
    "registry": {"core", "platform", "transport", "store", "proto"},
    "config": {"core", "store", "proto"},
    "store": {"core", "platform", "transport", "observability"},
    "integrations": {"core", "platform", "transport", "web", "observability"},
    # uvpp::proto only depends on core (result/error); protobuf-lite is external.
    "proto": {"core"},
}
# Baseline captured at the v5.0.0 mechanical layout migration: these edges
# already existed in the monolithic tree and are tracked for later cleanup.
# Any NEW cross-module dependency fails this check.
GRANDFATHERED = {
    "include/uvpp/core/coro_io.h": ['platform'],
    "include/uvpp/pcdn/pcdn_server.h": ['resilience'],
    "include/uvpp/platform/interface.h": ['transport'],
    "include/uvpp/signaling/signaling_catalog.h": ['resilience'],
    "include/uvpp/signaling/signaling_negotiate.h": ['resilience'],
    "include/uvpp/signaling/signaling_query.h": ['resilience'],
    "include/uvpp/transport/access_policy.h": ['resilience'],
    "include/uvpp/transport/manager.h": ['resilience'],
    "include/uvpp/transport/qos_policy.h": ['resilience'],
    "include/uvpp/transport/stream_adapter.h": ['p2p', 'web'],
    "include/uvpp/transport/transport_router.h": ['resilience'],
    "include/uvpp/transport/transports.h": ['web'],
    "src/core/handle.cc": ['pcdn'],
    "src/core/loop.cc": ['pcdn', 'platform'],
    "src/observability/trace.cc": ['platform'],
    "src/p2p/p2p_signaling_wire.cc": ['signaling'],
    "src/platform/process.cc": ['transport'],
    "src/platform/resolve.cc": ['transport'],
    "src/resilience/probe.cc": ['web'],
    "src/signaling/signaling_negotiate.cc": ['resilience'],
    "src/transport/address.cc": ['p2p'],
    "src/transport/migration.cc": ['p2p'],
    "tests/unit/core/test_config.cc": ['signaling'],
    "tests/unit/core/test_api_surface.cc": ['transport'],
    "tests/unit/core/test_codec.cc": ['transport'],
    "tests/unit/core/test_coro.cc": ['transport'],
    "tests/unit/core/test_loop_pool.cc": ['transport'],
    "examples/core/codec_framing.cc": ['transport'],
    "examples/core/coro_echo.cc": ['transport'],
    "tests/unit/transport/test_observability.cc": ['rpc'],
    "tests/unit/transport/test_plugins.cc": ['p2p'],
    "tests/unit/transport/test_stream_adapter.cc": ['p2p'],
    "tests/unit/transport/test_transport_router.cc": ['resilience'],
}

INCLUDE_RE = re.compile(r'^\s*#\s*include\s*[<"]uvpp/([^>"]+)[>"]', re.MULTILINE)
# protoc-generated headers live in the build tree, not in include/uvpp:
# <uvpp/v1/<name>.pb.h> is generated from proto/uvpp/v1/<name>.proto.
PROTO_GEN_RE = re.compile(r'^v1/([^/]+)\.pb\.h$')

def file_module(rel: str):
    parts = Path(rel).parts
    if len(parts) >= 3 and parts[0] == "include" and parts[1] == "uvpp":
        return parts[2] if parts[2] in MODULES and len(parts) >= 3 else None
    if len(parts) >= 2 and parts[0] == "src" and parts[1] in MODULES:
        return parts[1]
    if len(parts) >= 4 and parts[0] == "tests" and parts[1] == "unit" and parts[2] in MODULES:
        return parts[2]
    if len(parts) >= 3 and parts[0] == "examples" and parts[1] in MODULES:
        return parts[1]
    return None

def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--report", action="store_true")
    args = ap.parse_args()
    violations = []
    grandfathered = 0
    # root directory must contain only root entry headers as files
    inc_root = ROOT / "include" / "uvpp"
    for p in sorted(inc_root.iterdir()):
        if p.is_file() and p.name not in ROOT_ALLOWED:
            violations.append(f"stale root header: include/uvpp/{p.name}")
    # module umbrella headers may only aggregate headers from their own module
    for m in MODULES:
        umbrella = inc_root / f"{m}.h"
        if umbrella.is_file():
            for inc in INCLUDE_RE.findall(umbrella.read_text(errors="ignore")):
                if m == "proto" and PROTO_GEN_RE.match(inc):
                    continue
                if Path(inc).name in ROOT_CONTRACT:
                    continue
                if not inc.startswith(f"{m}/"):
                    violations.append(
                        f"include/uvpp/{m}.h: umbrella includes another module <uvpp/{inc}>")
    # all module headers must belong to declared module mapping
    for m, hs in MODULES.items():
        for h in hs:
            p = inc_root / m / f"{h}.h"
            if not p.is_file():
                violations.append(f"missing declared header: include/uvpp/{m}/{h}.h")
    # reverse check: every header under a module directory must be declared in MODULES
    for m in MODULES:
        mod_dir = inc_root / m
        if not mod_dir.exists():
            continue
        declared = set(MODULES[m])
        for p in sorted(mod_dir.rglob("*.h")):
            rel_entry = p.relative_to(mod_dir).with_suffix("").as_posix()
            if rel_entry not in declared:
                violations.append(
                    f"undeclared header (not listed in MODULES): include/uvpp/{m}/{rel_entry}.h")
    # scan includes
    scan_roots = ["include", "src", "tests", "examples", "benchmarks"]
    for base in scan_roots:
        b = ROOT / base
        if not b.exists(): continue
        for p in b.rglob("*"):
            if not p.is_file() or p.suffix not in (".h", ".hh", ".hpp", ".cc", ".c", ".cpp"):
                continue
            rel = p.relative_to(ROOT).as_posix()
            src_mod = file_module(rel)
            for inc in INCLUDE_RE.findall(p.read_text(errors="ignore")):
                gen = PROTO_GEN_RE.match(inc)
                if gen:
                    proto_src = ROOT / "proto" / "uvpp" / "v1" / f"{gen.group(1)}.proto"
                    if not proto_src.is_file():
                        violations.append(
                            f"{rel}: include <uvpp/{inc}> has no proto/uvpp/v1/{gen.group(1)}.proto")
                    # 生成头不是模块头：任何声明了 proto 依赖的模块都可以用它编解码自己的值
                    # （P2 起 registry/config 这么做）；没声明依赖的模块仍然禁止。
                    if (src_mod is not None and src_mod != "proto"
                            and "proto" not in DEPENDENCIES.get(src_mod, set())):
                        violations.append(
                            f"{rel}: {src_mod} module includes generated proto header <uvpp/{inc}> without a proto dependency")
                    continue
                target = inc_root / inc
                if not target.is_file():
                    violations.append(f"{rel}: include <uvpp/{inc}> does not exist")
                    continue
                parts = Path(inc).parts
                if len(parts) == 1:
                    if parts[0] not in ROOT_ALLOWED:
                        violations.append(f"{rel}: non-module root include <uvpp/{inc}>")
                        continue
                    if parts[0] in ROOT_UMBRELLAS and src_mod in DEPENDENCIES:
                        dst_mod = ROOT_UMBRELLAS[parts[0]]
                        if dst_mod != src_mod and dst_mod != "observability" and dst_mod not in DEPENDENCIES[src_mod]:
                            line = f"{rel}: forbidden dependency {src_mod} -> {dst_mod} (<uvpp/{inc}>)"
                            if dst_mod in GRANDFATHERED.get(rel, ()):
                                grandfathered += 1
                            else:
                                violations.append(line)
                    continue
                dst_mod = parts[0]
                if dst_mod not in MODULES:
                    violations.append(f"{rel}: include <uvpp/{inc}> is not under a module")
                    continue
                if src_mod in DEPENDENCIES and dst_mod != src_mod:
                    if dst_mod != "observability" and dst_mod not in DEPENDENCIES[src_mod]:
                        line = f"{rel}: forbidden dependency {src_mod} -> {dst_mod} (<uvpp/{inc}>)"
                        if dst_mod in GRANDFATHERED.get(rel, ()):
                            grandfathered += 1
                        else:
                            violations.append(line)
    if violations:
        print(f"uvpp layout check: {len(violations)} violation(s)")
        for v in violations:
            print("  " + v)
        return 0 if args.report else 1
    print(f"uvpp layout check: OK (0 new violations, {grandfathered} grandfathered baseline edges)")
    return 0

if __name__ == "__main__":
    sys.exit(main())

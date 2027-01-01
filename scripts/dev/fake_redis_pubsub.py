#!/usr/bin/env python3
"""极简 RESP2 pub/sub 假服务器：没有 redis-server 时手工冒烟 `sig:kick` 通道用。

它只做三件事：回 `SUBSCRIBE` 的确认帧、隔一小段时间推一条 `message`、然后把连接关掉。
连接被关掉正是我们要验的路径——`KickSubscriber::RunForever()` 应该退避重拨、`Reattach`
重放订阅、继续收通知；`/metrics` 里 `uvppd_kick_reconnects` 会跟着涨。

用法：

    python3 scripts/dev/fake_redis_pubsub.py --port 6395 --channel sig:kick --node n29 --rounds 3
    apps/uvppd --node-id n29 --admin-listen 127.0.0.1:39336 --redis-url 127.0.0.1:6395
    curl -s http://127.0.0.1:39336/metrics | grep uvppd_kick

注意帧长必须按字节数写（`$8` 是 `sig:kick`，`$7` 会错位成脏帧，客户端就此卡在解析中）。
"""

import argparse
import socket
import threading
import time


def _field(value: str) -> bytes:
    raw = value.encode()
    return str(len(raw)).encode() + b":" + raw


def _notice(node: str, connection_id: str) -> bytes:
    # 字段顺序必须与 `EncodeKickNotice()` 一致：node / connection / peer / session / reason。
    return b"".join(
        _field(part) for part in [node, connection_id, "peer-fake", "sess-fake", "fake"]
    )


def _bulk(payload: bytes) -> bytes:
    return b"$" + str(len(payload)).encode() + b"\r\n" + payload + b"\r\n"


def serve_connection(conn: socket.socket, index: int, args) -> None:
    try:
        seen = b""
        while True:
            chunk = conn.recv(4096)
            if not chunk:
                return
            seen += chunk
            if b"SUBSCRIBE" not in seen.upper():
                continue
            seen = b""  # 只应答一轮，之后的 SUBSCRIBE 重放不再触发推送
            conn.sendall(b"*3\r\n$9\r\nsubscribe\r\n" + _bulk(args.channel.encode()) + b":1\r\n")
            time.sleep(args.delay)
            frame = (
                b"*3\r\n$7\r\nmessage\r\n"
                + _bulk(args.channel.encode())
                + _bulk(_notice(args.node, "c-fake-%d" % index))
            )
            conn.sendall(frame)
            time.sleep(args.hold)
            conn.close()
            return
    finally:
        try:
            conn.close()
        except OSError:
            pass


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=6395)
    parser.add_argument("--channel", default="sig:kick")
    parser.add_argument("--node", default="n1", help="通知里的目标 node_id")
    parser.add_argument("--delay", type=float, default=0.5, help="订阅确认后多久推消息")
    parser.add_argument("--hold", type=float, default=2.0, help="推完多久断开（触发重连）")
    args = parser.parse_args()

    server = socket.socket()
    server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    server.bind((args.host, args.port))
    server.listen(8)
    print("fake redis pub/sub on %s:%d (channel %s)" % (args.host, args.port, args.channel),
          flush=True)
    index = 0
    while True:
        conn, _ = server.accept()
        index += 1
        threading.Thread(target=serve_connection, args=(conn, index, args), daemon=True).start()


if __name__ == "__main__":
    raise SystemExit(main())

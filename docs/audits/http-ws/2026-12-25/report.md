# HTTP/1.1 · HTTPS · WebSocket · WSS 验收报告（第一轮诊断）

- 日期：2026-12-25
- 任务书：https://feishu.doubao.com/docx/LlaGdyeRto7d7YxJj5ocjgBOnrb
- 计划：`docs/PLAN-HTTP-WS-TLS-AUDIT.md`
- 状态：**第一轮诊断进行中 / P0 未全 PASS，当前为 L0**
- 原则：只诊断，不改实现、不改测试迁就实现；PASS 附命令级证据。

## 已执行条目

| 条目 | 级别 | 检查项 | 结果 | 证据 / 说明 |
|---|---|---|---|---|
| H-01 | P0 | Host 头缺失 | FAIL | status=200 closed=False |
| H-02 | P0 | Host 头重复 | FAIL | status=200 closed=False |
| H-03 | P0 | 请求行畸形 | PASS | HTTX=400, FOO=405 |
| H-04 | P0 | 头部超长 | PASS | status=431 closed=True |
| H-05 | P0 | 头部个数超限 | PASS | status=431 closed=True |
| H-07 | P0 | obs-fold | PASS | status=400 |
| H-08 | P0 | 头部名大小写 | PASS | status=200 raw_body_tail=b'hello' |
| H-11 | P0 | chunked 解析 | PASS | status=200 body=b'hello' |
| H-12 | P0 | chunked trailer | FAIL | parse_status=200; Request has no trailers accessor, business cannot read trailer |
| H-13 | P0 | CL + TE 冲突 | FAIL | status=200 closed=False |
| X-01 | P0 | CL.TE | FAIL | status=200 closed=False |
| X-02 | P0 | TE.CL | FAIL | status=200 closed=False |
| H-46 | P1 | 双 CL 不同值 | PASS | status=400 closed=True |
| X-03 | P0 | 双 CL 不同值 | PASS | status=400 closed=True |
| X-04 | P0 | TE 冒号前空格 | PASS | status=400 closed=True |
| X-05 | P0 | TE 混淆 | FAIL | chunked, identity->400/closed=True; identity, chunked->200/closed=False |
| X-06 | P0 | chunk size 畸形 | FAIL | statuses=[400, 200, 400] |
| X-07 | P0 | 头名含空格 | PASS | status=400 closed=True |
| H-65 | P1 | TE 组合 | FAIL | status=200 |
| H-16 | P0 | 204/304 无 body | PASS | 204: first=204 body=b'' next=200; 304: first=304 body=b'' next=200 |
| H-17 | P0 | HEAD 无 body | PASS | HEAD=200 cl=5 body=b'' next=200 |
| H-19 | P0 | keep-alive 复用 | PASS | first=200 second=200 body2=b'one two three\n' |
| H-21 | P0 | Connection: close | FAIL | status=200 closed=False |
| H-22 | P0 | HTTP/1.0 语义 | FAIL | default=200/closed=False; keepalive=200/closed=False/next=200 |
| H-54 | P0 | 错误后必须关闭 | FAIL | 404: status=404 closed=False; 500: status=500 closed=False |
| H-53 | P0 | 不读 body 时正确 drain | PASS | first=200 second=200 |
| H-52 | P0 | 服务端收 FIN 后写完响应 | PASS | status=200 bytes=111 closed=True |
| H-51 | P0 | 客户端半关闭 | BLOCKED | needs uvpp http::Client half-close driver; not exercised by audit client |
| H-62 | P1 | pipeline 请求 | PASS | responses=[(200, 11), (200, 11), (200, 11)] closed=False |
| H-69 | P1 | 响应头注入防护 | FAIL | status=0 injected=False closed=False (clean 4xx/5xx or close required) |
| X-10 | P0 | CRLF 注入 | FAIL | status=0 injected=False closed=False (clean 4xx/5xx or close required) |
| X-11 | P1 | 响应体回显 | PASS | status=404 reflected=False |
| X-12 | P0 | 400 后不复用 | FAIL | status=0 closed=False |
| H-25 | P0 | 单段 Range | FAIL | status=200 expected=206; http::Server has no Range handling |
| H-26 | P0 | 开放区间 Range | FAIL | status=200 expected=206; http::Server has no Range handling |
| H-27 | P0 | 后缀 Range | FAIL | status=200 expected=206; http::Server has no Range handling |
| H-28 | P0 | 越界 Range | FAIL | status=200 expected=416; http::Server has no Range handling |
| H-29 | P1 | 多段 Range | FAIL | status=200 expected=206; http::Server has no Range handling |
| H-31 | P0 | ETag / 304 | FAIL | status=200; server neither emits ETag nor evaluates If-None-Match |
| H-32 | P1 | Last-Modified / If-Modified-Since | FAIL | status=200 |
| H-33 | P1 | 缓存头透传 | FAIL | no policy/helper for Cache-Control/Expires/Age/Vary; raw response only carries handler headers |
| H-41 | P1 | 任意方法透传 | PASS | [('PUT', 200, b'PUT:'), ('PATCH', 200, b'PATCH:'), ('DELETE', 200, b'DELETE:'), ('OPTIONS', 200, b'OPTIONS:'), ('TRACE', 200, b'TRACE:')] |
| W-24 | P0 | 握手响应头完整性 | PASS | status=101 accept=MhCIBIn+r7DB3MsYxyvyYYV25Ns= expected=MhCIBIn+r7DB3MsYxyvyYYV25Ns= headers={'upgrade': 'websocket', 'connection': 'Upgrade'} |
| W-02 | P1 | Accept 计算 | PASS | accept=MhCIBIn+r7DB3MsYxyvyYYV25Ns= expected=MhCIBIn+r7DB3MsYxyvyYYV25Ns= |
| W-07 | P0 | 服务端发送不得掩码 | PASS | masked=False opcode=1 payload=b'hello' |
| W-09 | P0 | 分片消息 | PASS | opcode=1 payload=b'hello' fin=True |
| W-13 | P0 | close 握手 | PASS | close_reply=True socket_closed=True |
| W-06 | P0 | 服务端收到未掩码帧 | PASS | opcode=8 payload=b'\x03\xea' |
| W-16 | P0 | text 帧 UTF-8 | PASS | opcode=8 payload=b'\x03\xef' |
| W-30 | P0 | 长度溢出防护 | PASS | opcode=8 payload=b'\x03\xea' |
| W-01 | P1 | 握手校验 | FAIL | statuses={'missing-upgrade': 404, 'missing-connection': 404, 'bad-version': 400} |
| W-25 | P0 | Key 非法 | PASS | status=400 |
| W-05 | P0 | 客户端掩码 | BLOCKED | requires uvpp::ws::Client frame-capture driver; server-side echo does not prove client masking |
| H-09 | P0 | 状态行解析 | PASS | result={'status': '200', 'body_len': '2', 'redirects': '0', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': '', 'location': ''} err='' |
| H-10 | P0 | Content-Length 解析 | PASS | extra-bytes result={'status': '200', 'body_len': '5', 'redirects': '0', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': '', 'location': ''} |
| H-14 | P0 | 无 CL 无 TE 的响应 | PASS | result={'status': '200', 'body_len': '3', 'redirects': '0', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': '', 'location': ''} err='' |
| H-15 | P0 | 截断响应 | PASS | result={'error': '-71'} rc=2 |
| H-18 | P0 | 1xx 无 body | FAIL | result={'error': '-71'} |
| H-16-client-204 | P0 | 204 无 body（客户端） | PASS | result={'status': '204', 'body_len': '0', 'redirects': '0', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': '', 'location': ''} |
| H-17-client | P0 | HEAD 无 body（客户端） | PASS | result={'status': '200', 'body_len': '0', 'redirects': '0', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': 'text/plain', 'location': ''} |
| H-42 | P1 | 重定向语义（客户端） | PASS | 303 POST->GET->status=200 body='GET:' redirects=1; 307 preserve->status=200 body='POST:abc' redirects=1; 308 preserve->status=200 body='POST:abc' redirects=1; 301 POST->GET->status=200 body='GET:' redirects=1; 302 POST->GET->status=200 body='GET:' redirects=1 |
| H-43 | P1 | 相对 Location | PASS | relative={'status': '200', 'body_len': '11', 'redirects': '1', 'reused': '1', 'decoded': '0', 'encoding': '', 'content_type': 'text/plain;', 'charset': 'utf-8', 'location': ''} loop={'error': '-40'} |
| H-48 | P1 | URL 解析 | PASS | target_seen='/request?x=1&y=2' expected='/request?x=1&y=2' |
| IOP-05 | P0 | curl 作客户端打 uvpp 服务端 | PASS | rc=0 first_line=['HTTP/1.1 200 OK'] |
| H-23 | P1 | idle 超时 | PASS | closed=True elapsed=0.300s |
| H-06 | P0 | 慢速头部 | PASS | connection_closed_during_slow_head=True |
| S-01 | P0 | 证书校验失败必须报错 | PASS | result={'error': '-71'} rc=2 |
| T-07 | P0 | wss 与 ws 行为一致 | PARTIAL | https GET result={'status': '200', 'body_len': '11', 'redirects': '0', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': 'text/plain;', 'charset': 'utf-8', 'location': ''}; wss handshake/frame parity pending |
| S-02 | P0 | 禁止静默降级明文 | PASS | https->plain result={'error': '-71'} rc=2 |
| S-04 | P0 | ALPN 协商 | PASS | negotiated_h2=False alpn_lines=[] |
| IOP-10 | P0 | openssl s_client | PASS | tls13_handshake=True |
| T-09 | P0 | 版本矩阵 | PARTIAL | TLS1.3 basic GET=True; TLS1.2 handshake=True; full H-group not yet rerun per version |
| S-03 | P0 | H 组全量复跑 | BLOCKED | first pass only; full H-group over TLS pending |
| S-14 | P0 | 明密文 diff 报告 | BLOCKED | first pass only; requires complete S-03 matrix |
| H-57 | P0 | Range 与 Encoding 冲突 | PASS | status=200 content_encoding_gzip=True |
| H-50 | P1 | IPv6 字面量 URL | FAIL | result={'error': '-3008'} rc=2 |

## 本轮结论

- P0 已执行 60 项，PASS 35 项，FAIL/PARTIAL/BLOCKED 25 项。
- 未达到 L1：P0 仍有失败项；本轮明确不能声明 HTTP/1.1/WebSocket 已支持。
- P0 未通过/未完成条目：H-01、H-02、H-12、H-13、X-01、X-02、X-05、X-06、H-21、H-22、H-54、H-51、X-10、X-12、H-25、H-26、H-27、H-28、H-31、W-05、H-18、T-07、T-09、S-03、S-14
- 本轮未覆盖的 P0 子项：H-20、H-51 客户端半关闭驱动、S-05（TLS close_notify 后 length-until-close）、T-07 WSS 对等、T-09 全量版本双跑、R-01、IOP-01、IOP-06、IOP-08。

## 证据日志

```
[H-01] FAIL: status=200 closed=False
[H-02] FAIL: status=200 closed=False
[H-03] PASS: HTTX=400, FOO=405
[H-04] PASS: status=431 closed=True
[H-05] PASS: status=431 closed=True
[H-07] PASS: status=400
[H-08] PASS: status=200 raw_body_tail=b'hello'
[H-11] PASS: status=200 body=b'hello'
[H-12] FAIL: parse_status=200; Request has no trailers accessor, business cannot read trailer
[H-13] FAIL: status=200 closed=False
[X-01] FAIL: status=200 closed=False
[X-02] FAIL: status=200 closed=False
[H-46] PASS: status=400 closed=True
[X-03] PASS: status=400 closed=True
[X-04] PASS: status=400 closed=True
[X-05] FAIL: chunked, identity->400/closed=True; identity, chunked->200/closed=False
[X-06] FAIL: statuses=[400, 200, 400]
[X-07] PASS: status=400 closed=True
[H-65] FAIL: status=200
[H-16] PASS: 204: first=204 body=b'' next=200; 304: first=304 body=b'' next=200
[H-17] PASS: HEAD=200 cl=5 body=b'' next=200
[H-19] PASS: first=200 second=200 body2=b'one two three\n'
[H-21] FAIL: status=200 closed=False
[H-22] FAIL: default=200/closed=False; keepalive=200/closed=False/next=200
[H-54] FAIL: 404: status=404 closed=False; 500: status=500 closed=False
[H-53] PASS: first=200 second=200
[H-52] PASS: status=200 bytes=111 closed=True
[H-51] BLOCKED: needs uvpp http::Client half-close driver; not exercised by audit client
[H-62] PASS: responses=[(200, 11), (200, 11), (200, 11)] closed=False
[H-69] FAIL: status=0 injected=False closed=False (clean 4xx/5xx or close required)
[X-10] FAIL: status=0 injected=False closed=False (clean 4xx/5xx or close required)
[X-11] PASS: status=404 reflected=False
[X-12] FAIL: status=0 closed=False
[H-25] FAIL: status=200 expected=206; http::Server has no Range handling
[H-26] FAIL: status=200 expected=206; http::Server has no Range handling
[H-27] FAIL: status=200 expected=206; http::Server has no Range handling
[H-28] FAIL: status=200 expected=416; http::Server has no Range handling
[H-29] FAIL: status=200 expected=206; http::Server has no Range handling
[H-31] FAIL: status=200; server neither emits ETag nor evaluates If-None-Match
[H-32] FAIL: status=200
[H-33] FAIL: no policy/helper for Cache-Control/Expires/Age/Vary; raw response only carries handler headers
[H-41] PASS: [('PUT', 200, b'PUT:'), ('PATCH', 200, b'PATCH:'), ('DELETE', 200, b'DELETE:'), ('OPTIONS', 200, b'OPTIONS:'), ('TRACE', 200, b'TRACE:')]
[W-24] PASS: status=101 accept=MhCIBIn+r7DB3MsYxyvyYYV25Ns= expected=MhCIBIn+r7DB3MsYxyvyYYV25Ns= headers={'upgrade': 'websocket', 'connection': 'Upgrade'}
[W-02] PASS: accept=MhCIBIn+r7DB3MsYxyvyYYV25Ns= expected=MhCIBIn+r7DB3MsYxyvyYYV25Ns=
[W-07] PASS: masked=False opcode=1 payload=b'hello'
[W-09] PASS: opcode=1 payload=b'hello' fin=True
[W-13] PASS: close_reply=True socket_closed=True
[W-06] PASS: opcode=8 payload=b'\x03\xea'
[W-16] PASS: opcode=8 payload=b'\x03\xef'
[W-30] PASS: opcode=8 payload=b'\x03\xea'
[W-01] FAIL: statuses={'missing-upgrade': 404, 'missing-connection': 404, 'bad-version': 400}
[W-25] PASS: status=400
[W-05] BLOCKED: requires uvpp::ws::Client frame-capture driver; server-side echo does not prove client masking
[H-09] PASS: result={'status': '200', 'body_len': '2', 'redirects': '0', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': '', 'location': ''} err=''
[H-10] PASS: extra-bytes result={'status': '200', 'body_len': '5', 'redirects': '0', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': '', 'location': ''}
[H-14] PASS: result={'status': '200', 'body_len': '3', 'redirects': '0', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': '', 'location': ''} err=''
[H-15] PASS: result={'error': '-71'} rc=2
[H-18] FAIL: result={'error': '-71'}
[H-16-client-204] PASS: result={'status': '204', 'body_len': '0', 'redirects': '0', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': '', 'location': ''}
[H-17-client] PASS: result={'status': '200', 'body_len': '0', 'redirects': '0', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': 'text/plain', 'location': ''}
[H-42] PASS: 303 POST->GET->status=200 body='GET:' redirects=1; 307 preserve->status=200 body='POST:abc' redirects=1; 308 preserve->status=200 body='POST:abc' redirects=1; 301 POST->GET->status=200 body='GET:' redirects=1; 302 POST->GET->status=200 body='GET:' redirects=1
[H-43] PASS: relative={'status': '200', 'body_len': '11', 'redirects': '1', 'reused': '1', 'decoded': '0', 'encoding': '', 'content_type': 'text/plain;', 'charset': 'utf-8', 'location': ''} loop={'error': '-40'}
[H-48] PASS: target_seen='/request?x=1&y=2' expected='/request?x=1&y=2'
[IOP-05] PASS: rc=0 first_line=['HTTP/1.1 200 OK']
[H-23] PASS: closed=True elapsed=0.300s
[H-06] PASS: connection_closed_during_slow_head=True
[S-01] PASS: result={'error': '-71'} rc=2
[T-07] PARTIAL: https GET result={'status': '200', 'body_len': '11', 'redirects': '0', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': 'text/plain;', 'charset': 'utf-8', 'location': ''}; wss handshake/frame parity pending
[S-02] PASS: https->plain result={'error': '-71'} rc=2
[S-04] PASS: negotiated_h2=False alpn_lines=[]
[IOP-10] PASS: tls13_handshake=True
[T-09] PARTIAL: TLS1.3 basic GET=True; TLS1.2 handshake=True; full H-group not yet rerun per version
[S-03] BLOCKED: first pass only; full H-group over TLS pending
[S-14] BLOCKED: first pass only; requires complete S-03 matrix
[H-57] PASS: status=200 content_encoding_gzip=True
[H-50] FAIL: result={'error': '-3008'} rc=2
```

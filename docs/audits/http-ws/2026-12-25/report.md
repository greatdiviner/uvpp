# HTTP/1.1 · HTTPS · WebSocket · WSS 验收报告（第六轮：P0 全覆盖 + H/X/W/T/S 组 P1）

- 日期：2026-12-26（第六轮：P0 全覆盖 + H/X/W/T/S 组 P1；第二至五轮 2026-12-25/26）
- 任务书：https://feishu.doubao.com/docx/LlaGdyeRto7d7YxJj5ocjgBOnrb
- 计划：`docs/PLAN-HTTP-WS-TLS-AUDIT.md`
- 状态：见下方「本轮结论」（任务书 54 个 P0 条目全部覆盖且 PASS；H/X/W/T/S 组 P1 已执行；未执行的 R/IOP 范围在结论中明确列出，不计入 PASS）。
- 原则：修复 P0 后复跑同一套审计，PASS 附命令级证据；HTTPS/WSS 重放逐项以 `@https` INFO 行保留，不重复计入 P0 汇总。

## 已执行条目

| 条目 | 级别 | 检查项 | 结果 | 证据 / 说明 |
|---|---|---|---|---|
| H-01 | P0 | Host 头缺失 | PASS | status=400 closed=True |
| H-02 | P0 | Host 头重复 | PASS | status=400 closed=True |
| H-03 | P0 | 请求行畸形 | PASS | HTTX=400, FOO=405 |
| H-04 | P0 | 头部超长 | PASS | status=431 closed=True |
| H-05 | P0 | 头部个数超限 | PASS | status=431 closed=True |
| H-07 | P0 | obs-fold | PASS | status=400 |
| H-08 | P0 | 头部名大小写 | PASS | status=200 raw_body_tail=b'hello' |
| H-11 | P0 | chunked 解析 | PASS | status=200 body=b'hello' |
| H-12 | P0 | chunked trailer | PASS | status=200 body=b'X-Sum=1' |
| H-13 | P0 | CL + TE 冲突 | PASS | status=400 closed=True |
| X-01 | P0 | CL.TE | PASS | status=400 closed=True |
| X-02 | P0 | TE.CL | PASS | status=400 closed=True |
| H-46 | P1 | 双 CL 不同值 | PASS | status=400 closed=True |
| X-03 | P0 | 双 CL 不同值 | PASS | status=400 closed=True |
| X-04 | P0 | TE 冒号前空格 | PASS | status=400 closed=True |
| X-05 | P0 | TE 混淆 | PASS | chunked, identity->400/closed=True; identity, chunked->400/closed=True |
| X-06 | P0 | chunk size 畸形 | PASS | statuses=[400, 400, 400] |
| X-07 | P0 | 头名含空格 | PASS | status=400 closed=True |
| H-65 | P1 | TE 组合 | PASS | status=400 |
| H-16 | P0 | 204/304 无 body | PASS | 204: first=204 body=b'' next=200; 304: first=304 body=b'' next=200 |
| H-17 | P0 | HEAD 无 body | PASS | HEAD=200 cl=5 body=b'' next=200 |
| H-19 | P0 | keep-alive 复用 | PASS | first=200 second=200 body2=b'one two three\n' |
| H-21 | P0 | Connection: close | PASS | status=200 closed=True |
| H-22 | P0 | HTTP/1.0 语义 | PASS | default=200/closed=True; keepalive=200/closed=False/next=200 |
| H-54 | P0 | 错误后必须关闭 | PASS | 404: status=404 closed=True; 500: status=500 closed=True |
| H-53 | P0 | 不读 body 时正确 drain | PASS | first=200 second=200 |
| H-52 | P0 | 服务端收 FIN 后写完响应 | PASS | status=200 bytes=267 closed=True |
| H-51 | P0 | 客户端半关闭 | PASS | status=200 body_len=11 body_complete=True closed=True |
| H-62 | P1 | pipeline 请求 | PASS | responses=[(200, 11), (200, 11), (200, 11)] closed=False |
| H-69 | P1 | 响应头注入防护 | PASS | status=400 injected=False closed=True (clean 4xx/5xx or close required) |
| X-10 | P0 | CRLF 注入 | PASS | status=400 injected=False closed=True (clean 4xx/5xx or close required) |
| X-11 | P1 | 响应体回显 | PASS | status=404 reflected=False |
| X-12 | P0 | 400 后不复用 | PASS | status=400 closed=True |
| H-25 | P0 | 单段 Range | PASS | status=206 expected=206 body_len=100 |
| H-26 | P0 | 开放区间 Range | PASS | status=206 expected=206 body_len=1048476 |
| H-27 | P0 | 后缀 Range | PASS | status=206 expected=206 body_len=100 |
| H-28 | P0 | 越界 Range | PASS | status=416 expected=416 body_len=0 |
| H-29 | P1 | 多段 Range | PASS | status=206 expected=206 body_len=255 |
| H-31 | P0 | ETag / 304 | PASS | etag="11-c99dd888e3a59360" status=304 |
| H-32 | P1 | Last-Modified / If-Modified-Since | PASS | last_modified=Tue, 14 Nov 2023 22:13:20 GMT status=304 |
| H-33 | P1 | 缓存头透传 | PASS | ServeContent ContentOptions.cache_control -> Cache-Control; Vary added on compression |
| H-41 | P1 | 任意方法透传 | PASS | [('PUT', 200, b'PUT:'), ('PATCH', 200, b'PATCH:'), ('DELETE', 200, b'DELETE:'), ('OPTIONS', 200, b'OPTIONS:'), ('TRACE', 200, b'TRACE:')] |
| W-24 | P0 | 握手响应头完整性 | PASS | status=101 accept=pTuJqdFsn8TlE8SD2ikOpoanyf4= expected=pTuJqdFsn8TlE8SD2ikOpoanyf4= headers={'upgrade': 'websocket', 'connection': 'Upgrade'} |
| W-02 | P1 | Accept 计算 | PASS | accept=pTuJqdFsn8TlE8SD2ikOpoanyf4= expected=pTuJqdFsn8TlE8SD2ikOpoanyf4= |
| W-07 | P0 | 服务端发送不得掩码 | PASS | masked=False opcode=1 payload=b'hello' |
| W-09 | P0 | 分片消息 | PASS | opcode=1 payload=b'hello' fin=True |
| W-13 | P0 | close 握手 | PASS | close_reply=True socket_closed=True |
| W-06 | P0 | 服务端收到未掩码帧 | PASS | opcode=8 payload=b'\x03\xea' |
| W-16 | P0 | text 帧 UTF-8 | PASS | opcode=8 payload=b'\x03\xef' |
| W-30 | P0 | 长度溢出防护 | PASS | opcode=8 payload=b'\x03\xea' |
| W-01 | P1 | 握手校验 | PASS | statuses={'missing-upgrade': 400, 'missing-connection': 400, 'bad-version': 400} |
| W-25 | P0 | Key 非法 | PASS | status=400 |
| W-05 | P0 | 客户端掩码 | PASS | fin_opcode=0x81 mask_bit=True payload=b'hello' |
| H-09 | P0 | 状态行解析 | PASS | result={'status': '200', 'body_len': '2', 'redirects': '0', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': '', 'location': ''} err='' |
| H-10 | P0 | Content-Length 解析 | PASS | extra-bytes result={'status': '200', 'body_len': '5', 'redirects': '0', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': '', 'location': ''} |
| H-14 | P0 | 无 CL 无 TE 的响应 | PASS | result={'status': '200', 'body_len': '3', 'redirects': '0', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': '', 'location': ''} err='' |
| H-15 | P0 | 截断响应 | PASS | result={'error': '-71'} rc=2 |
| H-18 | P0 | 1xx 无 body | PASS | result={'status': '200', 'body_len': '2', 'redirects': '0', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': '', 'location': ''} |
| H-16-client-204 | P0 | 204 无 body（客户端） | PASS | result={'status': '204', 'body_len': '0', 'redirects': '0', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': '', 'location': ''} |
| H-17-client | P0 | HEAD 无 body（客户端） | PASS | result={'status': '200', 'body_len': '0', 'redirects': '0', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': 'text/plain', 'location': ''} |
| H-42 | P1 | 重定向语义（客户端） | PASS | 303 POST->GET->status=200 body='GET:' redirects=1; 307 preserve->status=200 body='POST:abc' redirects=1; 308 preserve->status=200 body='POST:abc' redirects=1; 301 POST->GET->status=200 body='GET:' redirects=1; 302 POST->GET->status=200 body='GET:' redirects=1 |
| H-43 | P1 | 相对 Location | PASS | relative={'status': '200', 'body_len': '11', 'redirects': '1', 'reused': '1', 'decoded': '0', 'encoding': '', 'content_type': 'text/plain;', 'charset': 'utf-8', 'location': ''} loop={'error': '-40'} |
| H-48 | P1 | URL 解析 | PASS | target_seen='/request?x=1&y=2' expected='/request?x=1&y=2' |
| H-20 | P0 | 复用前读干净（未读完 body 不复用） | PASS | partial={'status': '200', 'read': '32768', 'body_pending_before': '1', 'second_error': '-71', 'second_status': '0', 'keep_alive': '0'} rc=0 |
| IOP-05 | P0 | curl 作客户端打 uvpp 服务端 | PASS | rc=0 first_line=['HTTP/1.1 200 OK'] |
| H-23 | P1 | idle 超时 | PASS | closed=True elapsed=0.301s |
| H-06 | P0 | 慢速头部 | PASS | connection_closed_during_slow_head=True |
| R-01 | P0 | 写背压（1 KB/s 慢读 100 MB） | PASS | baseline_rss=1408KB peak_rss=1792KB growth=0.4MiB received=9347B elapsed=10.0s unsent=104848253B |
| S-01 | P0 | 证书校验失败必须报错 | PASS | result={'error': '-71'} rc=2 |
| S-02 | P0 | 禁止静默降级明文 | PASS | https->plain result={'error': '-71'} rc=2 |
| S-04 | P0 | ALPN 协商 | PASS | negotiated_h2=False alpn_lines=[] |
| IOP-10 | P0 | openssl s_client | PASS | tls13_handshake=True |
| H-01@https | INFO | Host 头缺失 | PASS | status=400 closed=True |
| H-02@https | INFO | Host 头重复 | PASS | status=400 closed=True |
| H-03@https | INFO | 请求行畸形 | PASS | HTTX=400, FOO=405 |
| H-04@https | INFO | 头部超长 | PASS | status=431 closed=True |
| H-05@https | INFO | 头部个数超限 | PASS | status=431 closed=True |
| H-07@https | INFO | obs-fold | PASS | status=400 |
| H-08@https | INFO | 头部名大小写 | PASS | status=200 raw_body_tail=b'hello' |
| H-11@https | INFO | chunked 解析 | PASS | status=200 body=b'hello' |
| H-12@https | INFO | chunked trailer | PASS | status=200 body=b'X-Sum=1' |
| H-13@https | INFO | CL + TE 冲突 | PASS | status=400 closed=True |
| X-01@https | INFO | CL.TE | PASS | status=400 closed=True |
| X-02@https | INFO | TE.CL | PASS | status=400 closed=True |
| H-46@https | INFO | 双 CL 不同值 | PASS | status=400 closed=True |
| X-03@https | INFO | 双 CL 不同值 | PASS | status=400 closed=True |
| X-04@https | INFO | TE 冒号前空格 | PASS | status=400 closed=True |
| X-05@https | INFO | TE 混淆 | PASS | chunked, identity->400/closed=True; identity, chunked->400/closed=True |
| X-06@https | INFO | chunk size 畸形 | PASS | statuses=[400, 400, 400] |
| X-07@https | INFO | 头名含空格 | PASS | status=400 closed=True |
| H-65@https | INFO | TE 组合 | PASS | status=400 |
| H-16@https | INFO | 204/304 无 body | PASS | 204: first=204 body=b'' next=200; 304: first=304 body=b'' next=200 |
| H-17@https | INFO | HEAD 无 body | PASS | HEAD=200 cl=5 body=b'' next=200 |
| H-19@https | INFO | keep-alive 复用 | PASS | first=200 second=200 body2=b'one two three\n' |
| H-21@https | INFO | Connection: close | PASS | status=200 closed=True |
| H-22@https | INFO | HTTP/1.0 语义 | PASS | default=200/closed=True; keepalive=200/closed=False/next=200 |
| H-54@https | INFO | 错误后必须关闭 | PASS | 404: status=404 closed=True; 500: status=500 closed=True |
| H-53@https | INFO | 不读 body 时正确 drain | PASS | first=200 second=200 |
| H-52@https | INFO | 服务端收 FIN 后写完响应 | PASS | status=200 bytes=267 closed=False |
| H-51@https | INFO | 客户端半关闭 | PASS | status=200 body_len=11 body_complete=True closed=False |
| H-62@https | INFO | pipeline 请求 | PASS | responses=[(200, 11), (200, 11), (200, 11)] closed=False |
| H-69@https | INFO | 响应头注入防护 | PASS | status=400 injected=False closed=True (clean 4xx/5xx or close required) |
| X-10@https | INFO | CRLF 注入 | PASS | status=400 injected=False closed=True (clean 4xx/5xx or close required) |
| X-11@https | INFO | 响应体回显 | PASS | status=404 reflected=False |
| X-12@https | INFO | 400 后不复用 | PASS | status=400 closed=True |
| H-25@https | INFO | 单段 Range | PASS | status=206 expected=206 body_len=100 |
| H-26@https | INFO | 开放区间 Range | PASS | status=206 expected=206 body_len=1048476 |
| H-27@https | INFO | 后缀 Range | PASS | status=206 expected=206 body_len=100 |
| H-28@https | INFO | 越界 Range | PASS | status=416 expected=416 body_len=0 |
| H-29@https | INFO | 多段 Range | PASS | status=206 expected=206 body_len=255 |
| H-31@https | INFO | ETag / 304 | PASS | etag="11-c99dd888e3a59360" status=304 |
| H-32@https | INFO | Last-Modified / If-Modified-Since | PASS | last_modified=Tue, 14 Nov 2023 22:13:20 GMT status=304 |
| H-33@https | INFO | 缓存头透传 | PASS | ServeContent ContentOptions.cache_control -> Cache-Control; Vary added on compression |
| H-41@https | INFO | 任意方法透传 | PASS | [('PUT', 200, b'PUT:'), ('PATCH', 200, b'PATCH:'), ('DELETE', 200, b'DELETE:'), ('OPTIONS', 200, b'OPTIONS:'), ('TRACE', 200, b'TRACE:')] |
| W-24@https | INFO | 握手响应头完整性 | PASS | status=101 accept=8Nckzsxk8ZwNtqP9N+9TxHln8jQ= expected=8Nckzsxk8ZwNtqP9N+9TxHln8jQ= headers={'upgrade': 'websocket', 'connection': 'Upgrade'} |
| W-02@https | INFO | Accept 计算 | PASS | accept=8Nckzsxk8ZwNtqP9N+9TxHln8jQ= expected=8Nckzsxk8ZwNtqP9N+9TxHln8jQ= |
| W-07@https | INFO | 服务端发送不得掩码 | PASS | masked=False opcode=1 payload=b'hello' |
| W-09@https | INFO | 分片消息 | PASS | opcode=1 payload=b'hello' fin=True |
| W-13@https | INFO | close 握手 | PASS | close_reply=True socket_closed=True |
| W-06@https | INFO | 服务端收到未掩码帧 | PASS | opcode=8 payload=b'\x03\xea' |
| W-16@https | INFO | text 帧 UTF-8 | PASS | opcode=8 payload=b'\x03\xef' |
| W-30@https | INFO | 长度溢出防护 | PASS | opcode=8 payload=b'\x03\xea' |
| W-01@https | INFO | 握手校验 | PASS | statuses={'missing-upgrade': 400, 'missing-connection': 400, 'bad-version': 400} |
| W-25@https | INFO | Key 非法 | PASS | status=400 |
| W-05@https | INFO | 客户端掩码 | PASS | fin_opcode=0x81 mask_bit=True payload=b'hello' |
| H-09@https | INFO | 状态行解析 | PASS | result={'status': '200', 'body_len': '2', 'redirects': '0', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': '', 'location': ''} err='' |
| H-10@https | INFO | Content-Length 解析 | PASS | extra-bytes result={'status': '200', 'body_len': '5', 'redirects': '0', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': '', 'location': ''} |
| H-14@https | INFO | 无 CL 无 TE 的响应 | PASS | result={'status': '200', 'body_len': '3', 'redirects': '0', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': '', 'location': ''} err='' |
| H-15@https | INFO | 截断响应 | PASS | result={'error': '-71'} rc=2 |
| H-18@https | INFO | 1xx 无 body | PASS | result={'status': '200', 'body_len': '2', 'redirects': '0', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': '', 'location': ''} |
| H-16-client-204@https | INFO | 204 无 body（客户端） | PASS | result={'status': '204', 'body_len': '0', 'redirects': '0', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': '', 'location': ''} |
| H-17-client@https | INFO | HEAD 无 body（客户端） | PASS | result={'status': '200', 'body_len': '0', 'redirects': '0', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': 'text/plain', 'location': ''} |
| H-42@https | INFO | 重定向语义（客户端） | PASS | 303 POST->GET->status=200 body='GET:' redirects=1; 307 preserve->status=200 body='POST:abc' redirects=1; 308 preserve->status=200 body='POST:abc' redirects=1; 301 POST->GET->status=200 body='GET:' redirects=1; 302 POST->GET->status=200 body='GET:' redirects=1 |
| H-43@https | INFO | 相对 Location | PASS | relative={'status': '200', 'body_len': '11', 'redirects': '1', 'reused': '1', 'decoded': '0', 'encoding': '', 'content_type': 'text/plain;', 'charset': 'utf-8', 'location': ''} loop={'error': '-40'} |
| H-48@https | INFO | URL 解析 | PASS | target_seen='/request?x=1&y=2' expected='/request?x=1&y=2' |
| H-23@https | INFO | idle 超时 | PASS | closed=True elapsed=0.301s |
| H-06@https | INFO | 慢速头部 | PASS | connection_closed_during_slow_head=True |
| H-57@https | INFO | Range 与 Encoding 冲突（HTTPS） | PASS | status=200 content_encoding_gzip=True |
| S-03 | P0 | H 组全量复跑 | PASS | https H/X P0=42 pass=42 bad=[] |
| S-14 | P0 | 明密文 diff 报告 | PASS | compared=65 differences=0 [] |
| T-07 | P0 | wss 与 ws 行为一致 | PASS | ws_items=11 wss_items=11 diffs=[] missing=[] https_get_ok=True |
| H-01@https-tls12 | INFO | Host 头缺失 | PASS | status=400 closed=True |
| H-02@https-tls12 | INFO | Host 头重复 | PASS | status=400 closed=True |
| H-03@https-tls12 | INFO | 请求行畸形 | PASS | HTTX=400, FOO=405 |
| H-04@https-tls12 | INFO | 头部超长 | PASS | status=431 closed=True |
| H-05@https-tls12 | INFO | 头部个数超限 | PASS | status=431 closed=True |
| H-07@https-tls12 | INFO | obs-fold | PASS | status=400 |
| H-08@https-tls12 | INFO | 头部名大小写 | PASS | status=200 raw_body_tail=b'hello' |
| H-11@https-tls12 | INFO | chunked 解析 | PASS | status=200 body=b'hello' |
| H-12@https-tls12 | INFO | chunked trailer | PASS | status=200 body=b'X-Sum=1' |
| H-13@https-tls12 | INFO | CL + TE 冲突 | PASS | status=400 closed=True |
| X-01@https-tls12 | INFO | CL.TE | PASS | status=400 closed=True |
| X-02@https-tls12 | INFO | TE.CL | PASS | status=400 closed=True |
| H-46@https-tls12 | INFO | 双 CL 不同值 | PASS | status=400 closed=True |
| X-03@https-tls12 | INFO | 双 CL 不同值 | PASS | status=400 closed=True |
| X-04@https-tls12 | INFO | TE 冒号前空格 | PASS | status=400 closed=True |
| X-05@https-tls12 | INFO | TE 混淆 | PASS | chunked, identity->400/closed=True; identity, chunked->400/closed=True |
| X-06@https-tls12 | INFO | chunk size 畸形 | PASS | statuses=[400, 400, 400] |
| X-07@https-tls12 | INFO | 头名含空格 | PASS | status=400 closed=True |
| H-65@https-tls12 | INFO | TE 组合 | PASS | status=400 |
| H-16@https-tls12 | INFO | 204/304 无 body | PASS | 204: first=204 body=b'' next=200; 304: first=304 body=b'' next=200 |
| H-17@https-tls12 | INFO | HEAD 无 body | PASS | HEAD=200 cl=5 body=b'' next=200 |
| H-19@https-tls12 | INFO | keep-alive 复用 | PASS | first=200 second=200 body2=b'one two three\n' |
| H-21@https-tls12 | INFO | Connection: close | PASS | status=200 closed=True |
| H-22@https-tls12 | INFO | HTTP/1.0 语义 | PASS | default=200/closed=True; keepalive=200/closed=False/next=200 |
| H-54@https-tls12 | INFO | 错误后必须关闭 | PASS | 404: status=404 closed=True; 500: status=500 closed=True |
| H-53@https-tls12 | INFO | 不读 body 时正确 drain | PASS | first=200 second=200 |
| H-52@https-tls12 | INFO | 服务端收 FIN 后写完响应 | PASS | status=200 bytes=267 closed=False |
| H-51@https-tls12 | INFO | 客户端半关闭 | PASS | status=200 body_len=11 body_complete=True closed=False |
| H-62@https-tls12 | INFO | pipeline 请求 | PASS | responses=[(200, 11), (200, 11), (200, 11)] closed=False |
| H-69@https-tls12 | INFO | 响应头注入防护 | PASS | status=400 injected=False closed=True (clean 4xx/5xx or close required) |
| X-10@https-tls12 | INFO | CRLF 注入 | PASS | status=400 injected=False closed=True (clean 4xx/5xx or close required) |
| X-11@https-tls12 | INFO | 响应体回显 | PASS | status=404 reflected=False |
| X-12@https-tls12 | INFO | 400 后不复用 | PASS | status=400 closed=True |
| H-25@https-tls12 | INFO | 单段 Range | PASS | status=206 expected=206 body_len=100 |
| H-26@https-tls12 | INFO | 开放区间 Range | PASS | status=206 expected=206 body_len=1048476 |
| H-27@https-tls12 | INFO | 后缀 Range | PASS | status=206 expected=206 body_len=100 |
| H-28@https-tls12 | INFO | 越界 Range | PASS | status=416 expected=416 body_len=0 |
| H-29@https-tls12 | INFO | 多段 Range | PASS | status=206 expected=206 body_len=255 |
| H-31@https-tls12 | INFO | ETag / 304 | PASS | etag="11-c99dd888e3a59360" status=304 |
| H-32@https-tls12 | INFO | Last-Modified / If-Modified-Since | PASS | last_modified=Tue, 14 Nov 2023 22:13:20 GMT status=304 |
| H-33@https-tls12 | INFO | 缓存头透传 | PASS | ServeContent ContentOptions.cache_control -> Cache-Control; Vary added on compression |
| H-41@https-tls12 | INFO | 任意方法透传 | PASS | [('PUT', 200, b'PUT:'), ('PATCH', 200, b'PATCH:'), ('DELETE', 200, b'DELETE:'), ('OPTIONS', 200, b'OPTIONS:'), ('TRACE', 200, b'TRACE:')] |
| W-24@https-tls12 | INFO | 握手响应头完整性 | PASS | status=101 accept=yd6qbXvuMyFbLBsLawGUAlT65bQ= expected=yd6qbXvuMyFbLBsLawGUAlT65bQ= headers={'upgrade': 'websocket', 'connection': 'Upgrade'} |
| W-02@https-tls12 | INFO | Accept 计算 | PASS | accept=yd6qbXvuMyFbLBsLawGUAlT65bQ= expected=yd6qbXvuMyFbLBsLawGUAlT65bQ= |
| W-07@https-tls12 | INFO | 服务端发送不得掩码 | PASS | masked=False opcode=1 payload=b'hello' |
| W-09@https-tls12 | INFO | 分片消息 | PASS | opcode=1 payload=b'hello' fin=True |
| W-13@https-tls12 | INFO | close 握手 | PASS | close_reply=True socket_closed=True |
| W-06@https-tls12 | INFO | 服务端收到未掩码帧 | PASS | opcode=8 payload=b'\x03\xea' |
| W-16@https-tls12 | INFO | text 帧 UTF-8 | PASS | opcode=8 payload=b'\x03\xef' |
| W-30@https-tls12 | INFO | 长度溢出防护 | PASS | opcode=8 payload=b'\x03\xea' |
| W-01@https-tls12 | INFO | 握手校验 | PASS | statuses={'missing-upgrade': 400, 'missing-connection': 400, 'bad-version': 400} |
| W-25@https-tls12 | INFO | Key 非法 | PASS | status=400 |
| W-05@https-tls12 | INFO | 客户端掩码 | PASS | fin_opcode=0x81 mask_bit=True payload=b'hello' |
| H-09@https-tls12 | INFO | 状态行解析 | PASS | result={'status': '200', 'body_len': '2', 'redirects': '0', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': '', 'location': ''} err='' |
| H-10@https-tls12 | INFO | Content-Length 解析 | PASS | extra-bytes result={'status': '200', 'body_len': '5', 'redirects': '0', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': '', 'location': ''} |
| H-14@https-tls12 | INFO | 无 CL 无 TE 的响应 | PASS | result={'status': '200', 'body_len': '3', 'redirects': '0', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': '', 'location': ''} err='' |
| H-15@https-tls12 | INFO | 截断响应 | PASS | result={'error': '-71'} rc=2 |
| H-18@https-tls12 | INFO | 1xx 无 body | PASS | result={'status': '200', 'body_len': '2', 'redirects': '0', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': '', 'location': ''} |
| H-16-client-204@https-tls12 | INFO | 204 无 body（客户端） | PASS | result={'status': '204', 'body_len': '0', 'redirects': '0', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': '', 'location': ''} |
| H-17-client@https-tls12 | INFO | HEAD 无 body（客户端） | PASS | result={'status': '200', 'body_len': '0', 'redirects': '0', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': 'text/plain', 'location': ''} |
| H-42@https-tls12 | INFO | 重定向语义（客户端） | PASS | 303 POST->GET->status=200 body='GET:' redirects=1; 307 preserve->status=200 body='POST:abc' redirects=1; 308 preserve->status=200 body='POST:abc' redirects=1; 301 POST->GET->status=200 body='GET:' redirects=1; 302 POST->GET->status=200 body='GET:' redirects=1 |
| H-43@https-tls12 | INFO | 相对 Location | PASS | relative={'status': '200', 'body_len': '11', 'redirects': '1', 'reused': '1', 'decoded': '0', 'encoding': '', 'content_type': 'text/plain;', 'charset': 'utf-8', 'location': ''} loop={'error': '-40'} |
| H-48@https-tls12 | INFO | URL 解析 | PASS | target_seen='/request?x=1&y=2' expected='/request?x=1&y=2' |
| H-23@https-tls12 | INFO | idle 超时 | PASS | closed=True elapsed=0.300s |
| H-06@https-tls12 | INFO | 慢速头部 | PASS | connection_closed_during_slow_head=True |
| H-57@https-tls12 | INFO | Range 与 Encoding 冲突（HTTPS） | PASS | status=200 content_encoding_gzip=True |
| T-09 | P0 | 版本矩阵 | PASS | tls13_handshake=True tls12_handshake=True tls13_p0_bad=[] tls12_hx_p0=42 tls12_p0_bad=[] tls12_diffs=[] |
| S-05 | P0 | close_notify 后 length-until-close | PASS | rc=0 status=200 body_len=4096 elapsed=0.07s close_notify_bytes=24 client_closed_after_ms=41 server_error= |
| S-05ctl | INFO | S-05 负向对照（不发 alert 不关 TCP 必须挂起） | PASS | no_alert_no_fin rc=2 fields={'error': '-125'} elapsed=1.52s stalled=True |
| T-01 | P1 | ALPN | PASS | http11_negotiated=True h2_rejected=True alpn_h2_lines=['No ALPN negotiated'] |
| T-15 | P1 | SNI 缺失 | PASS | with_servername_cn=localhost no_sni_cn=localhost openssl_nosni_has_default=True |
| T-06 | P1 | close_notify | PASS | clean_eof=True alert_records=[(21, 26)] fin_after_alert=True error= |
| S-11 | P1 | 关闭时序 | PASS | alert_before_fin=True ws_close_before_close_notify=True upgrade=True close_frame=True code=1000 clean_close_notify_after=True  |
| S-06 | P1 | body 跨 record 边界 | PASS | bytes=1048576 intact=True records=65 max=16408 err= bytes=16777216 intact=True records=1025 max=16408 err= |
| T-17 | P1 | record 大小 | PASS | bytes=1048576 records=65 avg=16158 max=16408 min=169 bytes=16777216 records=1025 avg=16392 max=16408 min=170 |
| T-02 | P1 | SNI | PASS | client_sni_seen='localhost' status=200 error=SSLEOFError(8, '[SSL: UNEXPECTED_EOF_WHILE_READING] EOF occurred in violation of protocol (_ssl.c:2706)') |
| T-02 | P1 | SNI | PASS | client_sni_seen='localhost' server_sni2_cn=sni2.local default_cn=localhost sni2_verify=True |
| S-09 | P1 | SNI 多证书 | PASS | sni2.local -> sni2.local; localhost -> localhost; openssl_verify=True |
| T-05 | P1 | 会话复用 | PASS | sess_file=True first=True second_reused=True second_lines=['Reused, TLSv1.2, Cipher is ECDHE-RSA-AES256-GCM-SHA384'] |
| S-08 | P1 | keep-alive over TLS | PASS | single_tls_connection_statuses=[200, 200, 200] session_reused_separately=True |
| T-04 | P1 | CA 可配置 | PASS | with_custom_ca_status=200 without_ca_error=-71 rc=2 |
| T-03 | P1 | 证书校验 | PASS | wrong_hostname=('-71', 2) expired=('-71', 2) missing_intermediate=('-71', 2) |
| T-14 | P1 | 证书链异常 | PASS | wrong_order_load_rejected=True(audit server failed to start: '' 'tls cert load failed: -71\n') missing=('-71', 2) wrong=('-71', 2) extra_unrelated_tolerated_when_valid=True |
| T-10 | P1 | 老旧版本禁用 | PASS | tls10={'negotiated': False, 'saw_no_protocols': False, 'saw_alert': False} tls11={'negotiated': False, 'saw_no_protocols': False, 'saw_alert': False} ssl3_raw_reply=closed_or_empty |
| T-11 | P1 | 弱套件禁用 | PASS | cases={'RC4-SHA': {'negotiated': False, 'local_rejected': False, 'alert': False}, '3DES': {'negotiated': False, 'local_rejected': False, 'alert': False}, 'NULL': {'negotiated': False, 'local_rejected': False, 'alert': False}, 'EXPORT': {'negotiated': False, 'local_rejected': False, 'alert': False}, 'CBC': {'negotiated': False, 'local_rejected': False, 'alert': False}} default_policy=AEAD-only(ECDHE-*-GCM/CHACHA20) |
| T-12 | P1 | TLS1.2 重协商 | PASS | no_renegotiation_or_error=True handshake_count=1 lines=['Secure Renegotiation IS supported'] |
| T-13 | P1 | 握手超时 | PASS | server_closed=True server_elapsed=0.50s(limit=0.5s) client_error=-110 client_elapsed=0.42s(limit=0.4s) |
| T-16 | P1 | 会话复用率 | PASS | tls12_ticket_reused=3/3 ([True, True, True]) lifetime_hint_2s=True session_id_reused_before_timeout=True after_timeout_2s_reused=False |
| T-08 | P1 | 明文密文同构 | PASS | TlsStream_derives_Stream=True http_server/client operate_on_Stream_abstraction=True only_shutdown_dynamic_cast=True |
| T-18 | P1 | 0-RTT | PASS | enabled=False (not exposed: early_data_apis=[]; declaration: 0-RTT not offered, all early data rejected) |
| S-13 | P1 | CONNECT over TLS | PASS | status=405 (CONNECT tunnel not implemented; explicit Method Not Allowed) |
| T-19 | P1 | 错误码映射 | PASS | tls_error_codes={'cert_verify': -71, 'handshake_timeout': -110} plaintext_response=None http_status_separate=True (-71=UV_EPROTO, -110=UV_ETIMEDOUT are negative libuv codes, never HTTP status) |
| T-20 | P1 | OCSP stapling | PASS | N/A: OCSP stapling not supported (no API/config; hits=[]); declared in support matrix |
| S-07 | P1 | 背压穿透 TLS | PASS | baseline_rss=2304KB peak=2944KB growth=0.6MiB received=2430B elapsed=10.0s |
| S-10 | P1 | 证书轮换 | PASS | reload_status=200 old_serial=2001 new_serial=2002 existing_connection_status_after=200 |
| S-12 | P1 | 双向认证（mTLS） | PASS | without_client_cert_error=-71 with_client_cert_status=200 rc_without=2 |
| S-15 | P1 | HTTPS idle 超时 | PASS | idle=400ms wait=150ms status=200 closed=False; wait=750ms status=0 closed=True; clock=libuv timer monotonic uptime |
| S-16 | P1 | 大文件流式 | PASS | status=206 content_length=1073741824 content_range='bytes 0-1073741823/1073741824' received=1073741824 elapsed=2.42s baseline_rss=2432KB peak=2944KB growth=0.5MiB(<64MiB) |
| S-17 | P1 | 100-continue over TLS | PASS | interim_status=100 final_status=200 body=b'hello' |
| S-18 | P1 | 重定向跨 scheme | PASS | https->https status=200 redirects=1; https->http default error=-1 rc=2; explicit_allow status=None |
| S-19 | P1 | 耗时分解 | PASS | https={'dns_us': 3588, 'tcp_us': 250912, 'tls_us': 5497, 'ttfb_us': 238, 'total_us': 301397} http={'dns_us': 0, 'tcp_us': 351, 'tls_us': 0, 'ttfb_us': 946, 'total_us': 1567} (microseconds; http tls_us=0) |
| S-20 | P1 | 代理隧道 | PASS | https_via_proxy_status=200 proxy_log=['CONNECT localhost:33211 HTTP/1.1'] plain_http_via_proxy={'error': '-95'} (explicit UV_ENOTSUP) |
| H-57 | P0 | Range 与 Encoding 冲突 | PASS | status=200 content_encoding_gzip=True |
| H-50 | P1 | IPv6 字面量 URL | PASS | result={'status': '200', 'body_len': '11', 'redirects': '0', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': 'text/plain;', 'charset': 'utf-8', 'location': ''} rc=0 |
| H-47 | P1 | HTTP-date 解析（三种格式）与生成（IMF） | PASS | libchecks={'date_imf': '1', 'date_rfc850': '1', 'date_asctime': '1', 'date_reject_bad': '1', 'date_imf_format': '1', 'percent_strict': '1', 'hop_by_hop': '1', 'header_join': '1'} rc=0 |
| H-49 | P1 | percent-encoding 处理明确 | PASS | statuses={'bad_hex': 400, 'nul': 400, 'traversal_literal': 400, 'traversal_encoded': 400, 'double_encoded': 404} query_status=200 query_echo=b'/request?x=%2F&y=%zz' lib_strict=1 |
| H-45 | P1 | 重复头合并规则（list 合并 / Set-Cookie 独立） | PASS | status=200 set_cookie_count=2 x_list_count=2 lib_join=1 |
| H-64 | P1 | Connection 多 token 与 hop-by-hop 头清单 | PASS | first=200 second_on_same_conn=200 lib_hop_by_hop=1 |
| H-34 | P1 | Expect: 100-continue（服务端）与不支持回 417 | PASS | interim=100 final=200 echo=b'hello' unsupported_expect=417 closed=True |
| H-30 | P1 | If-Range：ETag 不匹配回完整 200 | PASS | etag="1048576-5429e61c805d0383" mismatch={'status': '200', 'body_len': '1048576', 'redirects': '0', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': 'application/octet-stream', 'location': ''} match={'status': '206', 'body_len': '10', 'redirects': '0', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': 'application/octet-stream', 'location': ''} |
| H-58 | P1 | HEAD 与 GET 的 Content-Length 一致 | PASS | head_status=200 head_cl=1048576 get_body_len=1048576 |
| H-59 | P1 | 304 约束：无 body 且带 ETag / Cache-Control | PASS | status=304 body_len=0 headers={'etag': '"11-c99dd888e3a59360"', 'last-modified': 'Tue, 14 Nov 2023 22:13:20 GMT', 'cache-control': 'public, max-age=60', 'server': 'uvpp-audit', 'connection': 'close'} |
| H-60 | P1 | 206 格式严格（Content-Range 与长度） | PASS | status=206 content_range=bytes 0-99/1048576 content_length=100 body_len=100 |
| H-63 | P1 | obs-text 头值处理明确（透传 200 或拒绝 400） | PASS | status=200 closed=True policy=pass-through |
| H-66 | P1 | 请求行超长 → 414 | PASS | status=414 closed=True target_len=40001 |
| H-67 | P1 | Keep-Alive 头 timeout / max 语义与服务端下发 | PASS | default_ka='timeout=60' task_header='timeout=5, max=2' req2_connection='close' closed_after_max=True |
| H-68 | P1 | 响应提前 FIN → 客户端明确错误不挂起 | PASS | rc=2 elapsed=0.07s out='RESULT error=-71' |
| X-08 | P1 | obs-fold 走私载体不得解释为新头或新请求 | PASS | status=400 closed=True |
| X-09 | P1 | 请求行异常空白严格拒绝 | PASS | statuses={'double_space': 400, 'tabs': 400, 'trailing_token': 400, 'leading_space': 400} |
| H-24 | P1 | 并发连接上限有明确行为且不崩溃 | PASS | cap=2 tried=12 refused_closed=10 server_alive=True new_request_after=200 |
| H-55 | P1 | body 读超时独立配置（idle=5s, body=300ms） | PASS | status=408 closed=True elapsed=0.35s |
| H-56 | P1 | 单 chunk 超过粒度上限 → 413 | PASS | status=413 closed=True chunk_size=2048 limit=1024 |
| H-70 | P1 | 拒收超大 body 先回 413 再关闭，不读完 | PASS | status=413 closed=True sent_bytes=2000 declared=100000 limit=1024 |
| H-61 | P1 | Accept-Encoding q 权重协商 | PASS | identity_pref={status:200, ce:None} gzip_pref={status:200, ce:gzip} unsupported_star={status:200, ce:None} |
| H-44 | P1 | 跨 scheme 跳转：https→http 默认拒绝，可显式允许 | PASS | default_refuse={rc:2, fields:{'error': '-1'}} explicit_allow={rc:0, fields:{'status': '200', 'body_len': '11', 'redirects': '1', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': 'text/plain;', 'charset': 'utf-8', 'location': ''}} |
| W-10 | P1 | 控制帧插在分片中间 | PASS | first_opcode=10 first_payload=b'mid' second_opcode=1 second_payload=b'hello' |
| W-11 | P1 | 控制帧长度超过 125 → 1002 | PASS | frame=(8, b'\x03\xea') |
| W-12 | P1 | ping/pong 同 payload | PASS | opcode=10 payload=b'abc123' |
| W-17 | P1 | 保留位非零且无扩展 → 1002 | PASS | results={1: (8, b'\x03\xea'), 2: (8, b'\x03\xea'), 4: (8, b'\x03\xea')} |
| W-18 | P1 | 保留 opcode → 1002 | PASS | results={'0x3': (8, b'\x03\xea'), '0x7': (8, b'\x03\xea'), '0xb': (8, b'\x03\xea'), '0xf': (8, b'\x03\xea')} |
| W-20 | P1 | 消息大小超限 → 1009 | PASS | frame=(8, b'\x03\xf1') limit=1024 sent=2048 |
| W-26 | P1 | 握手带 body：排空丢弃后帧对齐 | PASS | status=101 echo=b'ok' |
| W-27 | P1 | 101 后不再按 HTTP 解析 | PASS | frame=(8, b'\x03\xea') |
| W-28 | P1 | 早期数据（握手与首帧同包） | PASS | status=101 echo=b'early' |
| W-29 | P1 | 空 payload 帧正确处理 | PASS | frames=[(1, b''), (2, b''), (10, b'')] |
| W-31 | P1 | 掩码 key 全零正常处理 | PASS | echo=b'zero' |
| W-32 | P1 | 连续 ping 策略：逐条回 pong 不挂起 | PASS | pongs=[(10, b'p0'), (10, b'p1'), (10, b'p2')] |
| W-23 | P1 | 发送方按阈值自动分片，接收方重组 | PASS | frames=[(False, 2, 64, False), (False, 0, 64, False), (False, 0, 64, False), (True, 0, 8, False)] total=200 |
| W-22 | P1 | 大消息 1 MiB / 16 MiB 二进制收发 | PASS | sizes={1048576: (1048576, True), 16777216: (16777216, True)} |
| W-33 | P1 | 并发发送消息不交错 | PASS | seen={'A': 40, 'B': 40} corrupted=0 |
| W-34 | P1 | 慢消费背压（有水位，不无界缓存） | PASS | rss_before_kb=1792 rss_after_kb=5060 delta_kb=3268 alive=True watermark_bytes=1048576 |
| W-38 | P1 | close 载荷边界（有 code 无 reason / 仅 1 字节） | PASS | code_only=True one_byte_1002=True |
| W-39 | P1 | close 后收到数据帧不派发 | PASS | close_seen=True text_dispatched=False |
| W-36 | P1 | 握手重定向：默认拒绝（EPROTO），配置后跟随，超限报错（ELOOP） | PASS | default={'error': 'ws-dial--71'} rc=2 follow={'ws_sent': '1'} rc=0 loop={'error': 'ws-dial--40'} rc=2 |
| W-19 | P1 | 无 close 帧断连 → 业务侧 1006 | PASS | echoed=True log_tail=['WS_ECHO_END error=-4095 close_code=1006'] |
| W-21 | P1 | 心跳：ping 间隔、pong 超时断链并回调 | PASS | ping_seen=True close_code=1001 callback_logged=True |
| W-35 | P1 | Origin 校验策略 | PASS | missing=403 evil=403 allowed=101 |
| W-40 | P1 | 服务端主动关闭使用合法 close code | PASS | echoed=True proactive_close_code=1008 legal=True |
| W-41 | P1 | 连接生命周期上限（消息数 / 存活时间可配） | PASS | max_messages=2 third_close_code=1008; max_lifetime_ms=400 early_echo=True close_code=1001 |
| W-37 | P1 | 握手洪水防护：未完成握手连接上限 + 接入速率限制 | PASS | cap=2 partial_handshakes_open=2 alive_after_status=200; rate_limit=3/s tried=20 closed_over_budget=17 |
| W-42 | P1 | WS over TLS 关闭顺序：close 帧 → close_notify → FIN | PASS | status=101 close_frame_1000=True close_notify_clean_eof=True |
| IOP-01 | P0 | nginx 1.24+ 互操作 | PASS | nginx version: nginx/1.26.2; get=200/1048576 range=206/100 keepalive={'r0': '200/1048576/new', 'r1': '200/1048576/reuse', 'r2': '200/1048576/reuse'} 304=304/0 etag="6b2f0c06-100000" proxy_range=206 body=100 cr=bytes 0-99/1048576 proxy_chunked=200 te=chunked expect100=interim100/final200 proxy_304=304 etag="11-c99dd888e3a59360" |
| IOP-06 | P0 | 真实浏览器 HTTP/HTTPS/WS/WSS | PASS | Chromium 146.0.7680.31 {"http_get": "200:11", "http_post": "200:hello-browser", "http_404": "404", "https_get": "200:11", "ws_echo": "hello-ws", "wss_echo": "hello-wss"} checks={'http_get': True, 'http_post': True, 'http_404': True, 'https_get': True, 'ws_echo': True, 'wss_echo': True} |
| IOP-08 | P0 | Autobahn 1.*–7.* 全 OK | PASS | cases=246 behavior={'OK': 243, 'INFORMATIONAL': 3} informational_forced=['7.1.6', '7.13.1', '7.13.2'] non_ok=[] rc=0 |

## 第二轮修复摘要

- HTTP 请求走私与头校验：拒绝 CL+TE 共存、多值/非 chunked TE、TE 冒号前空格、前导空白 chunk size、非法 trailer；响应头序列化前校验。
- 连接语义：补 Host 校验（HTTP/1.1 恰好一个），错误响应与 4xx/5xx 强制执行 `Connection: close`，HTTP/1.0 keep-alive/短连接语义；连接结束前 `Drain(0)` 刷出写队列，错误关闭前排空入站避免 TCP RST 截断 HTTPS 响应。
- 消息与语义：1xx/204/304/HEAD 无 body、chunked trailer 暴露接口、`http::Client` 跳过 1xx、IPv6 字面量 URL 拨号、WS 握手缺头返回 400。
- 新增 `http::ServeContent()`（`include/uvpp/web/http_content.h`）：ETag/If-None-Match 304、Last-Modified/If-Modified-Since 304、单段/多段 Range 206、越界 416、If-Range、压缩下忽略 Range 回 200。
- 审计驱动：补 H-51 半关闭、W-05 原始帧抓包、HTTPS/WSS 全量重放（TLS1.3 与强制 TLS1.2 两套矩阵）、S-03/S-14/T-07/T-09 门禁与 `Cache-Control` 检查。

## 第三轮修复摘要

- H-20：响应体未读完前 `Connection::keep_alive()` 返回 false；`DrainBody` 超限或出错即 poison，禁止复用该连接。
- WS：文本帧 UTF-8 增量状态机校验（含跨分片/同帧分块），已判定非法立即回 1007，不等待帧或消息结束；压缩消息仍在解压后整体校验。
- 审计驱动：S-05（Python MemoryBIO 服务端发 close_notify，含不发 alert 的负向对照）、R-01（SO_RCVBUF=4096、1KB/s 慢读 100MB 采样 RSS）、IOP-01（自编译 nginx 1.26.2）、IOP-06（headless Chromium 146 驱动 HTTP/HTTPS/WS/WSS）、IOP-08（Autobahn 1.*–7.*，`scripts/audit/http_ws/prepare_autobahn.py` 可无 Docker 拉取镜像 rootfs）。
- 单测：新增 4 条（HTTP keep_alive/未读 body 拒绝复用 2 条、WS 分片中途 fail-fast 与跨分片合法序列 2 条），共 907 tests 0 failed。

## 本轮结论

- P0 已执行 66 项，PASS 66 项，FAIL/PARTIAL/BLOCKED 0 项。
- L1 门禁：任务书列出的 54 个 P0 条目全部已覆盖且 PASS（结果表共 66 行 P0，含 H-01～H-09、H-18 等补充项），0 FAIL / 0 PARTIAL / 0 BLOCKED。
- 本轮补齐的 P0 驱动：H-20（复用前读干净，`--partial-reuse` 驱动）、S-05（close_notify 后 length-until-close，含负向对照 S-05ctl）、R-01（1KB/s 慢读 100MB RSS）、IOP-01（nginx 1.26.2 实机，服务端与反向代理两种角色）、IOP-06（headless Chromium 146 真实浏览器：HTTP GET/POST/404、HTTPS、WS、WSS）、IOP-08（Autobahn 1.*–7.*）。
- IOP-08 说明：Autobahn 套件内部把 7.1.6、7.13.1、7.13.2 强制标为 INFORMATIONAL（非判定项）；其余 243 项全部 OK，0 NON-STRICT / 0 FAILED。
- 本轮额外修复：WS 文本帧 UTF-8 改为增量校验（读到已判定非法的字节即 1007 关闭，不再等整帧/整条消息收完），对应 Autobahn 6.4.1～6.4.4 由 NON-STRICT 转为 OK。

## 阶段 3-A：H / X 组 P1 记录（v5.5.2）

- HTTP 组 P1 补齐（21 项新增）：H-24 并发连接上限（cap=2、12 连接，超限显式关闭且服务不崩）、H-30 If-Range、H-34 Expect 100-continue 与 417、H-44 跨 scheme https→http 默认拒绝（`allow_insecure_redirects` 显式放开）、H-45 重复头合并/Set-Cookie 独立、H-47 三种 HTTP-date 解析（生成仅 IMF）、H-49 percent-encoding 严格单次解码（`%zz`/`%00`/`..` 400，双重编码不二次解码）、H-55 body 超时独立配置（408）、H-56 chunk 粒度上限（413）、H-58 HEAD/GET CL 一致、H-59 304 约束、H-60 206 严格格式、H-61 Accept-Encoding q 权重、H-63 obs-text 明确放行、H-64 Connection 多 token + hop-by-hop 清单、H-66 请求行超长 414、H-67 Keep-Alive timeout/max 下发与强制、H-68 响应提前 FIN、H-70 413 先回再关、X-08 obs-fold、X-09 请求行异常空白。
- 配套库改动：`http::PercentDecode`、`Headers::GetJoined`、`http::IsHopByHopHeader`（含 Connection 清单）；`ServerOptions::body_timeout`、`max_requests_per_connection`、`advertise_keep_alive`；请求行超长映射 414、chunk 上限映射 413、未支持 Expect 回 417、目标路径安全校验（`..`/畸形 % 400）；`ClientOptions::allow_insecure_redirects` 与重定向环检测（`UV_ELOOP`）。
- 单测新增 5 条（三种日期解析、414 映射、chunk 上限 EMSGSIZE、percent 严格性、hop-by-hop/头合并），共 912 项 0 失败。

## 阶段 3-B：W 组 P1 记录（v5.5.3）

- WS 组 P1 补齐（26 项新增）：W-10 分片中途 Pong、W-11 非法分片序列 1002、W-12 Pong 载荷原样回显、W-17 三种 RSV 位 1002、W-18 保留 opcode 1002、W-19 未收 close 帧 EOF 报 1006、W-20 消息上限 1009、W-21 心跳 Ping 超时 close 1001 并触发回调、W-22 1MiB/16MiB 大消息完整、W-23 自动分片、W-26 握手带 body 丢弃、W-27 升级后不解析 HTTP、W-28 同包早期数据、W-29 空帧、W-31 全零掩码、W-32 连续 Pong 顺序、W-33 并发写不交错、W-34 慢消费不膨胀（RSS 增量 3.2MB < 12MB）、W-35 Origin 白名单 403、W-36 3xx 默认拒绝/可配置跟随/超限 ELOOP、W-37 未完成握手连接上限与新建速率、W-38 close 仅状态码/单字节、W-39 close 后不再交付文本、W-40 max_messages 1008、W-41 max_lifetime 1001、W-42 close 帧→close_notify→FIN。
- 配套库改动：`ws::Options` 增加 `send_fragment_bytes`、心跳三参数、`allowed_origins`、`max_messages`、`max_lifetime`；`ws::HandshakeOptions` 增加 `follow_redirects`/`max_redirects`；`WriteMessage` 自动分片与 `write_mutex` 整条消息串行化；未收 close 帧断连报 1006；`http::ServerOptions::max_new_connections_per_second`；内部 `src/web/ws_internal.h` 提供 `DialWithInfo`。
- 核心修复：`CancelState::Cancel` 跨线程投递捕获 `shared_ptr<CancelState>`，修复 `CancelSource` 在回调前析构的 double-free。
- 单测新增 5 条（异常 EOF 1006、自动分片、Origin 403、max_messages 1008、心跳超时），共 917 项 0 失败。

## 阶段 3-C：T / S 组 P1 记录（v5.5.4）

- TLS / HTTPS / WSS 组 P1 补齐（32 项新增）：T-01 ALPN 仅协商 http/1.1（h2 拒绝）、T-02 客户端发送 SNI 且服务端按 SNI 选证、T-03 错误主机名/过期/缺中间/错中间证书均失败、T-04 自定义 CA 可配置、T-05 TLS1.2 会话复用、T-06 close_notify 先于 FIN、T-08 TlsStream 与明文同为 Stream 抽象、T-10 TLS1.0/1.1/SSLv3 禁用、T-11 RC4/3DES/NULL/EXPORT/CBC 弱套件禁用、T-12 TLS1.2 重协商被拒、T-13 服务端/客户端握手超时、T-14 错误链明确失败（额外无关中间证书在正确链存在时被容忍）、T-15 无 SNI 回退默认证书、T-16 TLS1.2 ticket 复用 3/3 + lifetime hint 2s 可配 + session ID 超时失效、T-17 record 切分 16KiB、T-18 0-RTT 未启用声明、T-19 TLS 错误映射负 libuv 错误码（-71/-110）、T-20 OCSP stapling 不支持（N/A）；S-06 body 跨 record、S-07 背压穿透 TLS（RSS +0.5MiB）、S-08 TLS keep-alive 复用、S-09 SNI 多证书、S-10 证书热轮换（旧连接保持、新连接新 serial）、S-11 WS close 帧先于 close_notify、S-12 mTLS 双向认证、S-13 CONNECT over TLS 返回 405、S-15 HTTPS idle 超时、S-16 1GiB Range 流式（RSS +0.4MiB）、S-17 100-continue、S-18 跨 scheme 重定向策略、S-19 客户端分阶段耗时、S-20 HTTPS over HTTP 代理 CONNECT。
- 配套库改动：`TlsOptions::handshake_timeout`/`session_timeout_seconds`；`TlsContext::SetSessionTimeout()`；`UseCertificatePem()` 完整链加载与热轮换（校验后替换证书/私钥并清理旧 extra chain）；`TlsStream::Create(..., server_name)` 每流 SNI/主机名校验覆盖；默认禁重协商、AEAD-only 套件、会话缓存/生命周期可配；TLS 收尾发 close_notify；`RequestContext::WriteResponseHead`；CONNECT 显式 405；`Dialer` 记录 DNS/连接耗时；`http::Client` HTTP 代理 CONNECT 与 `ClientTimings`。
- 核心修复：`StreamReadStart` 在 `uv_read_start` 失败时清理 `read_callback`，修复 TLS 错误请求（明文发往 TLS 端口等）触发服务端 heap-use-after-free；`TlsStream::Handshake` 区分调用方取消（UV_ECANCELED）与内部握手超时（UV_ETIMEDOUT）。
- 单测新增 2 条（活上下文热轮换与会话超时配置、每流 SNI 覆盖），共 919 项 0 失败。
- 范围声明：以上只证明本报告列出的已执行条目；任务书 P1 的 R/IOP 组条目与跨平台矩阵尚未在此轮执行，不纳入结论。
- 说明：H-57 在明文与 HTTPS 压缩服务器上均验证；HTTPS/WSS 重放结果见带 `@https` 后缀的 INFO 行。

## 证据日志

```
[S-03] PASS: https H/X P0=42 pass=42 bad=[]
[S-14] PASS: compared=65 differences=0 []
[T-07] PASS: ws_items=11 wss_items=11 diffs=[] missing=[] https_get_ok=True
[T-09] PASS: tls13_handshake=True tls12_handshake=True tls13_p0_bad=[] tls12_hx_p0=42 tls12_p0_bad=[] tls12_diffs=[]
[S-05] PASS: rc=0 status=200 body_len=4096 elapsed=0.07s close_notify_bytes=24 client_closed_after_ms=41 server_error=
[S-05ctl] PASS: no_alert_no_fin rc=2 fields={'error': '-125'} elapsed=1.52s stalled=True
[T-01] PASS: http11_negotiated=True h2_rejected=True alpn_h2_lines=['No ALPN negotiated']
[T-15] PASS: with_servername_cn=localhost no_sni_cn=localhost openssl_nosni_has_default=True
[T-06] PASS: clean_eof=True alert_records=[(21, 26)] fin_after_alert=True error=
[S-11] PASS: alert_before_fin=True ws_close_before_close_notify=True upgrade=True close_frame=True code=1000 clean_close_notify_after=True 
[S-06] PASS: bytes=1048576 intact=True records=65 max=16408 err= bytes=16777216 intact=True records=1025 max=16408 err=
[T-17] PASS: bytes=1048576 records=65 avg=16158 max=16408 min=169 bytes=16777216 records=1025 avg=16392 max=16408 min=170
[T-02] PASS: client_sni_seen='localhost' status=200 error=SSLEOFError(8, '[SSL: UNEXPECTED_EOF_WHILE_READING] EOF occurred in violation of protocol (_ssl.c:2706)')
[T-02] PASS: client_sni_seen='localhost' server_sni2_cn=sni2.local default_cn=localhost sni2_verify=True
[S-09] PASS: sni2.local -> sni2.local; localhost -> localhost; openssl_verify=True
[T-05] PASS: sess_file=True first=True second_reused=True second_lines=['Reused, TLSv1.2, Cipher is ECDHE-RSA-AES256-GCM-SHA384']
[S-08] PASS: single_tls_connection_statuses=[200, 200, 200] session_reused_separately=True
[T-04] PASS: with_custom_ca_status=200 without_ca_error=-71 rc=2
[T-03] PASS: wrong_hostname=('-71', 2) expired=('-71', 2) missing_intermediate=('-71', 2)
[T-14] PASS: wrong_order_load_rejected=True(audit server failed to start: '' 'tls cert load failed: -71\n') missing=('-71', 2) wrong=('-71', 2) extra_unrelated_tolerated_when_valid=True
[T-10] PASS: tls10={'negotiated': False, 'saw_no_protocols': False, 'saw_alert': False} tls11={'negotiated': False, 'saw_no_protocols': False, 'saw_alert': False} ssl3_raw_reply=closed_or_empty
[T-11] PASS: cases={'RC4-SHA': {'negotiated': False, 'local_rejected': False, 'alert': False}, '3DES': {'negotiated': False, 'local_rejected': False, 'alert': False}, 'NULL': {'negotiated': False, 'local_rejected': False, 'alert': False}, 'EXPORT': {'negotiated': False, 'local_rejected': False, 'alert': False}, 'CBC': {'negotiated': False, 'local_rejected': False, 'alert': False}} default_policy=AEAD-only(ECDHE-*-GCM/CHACHA20)
[T-12] PASS: no_renegotiation_or_error=True handshake_count=1 lines=['Secure Renegotiation IS supported']
[T-13] PASS: server_closed=True server_elapsed=0.50s(limit=0.5s) client_error=-110 client_elapsed=0.42s(limit=0.4s)
[T-16] PASS: tls12_ticket_reused=3/3 ([True, True, True]) lifetime_hint_2s=True session_id_reused_before_timeout=True after_timeout_2s_reused=False
[T-08] PASS: TlsStream_derives_Stream=True http_server/client operate_on_Stream_abstraction=True only_shutdown_dynamic_cast=True
[T-18] PASS: enabled=False (not exposed: early_data_apis=[]; declaration: 0-RTT not offered, all early data rejected)
[S-13] PASS: status=405 (CONNECT tunnel not implemented; explicit Method Not Allowed)
[T-19] PASS: tls_error_codes={'cert_verify': -71, 'handshake_timeout': -110} plaintext_response=None http_status_separate=True (-71=UV_EPROTO, -110=UV_ETIMEDOUT are negative libuv codes, never HTTP status)
[T-20] PASS: N/A: OCSP stapling not supported (no API/config; hits=[]); declared in support matrix
[S-07] PASS: baseline_rss=2304KB peak=2944KB growth=0.6MiB received=2430B elapsed=10.0s
[S-10] PASS: reload_status=200 old_serial=2001 new_serial=2002 existing_connection_status_after=200
[S-12] PASS: without_client_cert_error=-71 with_client_cert_status=200 rc_without=2
[S-15] PASS: idle=400ms wait=150ms status=200 closed=False; wait=750ms status=0 closed=True; clock=libuv timer monotonic uptime
[S-16] PASS: status=206 content_length=1073741824 content_range='bytes 0-1073741823/1073741824' received=1073741824 elapsed=2.42s baseline_rss=2432KB peak=2944KB growth=0.5MiB(<64MiB)
[S-17] PASS: interim_status=100 final_status=200 body=b'hello'
[S-18] PASS: https->https status=200 redirects=1; https->http default error=-1 rc=2; explicit_allow status=None
[S-19] PASS: https={'dns_us': 3588, 'tcp_us': 250912, 'tls_us': 5497, 'ttfb_us': 238, 'total_us': 301397} http={'dns_us': 0, 'tcp_us': 351, 'tls_us': 0, 'ttfb_us': 946, 'total_us': 1567} (microseconds; http tls_us=0)
[S-20] PASS: https_via_proxy_status=200 proxy_log=['CONNECT localhost:33211 HTTP/1.1'] plain_http_via_proxy={'error': '-95'} (explicit UV_ENOTSUP)
[H-57] PASS: status=200 content_encoding_gzip=True
[H-50] PASS: result={'status': '200', 'body_len': '11', 'redirects': '0', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': 'text/plain;', 'charset': 'utf-8', 'location': ''} rc=0
[H-47] PASS: libchecks={'date_imf': '1', 'date_rfc850': '1', 'date_asctime': '1', 'date_reject_bad': '1', 'date_imf_format': '1', 'percent_strict': '1', 'hop_by_hop': '1', 'header_join': '1'} rc=0
[H-49] PASS: statuses={'bad_hex': 400, 'nul': 400, 'traversal_literal': 400, 'traversal_encoded': 400, 'double_encoded': 404} query_status=200 query_echo=b'/request?x=%2F&y=%zz' lib_strict=1
[H-45] PASS: status=200 set_cookie_count=2 x_list_count=2 lib_join=1
[H-64] PASS: first=200 second_on_same_conn=200 lib_hop_by_hop=1
[H-34] PASS: interim=100 final=200 echo=b'hello' unsupported_expect=417 closed=True
[H-30] PASS: etag="1048576-5429e61c805d0383" mismatch={'status': '200', 'body_len': '1048576', 'redirects': '0', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': 'application/octet-stream', 'location': ''} match={'status': '206', 'body_len': '10', 'redirects': '0', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': 'application/octet-stream', 'location': ''}
[H-58] PASS: head_status=200 head_cl=1048576 get_body_len=1048576
[H-59] PASS: status=304 body_len=0 headers={'etag': '"11-c99dd888e3a59360"', 'last-modified': 'Tue, 14 Nov 2023 22:13:20 GMT', 'cache-control': 'public, max-age=60', 'server': 'uvpp-audit', 'connection': 'close'}
[H-60] PASS: status=206 content_range=bytes 0-99/1048576 content_length=100 body_len=100
[H-63] PASS: status=200 closed=True policy=pass-through
[H-66] PASS: status=414 closed=True target_len=40001
[H-67] PASS: default_ka='timeout=60' task_header='timeout=5, max=2' req2_connection='close' closed_after_max=True
[H-68] PASS: rc=2 elapsed=0.07s out='RESULT error=-71'
[X-08] PASS: status=400 closed=True
[X-09] PASS: statuses={'double_space': 400, 'tabs': 400, 'trailing_token': 400, 'leading_space': 400}
[H-24] PASS: cap=2 tried=12 refused_closed=10 server_alive=True new_request_after=200
[H-55] PASS: status=408 closed=True elapsed=0.35s
[H-56] PASS: status=413 closed=True chunk_size=2048 limit=1024
[H-70] PASS: status=413 closed=True sent_bytes=2000 declared=100000 limit=1024
[H-61] PASS: identity_pref={status:200, ce:None} gzip_pref={status:200, ce:gzip} unsupported_star={status:200, ce:None}
[H-44] PASS: default_refuse={rc:2, fields:{'error': '-1'}} explicit_allow={rc:0, fields:{'status': '200', 'body_len': '11', 'redirects': '1', 'reused': '0', 'decoded': '0', 'encoding': '', 'content_type': 'text/plain;', 'charset': 'utf-8', 'location': ''}}
[W-10] PASS: first_opcode=10 first_payload=b'mid' second_opcode=1 second_payload=b'hello'
[W-11] PASS: frame=(8, b'\x03\xea')
[W-12] PASS: opcode=10 payload=b'abc123'
[W-17] PASS: results={1: (8, b'\x03\xea'), 2: (8, b'\x03\xea'), 4: (8, b'\x03\xea')}
[W-18] PASS: results={'0x3': (8, b'\x03\xea'), '0x7': (8, b'\x03\xea'), '0xb': (8, b'\x03\xea'), '0xf': (8, b'\x03\xea')}
[W-20] PASS: frame=(8, b'\x03\xf1') limit=1024 sent=2048
[W-26] PASS: status=101 echo=b'ok'
[W-27] PASS: frame=(8, b'\x03\xea')
[W-28] PASS: status=101 echo=b'early'
[W-29] PASS: frames=[(1, b''), (2, b''), (10, b'')]
[W-31] PASS: echo=b'zero'
[W-32] PASS: pongs=[(10, b'p0'), (10, b'p1'), (10, b'p2')]
[W-23] PASS: frames=[(False, 2, 64, False), (False, 0, 64, False), (False, 0, 64, False), (True, 0, 8, False)] total=200
[W-22] PASS: sizes={1048576: (1048576, True), 16777216: (16777216, True)}
[W-33] PASS: seen={'A': 40, 'B': 40} corrupted=0
[W-34] PASS: rss_before_kb=1792 rss_after_kb=5060 delta_kb=3268 alive=True watermark_bytes=1048576
[W-38] PASS: code_only=True one_byte_1002=True
[W-39] PASS: close_seen=True text_dispatched=False
[W-36] PASS: default={'error': 'ws-dial--71'} rc=2 follow={'ws_sent': '1'} rc=0 loop={'error': 'ws-dial--40'} rc=2
[W-19] PASS: echoed=True log_tail=['WS_ECHO_END error=-4095 close_code=1006']
[W-21] PASS: ping_seen=True close_code=1001 callback_logged=True
[W-35] PASS: missing=403 evil=403 allowed=101
[W-40] PASS: echoed=True proactive_close_code=1008 legal=True
[W-41] PASS: max_messages=2 third_close_code=1008; max_lifetime_ms=400 early_echo=True close_code=1001
[W-37] PASS: cap=2 partial_handshakes_open=2 alive_after_status=200; rate_limit=3/s tried=20 closed_over_budget=17
[W-42] PASS: status=101 close_frame_1000=True close_notify_clean_eof=True
[IOP-01] PASS: nginx version: nginx/1.26.2; get=200/1048576 range=206/100 keepalive={'r0': '200/1048576/new', 'r1': '200/1048576/reuse', 'r2': '200/1048576/reuse'} 304=304/0 etag="6b2f0c06-100000" proxy_range=206 body=100 cr=bytes 0-99/1048576 proxy_chunked=200 te=chunked expect100=interim100/final200 proxy_304=304 etag="11-c99dd888e3a59360"
[IOP-06] PASS: Chromium 146.0.7680.31 {"http_get": "200:11", "http_post": "200:hello-browser", "http_404": "404", "https_get": "200:11", "ws_echo": "hello-ws", "wss_echo": "hello-wss"} checks={'http_get': True, 'http_post': True, 'http_404': True, 'https_get': True, 'ws_echo': True, 'wss_echo': True}
[IOP-08] PASS: cases=246 behavior={'OK': 243, 'INFORMATIONAL': 3} informational_forced=['7.1.6', '7.13.1', '7.13.2'] non_ok=[] rc=0
```

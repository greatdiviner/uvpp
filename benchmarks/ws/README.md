# WebSocket 压测

`wsc.c` 是一个最小 WebSocket echo 压测客户端：每连接一个阻塞 socket，掩码帧只建一次后原样重发，收到的回帧只校验长度。客户端侧没有分配、没有反射、没有解析以外的计算，所以数字里剩下的是服务端的成本加 loopback 的系统调用。

**同一个二进制压所有服务端**，这是比较能成立的前提：换客户端就等于换了一把尺。

发送与接收都按 pipeline 成批做：明文路径把整条 pipeline 用一次 `writev()` 发出（iovec 重复指向同一个预建帧，零拷贝），回包走带缓冲的帧解析器；TLS 路径仍逐帧 `SSL_write`。早期版本每帧一次 `write()`、每次回包重新读一遍，客户端每消息约 4.5 µs CPU，把吞吐卡在 250–270k QPS——四格对比的比值因此是客户端定的，不是服务端定的。现在客户端每消息 CPU 是 1.1–2.2 µs。

`scripts/bench-regression.sh ws` 会按下面的命令把客户端构建到 `/tmp/uvpp-bench-ws/`（源文件比二进制新就重建），所以跑回归不需要记住编译器参数；要自己控制，export `WS_CLIENT` / `WS_CLIENT_TLS` 即可，脚本不再动它们。

```bash
# 压缩格必须链 zlib-ng：系统 zlib 1.2.11 的 inflate 慢约 4 倍，客户端会成为瓶颈
cc -O2 -pthread -I/home/user/deps/zlib-ng/include -o wsc wsc.c /home/user/deps/zlib-ng/lib/libz.a
cc -O2 -pthread -DWSC_TLS -I/home/user/deps/zlib-ng/include -o wscs wsc.c /home/user/deps/zlib-ng/lib/libz.a -lssl -lcrypto

# uvpp（同一进程内的 ws-echo 模式，见 benchmarks/io_path.cc）
uvpp_bench_io_path --mode ws-echo --port 21701 &
taskset -c 1 ./wsc 21701 16 4096 40000 16     # 端口 连接数 载荷 每连接请求数 pipeline

# uWebSockets（examples 里另写一个关闭 permessage-deflate 的 echo，别用自带的）
taskset -c 1 ./wsc 21702 16 4096 40000 16
```

第 5 个参数 `pipeline` 是「一次发几帧再一起收」。默认 1 测的是往返延迟，吞吐要看 8–16；两者结论差一倍以上，写数字时必须说清用的是哪个。

**读数字前先看**：服务端与客户端要绑不同核（`taskset`）；两个服务端交替跑、多轮取中位，跨时间的数字不可比；这台 2 vCPU 的机器上服务端与客户端共用两个核，先确认哪一边先打满（`/proc/<pid>/schedstat`）再解读比值。

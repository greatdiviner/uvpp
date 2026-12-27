# WebSocket 压测

`wsc.c` 是一个最小 WebSocket echo 压测客户端：每连接一个阻塞 socket，掩码帧只建一次后原样重发，收到的回帧只校验长度。客户端侧没有分配、没有反射、没有解析以外的计算，所以数字里剩下的是服务端的成本加 loopback 的系统调用。

**同一个二进制压所有服务端**，这是比较能成立的前提：换客户端就等于换了一把尺。

```bash
cc -O2 -pthread -o wsc wsc.c

# uvpp（同一进程内的 ws-echo 模式，见 benchmarks/io_path.cc）
uvpp_bench_io_path --mode ws-echo --port 21701 &
taskset -c 1 ./wsc 21701 16 4096 40000 16     # 端口 连接数 载荷 每连接请求数 pipeline

# uWebSockets（examples 里另写一个关闭 permessage-deflate 的 echo，别用自带的）
taskset -c 1 ./wsc 21702 16 4096 40000 16
```

第 5 个参数 `pipeline` 是「一次发几帧再一起收」。默认 1 测的是往返延迟，吞吐要看 8–16；两者结论差一倍以上，写数字时必须说清用的是哪个。

**读数字前先看**：服务端与客户端要绑不同核（`taskset`）；两个服务端交替跑、多轮取中位，跨时间的数字不可比；这台 2 vCPU 的机器上 4 个连接就到平台。

# 资源节点查询与分片下载协议规划

> 场景：客户端按 `file_id` 请求可用资源节点，服务端查询资源索引并返回节点列表；
> 节点支持 TCP、KCP、QUIC、HTTP(S)、WS(S)。下载请求拆分为两类：
> **block 请求**（询问某文件对应 block 是否存在/可取）与 **piece 请求**（请求若干 piece 的数据）。
> HTTP(S) 下 block 请求可用 `HEAD` 或 `GET Range`，piece 请求用 `GET Range`。
>
> 边界：索引存储/节点选择策略由上层注入，不在协议层写死“优先直连/轮询”；
> 协议只定义消息、传输映射、状态语义、安全限制与错误码；所有能力可编译关闭。
>
> 状态：规划中（未实施）。排期 **v3.95–v3.100**，位于元数据/磁盘缓存清理之后；
> 复用 `signaling::CatalogStore`、`pcdn::Server`/`Ticket`、`block::Store`、`transport::Node`。

---

## 1. 目标与不变量

1. **资源索引查询**：客户端发 `ResourceQuery`（`file_id` + 可选 block 范围 + 协议偏好），
   服务端查询索引并返回 `ResourceQueryReply`：节点 id、地址、支持的传输类型、可提供的
   block 位图/范围、租期/过期时间、可选权重/能力标记；索引查询与数据下载分离。
2. **block 请求**：询问“这个文件的第 N 个 block 是否存在且可服务”，不返回块数据；
   状态明确区分 `present` / `missing` / `not_ready`（正在下载/校验）/ `denied`，避免把
   “还没好”当“没有”导致错误淘汰节点。
3. **piece 请求**：请求一个 block 内若干个 piece 的数据；请求必须带 `file_id`、`block_id`、
   piece 索引集合（或等价的字节范围）；响应按 piece 返回数据 + 校验摘要/状态，
   支持整段连续 range 的紧凑返回。
4. **协议无关**：消息模型与传输无关；TCP/KCP/QUIC 走二进制 TLV 帧，HTTP(S) 走 REST 映射，
   WS(S) 走文本控制帧 + 二进制数据帧；同一套业务语义与错误码在所有传输上保持一致。
5. **长度与资源上限**：任何对端输入不得导致无界内存/磁盘分配；限制 `file_id` 长度、
   最大 block 数、单次 piece 数/字节数、HTTP Range 长度、帧大小、并发请求数与超时。
6. **不改写默认行为**：新增模块通过 `UVPP_RESOURCE_QUERY`（默认 ON、无新增第三方依赖，
   HTTP/WS 部分依赖现有 `UVPP_HTTP`）控制；关闭后不影响现有 `signaling`/`pcdn`/`block` API。

---

## 2. 数据模型

```cpp
namespace uvpp::discovery {

/// 资源节点可达的传输类型。与 transport::Kind 对应时：tcp/kcp/quic 直连，
/// http/https/ws/wss 使用 URL/Endpoint + TLS；p2p 不在此枚举（由直连传输承载）。
enum class NodeTransport : std::uint8_t {
  kTcp = 0, kKcp = 1, kQuic = 2, kHttp = 3, kHttps = 4, kWs = 5, kWss = 6,
};

struct ResourceNode {
  std::string node_id;              ///< 稳定节点标识（非空，输出前校验）
  NodeTransport transport = NodeTransport::kTcp;
  std::string endpoint;             ///< "ip:port" 或 URL（http/https/ws/wss）
  Address address;                  ///< v3.66 统一地址（URL 时可存域名地址）
  std::uint64_t expires_at_ms = 0;  ///< 节点租期；0 = 不过期
  std::vector<std::uint32_t> blocks;///< 可提供的 block 索引列表（可选，受上限约束）
  std::uint32_t weight = 1;         ///< 调度提示；协议不做强制负载均衡
};

struct ResourceQuery {
  std::string request_id;
  std::string file_id;              ///< 规范化后的唯一资源字符串（与 catalog 一致）
  std::uint32_t first_block = 0;
  std::uint32_t block_count = 0;    ///< 0 = 全部/不限（由服务端上限截断）
  std::uint32_t preferred_transports = 0;  ///< NodeTransport 位掩码，0 = 不限
};

struct ResourceQueryReply {
  std::string request_id;
  std::string file_id;
  int status = 0;                   ///< 0 成功；UV_ENOENT/UV_EACCES/UV_EINVAL...
  std::vector<ResourceNode> nodes;
  std::uint64_t index_version = 0;  ///< 索引版本/位点，便于客户端缓存合并
  std::uint64_t ttl_ms = 0;         ///< 本次结果建议缓存时间
};

struct BlockProbe {
  std::string request_id;
  std::string file_id;
  std::uint32_t block_id = 0;
  std::uint64_t block_size = 0;     ///< 可选：调用方期望大小；0 = 由服务端返回
};

enum class BlockState : std::uint8_t { kPresent, kMissing, kNotReady, kDenied };

struct BlockProbeReply {
  std::string request_id;
  BlockState state = BlockState::kMissing;
  std::uint64_t block_size = 0;
  std::string etag;                 ///< 可选内容摘要/版本（HTTP 映射 ETag）
  int error = 0;
};

struct PieceRequest {
  std::string request_id;
  std::string file_id;
  std::uint32_t block_id = 0;
  std::uint32_t piece_size = 0;     ///< 0 = 服务端默认/按协议确定
  /// 两种表达二选一：indices 非空按索引；否则 [first_piece, piece_count)。
  std::vector<std::uint32_t> indices;
  std::uint32_t first_piece = 0;
  std::uint32_t piece_count = 0;
};

enum class PieceState : std::uint8_t { kOk, kMissing, kNotReady, kDenied, kChecksumMismatch };

struct PieceData {
  std::uint32_t index = 0;
  PieceState state = PieceState::kOk;
  std::string data;                 ///< 二进制 piece 内容
  std::string checksum;             ///< 空 = 沿用外层 block/协议摘要；有值需校验
  std::uint64_t offset = 0;         ///< 文件内字节偏移（便于 HTTP Content-Range 对齐）
};

struct PieceReply {
  std::string request_id;
  int error = 0;                    ///< 整请求错误（如范围越界 UV_ERANGE/UV_EINVAL）
  std::vector<PieceData> pieces;    ///< 允许部分 piece 失败并逐项标注状态
};
}
```

- 编码：TCP/KCP/QUIC 使用 `tlv::` 字段（字段号固定、未知字段透传、字符串/二进制长度上限）；
  HTTP(S) 使用 JSON（仅现有 `json` 无第三方依赖；或表单+头，成功响应体为 JSON）；
  WS(S) 控制消息用 JSON 文本帧，piece 数据用二进制帧（固定小端头 + payload）。
- `file_id`/`block_id` 语义与 `signaling.h`、`block::Store` 保持一致；`piece_size`/块内偏移
  由调用方与节点按同一配置解释（不匹配时服务端返回 `UV_EINVAL`，客户端校验长度）。

---

## 3. 各传输映射

### 3.1 TCP / KCP / QUIC（统一二进制帧）

- 帧头：`version(1) | type(1) | flags(1) | reserved(1) | request_id_len(2) | payload_len(4)`，
  后跟 `request_id` 与 TLV payload；`payload_len` 受最大帧限制。
- 请求/响应类型：`resource_query` / `resource_query_reply` / `block_probe` / `block_probe_reply` /
  `piece_request` / `piece_reply`（可分包：piece 数据超过帧上限时按 `chunk` 分片并带总长校验）。
- TCP 长连接按 `request_id` 多路复用，响应可乱序；KCP 同上；QUIC 可为每请求开一条双向流
  （请求结束 `STREAM FIN`，取消用 `RESET_STREAM`），也支持单流多路复用（按能力协商）。
- 取消/超时：客户端取消时向服务端发送 `cancel(request_id)`（可选）或直接关闭流；服务端在
  写响应前检查取消/超时并释放 `pcdn::Lease`。

### 3.2 HTTP(S)

| 业务 | 方法/路径 | 请求 | 成功响应 | 状态映射 |
| --- | --- | --- | --- | --- |
| 资源节点查询 | `POST /v1/resource/query` | JSON `ResourceQuery` | 200 JSON `ResourceQueryReply` | 400 参数错 / 401 鉴权 / 404 无索引 / 429 限流 |
| block 询问（优先） | `HEAD /v1/resource/{file_id}/blocks/{block_id}` | 可带 `If-None-Match` 等 | 200，`X-UVPP-Block-State: present`，`Content-Length`/`ETag` | 404 missing；412/423 not-ready（带状态头）；403 denied |
| block 询问（HEAD 不可用回落） | `GET /v1/resource/{file_id}/blocks/{block_id}` + `Range: bytes=0-0` | Range 单字节 | 206 + `Content-Range: bytes 0-0/size` | 404 missing；416 范围错；405 回 HEAD 失败时改用 GET Range；`X-UVPP-Block-State` 同上 |
| piece 数据 | `GET /v1/resource/{file_id}/blocks/{block_id}` + `Range: bytes=A-B` | 一段连续 piece 字节范围 | 206 + `Content-Range` + 数据体；`X-UVPP-Checksum`/`Digest` 可选 | 404 missing；416 越界；409 not-ready；403 denied；200 仅在无 Range 时按整块（不推荐） |

- `file_id` 为 URL 编码路径段（或 base64url 摘要，服务端映射回完整 `file_id`，避免超长/斜杠歧义；
  实现提供 `EncodeResourcePath`/`DecodeResourcePath` 并做长度/字符校验）。
- HTTP adapter 根据一串 piece 索引换算连续字节区间：**每个连续区间一次 GET Range**；
  非连续索引拆成多次 Range 请求，按 `request_id`/区间顺序合并；区间越出块大小直接本地拒绝
  （`UV_ERANGE`），不发请求。
- HEAD 响应若缺少块大小/状态头，客户端可回落到 `GET Range: bytes=0-0` 探测；
  不支持 `Range`（405/501）时明确返回 `UV_ENOTSUP`，不做整块下载。
- 服务端可选支持 `If-Range`/`ETag` 防止缓存错配；TLS 校验/SNI/代理沿用现有 `http::Client`。

### 3.3 WS(S)

- 连接 `GET /v1/ws` 升级后：文本帧发 JSON 控制消息（`resource_query`、`block_probe`、
  `piece_request` 元数据、`cancel`）；服务端先回 JSON 元数据响应（含每个 piece 的状态/长度），
  再按 piece 顺序发二进制帧：`request_id_len(2) | piece_index(4) | flags(1) | len(4) | payload`，
  最后一个 piece 带 `end` 标志；客户端按 `request_id` 聚合与长度校验。
- 背压：服务端发送前等待 WS `Write` 水位；客户端取消发 `cancel` 或关闭连接。
- 大 piece 允许分块（同一 `request_id` + `piece_index` 连续帧，按总长重组），帧大小受上限限制。

---

## 4. 服务端与索引抽象

```cpp
class ResourceIndex {
 public:
  virtual ~ResourceIndex() = default;
  /// 按 file_id 查询可提供节点；block 过滤为空表示不限；实现负责上限/分页。
  virtual Result<std::vector<ResourceNode>> Query(const ResourceQuery& query) = 0;
  /// block 状态查询（用于 block_probe；默认由节点本地 block 状态提供）。
  virtual Result<BlockState> BlockState(const std::string& file_id,
                                        std::uint32_t block_id) = 0;
};

struct ResourceQueryServiceOptions {
  std::size_t max_nodes = 32;
  std::size_t max_blocks_per_node = 4096;
  std::size_t max_query_bytes = 64 * 1024;
  std::uint64_t default_ttl_ms = 30'000;
};

class ResourceQueryService {
 public:
  static Result<std::shared_ptr<ResourceQueryService>> Create(
      std::shared_ptr<ResourceIndex> index, ResourceQueryServiceOptions options = {});
  Task<Result<ResourceQueryReply>> HandleQuery(ResourceQuery query, CancelToken token = {});
  Task<Result<BlockProbeReply>> HandleBlockProbe(BlockProbe probe, CancelToken token = {});
  Task<Result<PieceReply>> HandlePieceRequest(PieceRequest request,
                                              std::shared_ptr<block::Store> store,
                                              CancelToken token = {});
  // 传输适配：绑定到 TCP/KCP/QUIC 帧循环 / http::Server 路由 / ws::Server。
};
```

- `CatalogBackedIndex`：把现有 `signaling::CatalogStore`/`CatalogService` 的副本表适配成
  `ResourceIndex`（按 `file_id`/`block_id` 过滤过期租期，转换节点地址与传输类型）；
  其他实现（内存、配置中心、自研索引服务）通过同一接口注入；
- block 状态来源：`block::Store` 状态（`kSealed` => present，写入中/校验中 => not-ready，
  不存在 => missing），HTTP HEAD 仅查状态不读盘；piece 请求只服务已封块，经过 `pcdn::Server`
  的票据/配额/限速校验（复用现有 `TicketValidator`/`Limits`/`Lease`），校验失败返回
  `kDenied`/`kNotReady`；
- 索引查询本身不签发下载权限；下载仍需票据或上层鉴权（`Ticket`/token 由服务端配置挂入）。

---

## 5. 客户端 API 与传输适配

```cpp
struct ResourceQueryClientOptions {
  std::chrono::milliseconds query_timeout{3000};
  std::chrono::milliseconds request_timeout{10'000};
  std::size_t max_piece_batch = 256;
  std::uint64_t max_response_bytes = 64ull * 1024 * 1024;
  bool verify_checksum = true;
};

class ResourceQueryClient {
 public:
  /// 通过指定传输或 URL 查询索引；返回原始节点列表，节点排序/选路留给上层策略。
  static Result<std::shared_ptr<ResourceQueryClient>> Create(Loop* loop,
      ResourceQueryClientOptions options = {});
  Task<Result<ResourceQueryReply>> Query(ResourceQuery query, CancelToken token = {});
  Task<Result<BlockProbeReply>> ProbeBlock(BlockProbe probe, CancelToken token = {});
  Task<Result<PieceReply>> FetchPieces(PieceRequest request,
                                       std::shared_ptr<Stream> stream,
                                       CancelToken token = {});
  Task<Result<PieceReply>> FetchPiecesOverHttp(PieceRequest request,
                                               std::string base_url,
                                               CancelToken token = {});
  Task<Result<PieceReply>> FetchPiecesOverWs(PieceRequest request,
                                             std::shared_ptr<Stream> ws,
                                             CancelToken token = {});
};
```

- `TransportAdapter` 内部接口统一同一请求/响应模型；实现：
  `TcpAdapter`（也可承载 KCP/QUIC 的 `Stream`）、`HttpAdapter`（HEAD/GET Range，依赖 `UVPP_HTTP`）、
  `WsAdapter`（依赖 `UVPP_HTTP`）；未编译对应传输返回 `UV_ENOTSUP`；
- 取消/超时：每个请求由 `CancelToken` + `Deadline` 控制；取消时回收 HTTP 请求/WS/流读写，
  不泄漏连接；失败按业务语义返回（找不到节点 `UV_ENOENT`，状态不对 `UV_EAGAIN`/`UV_EPERM`，
  校验失败 `UV_EBADMSG`），不隐藏错误码；
- 分片下载整合：`PieceRequest` 一次最多 `max_piece_batch` 个 piece；HTTP 按连续区间拆请求；
  校验钩子支持 `piece::`/`block::` 现有摘要函数，失败标记 `kChecksumMismatch` 并允许上层重试其他节点；
- 节点选择、换源、重试退避、并发调度不写死在协议层：并行下载的节点会话动态管理与请求分配见
  `docs/PLAN-DOWNLOAD-SCHEDULER.md`（v3.99–v4.02），`pcdn::Scheduler` 或上层策略通过接口接入。

---

## 6. 并行下载节点会话动态管理与请求调度（含劣质淘汰/节点补充）

### 6.1 节点会话池

一个**节点会话**表示到某个资源节点的一条可用下载通道：
TCP/KCP/QUIC 为长连接（QUIC 可多 stream 复用），HTTP(S) 为连接池池化会话，WS(S) 为长连接。
会话状态：`connecting -> ready -> busy/draining -> closed/quarantined`。

- 同一个 `node_id + transport + endpoint` 去重，只保留一个逻辑会话（底层连接池可有多个句柄）；
- 会话按需建立、空闲超时关闭；连接上限由 `max_active_sessions`、`max_sessions_per_node`、
  `max_inflight_per_node`、`max_inflight_bytes_per_node` 控制；
- 每条会话记录在途请求数、在途字节、最近 RTT/吞吐、错误计数、租约/健康状态；
- **动态增删**：索引刷新、劣质淘汰或需求上升时补充会话，需求下降或节点降级时 drain（不再接新请求，
  等在途请求结束或超时后关闭）；`CancelToken` 取消时立即释放会话槽位与在途配额；
- 会话创建/关闭与业务协程解耦：后台维护，请求只拿 `SessionLease`（RAII，析构归还并发与字节配额，
  不持裸指针）。

### 6.2 请求分配策略（可插拔）

```cpp
struct RequestDemand {
  std::string file_id;
  std::uint32_t block_id = 0;
  std::uint32_t piece_count = 1;
  std::uint64_t bytes = 0;
  bool block_probe = false;
  TrafficPriority priority = TrafficPriority::kNormal;
  std::string tenant;
};

struct NodeCandidate {
  ResourceNode node;
  NodeHealth health;   ///< 健康分/滑动窗口/在途数/隔离截止时间
};

class NodeSelectionPolicy {
 public:
  virtual ~NodeSelectionPolicy() = default;
  /// 返回候选优先级分数（越大越优先），或不可选返回 std::nullopt。
  virtual std::optional<double> Score(const NodeCandidate& candidate,
                                      const RequestDemand& demand,
                                      std::int64_t now_ms) const = 0;
  /// 当一轮分配完成后决定是否继续尝试备选节点（重试/对冲）。
  virtual bool AllowRetry(std::uint32_t attempt, int last_error) const {
    (void)attempt; (void)last_error; return attempt < 2; }
};

class NodeSessionManager {
 public:
  static Result<std::shared_ptr<NodeSessionManager>> Create(
      Loop* loop, std::shared_ptr<ResourceQueryClient> query,
      std::shared_ptr<NodeSelectionPolicy> policy,
      NodeSessionOptions options = {});
  /// 为一个请求（block 探测或 piece 批次）分配会话与配额；无可用会话时等待/触发补充。
  Task<Result<SessionLease>> Acquire(const RequestDemand& demand, CancelToken token = {});
  /// 回报结果，用于健康分/熔断/淘汰与补充判断（成功/失败/超时/校验失败/字节数/RTT）。
  void Report(std::string_view node_id, NodeTransport transport,
              const RequestOutcome& outcome);
  /// 注入索引查询结果（自动去重、按需探测/预热）；返回新增可用节点数。
  Result<std::size_t> OnIndexReply(ResourceQueryReply reply);
  void Start();  ///< 启动后台维护：健康检查、索引刷新、会话补充/回收
  void Stop();
  NodeSessionStats Stats() const;
};
```

内置策略（均只做打分/选择，不写死业务）：
- **加权最少负载**（默认）：`score = weight * health / (1 + inflight_requests)`，并叠加
  RTT/带宽估计、优先级加权；避免同一请求集中到单节点；
- **低延迟优先**：RTT EWMA 小者优先，适合实时分片 / 紧急 block 探测；
- **吞吐/带宽优先**：可用带宽高者优先，适合大块下载；
- 可组合租户公平/节点权重（复用 `throttle::WeightedQueue` 思路，不复制实现）。

分配规则：
1. **block 探测与 piece 请求区分**：block 探测只查状态、成本低，独立小配额与超时，可优先走
   低延迟节点；piece 请求按字节配额做背压，不因 block 探测被饿死或反过来阻塞；
2. **同 piece 去重**：同一 `(file_id, block_id, piece_index)` 已有在途请求时，新请求等待其结果
   或合并为跟随者（single-flight），避免多节点重复下载浪费带宽；失败后才允许换节点；
3. **并发与背压**：每节点 in-flight 上限 + 全局字节预算；达到上限时请求排队而不是无限建连接；
   队列按优先级/租户权重服务，取消时从队列移除；
4. **重试与对冲**：主节点失败/超时/校验失败时按策略换备选；可选**延迟对冲**（超过
   `hedge_delay` 仍无结果才向第二个节点发起同一请求，先成功者胜出，另一路取消），默认关闭；
5. **确定性**：分数相同按 `node_id` 字典序，便于测试复现；不在协议层写死“必须直连优先”。

### 6.3 劣质节点判定与淘汰

`NodeHealth` 采用滑动窗口/EWMA（输入：连接成功、请求成功/失败/超时、校验失败、
RTT、超时率、重试次数、在途超限次数）：

- **立即隔离**：连续连接失败达到阈值、连续校验失败（`UV_EBADMSG`，数据错误优先于慢）、
  或单个窗口超时率/失败率越阈值；
- **隔离态**：`quarantined_until` 前分配器不选该节点（`Score` 返回 nullopt），会话 drain 并关闭；
  冷却时间指数退避（`base * 2^n`，上限 `max_quarantine`）；复用 `circuit::Breaker` 半开探测，
  隔离到期后只放有限探测请求，成功 N 次恢复，再次失败重新隔离；
- **滞回防抖**：健康分恢复需连续成功/低于另一阈值，避免刚恢复就再次因抖动被踢；
- **降级而非永久拉黑**：淘汰 = 从活跃集合移除 + 冷却；节点租期到期/节点下线后从索引移除；
  若全部节点都劣质，可返回最近失败错误并继续低频探测，不无限拒绝所有请求；
- **切换成本**：淘汰时在途请求允许完成或按取消策略终止；正在写入的 piece 不重复写；
  上层收到 `UV_EAGAIN` 按策略重试/换源。

### 6.4 新节点动态补充

触发条件（满足其一即可，均可配）：
- 活跃健康节点数低于 `min_active_nodes`，或可用并发/字节容量低于当前排队需求；
- 索引查询 TTL 到期 / 收到 `index_version` 变化 / 周期性刷新；
- 一轮淘汰后活跃节点低于目标（`target_active_nodes`）——触发**限速的**补充查询；
- 某资源首次下载（索引未命中）或本地缓存过期。

补充流程：
1. 通过 `ResourceQueryClient::Query` 拉取 `ResourceNode` 列表（复用 `ttl_ms`，带取消/超时）；
2. 过滤/去重（已存在、已拉黑冷却、租期过期、传输类型不可用/未编译）；
3. 渐进补充：每轮最多新增 `max_new_nodes_per_round`，新节点先作为候选，探测/试下载成功后才升为
   活跃，避免一次涌入大量劣质连接；
4. 查询限速：补充分支单飞（single-flight）+ 冷却/退避，防止节点连续失败时打爆索引服务；
5. 与健康检查/指标联动：`replenish_queries`、`nodes_added`、`nodes_evicted`、`nodes_quarantined`。

### 6.5 测试与验收（调度器层）

- 会话池上限/动态增删/drain/取消归还配额；同节点去重与连接复用；
- 加权最少负载/低延迟/带宽策略分配确定性；block 探测与 piece 请求不互相饿死；
- 同 piece single-flight 合并与失败换源；对冲仅在延迟阈值后发起且胜者取消败者；
- 劣质节点：连续失败/超时/校验错误触发隔离 → 半开探测 → 恢复或重新隔离；隔离期间不再分配；
- 节点补充：活跃节点不足/TTL 到期/淘汰后触发查询；单飞与限速生效；新节点未探测成功前不涌入；
- 全节点不可用时返回明确错误且不泄漏会话/租约；关闭调度器开关无残留依赖。

## 7. 安全、限流与错误语义

- **鉴权**：查询请求可带服务端签发的 token/ticket；服务端 `ResourceQueryService` 通过可注入
  的 `Authorizer` 接口校验（默认允许本机/测试，生产可挂 HMAC/签名）；未授权返回 `kDenied`/
  HTTP 403，不泄露文件是否存在。
- **输入校验**：`file_id` 最大 4096 字节、不允许控制字符；`block_id`/piece 索引不超过配置上限；
  piece 总字节数不超过 `max_piece_batch * piece_size`；HTTP Range 必须单区间，越界 `416`；
  所有响应头/帧长度在分配前检查。
- **限流**：查询接口按连接/租户限速复用现有 `rate_limit`/`throttle`；piece 下载复用 `pcdn::Limits`
  三路限速与每对端在途配额；超过限制返回 `UV_EBUSY`/HTTP 429，不排队无限增长。
- **错误码约定**（统一跨传输）：
  - `UV_ENOENT`：文件/索引/块不存在；
  - `UV_EAGAIN`：块 not-ready / 临时不可用 / 限流稍后重试；
  - `UV_EACCES`/`UV_EPERM`：无权限/票据失效/被拒；
  - `UV_ERANGE`：Range/索引越界；
  - `UV_EMSGSIZE`：请求/响应超过上限；
  - `UV_EBADMSG`：校验和/内容长度不匹配；
  - `UV_ENOTSUP`：该传输未编译或不支持（如 HTTP 服务端不支持 Range）。
- **日志**：不打印完整鉴权 token/密钥；`file_id` 可截断记录；错误不包含内部路径。

---

## 8. 开发排期（v3.95–v3.100）

### v3.95 — 消息模型、TLV/JSON 编解码与资源索引接口

- 新增 `include/uvpp/discovery/resource_query.h`（上述数据模型与限制常量）、
  `src/discovery/resource_query.cc`（TLV 编解码、JSON 映射、`EncodeResourcePath`/`DecodeResourcePath`）；
- 定义 `ResourceIndex` 抽象与 `CatalogBackedIndex`（适配 `signaling::CatalogStore`）、
  内存测试索引；
- 测试：模型 round-trip、未知 TLV 字段透传、长度/索引越界拒绝、非法 UTF-8/控制字符拒绝、
  URL 编码 round-trip、目录索引租期过滤与 block 过滤；
- **验收**：无网络编解码全绿；`UVPP_RESOURCE_QUERY=OFF` 无新增目标/符号。

### v3.96 — 服务端：资源查询、block 探测、piece 响应（TCP/KCP/QUIC/HTTP/WS）

- `ResourceQueryService` 与二进制帧循环适配；`http::Server` 路由（`POST /v1/resource/query`、
  `HEAD`/`GET Range` block、`GET Range` piece）；`ws::Server` 控制+二进制帧；
  未编译 HTTP/WS/KCP/QUIC 时对应适配器返回 `UV_ENOTSUP` 或不构建；
- block 状态绑定 `block::Store` 状态机（present/missing/not-ready/denied）；piece 数据经
  `pcdn::Server` 票据/配额/限速并逐片返回状态；
- 测试：TCP 上 query/block/piece 全流程；HTTP HEAD 200/404/not-ready、HEAD 405 回落 GET Range、
  206 Content-Range 与 416；WS 控制+二进制分包；KCP/QUIC（对应模块开启时）同一契约测试；
  越界/超限/限流/未授权错误码；
- **验收**：至少 TCP + HTTP(S) + WS(S) 契约用例通过；检查 HTTP 响应头/状态映射一致。

### v3.97 — 客户端：跨传输查询与分片请求适配

- `ResourceQueryClient`、`TransportAdapter` 内部接口与 TCP/KCP/QUIC/HTTP(S)/WS(S) 适配；
  HTTP 连续范围合并、非连续索引拆分、HEAD→GET Range 回落；piece 校验钩子与部分失败处理；
- 超时/取消（`Deadline` + `CancelToken`）与连接回收（`defer`）；最大并发/响应字节限制；
- 测试：客户端针对本地服务端在 TCP/HTTP/HTTP+HEAD 回落/WS 上的完整流程；
  与 `KCP`/`QUIC` 开启构型集成；取消后无泄漏、错误码透传、校验失败标记；
  多节点列表返回但不做强制排序（由测试断言返回原始候选）；
- **验收**：同一套客户端契约测试在多传输上通过（无对应模块的组合跳过并记录）。

### v3.98 — 与 PCDN 调度/统一连接管理集成、可观测性与全矩阵

- `pcdn::Scheduler` 可选通过 `ResourceQueryClient` 拉取候选节点并转换为现有候选源；
  `transport::Node`/`ConnectionManager` 承载到 TCP/KCP/QUIC 节点的连接与标签
  （`tag=p2p_peer`/`server_to_server` 按场景挂接）；不改默认调度策略，开关控制；
- 客户端结果缓存（受 `ttl_ms` 控制）与索引版本合并；指标：
  `resource.query.requests/success/failure`、`resource.block.probe`、
  `resource.piece.requests/bytes/checksum_failures`（标签 `transport=...`，低基数）；
- 示例：服务端起索引+块缓存，客户端查询节点后按 block 探测→piece 下载（TCP 与 HTTP Range 各一条）；
- 文档/CHANGELOG/CI：`UVPP_RESOURCE_QUERY` ON/OFF、HTTP/KCP/QUIC 开关组合、
  `UVPP_LINK_DEPS_SHARED` 矩阵；关闭模块无符号回归。

### v3.99 — 并行下载节点会话管理与请求分配

- 实现 `NodeSessionManager` 会话池（TCP/KCP/QUIC/HTTP(S)/WS(S) 适配）、`SessionLease` RAII、
  在途请求/字节配额、队列背压与取消清理；
- 实现 `NodeSelectionPolicy` 内置加权最少负载/低延迟/带宽优先；block 探测独立配额；
  同 piece single-flight 去重与失败换源；可选延迟对冲；
- 测试：并发会话上限、动态增删/drain、优先级/租户公平、single-flight、取消释放配额、
  全忙背压；内存/模拟时钟下的确定性分配；
- **验收**：并发 100+ 请求不超每节点在途上限；取消后无泄漏会话/队列项；无饿死。

### v3.100 — 劣质节点淘汰、健康评分与动态补充

- 实现 `NodeHealth` 滑动窗口/EWMA、`circuit::Breaker` 联动隔离/半开探测/滞回恢复；
  淘汰后会话 drain 与在途请求处理；
- 实现新节点补充：索引刷新触发（最低活跃数/容量不足/TTL/淘汰）、单飞查询限速、
  去重/租约过滤、渐进预热与 `max_new_nodes_per_round`；
- 测试：连续失败/超时/校验失败隔离与半开恢复；全节点劣质时的错误与继续探测；
  淘汰后自动触发补充、索引查询单飞/退避、新节点预热；与 `ResourceQueryClient` 契约联调；
- **验收**：模拟节点批量失效后活跃节点数恢复；不发生查询风暴；指标计数与状态一致；
  `UVPP_RESOURCE_QUERY`/调度器开关关闭时无符号与依赖回归。

---

## 9. 编译开关与依赖

| 开关 | 默认 | 说明 |
| --- | --- | --- |
| `UVPP_RESOURCE_QUERY` | ON | 消息模型/索引接口/服务端核心/客户端核心；零新增第三方依赖 |
| `UVPP_NODE_SCHEDULER` | ON | 并行节点会话管理、请求分配、健康淘汰与动态补充；复用现有 breaker/quality |
| `UVPP_HTTP` | ON | 提供 HTTP(S)/WS(S) 适配器；OFF 时仅保留 TCP/KCP/QUIC 适配 |
| `UVPP_KCP` / `UVPP_QUIC` | ON/按环境 | 对应传输节点与客户端适配随原开关 |
| `UVPP_TLS` | ON | HTTPS/WSS 客户端证书校验与 TLS 服务端依赖现有实现 |

- HTTP(S)/WS(S) 适配复用现有自研 HTTP/WS 栈（无 llhttp 依赖）；
- `file_id` 路径编码/解码与 Range 换算在核心模块，平台无关；
- 所有新增类型放 `include/uvpp/discovery/`（目录重构后），不向公共头暴露第三方类型。

---

## 10. 验证矩阵与风险

| 场景 | TCP | KCP | QUIC | HTTP | HTTPS | WS | WSS |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 资源索引查询 | 契约 | 契约 | 契约 | POST JSON | POST JSON | 文本帧 | 文本帧 |
| block 探测 present/missing/not-ready | 帧 | 帧 | 帧 | HEAD / GET Range | 同左 | 文本帧 | 文本帧 |
| piece 连续范围 | 帧 | 帧 | 帧 | GET Range 206 | 同左 | 二进制帧 | 二进制帧 |
| piece 非连续索引 | 帧 | 帧 | 帧 | 拆多次 Range | 同左 | 二进制帧 | 二进制帧 |
| 取消/超时 | 流关闭/帧取消 | 同左 | RESET_STREAM | 中止请求 | 同左 | cancel 帧 | 同左 |

- **风险：HTTP HEAD 语义不统一** -> 明确回落 GET `Range: bytes=0-0`，服务端总是提供该 Range 探测；
  不支持 Range 的服务端返回 `UV_ENOTSUP`，不降级为整块下载。
- **风险：大 piece 响应拖垮内存** -> 帧/响应上限、客户端逐片聚合、HTTP 流式读取、超限 `UV_EMSGSIZE`。
- **风险：索引与真实块状态不一致** -> `block_probe` 以节点本地 `block::Store` 状态为准；
  索引租期到期自动过滤；下载失败由上层换源。
- **风险：跨传输错误码漂移** -> 统一错误映射表 + 同一套契约测试在各传输上运行；
  HTTP 状态码到 uvpp 错误码集中在一个函数并单测。
- **回退**：`UVPP_RESOURCE_QUERY=OFF` 不编译模块，不影响既有 `pcdn`/`catalog`/`block` 默认行为。

---

## 11. 给 Agent 的一句话计划

> 新增资源查询与分片下载协议层：客户端按 `file_id` 查询索引获取支持 TCP/KCP/QUIC/HTTP(S)/WS(S)
> 的资源节点；下载拆成 block 存在性探测（HTTP 用 HEAD 或 GET Range）与若干 piece 数据请求
> （HTTP 用 GET Range 按连续区间合并/拆分），统一 TLV/REST/WS 映射、状态与错误码、限流与校验，
> 索引与节点选择通过接口注入，模块可编译关闭。

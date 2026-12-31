# LVP MVP Phase 0–5 详细设计
# 单活动 Path 的弱网自适应与自恢复实时图传

**文档版本：** MVP-1.0  
**上游架构文档：** `design-v2.md` V2.1  
**适用范围：** Phase 0–5（开发、测试、验收与实现约束）  
**目标平台：** Linux x86_64 开发机 / Ubuntu / NVIDIA Jetson  
**语言与媒体：** C++20 / GStreamer / RTP / UDP / H.264 / H.265  

---

## 0. 文档目的与边界

本文把 V2.1 专家优化版收窄为可落地、可验收的 MVP：

- **Phase 0**：工程基础、冻结线格式、接口与测试脚手架。
- **Phase 1**：单 Path 的 GStreamer → RTP/UDP → GStreamer 垂直闭环。
- **Phase 2**：`send_by` 显式 Deadline、有界调度、直发 Socket、接收端重组。
- **Phase 3**：Path 健康、探测、容量估计与单活动 Path 的故障检测/恢复。
- **Phase 4**：单一预算控制器与编码码率映射（只自动改码率）。
- **Phase 5**：NACK/RTX、全字节块式 FEC、IDR 恢复，完成弱网自恢复闭环。

**MVP 不做：** 多 Path 并发/包级聚合、多 Path 主备媒体切换（Phase 7）、生产 Noise 握手与密钥管理（Phase 6）、多流全局分配（Phase 8）、自动帧率/分辨率/GOP、跨帧 FEC、Path 专属 MTU 重打包、STAP-A/AP、复杂 B 帧、元数据加密。

> 安全说明：Phase 1–5 使用 `TestKeySecurityContext`（真实 AEAD、固定测试密钥、每 Session 随机盐），不是生产安全。Phase 6 完成 Noise 握手、身份认证、生产密钥与轮换后，才允许真实外场/多机部署。

---

## 1. MVP 目标与成功标准

### 1.1 功能目标

1. 1080p30 H.264/H.265 单 Path 实时编码、打包、传输、重组、解码显示。
2. 发送端使用本端单调时钟计算 `frame_deadline` 与 `send_by`，过期数据主动丢弃。
3. 发送调度器直接持有媒体发送 Socket，无独立 `PathSendQueue` 多跳。
4. Path 独立探测与健康状态；单活动 Path 断开后保持会话并探测恢复。
5. 全局预算器输出单流 `wire_budget_bps`，编码器只自动调整码率。
6. 接收端只向解码器提交完整且依赖链完整的帧；支持 NACK/RTX、全字节 FEC、IDR 恢复。
7. 弱网下支持传输恢复、解码恢复、Path 恢复、会话恢复和编码器恢复。

### 1.2 弱网“自恢复”的 MVP 定义

MVP 的自恢复不是“永不丢包”，而是：

| 恢复层级 | MVP 行为 |
|---|---|
| 传输恢复 | 丢包/突发丢包由 NACK/RTX、全字节 FEC 恢复；超 `send_by` 主动放弃，不无限重传 |
| 解码恢复 | 不完整帧不送解码器；依赖链中断后丢弃并限速请求 IDR；收到 IDR 后重置依赖状态 |
| 队列恢复 | 所有队列/缓存有界；拥塞时按策略丢弃旧帧/过期包，不持续堆积；恢复后只处理新帧 |
| Path 恢复 | 连续探测失败进入 `UNAVAILABLE`；链路恢复后经健康窗口进入 `AVAILABLE`，清空过期队列/令牌，重新开始发送 |
| 会话恢复 | 无 Path/无控制心跳时进入 `DEGRADED`；恢复探测成功后进入 `RECOVERING`，强制 IDR 后回到 `ACTIVE`；不销毁会话、不重置安全计数器 |
| 编码器恢复 | 编码器命令失败或管线异常时有限次重试/重启，随后强制 IDR；不得无限重试或阻塞调度 |
| 解码器恢复 | 解码错误/积压时清空 `FrameQueue`、刷新/重启解码管线、请求 IDR；只显示完整帧 |
| 控制恢复 | 心跳/可靠控制重试有退避和上限；重复/乱序消息幂等；对端重启必须新建会话和新盐 |

MVP **不包含**：多个 Path 同时承载媒体、主备 Path 自动切换；这些属于 Phase 7。Phase 3 的 Path 探测与健康状态为 Phase 7 复用，但 MVP 只允许一个活动媒体 Path。

### 1.3 成功标准

| 类别 | 指标 | MVP 门槛（初始，需实测校准） |
|---|---|---|
| 基本闭环 | 1080p30 H.264/H.265 | T1 连续 30min；丢帧 <0.1%；无持续 RSS 增长 |
| 时延 | 运输段 P95 / P99 | 初始目标 ≤60ms / ≤100ms（同步测量）；未同步只报分段 |
| 弱网 | T2/T5 | 有 NACK/RTX/FEC 的恢复记录；过期后 RTX=0；不完整帧进解码=0 |
| 带宽 | T7 | 2s 内开始降码率，10s 内稳定；稳态 60s 码率变化 ≤6 次/min；2s 内方向反转 ≤2 |
| 恢复 | R1–R8 | 链路恢复后首个完整帧/显示可测；无旧帧污染；无 FD/线程/内存泄漏 |
| 资源配置 | 队列/缓存 | 均不超过配置上限；过载时丢弃有统计，不 OOM |
| 安全测试 | TestKey AEAD | 线包/AAD/tag golden 通过；篡改/重放/错误计数器拒绝；不发明文阻塞 |

---

## 2. 架构与模块

### 2.1 MVP 拓扑

```text
Sender:
Camera/TestSource
  → GStreamer capture/encode
  → appsink (ref only)
  → MediaIngressQueue
  → MediaWorker (map/parse/NAL/timestamp)
  → EncodedFrameQueue
  → TxScheduler [packetize / full-packet FEC / TestKey AEAD / send_by / direct sendmmsg]
  → Single active Path media TX socket
  → UDP Network (single Path, tc netem)
  → Receiver media/control socket
  → PathIo (epoll, classify)
  → RxRawQueue
  → RxAssembly [AEAD verify / dedup / FEC / reorder / frame assembly / fast NACK/IDR]
  → FrameQueue
  → GStreamer appsrc/decode/display
```

控制/探测路径：

```text
Sender/Receiver ControlLoop ⇄ Control/Probe sockets
FastFeedbackWorker ⇄ NACK / KEYFRAME_REQUEST / PATH_REPORT fast queue
```

### 2.2 模块清单与目录

```text
include/lvp/
├── common/        Result, Error, StrongId, Time, Clock, Buffer, BufferPool, Metric
├── queue/         BoundedQueue, QueueStats, DropPolicy
├── wire/          RtpHeader, LvpMeta, LvpSec, WirePacketCodec, FecHeader, RtxHeader
├── security/      ISecurityContext, TestKeySecurityContext, Nonce, ReplayWindow
├── media/         EncodedFrame, MediaAdapter, IEncoderController, NalView
├── scheduler/     DeadlineScheduler, StreamTokenBucket, PathTokenBucket, SchedulerStats
├── path/          PathConfig, PathState, PathManager, PathEstimator, Probe
├── reliability/   IFecBlockEncoder/Decoder, FecBlockManager, RtxCache, RecoveryRegistry
├── control/       ControlHeader, ControlMessage, SessionStateMachine, ControlCodec
├── telemetry/     Metrics, Histogram, TraceEvent, JsonlSink
├── sender/        SenderApp, SenderPipeline
└── receiver/      ReceiverApp, ReceiverPipeline

src/
├── common/, queue/, wire/, security/, media/, scheduler/, path/,
├── reliability/, control/, telemetry/, sender/, receiver/

apps/
├── lvp_sender/    Phase 1 起的发送端进程
├── lvp_receiver/  接收端进程
└── lvp_benchmark/ Phase 2+ 指标/特定测试

tests/
├── unit/          虚拟时钟、无 Socket、无睡眠
├── integration/   loopback/veth、真实定时器/Socket
├── network/       netns + netem 脚本与场景
├── media/         GStreamer/文件源/硬编软编
└── security/      AEAD/AAD/nonce/replay/golden

config/
├── mvp-default.yaml
├── mvp-sender.yaml
├── mvp-receiver.yaml
└── test-mvp.yaml

scripts/
├── build.sh
├── test.sh
├── netem_setup.sh
├── benchmark_mvp.sh
└── soak.sh
```

### 2.3 线程模型（MVP）

| 线程/上下文 | 数量 | 职责 | 禁止 |
|---|---:|---|---|
| GStreamer 媒体线程 | GStreamer 决定 | 采集/编码/解码/显示 | 回调内 map/解析/分配/阻塞 |
| MediaWorker | 1×sender | 映射 GstBuffer、提取 NAL/时间戳、构造 EncodedFrame、执行编码器命令队列 | 阻塞回调；直接改 GStreamer 属性 |
| TxScheduler | 1×sender | 分片、FEC、AEAD、`send_by` 调度、Path 令牌、直发媒体 Socket | 阻塞发送；把发送转到独立大队列 |
| PathIo | 1×endpoint | epoll 接收媒体/控制 Socket；分类入队；发送探测/控制；Path 状态唯一写者 | 解密、FEC 解码、帧重组 |
| FastFeedbackWorker | 1×endpoint | 低延迟处理 NACK/IDR/活跃 Path 报告；发送快速控制消息 | 慢统计/自适应/日志聚合 |
| RxAssembly | 1×receiver | 校验、AEAD、FEC、去重、重排、帧组装、恢复重置 | 等待慢 Path；把不完整帧送解码 |
| ControlLoop | 1×endpoint | 会话、Path 快照聚合、容量估计、全局预算、码率映射、指标快照 | 直接改媒体发送顺序；直接改 GStreamer 属性 |
| GStreamer 解码线程 | GStreamer 决定 | 消费 FrameQueue，appsrc，解码显示 | 等待网络 |

EAGAIN 处理：TxScheduler 持有每 Path 的有界重试环（按字节和时间双限）；下一次调度优先重试，超过 `send_by` 丢弃并计数。禁止另设 `PathSendQueue`。

### 2.4 队列、缓存与上限

| 对象 | 上限（初始） | 满策略 |
|---|---|---|
| `MediaIngressQueue` | 4 帧 / 8MB | 丢最旧引用 |
| `EncodedFrameQueue` | 4 帧 / 8MB | 丢最旧帧；若丢 IDR 记 `keyframe_drop` 并在恢复时请求 IDR |
| TxScheduler EAGAIN 环 | 每 Path 256KB / 50ms | 丢过期/最低优先级；计数 |
| `RxRawQueue` | 4096 包 / 8MB | 丢最旧或过期包；控制走独立队列 |
| `FrameQueue` | 4 帧 / 16MB | 丢最旧不完整/过期帧 |
| `FastFeedbackQueue` | 256 事件 / 256KB | 保留当前帧 NACK/IDR；丢过期报告 |
| `ControlQueue` | 512 消息 / 512KB | 丢探测/冗余报告；保留会话关键消息 |
| RTX cache | 2s 或 16MB | 淘汰最旧；释放/清零 |
| FEC blocks | 最多 2 帧在途 | 超时中止并计数 |
| Reorder assemblies | 4 帧 / 16MB | 淘汰最旧不完整帧 |
| Control dedup table | 1024 项 / 2s | 淘汰最旧；防无限增长 |
| BufferPool | 默认 64MB（可配置） | 池耗尽丢帧/计数；不得无限分配 |

所有上限来自配置；生产配置修改需要测试记录。

### 2.5 单一写者与单一预算

- Path 状态唯一写者：PathIo；TxScheduler 读取不可变快照。
- 流媒体发送唯一决策者：TxScheduler；无第二发送队列/第二选路器。
- 全局预算唯一决策者：GlobalBudgetAllocator（ControlLoop）；编码器只执行映射。
- 接收重组/依赖状态唯一写者：RxAssembly。
- 会话状态唯一写者：ControlLoop；PathIo/FastFeedback 只提交事件。
- 编码器状态唯一写者：MediaWorker 的命令执行上下文。

---

## 3. 时间、ID 与 Deadline

### 3.1 时钟

- 发送/接收调度使用各自 `CLOCK_MONOTONIC`。
- 测量时钟：单机 netns 使用同一内核 MONOTONIC；跨机用 PTP/chrony，记录同步不确定度；`UNSYNCHRONIZED` 时不输出精确单程时延/AoI。
- 内核时间戳若使用 `SO_TIMESTAMPNS`，必须显式转换到测量时基，禁止与 MONOTONIC 混算。
- 所有时间源通过 `IClock` 注入，测试使用 `FakeClock`，禁止真实 `sleep` 的单测。

### 3.2 标识

| ID | 规则 |
|---|---|
| SessionId | 128-bit，随机会话 ID；控制头携带；媒体通过会话密钥/SSRC 绑定 |
| StreamId | 16-bit，Session 内唯一 |
| PathId | 16-bit，Session 内唯一；接口名仅为属性 |
| FrameId | 64-bit，Stream 内递增；恢复时不得回退 |
| PacketId | 64-bit，Stream 内递增；同帧连续 |
| RtpSequence | 16-bit，每 SSRC 独立；显式回绕 |
| RtpTimestamp | 32-bit，90kHz；显式回绕 |
| TxCounter | 64-bit，每（方向、域、epoch）独立；每 AEAD 调用递增；不随 Path/重传/恢复重置 |

### 3.3 Deadline 与 send_by

```text
frame_deadline = capture_ns + max_transport_latency_ms(stream) * 1e6
send_by = frame_deadline
          - transport_and_receiver_reserve_ns
          - safety_margin_ns
```

- `transport_and_receiver_reserve` 初始由配置给出，运行期按实测 p95 校准；包含分片/AEAD/FEC 计算、最小网络交付、接收重组/解码输入余量。
- 准入与丢弃全部使用 `send_by`：`now >= send_by - drop_guard` 即丢弃。
- 接收端不使用发送端绝对时间；以首包到达启动本地 `assembly_window_ms`，并确保窗口覆盖 FEC 恢复与 RTX RTT 上限。
- 新完整帧到达立即淘汰旧不完整帧；不等待固定帧数。

---

## 4. V1 线协议（MVP 冻结）

### 4.1 RTP 固定头与扩展

- RTP 固定头 RFC 3550；`P=0`、`CC=0`、`X=1`（携带扩展）。
- 扩展使用 **RFC 5285 two-byte header**，profile `0x1000`；同一 Stream 不得混用 one-byte/two-byte。
- 元素 ID：1 = LVP-Meta（24 字节），2 = LVP-Sec（12 字节）；其余保留。
- 扩展总长度 4 字节对齐；填充字节全 0。
- 媒体/RTX/FEC 使用独立 SSRC 和 PT；原始媒体序列号按 Stream 的媒体 SSRC 独立分配，**不按 Path 分配**。

**注意：** RFC 5285 one-byte header 的 length 为 4 bit，仅允许 1–16 字节数据，不能承载 24 字节 LVP-Meta；因此 V1 必须使用 two-byte header。

### 4.2 LVP-Meta（24B）

| 偏移 | 长度 | 字段 | 说明 |
|---|---|---|---|
| 0 | 1B | `version:4 / flags:4` | version=1；flags：keyframe(0)、disposable(1)、retransmission(2)、fec_repair(3)，其余保留 |
| 1 | 2B | `stream_id` | 大端 |
| 3 | 1B | `frame_type` | UNKNOWN=0/IDR=1/I=2/P=3/B=4 |
| 4 | 2B | `packet_index` | 帧内包索引，从 0 开始 |
| 6 | 2B | `packet_count` | 原帧总包数；FEC 修复包为修复包总数 |
| 8 | 8B | `frame_id` | 大端 |
| 16 | 8B | `packet_id` | 大端；媒体为源包；RTX 为原始源包；FEC 修复为修复包 ID |

不携带 `frame_budget_us` 等发送时间；发送预算只在发送端本地使用。

### 4.3 LVP-Sec（12B）

| 偏移 | 长度 | 字段 | 规则 |
|---|---|---|---|
| 0 | 2B | `key_epoch` | 当前密钥 epoch |
| 2 | 1B | `security_flags` | bit0 = encrypted，V1 必须为 1；其余保留必须为 0 |
| 3 | 1B | `reserved` | 必须为 0 |
| 4 | 8B | `tx_counter` | 大端；当前方向/域计数器 |

安全模式下缺 LVP-Sec、flags 非法、reserved 非零、AEAD 失败、epoch 错误均 `security_drop`，不得回退明文。

### 4.4 TestKey AEAD 与 AAD

MVP 使用真实 AEAD（ChaCha20-Poly1305）与固定测试密钥：

- 每 Session 生成随机 4 字节 `key_salt`；`salt` 不重复；计数器从 0 开始，同一 Session 内不重置。
- 密钥域：`media_c2s`、`media_s2c`、`rtx_c2s`、`rtx_s2c`、`fec_c2s`、`fec_s2c`、`control_c2s`、`control_s2c`；由固定测试主密钥 + 域标签 + salt 通过 HKDF 派生。
- Nonce(12B) = `salt[4] || tx_counter_be[8]`。
- 媒体 AAD 固定为：

```text
ASCII("LVP1/MEDIA")
|| domain_byte
|| rtp_fixed_header(12B)
|| extension_header(4B, profile=0x1000 + length)
|| LVP_Meta_element(2B header + 24B)
|| LVP_Sec_element(2B header + 12B)
|| extension_padding(全 0)
|| payload_length_be32
```

- 控制 AAD = `ASCII("LVP1/CTRL") || domain_byte || control_header(48B)`。
- 标签 16 字节附加在负载后；接收端复算 AAD 验证。
- 安全模式 LVP-Meta 明文但被认证；MVP 不承诺元数据机密性。
- 多路径复制（Phase 9）、RTX、FEC 修复包、重传均重新加密并分配新 `tx_counter`；逻辑 `packet_id` 可不变。
- 计数器不得回绕；达到配置上限时 MVP 需重启/新 Session，Phase 6 生产实现密钥轮换。
- 进程重启或新 Session：使用新的随机 salt 和 SessionId；不得沿用旧 Session 计数器。

### 4.5 RTX/FEC 线格式（MVP 冻结）

- **媒体包：** 原始 RTP 头 + 扩展 + 密文负载 + 16B tag。
- **RTX 包：** 独立 `ssrc_rtx`/PT；LVP-Meta 置 retransmission，复制原 `frame_id/packet_id/index/count`；明文负载 = `original_rtp_seq(2B) || original_codec_payload`；整包重新 AEAD。
- **FEC 修复包：** 独立 `ssrc_fec`/PT；LVP-Meta 置 fec_repair；`frame_id` 指向被保护帧，`packet_id` 为修复包 ID；密文负载内为 FEC 块头 + 校验数据。
- **FEC 块头（最小字段）：** `version`、`scheme`、`block_id`、`frame_id`、`base_packet_id`、`k`、`r`、`repair_index`、`block_deadline_us`、每源包 `(packet_index, wire_len)` 长度表；完整字节布局在 ADR-0005 冻结。
- **FEC 保护对象：** 完整源线包全部字节（RTP 头 + 扩展 + Meta/Sec + 密文 + tag），按块内最大长度补零；V1 每帧一个连续块，禁止跨帧。
- **FEC 恢复：** 先解密修复包，重建缺失源线包，按原 `tx_counter`/AAD 验证，通过后按 `packet_id` 去重。
- **NACK：** 不直接携带缺失 `packet_id` 列表；按 `SSRC + frame_id(可推断时) + packet_index 区间 + RTP 序号区间/位图 + 本地等待` 请求；整帧/关键帧缺失优先 `KEYFRAME_REQUEST`。
- **去重：** 接收端统一按 `packet_id` 登记 FEC/RTX 恢复；先通过 AEAD/重放并登记成功者胜出。

### 4.6 控制协议（MVP 子集）

固定 48B 控制头（magic/version/type/flags/session_id/message_id/key_epoch/tx_counter/payload_len/reserved）+ 负载 + 16B tag。MVP 控制负载可先用固定二进制结构或 Protobuf；**接口在 Phase 0 冻结，Protobuf 在 Phase 1 接入**。

MVP 消息：

`SESSION_CREATE_REQ/RSP`、`SESSION_UPDATE_REQ/RSP`、`SESSION_CLOSE`、`SESSION_KEEPALIVE`、`STREAM_ADD/UPDATE/REMOVE/PAUSE/RESUME`、`PATH_ADD/UPDATE/REMOVE`、`PATH_PROBE_REQ/RSP`、`PATH_REPORT`、`STREAM_FEEDBACK`、`PACKET_NACK`、`KEYFRAME_REQUEST`。

规则：

- 可靠消息：`message_id` 幂等；重传新 `tx_counter`；指数退避；最大重试；超时明确失败。
- 去重表有上限（MVP 1024 项 / 2s），不得无限增长。
- 控制逻辑上属于 Session，可由任意健康 Path 控制 Socket 承载；控制头不绑定 Path。
- 探测必须认证并校验源端点/PathId；未认证探测响应不得改变 Path 状态。
- 媒体包在 `STREAM_ADD` 生效前到达或 SSRC 未协商：直接丢弃并计数。
- MVP 使用 TestKey，**跳过 Noise 握手**；Phase 6 将 `AUTHENTICATING` 状态接入同一状态机，不得改变控制语义。

### 4.7 MTU 与兼容

- `session_mtu = min(启用 Path MTU)`，默认 1200；扣除 IPv4/IPv6/UDP/RTP/扩展/标签；禁止 IP 分片。
- V1 不做 Path 专属重打包。
- 兼容表述固定为：“RTP 线语法兼容”；仅明文、单 Path、无 RTX/FEC/多路径/预丢弃且 SDP 正确时标准接收端可忽略扩展并解码；安全/RTX/FEC/多路径需 LVP 接收端。

---

## 5. 数据模型与关键接口

### 5.1 结构体（MVP 必需）

- `SessionConfig/Runtime`、`StreamConfig/Runtime`、`PathConfig/PathState`。
- `EncodedFrame` 含 `capture_ns/encode_done_ns/frame_deadline_ns/send_by_ns/type/is_reference/disposable/packet_count/BufferRef`。
- `MediaFragment` 含 `packet_id/stream_id/frame_id/packet_index/packet_count/rtp_sequence/rtp_timestamp/flags/frame_buffer 视图`。
- `ScheduledPacket` 含 Path、尝试次数、调度时间、Deadline、`tx_counter`。
- `ReceivedPacket` 含入口 Path、接收时间、加密视图、解析字段；解密后为 `DecryptedPacket`。
- `FrameAssembly` 含 `frame_id`、已收索引、FEC 恢复索引、本地 assembly deadline、damage 状态。
- `RecoveryRegistry` 记录 `packet_id` 的来源（direct/FEC/RTX）、验证状态、交付状态。

### 5.2 接口

```cpp
class IClock {
public:
    virtual TimestampNs nowNs() const = 0;
};

template <typename T>
class BoundedQueue;

class ISecurityContext {
public:
    virtual Result<SealedPacket> seal(const PlainPacketView&, const ClearHeaderView&, KeyDomain) = 0;
    virtual Result<PlainPacket> open(const SealedPacketView&, const ClearHeaderView&, KeyDomain) = 0;
    virtual Result<void> rekeyForNewSession(const SessionId&) = 0;
    virtual void zeroize() = 0;
};

class IFecBlockEncoder {
public:
    virtual Result<void> addSource(const WirePacketView&, PacketId) = 0;
    virtual Result<std::vector<WirePacket>> finalize(const FecBlockConfig&) = 0;
    virtual void abort() = 0;
};

class IFecBlockDecoder {
public:
    virtual Result<FecAddResult> addPacket(const WirePacketView&) = 0;
    virtual Result<std::vector<WirePacket>> recoverBefore(TimestampNs local_deadline) = 0;
};

class IEncoderController {
public:
    virtual Result<EncoderCapabilities> capabilities() const = 0;
    virtual Result<void> setBitrate(uint32_t bps) = 0;
    virtual Result<void> setFrameRate(uint16_t fps) = 0;
    virtual Result<void> setResolution(uint16_t w, uint16_t h) = 0;
    virtual Result<void> setGop(uint16_t gop_ms) = 0;
    virtual Result<void> requestIdr() = 0;
};
```

所有接口返回 `Result<T, Error>`；错误必须带模块/阶段/原因码；不得用异常在数据路径传播。

### 5.3 错误码最小集

`OK`、`INVALID_ARGUMENT`、`INVALID_WIRE_FORMAT`、`SECURITY_DROP`、`EXPIRED`、`QUEUE_FULL`、`NO_PATH`、`PEER_UNAVAILABLE`、`ENCODER_UNAVAILABLE`、`DECODER_UNAVAILABLE`、`FEC_FAILED`、`RTX_EXPIRED`、`RESOURCE_LIMIT`、`INTERNAL`。

---

## 6. MediaAdapter 与 GStreamer 契约

### 6.1 发送端

1. GStreamer 采集/编码；`appsink` 回调只 `gst_buffer_ref` + `try_push` 到 `MediaIngressQueue`，不做 map/解析/分配；队列满丢引用并计数。
2. MediaWorker 映射缓冲、提取 NAL 视图和 PTS/DTS，构造 `EncodedFrame`；PTS 映射到发送端 MONOTONIC；`encode_done_ns` 在访问单元就绪后记录。
3. `capture_ns` 取源 PTS 映射值；缺失时使用当前接收时刻并标记 `estimated`，不得混用时钟域。
4. 编码器命令通过 `EncoderCommandQueue` 提交到 GStreamer 所属串行上下文并返回回执；ControlLoop 不直接调用 GStreamer API。
5. 编码器不支持的设置返回 `ENCODER_UNAVAILABLE`；不得假装成功。

### 6.2 接收端

1. RxAssembly 只把完整、依赖链完整的帧放入 `FrameQueue`。
2. 单一串行线程从 `FrameQueue` 推送 `appsrc`，携带 PTS/DTS；禁止并发 push。
3. 解码器错误/管线异常：清空 `FrameQueue`，执行 flush/重启（有界次数），请求 IDR，计入 `decoder_recovery`。
4. 显示端只显示最新完整帧；不完整帧不得进入解码器。

### 6.3 测试替身

Phase 0/单元测试提供 `FakeMediaAdapter`：按帧间隔生成带 NAL 负载的 `EncodedFrame`；接收端记录完整帧。生产二进制不得包含测试替身。

---

## 7. Deadline Scheduler（MVP 详细）

### 7.1 准入

```text
onFrameReady(frame):
    frame.deadline = capture + B
    frame.send_by = deadline - reserve - safety
    if now >= send_by - drop_guard: drop; maybeRequestIdr; return
    fragments = packetizer.split(frame, session_mtu)
    if fecEnabled: collect source wire packets into per-frame FEC block
    enqueue fragments with deadline/send_by
```

### 7.2 调度循环

1. 用全局预算快照补充每 Stream 令牌桶。
2. 候选集合：未过期、已分片、未发送的媒体包；控制队列单独严格优先。
3. 排序：优先级类（P1 主视频优先）→ `send_by` → `packet_index` → 同优先级流轮转。
4. Path 令牌：MVP 只有一个活动 Path；若 Path 不 `AVAILABLE/DEGRADED` 或令牌不足，不发送；若无可选 Path，按 `send_by` 等待/丢弃。
5. 线包构造：RTP + Meta + Sec + AEAD + tag；调用媒体 Socket `sendmmsg` 直发。
6. `EAGAIN`：放入 TxScheduler 自己的有界重试环；下次唤醒优先重试；超 `send_by` 丢弃并 `tx_eagain_drop`。
7. 每轮结束更新队列/令牌/Drop 统计；不得忙等。

### 7.3 丢弃规则

- 过期包不发送。
- 帧关键包丢失且 FEC/RTX 不可能在 `send_by` 前恢复：标记帧损坏，丢弃该帧未发包，必要时限速请求 IDR。
- FEC 块仍可关闭时不提前标记整帧损坏；成员被主动丢弃则中止整块。
- IDR 优先保留，但不得越过 `send_by`。
- 不完整帧不得送解码器；接收端丢弃后请求 IDR。

### 7.4 接收重组

- 首包到达启动 `assembly_window_ms`；窗口覆盖 FEC/RTX；到期未完整则丢帧并记录 `receiver_late_or_timeout`。
- 新完整帧到达淘汰旧不完整帧；不等待固定 1.5 帧。
- 依赖链：V1 关闭 B 帧、闭 GOP，所有 P 帧视为参考；丢失任意必要包即依赖链中断，直到 IDR。
- 恢复：依赖中断后清空后续帧，限速 `KEYFRAME_REQUEST`；IDR 到达后重置 assembly 状态。

---

## 8. Path Manager 与容量估计（MVP）

### 8.1 Path 状态机

```text
INITIALIZING → PROBING → AVAILABLE ⇄ DEGRADED
                  │          │          │
                  ▼          ▼          ▼
             UNAVAILABLE ← RECOVERING ←+
                  │
               DISABLED
```

- PathIo 唯一写者；TxScheduler/ControlLoop 只读快照。
- MVP 只有一个活动媒体 Path；额外 Path 可配置为探测/备份，但**不切媒体**（Phase 7 才切）。
- 探测 RTT：请求带 `t1`；接收端返回本地处理时长 `t3-t2`；`rtt=(t4-t1)-(t3-t2)`。
- 连续失败阈值/健康窗口/探测间隔配置化；探测需认证，防止伪造改变状态。
- 单次异常不判 `UNAVAILABLE`；恢复后必须连续健康窗口才回 `AVAILABLE`。

### 8.2 容量估计

- 以共享瓶颈组为单位，`shared_group_id=0` 独立；组内只维护一个估计器。
- 反馈按 `packet_id` 去重，多路径副本不重复计费（MVP 单 Path 仍保持该规则，为 Phase 7/9 复用）。
- 初始用配置 `initial_capacity_bps`，标记 `confidence=LOW/valid=false`；不按 0 或网卡标称速率。
- 拥塞/丢包持续恶化时乘性下调；稳定后才加性探测；单次报告不暴涨。
- Path 断链/恢复时容量估计失效，恢复后重新从保守下界开始，禁止沿用断链前高容量。
- 输出 `capacity_bps/available_bps/confidence/valid_until`；`available_bps` 扣安全余量。

### 8.3 弱网 Path 恢复（MVP 重点）

- 断链检测：连续 N 次探测无响应或对端报告超时；进入 `UNAVAILABLE`，记录 `t_detect`。
- 断链期间：TxScheduler 停止选包；丢弃/清空过期包、EAGAIN 环、FEC 在途块和 RTX 过期缓存；保留会话和密钥。
- 探测退避：从 `probe_interval_ms` 逐步增至 `probe_backoff_max_ms`，不得 hammer 网络；恢复后重置。
- 恢复条件：连续 `recovery_healthy_count` 次成功探测，达到 `recovery_hold_ms`；进入 `RECOVERING` → 健康窗口满足后 `AVAILABLE`。
- 恢复动作：重置 Path 令牌桶/整形等待；通知 ControlLoop 重新初始化容量估计（低置信度）；通知发送端强制新 IDR；接收端清空旧重组并等待 IDR。
- 抖动抑制：`unavailable → available` 切换次数超过窗口上限时延长健康窗口并告警，不无限振荡。

---

## 9. 单一预算与编码码率映射（MVP）

### 9.1 预算

```text
B_control_reserved = min(control_reserve_bps, control_max_bps)
B_available = max(0, capacity_estimate - B_control_reserved - safety_margin)
wire_budget_bps = B_available  (MVP 单流)
media_bitrate_bps = floor(wire_budget_bps / (1 + measured_overhead_ratio))
```

- 开销包括 RTP/扩展/标签/FEC/RTX/头部；用 EWMA 校正；不得只按裸视频码率。
- 编码器最终 setpoint = `min(desired, media_bitrate_bps)`；MVP 只有一个控制者，不另设自适应总上限。
- 控制预留独立；控制消息不得被视频饿死。

### 9.2 码率稳定

- 单次降幅 ≤20%，单次升幅 ≤10%；最小间隔 ≥500ms；滞回 5%；最小/最大码率硬限。
- 拥塞（队列/整形等待高、Deadline Miss 高、丢包伴随时延上升）→ 降码率，2s 内开始，10s 内稳定。
- 丢包但时延稳定 → 优先 FEC/RTX，不立即大幅降码率。
- 稳定低时延/低丢包达到 `stable_hold_ms` → 探测性升码率；恶化则回退。
- V1 自动只改码率；帧率/分辨率/GOP 仅手动控制面变更，需帧边界/管线安全点，不得自动触发重启风暴。

---

## 10. Reliability Manager（MVP）

### 10.1 快速反馈与 NACK

- RxAssembly/PathIo 接收分类后，NACK/IDR/活跃 Path 报告进入 `FastFeedbackQueue`，由 FastFeedbackWorker 立即处理，不等待 ControlLoop。
- NACK 按 SSRC/帧/包索引区间/RTP 序号区间请求；整帧缺失或关键帧缺失直接 `KEYFRAME_REQUEST`。
- NACK 认证、限速、合并；重复 NACK 有最小间隔和最大次数；过期帧不请求。
- FEC/RTX 统一 `RecoveryRegistry`：先通过 AEAD/重放并登记成功者胜出；后到副本丢弃。

### 10.2 RTX

- 缓存只登记真正发送过的源包；未发送、主动丢弃、中止 FEC 块的包不得复活。
- 缓存时间+字节双限；淘汰释放引用/清零；保存源帧缓冲引用而非无限复制明文。
- 收到 NACK：按 RTP 序号映射源包；若 `now + RTT + tx_time + safety > send_by`，拒绝并计数。
- 可行则构造 RTX 子流包，新 `tx_counter` 重新 AEAD；重试次数有上限；RTX 不挤占控制预留。

### 10.3 全字节 FEC

- 每帧一个连续块；保护完整线包全部字节；成熟 GF(256) RS；V1 禁止跨帧；源包成员被主动丢弃时中止整块。
- 源包立即发送；块关闭后立即发修复包，不等块 Deadline；块超时不可关闭则不发送不可达修复包。
- 接收端解密修复包 → 重建缺失源线包（含原转/扩展/计数器/tag）→ 重新 AEAD + 重放 → 去重/重组。
- `assembly_window_ms` 覆盖 FEC 恢复 + RTX 上限；FEC 开销计入预算。
- FEC 块不得阻塞后续帧；块状态机独立。

### 10.4 IDR 与依赖

- 发送端/接收端均可请求 IDR；合并、限速、最大未完成 1 个；默认最小间隔 200ms（配置）。
- 收到 IDR：清空旧依赖状态；旧帧在途数据不得拼到新 IDR。
- 不完整帧不送解码器；依赖中断显示最后完整帧并等 IDR；解码器错误隐藏不作为默认。

### 10.5 统计

`fec_recovery_rate = 恢复源包数 / 全部丢失源包数`（含失败块，不以“可恢复”做循环分母）；另报块级/帧级；`rtx_success_rate` 分母为实际 RTX 发送尝试；统计 FEC/RTX 字节/源字节、缓存淘汰、过期拒绝、IDR 请求/拒绝、恢复 P95。

---

## 11. 弱网自恢复专项设计（MVP 核心）

### 11.1 恢复状态机

Session 级：

```text
ACTIVE
  │  Path 连续失败 / 心跳超时 / 所有 Path 不可用
  ▼
DEGRADED        // 停止媒体发送，保留会话、密钥、SSRC 映射；继续探测/心跳
  │  探测成功达到门限
  ▼
RECOVERING      // 重建队列/令牌/容量；通知编解码恢复；强制 IDR
  │  首个完整 IDR 帧完成并进入 FrameQueue
  ▼
ACTIVE
```

Path 级：

```text
AVAILABLE → DEGRADED → UNAVAILABLE → RECOVERING → AVAILABLE
```

恢复原则：

- **不销毁会话**：断链不重新握手、不重置密钥/计数器、不重建 SSRC。
- **不复活旧数据**：断链/恢复时清理过期媒体队列、EAGAIN 环、FEC 在途块、过期 RTX 缓存；不重发历史帧。
- **先 IDR 再恢复画面**：恢复后发送端必须发新 IDR；接收端在 IDR 前丢弃所有非 IDR 帧；IDR 完整后恢复显示。
- **有界探测/退避**：探测和 IDR 请求均限速，不因失联持续打满网络。
- **计数器连续**：TestKey 的 `tx_counter` 在断链/恢复期间继续递增，不得归零；新 Session 才生成新 salt/计数器。
- **状态可观测**：记录恢复尝试、成功、时间、丢弃原因和旧帧拒绝数。

### 11.2 故障与动作表

| 故障 | 检测 | 立即动作 | 恢复条件 | 恢复后动作 |
|---|---|---|---|---|
| 随机丢包 | RTP 缺口/反馈 | NACK 合并限速；FEC 块按截止解码 | 缺失包补回或过期 | 完整帧继续；不中断会话 |
| 突发丢包 | 块缺口/反馈 | 全包 FEC 修复；必要时 RTX | 块关闭/恢复成功，未超窗口 | 继续；记录恢复率 |
| 带宽骤降（T7） | 队列/整形/RTT/反馈 | 预算乘性下调；暂停低优先级（MVP 单流降码率） | 稳定低队列/低丢包 | 缓慢加性升码率；不瞬时拉满 |
| Path 断开 | 连续探测失败/报告超时 | 进入 DEGRADED/UNAVAILABLE；清发送环/过期缓存；停止选包 | 连续探测成功 + 健康窗口 | Path 令牌重置；强制 IDR；重估容量 |
| Path 恢复抖动 | 状态快速切换 | 延长健康窗口/退避；禁止切回风暴 | 稳定健康窗口 | 记录；避免反复 |
| 关键帧丢失 | 帧完整度/依赖 | 丢弃后续不可解码帧；合并 KEYFRAME_REQUEST | 新 IDR 完整到达 | 清旧 assembly；恢复显示 |
| 解码器错误/卡顿 | 解码错误/FrameQueue 积压 | 清 FrameQueue；flush/重启（有界）；请求 IDR | 解码器恢复且 IDR 完整 | 继续；不重复无限重启 |
| 编码器失败 | 命令无回执/管线错误 | 有限重试/重启；暂停该流发送 | 编码器回执成功 | 强制 IDR；恢复调度 |
| 控制心跳丢失 | Keepalive 超时 | Session DEGRADED；继续探测；不销毁状态 | 控制恢复 + 健康 Path | 重发关键状态；IDR 恢复媒体 |
| 控制消息重复/乱序 | message_id/epoch | 幂等去重/重 ACK；限制去重表 | 正常窗口 | 不重复执行 |
| 队列/缓冲池过载 | 水位/池耗尽 | 按队列策略丢旧/丢低优先级；计数 | 水位恢复正常 | 丢弃旧帧；必要时 IDR |
| 对端进程重启 | 心跳丢失 + 新 SessionId/计数器 | 旧 Session 拒绝；不接收旧包 | 新 Session 建立/控制就绪 | 新 salt/新计数器；强制 IDR；不从旧状态拼接 |

### 11.3 恢复动作的线程归属

- PathIo：检测 Path/心跳，更新 Path 快照，向 ControlLoop 提交 `PEER_UNAVAILABLE/PATH_RECOVERED` 事件。
- ControlLoop：Session 状态机、恢复事件、预算重估、编码器命令、IDR 请求。
- TxScheduler：接收恢复快照后清理发送环/过期包/中止 FEC 块，恢复后按新 IDR 发送。
- RxAssembly：收到 `SESSION_RECOVERING` 提示或本地检测到断链后清空旧 assembly/FrameQueue，设置 `recovery_floor_frame_id`；只接受 `frame_id > floor` 的 IDR，后恢复完整帧。
- MediaWorker/解码线程：执行编码器/解码器重启/flush，返回回执。
- FastFeedbackWorker：在恢复窗口发送限速 IDR 请求；不发送历史 NACK。

### 11.4 防止恢复风暴

- Path 探测：指数退避，最大间隔配置上限；恢复健康窗口 ≥ `recovery_hold_ms`。
- IDR：最小间隔 200ms 起，单 Stream 未完成请求最多 1 个，失败重试有上限。
- 编码器重启：滑动窗口内最多 `max_encoder_restarts` 次；超限进入 `ENCODER_FAILED`，停止该流并报告，不无限重启。
- 解码器重启：窗口内最多 `max_decoder_restarts` 次；超限停止显示并告警，等待控制恢复。
- 控制可靠消息：指数退避 + 最大重试；会话关键消息失败进入 DEGRADED/FAILED，不无限刷。
- 恢复指标：`recovery_attempts`、`recovery_success`、`recovery_time_ms`、`idr_requests`、`stale_frames_dropped`、`path_flap_count`、`encoder_restarts`、`decoder_restarts`。

---

## 12. 可观测性与指标（MVP）

每帧 trace：`run_id`、git SHA、配置哈希、stream/frame/packet、`capture_ns`、`encode_done_ns`、`send_by_ns`、调度入/出队、Socket 发送/接收时间（内核时间戳如可用）、接收重组、`appsrc/解码输入`、显示；跨机附加同步状态/不确定度。

关键指标：

- `sender_sojourn`、`receiver_sojourn`、`transport_latency`（仅同步）、`glass_to_glass_latency`（LED/高速摄像机）。
- `sender_deadline_drop`、`receiver_late_or_timeout`、`e2e_deadline_miss`（仅同步）。
- `frame_delivery_rate`、`frame_drop_rate`（分主动/过期/依赖链）、`fec_recovery_rate`、`rtx_success_rate`。
- `path_rtt/jitter/loss/capacity/confidence/state`、`path_recovery_time`、`session_recovery_time`。
- 队列水位/丢弃、缓冲池、RTX 缓存、FEC 块状态、CPU/GPU/内存/线程/FD。
- AoI：`display_ts - capture_ts`；无新帧时持续增长并计入冻结；未同步标 `aoi_estimated_ms`。

---

## 13. 测试与验收

### 13.1 测试拓扑

```text
ns_sender -- veth_s --(netem egress)--> ns_router --(netem egress)--> ns_receiver
```

- 每 Path 两段 netem，双向延迟/丢包均配置；T13 上下行不对称。
- 禁用 GSO/TSO/GRO；统一 MTU；用 `tc -s` 与 pcap 校验生效。
- T7 带宽限制用 htbc/tbf；突发丢包用 `gemodel`；断链用 `ip link`/100% 丢包；记录 t0/恢复时刻。
- 单机 netns 共享内核 MONOTONIC；跨机记录同步不确定度。

### 13.2 基础测试矩阵

T1 clean、T2 1% 随机丢包、T5 10% 突发丢包、T6 RTT 10–100ms、T7 20→2Mbps、T8 断链、T9 恢复、T12 乱序/重排、T15 关键帧丢失、T16 时钟未同步、T17 篡改/截断、T21 FEC/RTX 竞争、T23 回绕/旧计数器恢复。

### 13.3 自恢复专项场景

| 场景 | 注入 | 验收 |
|---|---|---|
| R1 单 Path 断链 2s 后恢复 | 100% 丢包/接口 down 2s | 恢复后首个完整帧 ≤1s；无旧帧显示；会话存活；计数连续 |
| R2 断链 10s 后恢复 | 长时间中断 | 不无限探测/不刷日志；恢复健康窗口后恢复；无 OOM |
| R3 队列过载 | 编码速率 > 链路/暂停消费 | 队列有界；丢旧帧；恢复后只处理新帧 |
| R4 解码器卡顿/错误 | 注入 flush/错误 | 有界重启；请求 IDR；无花屏帧；恢复可测 |
| R5 编码器命令失败 | 注入命令失败/无回执 | 有界重试/重启；超限停止流并报错；不阻塞调度 |
| R6 控制丢包/重复/乱序 | T2/T12 对控制路径 | 幂等、重试有界；会话不误断 |
| R7 对端重启 | 重启 sender/receiver | 新 Session/新 salt；拒绝旧包；无 Nonce 复用 |
| R8 Path 抖动 | 反复 up/down | 健康窗口/退避抑制震荡；切换次数受控 |
| R9 旧包晚到 | 恢复后注入旧 frame_id/旧 counter | 拒绝旧帧；不污染新 IDR/显示 |
| R10 计数器边界 | TestKey 计数器接近上限 | 不溢出复用；拒绝/关闭并报告 |

### 13.4 Phase 0–5 阶段门槛

| 阶段 | 最小验收 |
|---|---|
| Phase 0 | 编译/单测/ASan/UBSan；two-byte Meta/Sec/AAD/tag/Nonce golden；解析 fuzz；队列满策略；缓冲池；虚拟时钟；无未决 ADR 阻塞 Phase 1 |
| Phase 1 | 1080p30 H.264/H.265 T1 30min；丢帧 <0.1%；无持久 RSS 增长；时延/吞吐/丢包指标；TestKey AEAD 全包格式 |
| Phase 2 | T7/T12 各 5min；队列不越界；不完整帧进解码=0；`send_by` 丢弃对账；EAGAIN 有界；无 `PathSendQueue`；调度 p99 <1ms |
| Phase 3 | 双/多 Path 探测隔离；RTT 误差 ≤10%；10s 后容量误差 ≤30%；断链检测 ≤1s；R1/R2/R8 通过 |
| Phase 4 | T7 5min：2s 内降码率、10s 内稳定；稳态 60s 变化 ≤6 次/min、2s 反转 ≤2；无编码器重启风暴 |
| Phase 5 | T2/T5 各 5min + R1–R10；过期 RTX=0；FEC 块按截止/中止；缓存有界；恢复率/恢复时延可统计；无内存/FD 泄漏 |
| MVP 总体 | Phase 0–5 全部通过；无未解决 P0/P1 问题；测试报告附硬件/配置/脚本/指标产物 |

### 13.5 CI/夜间

- PR CI：编译、单测、golden、解析 fuzz smoke、ASan/UBSan、TSan 并发子集、netns T1 冒烟（需 CAP_NET_ADMIN runner）。
- 夜间：T1/T2/T5/T7/T12 各 5min ×3；恢复场景 R1–R8；2h soak；基线回归（P95 恶化 >10% 或 >5ms 报警）。
- 24h soak 留给 Phase 10；MVP 用 2h soak + 资源曲线。

---

## 14. Phase 0–5 详细任务与交付

### Phase 0：工程基础与契约冻结

任务：

1. 初始化 CMake、C++20、编译选项、构建/测试脚本。
2. 定义 `Result/Error`、强类型 ID、时钟接口、虚拟时钟。
3. 实现有界队列、缓冲池/引用计数缓冲、统计类型。
4. 实现 V1 线格式编码/解码：RTP 固定头、two-byte 扩展（0x1000）、LVP-Meta 24B、LVP-Sec 12B、FEC/RTX 头部结构、AAD 构造。
5. 实现 `TestKeySecurityContext`（真实 AEAD、随机 salt、计数器、Nonce、重放窗口）。
6. 实现控制头 48B、消息编解码接口（负载可用 MVP 固定结构，Protobuf 接口预留）。
7. 建立 golden tests、fuzz 入口、虚拟媒体适配器、队列/缓冲池单测。
8. 冻结 ADR-0001/0002/0003/0004（安全字段部分）/0005/0006/0010/0012/0013。

交付：可编译库 + 单测 + golden/fuzz + ADR + Phase 1 接口清单。

### Phase 1：单 Path 垂直闭环

任务：

1. GStreamer MediaAdapter（camera/file/test source → encode → appsink → MediaWorker）。
2. 规范化 NAL（H.264/H.265），packetizer/depacketizer，FU-A/FU，marker。
3. 单 Path 媒体/控制 UDP Socket；PathIo epoll 分类。
4. 接收 RxAssembly 最小实现（AEAD、去重、完整帧重组）；appsrc → decode → sink/record。
5. 指标/JSONL trace；T1 视频文件/测试源链路。
6. 写入完整 V1 信封（含 Sec/tag）；TestKey AEAD；不做噪声握手。

交付：sender/receiver 进程 + T1 30min 报告 + 抓包/线格式验证。

### Phase 2：Deadline 与直发调度

任务：

1. `send_by` 计算、准入、过期/帧损坏丢弃。
2. TxScheduler 直发媒体 Socket；删除 PathSendQueue；EAGAIN 有界重试环。
3. 流令牌桶、优先级类、类内 EDF、轮转；MVP 单 Path。
4. 接收端 `assembly_window_ms`、新完整帧淘汰旧帧、依赖链与 `recovery_floor_frame_id`。
5. T7/T12 测试与调度 p99 统计。

交付：无 HOL/无无限等待的调度器 + T7/T12 报告。

### Phase 3：Path Manager 与容量估计

任务：

1. 多 Path Socket/绑定/探测（单活动媒体 Path）。
2. Path 健康状态机、不可用检测、恢复窗口、退避。
3. 认证探测、RTT 统计、`PATH_REPORT` 接收区间。
4. 共享瓶颈组单估计器、置信度/valid_until、容量低下限。
5. 断链/恢复清理动作：过期队列、令牌、FEC 块、RTX 缓存、容量失效重估；R1/R2/R8 测试。

交付：Path Manager + 恢复报告。

### Phase 4：单一预算与码率映射

任务：

1. GlobalBudgetAllocator 单活动 Path 单流预算；控制预留/安全余量/开销折算。
2. 编码器命令队列与生效回执；`setBitrate`/`requestIdr`；不支持时错误。
3. 码率变化率/滞回/最小间隔/恢复 ramp；仅自动码率，不自动帧率/分辨率/GOP。
4. T7 阶梯、恢复、稳定性曲线。

交付：预算/编码器控制 + T7 稳定性报告。

### Phase 5：NACK/RTX/全包 FEC 与弱网自恢复闭环

任务：

1. FastFeedbackWorker 快速通道；NACK 序号区间请求、合并、限速、重试上限。
2. RTX 缓存（仅已发送、时间+字节上限、淘汰清零/释放引用）；RTX 子流、新计数器、重新 AEAD。
3. 全字节 FEC 块（成熟 RS 库）：每帧连续块、补零、修复包头加密、块中止、接收重建/验证。
4. 统一 RecoveryRegistry；FEC/RTX 竞争先验签者胜出。
5. IDR 合并/限速；依赖恢复；解码器/编码器异常恢复路径。
6. 自恢复 R1–R10 + T2/T5/T15 测试；2h soak；资源曲线与恢复指标。

交付：MVP 全链路 + 完整测试报告 + MVP 验收结论。

---

## 15. 实现顺序与工程约束

1. Phase 0 先于其他阶段；Phase 0 的 wire/security golden 是后续所有阶段基础。
2. 所有代码遵守 V2.1：单一写者、无 PathSendQueue、单预算控制器、本地时钟、真实 AEAD TestKey。
3. 先写接口/测试，再写生产实现；测试替身不得进入生产二进制。
4. 每个阶段完成后运行：编译、单测、必要的集成、ASan/UBSan、TSan（并发子集）、格式检查；记录失败，不静默跳过。
5. 任何线格式/安全字段/线程归属/调度策略变化必须 ADR + golden 更新。
6. 所有指标输出必须带条件、样本数、测量点；不能把 TestKey 结果写成生产安全结论。
7. 依赖按实际环境锁定；缺失依赖必须在构建脚本中显式失败，不得静默降级为 mock 生产实现。

---

## 16. 主要风险与缓解

| 风险 | 影响 | 缓解 |
|---|---|---|
| 两层/多层排队导致时延 | 破坏低时延目标 | 删除 PathSendQueue；TxScheduler 直发；EAGAIN 有界环；p99 监控 |
| 恢复逻辑引入旧数据 | 花屏/旧画面/状态损坏 | recovery floor、只接 IDR、清空缓存、旧 counter/旧帧拒绝 |
| FEC/RTX/安全交互错误 | 恢复失败或 Nonce 复用 | 全字节 FEC、统一 RecoveryRegistry、先验证后登记、新计数器每次加密 |
| 预算与编码器互相打架 | 码率震荡/重启风暴 | 单预算控制器；MVP 仅自动码率；变化率/滞回/最小间隔 |
| GStreamer 回调阻塞 | 抖动/丢帧/死锁 | 回调只取引用入队；MediaWorker 映射；命令队列+回执 |
| Path 恢复震荡 | 探测/IDR 风暴 | 指数退避、健康窗口、切换频率限制、IDR 合并限速 |
| 测试结论不可信 | 无法验收 | 固定拓扑/条件/样本/测量点/基线；删失和分母固定 |
| 依赖/平台差异 | 构建失败或性能差异 | 构建锁定；Jetson/Ubuntu 分开报告；缺依赖快速失败 |

---

## 附录 A：MVP 初始配置

```yaml
session:
  protocol_version: 1
  control_reserve_bps: 262144
  control_max_bps: 262144

security:
  mode: test_key          # 仅实验室；生产禁止
  suite: chacha20poly1305
  test_key_hex: "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f"
  salt_bytes: 4
  replay_window_ms: 300

scheduler:
  encoded_frame_queue_frames: 4
  encoded_frame_queue_bytes: 8388608
  eagain_ring_bytes: 262144
  eagain_max_age_ms: 50
  assembly_window_ms: 60
  drop_guard_ms: 5
  scheduling_budget_p99_ms: 1

path:
  default_mtu: 1200
  probe_interval_active_ms: 50
  probe_interval_backup_ms: 200
  probe_backoff_max_ms: 1000
  unhealthy_threshold: 3
  recovery_healthy_count: 3
  recovery_hold_ms: 3000
  initial_capacity_bps: 4000000
  configured_max_bps: 20000000

allocator:
  safety_margin_bps: 524288
  update_period_ms: 100
  decrease_max_percent: 20
  increase_max_percent: 10
  hysteresis_percent: 5
  min_change_interval_ms: 500
  stable_hold_ms: 2000

recovery:
  keepalive_interval_ms: 200
  peer_timeout_ms: 1000
  idr_min_interval_ms: 200
  idr_max_retries: 3
  max_encoder_restarts_per_min: 3
  max_decoder_restarts_per_min: 3
  stale_frame_slack: 2

reliability:
  nack_coalesce_ms: 10
  nack_max_attempts: 3
  rtx_max_attempts: 2
  rtx_cache_max_ms: 2000
  rtx_cache_max_bytes: 16777216
  fec_k: 10
  fec_r: 2
  fec_block_deadline_ms: 40
  max_fec_blocks_inflight: 2
```

## 附录 B：MVP 自恢复验收清单

- [ ] R1 断链 2s 恢复：会话存活、首个完整帧 ≤1s、无旧帧显示、计数器连续。
- [ ] R2 断链 10s 恢复：无探测/日志风暴、无内存增长、健康窗口后恢复。
- [ ] R3 队列过载：队列有界、丢弃统计、恢复后只处理新帧。
- [ ] R4 解码器卡顿/错误：有界重启、请求 IDR、无花屏帧。
- [ ] R5 编码器失败：有界重试/重启、超限明确失败、不阻塞调度。
- [ ] R6 控制丢包/重复/乱序：幂等、重试有界、不误断会话。
- [ ] R7 对端重启：新 Session/新 salt、拒绝旧包、无 Nonce 复用。
- [ ] R8 Path 抖动：退避/健康窗口生效、切换次数受控。
- [ ] R9 旧包晚到：旧 frame_id/旧 counter 被拒绝，不污染新 IDR。
- [ ] R10 计数器边界：不溢出复用、正确拒绝/关闭。

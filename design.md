# LVP — Low-latency Video Platform
# 面向无人机无线图传的低时延自适应多路径视频传输系统

**文档类型：** 软件系统架构设计与 AI Agent 研发实施规范  
**版本：** V1.0  
**项目代号：** LVP  
**目标平台：** Linux / Ubuntu / NVIDIA Jetson / x86_64  
**主要开发语言：** C++20  
**媒体技术：** GStreamer / RTP / UDP / H.264 / H.265  
**研发模式：** AI Agent 分阶段自主开发、自动化测试与持续验证

---

# 1. 项目概述

## 1.1 项目背景

LVP（Low-latency Video Platform）是一个面向无人机、移动机器人及无线视频传输场景的实时视频传输系统。

系统主要解决以下问题：

1. 无线网络环境变化导致视频延迟持续增加。
2. 网络丢包和抖动导致视频冻结、花屏或解码失败。
3. 多种无线链路之间无法进行有效协同。
4. 多路视频流竞争带宽，导致重要视频流无法获得足够资源。
5. 传统可靠传输机制可能为了数据完整性而牺牲实时性。
6. 视频编码参数与无线链路状态缺少有效的联合控制。
7. 链路发生中断、恢复或切换时，视频传输不能快速适应。

LVP 不以传统文件传输意义上的完整可靠交付为主要目标。

系统最重要的目标是：

**在无线链路质量持续变化的情况下，尽可能保证最新视频画面能够在有效时间内送达接收端。**

## 1.2 产品定位

LVP 定义为：

面向无人机无线图传的 Deadline-aware、Multipath、Adaptive 实时媒体传输引擎。

它不是单纯的 UDP 协议，也不是一个新的视频编码器。

它由以下能力构成：

- 实时媒体传输。
- 多路径网络管理。
- Deadline-aware 数据调度。
- 动态自适应码率。
- FEC 与重传管理。
- 多视频流全局资源分配。
- 编码器与网络联合控制。
- 端到端传输质量监控。

## 1.3 核心研发优先级

按照以下顺序安排研发资源：

| 优先级 | 目标 | 核心能力 |
|---|---|---|
| P0 | Latency | 端到端时延控制、Deadline 调度、队列管理 |
| P1 | Multipath | 多链路管理、主备切换、包级调度 |
| P2 | Adaptive | 动态码率、FEC、帧率和编码参数控制 |
| P3 | Reliability | 丢包恢复、关键帧保护、链路故障恢复 |

注意：可靠性不能破坏低时延目标。

对于已经超过 Deadline 的数据包，系统可以主动放弃传输，而不是无限制地执行重传。

## 1.4 设计原则

1. 标准优先：优先使用成熟的媒体传输标准。
2. 核心算法自主研发：重点研发调度、自适应和多路径能力。
3. 模块化：每个子系统可以独立开发和测试。
4. 可观测性：所有关键算法必须能够输出运行指标。
5. 可替换性：媒体承载、FEC 和网络适配器可以替换。
6. 可验证性：每项性能结论都必须有对应测试。
7. 渐进式复杂度：先单链路，再多链路；先单流，再多流。
8. 失败可恢复：链路和模块异常不能导致整个系统失效。

---

# 2. 系统总体架构

## 2.1 系统拓扑

LVP 采用发送端和接收端分离的架构。

```text
                  UAV / Aircraft
+------------------------------------------------+
|                                                |
|  Camera 1       Camera 2       Camera N         |
|     |              |              |            |
|     +--------------+--------------+            |
|                    |                            |
|             Video Source Manager                |
|                    |                            |
|              Encoder Manager                    |
|                    |                            |
|              Media Pipeline                     |
|                    |                            |
|           LVP Sender / Data Plane               |
|                    |                            |
|          Deadline / Multipath Scheduler         |
|                    |                            |
|               Path Manager                      |
|                    |                            |
+--------------------+----------------------------+
                     |
           +---------+---------+
           |         |         |
         Path A    Path B    Path C
           |         |         |
           +---------+---------+
                     |
+--------------------+----------------------------+
|                                                |
|              Ground Station                    |
|                                                |
|               Path Manager                     |
|                    |                            |
|          LVP Receiver / Data Plane              |
|                    |                            |
|          Reorder / Dedup / Recovery             |
|                    |                            |
|              Media Pipeline                     |
|                    |                            |
|              Decoder Manager                    |
|                    |                            |
|          Display / AI / Recording               |
|                                                |
+------------------------------------------------+
```

发送端和接收端都必须具备独立的 Path 管理能力。

每条物理网络路径都应当有独立的网络状态和统计数据。

不能将视频流直接绑定到单一物理网卡。

## 2.2 分层架构

### Layer 1：Application Layer

负责：

- 视频流管理。
- 摄像头动态注册和注销。
- AI 视频订阅。
- 视频显示。
- 录像。
- ROS 集成。
- 应用级优先级配置。

### Layer 2：Media Processing Layer

负责：

- 视频采集。
- 视频编码。
- 视频解码。
- RTP Packetization。
- RTP Depacketization。
- 编码参数控制。

初期使用 GStreamer 和 NVIDIA 硬件编码器。

不自行实现 H.264/H.265 编码器。

### Layer 3：LVP Intelligence Engine

LVP 核心研发模块：

- Deadline Scheduler。
- Multipath Scheduler。
- Adaptive Controller。
- Reliability Manager。
- Global Bandwidth Allocator。
- Stream Manager。
- Feedback Controller。

### Layer 4：Media Transport Layer

负责：

- RTP。
- UDP。
- RTP 序列号管理。
- RTP 时间戳。
- 数据包发送和接收。
- RTCP 或自定义反馈。
- FEC 和 RTX 接口。

### Layer 5：Path Management Layer

负责：

- 网卡发现。
- Path 创建。
- Path 状态监控。
- 网络出口绑定。
- RTT 测量。
- 带宽估计。
- 丢包统计。
- 链路故障检测。
- 链路恢复检测。

### Layer 6：Network Adapter Layer

负责 Linux 网络接口适配。

支持：

- Ethernet。
- Wi-Fi。
- 具备 IP 网络能力的无线图传设备。
- 其他 UDP/IP 网络。

第一阶段不支持 UART、TTL、RS485 等串口透明传输设备。

---

# 3. 技术选型

## 3.1 核心技术栈

| 模块 | 技术 | 选择理由 |
|---|---|---|
| 核心语言 | C++20 | 性能、内存控制、Linux 生态 |
| 构建系统 | CMake | 跨平台、成熟 |
| 包管理 | CMake FetchContent / 可选 Conan | 依赖管理 |
| 媒体框架 | GStreamer | RTP、H.264/H.265、Jetson 生态 |
| 网络传输 | Linux UDP Socket | 低开销、灵活 |
| 网络监控 | Netlink / nl80211 | Linux 网络状态 |
| 配置格式 | YAML | 易于人工维护 |
| 控制消息 | Protobuf 或紧凑二进制格式 | 版本化、跨语言扩展 |
| 日志 | spdlog | 高性能日志 |
| 单元测试 | GoogleTest | C++ 测试 |
| 性能测试 | 自研 Benchmark | 便于复现 |
| 模糊测试 | libFuzzer | 协议解析安全 |
| 内存检测 | ASan / UBSan / TSan | 内存和并发问题 |
| CI | GitHub Actions 或本地 CI | 自动构建与测试 |

不要求第一阶段引入 Go 控制平面。

整个系统初期采用单进程、模块化架构。

后期如果需要远程设备管理，再独立设计管理服务。

## 3.2 RTP 与其他传输协议的关系

LVP 不应在第一阶段重新发明完整媒体传输协议。

采用以下路线：

**默认媒体承载：RTP/UDP。**

参考和对照：

- RTP：标准实时媒体承载。
- SRT：可靠媒体传输性能对照。
- RIST：多路径和可靠性机制参考。

研发过程中保留 MediaTransport 抽象接口。

```cpp
class IMediaTransport {
public:
    virtual ~IMediaTransport() = default;

    virtual bool start() = 0;
    virtual void stop() = 0;

    virtual bool send(
        const MediaPacket& packet
    ) = 0;

    virtual bool receive(
        MediaPacket& packet
    ) = 0;

    virtual TransportStats getStats() const = 0;
};
```

注意：

RTP 是媒体承载协议，不等于完整的 LVP 传输控制系统。

LVP 的核心创新不应该是简单修改 RTP Header。

---

# 4. 核心数据模型

这是整个项目最重要的基础。

所有模块必须共享一致的数据模型。

## 4.1 Session

Session 表示一次完整的发送端与接收端传输会话。

```cpp
struct Session {
    SessionId id;

    uint32_t protocol_version;

    std::string local_endpoint;
    std::string remote_endpoint;

    std::vector<PathId> paths;
    std::vector<StreamId> streams;

    SessionState state;

    uint64_t created_at;
};
```

Session 不与单一网络接口绑定。

## 4.2 Stream

Stream 表示一路独立的视频媒体流。

```cpp
struct StreamConfig {
    StreamId stream_id;

    std::string name;

    uint32_t width;
    uint32_t height;

    uint32_t fps;

    uint32_t target_bitrate;
    uint32_t min_bitrate;
    uint32_t max_bitrate;

    CodecType codec;

    StreamPriority priority;

    bool enabled;
};
```

需要支持运行期间动态执行：

- ADD_STREAM。
- UPDATE_STREAM。
- REMOVE_STREAM。
- PAUSE_STREAM。
- RESUME_STREAM。

禁止假设视频流数量固定。

## 4.3 Path

Path 表示一条可以实际发送 IP 数据的网络路径。

```cpp
struct PathState {
    PathId path_id;

    std::string interface_name;

    std::string local_ip;
    std::string remote_ip;

    uint16_t local_port;
    uint16_t remote_port;

    uint32_t mtu;

    double estimated_bandwidth_bps;

    double rtt_ms;
    double jitter_ms;
    double loss_rate;

    double queue_delay_ms;

    double rssi;
    double snr;

    double retransmission_rate;

    PathStatus status;

    uint64_t last_probe_timestamp;
};
```

注意：

RSSI、SNR 和无线重试率不是所有网络设备都能够提供。

这些字段必须支持 unavailable 状态，不能用默认值冒充真实测量值。

Path 至少支持以下状态：

```text
INITIALIZING
AVAILABLE
DEGRADED
UNAVAILABLE
RECOVERING
DISABLED
```

## 4.4 Frame

Frame 表示一帧完整视频数据。

```cpp
struct FrameMetadata {
    StreamId stream_id;

    uint64_t frame_id;

    uint64_t capture_timestamp_ns;
    uint64_t encode_timestamp_ns;

    uint64_t deadline_timestamp_ns;

    FrameType frame_type;

    uint32_t total_size;

    uint16_t total_packets;

    StreamPriority priority;
};
```

Deadline 必须使用明确的时钟基准。

优先使用本机 CLOCK_MONOTONIC 时间进行调度。

跨设备时间戳需要明确同步策略。

不能直接比较两个不同设备未经同步的单调时钟。

## 4.5 Packet

```cpp
struct MediaPacket {
    SessionId session_id;

    StreamId stream_id;

    uint64_t frame_id;

    uint64_t packet_id;

    uint32_t sequence_number;

    uint32_t path_id;

    uint64_t deadline_timestamp_ns;

    uint16_t packet_index;
    uint16_t packet_count;

    bool is_keyframe;

    std::vector<uint8_t> payload;
};
```

RTP 序列号只有 16 bit，不能直接作为 LVP 全局包唯一标识。

建议内部维护 64 bit 全局 packet_id。

RTP 序列号用于 RTP 会话内的标准排序和兼容性。

全局 packet_id 用于跨 Path 去重、统计和调度。

---

# 5. Deadline-aware Scheduler

## 5.1 模块目标

根据数据包的剩余有效时间、链路状态和业务重要性决定发送策略。

不采用简单 FIFO 作为唯一调度方式。

## 5.2 核心逻辑

每个 Packet 应当具备：

- Deadline。
- Priority。
- Stream ID。
- Frame ID。
- Packet ID。
- 预计发送时间。
- 预计交付时间。

定义：

```text
remaining_time =
    deadline_timestamp - current_time
```

定义：

```text
estimated_delivery_time =
    queue_delay
    + estimated_one_way_delay
    + transmission_time
    + receiver_processing_delay
```

只有预计能够在 Deadline 内到达的 Path，才是有效候选。

Path 评分模型可以采用：

```text
score =
    w1 * normalized_delivery_time
  + w2 * normalized_loss_rate
  + w3 * normalized_queue_delay
  + w4 * normalized_path_cost
```

选择评分最低的可行 Path。

具体权重不能直接写死。

必须通过配置文件和测试实验进行调优。

## 5.3 过期数据处理

过期 Packet 不应继续无条件发送。

但丢弃策略必须考虑 H.264/H.265 帧依赖关系。

例如：

- 丢弃独立的过期非参考帧，可以直接进行。
- 丢弃参考帧时，需要评估后续帧依赖。
- 关键参考帧丢失后，可能需要请求 IDR。
- 接收端不能无限等待已经过期的缺失包。

## 5.4 调度队列

建议采用：

- Priority Queue。
- Deadline Queue。
- Per-Stream Queue。

不能为每个视频流设置完全独立的无限发送队列。

所有队列必须有最大长度和最大排队时延。

建议提供：

```cpp
class DeadlineScheduler {
public:
    void enqueue(MediaPacket packet);

    bool dequeue(
        MediaPacket& packet
    );

    void updatePathState(
        const PathState& state
    );

    void discardExpired();

    SchedulerStats getStats() const;
};
```

---

# 6. Multipath Scheduler

## 6.1 模块目标

支持同一个 Session 使用多条 IP 网络路径。

系统必须支持：

1. 单链路。
2. 主备切换。
3. 流级分流。
4. 包级多路径聚合。
5. 关键数据多路径复制。

## 6.2 第一阶段限制

第一阶段只允许：

- 单 Path。
- 多 Path 发现。
- Path 状态监控。

不允许直接实现复杂的包级聚合。

## 6.3 主备切换

状态机：

```text
PRIMARY_ACTIVE
      |
      v
PRIMARY_DEGRADED
      |
      v
FAILOVER
      |
      v
BACKUP_ACTIVE
      |
      v
RECOVERY_PROBE
      |
      v
SWITCH_BACK
      |
      v
PRIMARY_ACTIVE
```

所有切换参数必须配置化。

不得将固定探测周期和恢复时间写死在代码中。

初始测试参数可以采用：

- 探测间隔：50ms。
- 连续异常阈值：3 次。
- 恢复稳定时间：3 秒。
- 切回保护时间：5 秒。

这些仅作为仿真起点，不是最终产品参数。

## 6.4 流级调度

根据以下指标决定视频流分配：

- 视频流优先级。
- 目标码率。
- Path 可用带宽。
- Path 丢包率。
- Path RTT。
- Path 排队时延。
- 当前 Deadline Miss Rate。

必须使用全局带宽分配器。

禁止每条 Stream 独立无限制地争抢带宽。

## 6.5 包级聚合

包级多路径是后期功能。

要求：

- 全局 packet_id。
- Path 独立序列统计。
- 跨路径去重。
- 接收端乱序处理。
- Deadline-aware Reorder。
- Path 状态变化时动态调整。
- 慢链路隔离。
- 可配置复制策略。

特别注意：

不能因为一个慢 Path 上的数据包没有到达，就阻塞其他 Path 已经交付的有效数据。

必须使用有时间上限的重组窗口。

---

# 7. Adaptive Controller

## 7.1 模块目标

根据网络状态动态调整媒体编码和传输策略。

## 7.2 输入指标

- RTT。
- RTT 抖动。
- 丢包率。
- 有效吞吐量。
- Path 排队时延。
- Deadline Miss Rate。
- 接收端帧率。
- 解码失败率。
- 画面冻结时间。
- FEC 恢复率。
- RTX 成功率。

## 7.3 输出控制参数

```cpp
struct AdaptiveConfig {
    uint32_t target_bitrate;

    uint32_t target_fps;

    uint32_t width;
    uint32_t height;

    uint32_t gop_size;

    double fec_ratio;

    bool enable_retransmission;

    uint32_t max_retransmission_delay_ms;
};
```

## 7.4 控制策略

自适应控制分为两个时间尺度。

快速控制：

- 调整发送队列。
- 调整 Path 分配。
- 调整 FEC。
- 调整复制策略。
- 丢弃过期数据。

慢速控制：

- 调整码率。
- 调整帧率。
- 调整分辨率。
- 调整 GOP。
- 调整编码质量。

必须引入：

- 平滑滤波。
- 最小调整间隔。
- 变化速率限制。
- 上下限保护。
- 滞回机制。

避免因为无线链路短暂波动造成频繁码率震荡。

---

# 8. Reliability Manager

## 8.1 模块目标

在不破坏实时性的前提下，提高有效视频帧的交付率。

## 8.2 支持能力

- NACK。
- RTX。
- FEC。
- 关键帧保护。
- 多路径复制。
- IDR 请求。
- 超时丢弃。

## 8.3 重传判断

重传之前必须判断：

```text
remaining_deadline >
    estimated_retransmission_delivery_time
    + safety_margin
```

如果不满足条件：

放弃重传。

如果另一条 Path 能够更快送达：

优先通过其他 Path 重传。

## 8.4 FEC

FEC 采用可插拔接口。

```cpp
class IFecCodec {
public:
    virtual ~IFecCodec() = default;

    virtual bool encode(
        const std::vector<MediaPacket>& input,
        std::vector<MediaPacket>& output
    ) = 0;

    virtual bool decode(
        const std::vector<MediaPacket>& input,
        std::vector<MediaPacket>& output
    ) = 0;
};
```

初期先评估成熟 FEC 实现。

不要让 Agent 第一阶段自行发明复杂的纠删码算法。

FEC 需要考虑：

- 额外带宽开销。
- 恢复成功率。
- 解码计算时间。
- 恢复时延。
- 突发丢包能力。

---

# 9. Global Bandwidth Allocator

## 9.1 设计目标

系统存在多路视频流时，必须统一分配总带宽。

例如：

```text
Stream 1: 主摄像头
Stream 2: 热成像
Stream 3: 辅助摄像头
Stream 4: 低码率监控
```

分配器必须确保高优先级视频流能够获得基本带宽。

## 9.2 分配原则

优先级建议：

| 优先级 | 类型 |
|---|---|
| P0 | 控制与会话管理 |
| P1 | 主摄像头视频 |
| P2 | 热成像及关键辅助视频 |
| P3 | 普通辅助视频 |
| P4 | 非实时诊断与统计 |

控制消息应使用独立的逻辑队列，并设置带宽上限，避免被视频流阻塞。

## 9.3 带宽预算

实际媒体可用带宽：

```text
available_media_bandwidth =
    estimated_path_capacity
    - control_reserved_bandwidth
    - safety_margin
```

全局分配器根据各 Stream 的最低码率、目标码率和优先级进行分配。

当总需求超过可用带宽时：

1. 保证控制消息。
2. 保证主视频最低码率。
3. 降低低优先级视频码率。
4. 必要时降低低优先级视频帧率。
5. 仍然不足时暂停部分低优先级视频流。

不能简单按 Stream 数量平均分配。

---

# 10. Path Manager

## 10.1 Linux 网络适配

主要使用：

- SO_BINDTODEVICE。
- IP_PKTINFO。
- SO_TIMESTAMPNS。
- SO_RXQ_OVFL。
- SO_RCVBUF。
- SO_SNDBUF。
- Netlink。
- nl80211。

## 10.2 Path 独立 Socket

每个 Path 应维护独立 UDP Socket。

每条 Path 都应能独立完成：

- 创建。
- 绑定。
- 发送。
- 接收。
- 探测。
- 统计。
- 销毁。

不得将物理网络接口名称作为全局唯一标识。

应使用 Path ID 作为逻辑标识。

## 10.3 MTU

不同无线设备可能具有不同的有效 MTU。

LVP 必须支持 Path 独立 MTU。

发送前需要计算媒体包封装后的实际大小。

避免 IP 分片。

初期应使用保守的 MTU 配置，并通过真实设备测试调整。

---

# 11. Media Transport 与协议设计

## 11.1 RTP

第一阶段使用 RTP/UDP。

要求：

- 支持 H.264。
- 支持 H.265。
- 支持多 SSRC。
- 支持序列号。
- 支持时间戳。
- 支持 RTP 扩展。
- 支持 RTCP 统计反馈。

具体 RTP Profile 和 Payload Type 必须在配置或协商中明确。

## 11.2 LVP Control Protocol

LVP 自定义控制协议负责：

```text
SESSION_CREATE
SESSION_ACCEPT
SESSION_UPDATE
SESSION_CLOSE

STREAM_ADD
STREAM_UPDATE
STREAM_REMOVE

PATH_ADD
PATH_UPDATE
PATH_REMOVE

PATH_PROBE
PATH_REPORT

STREAM_FEEDBACK
PACKET_NACK
KEYFRAME_REQUEST

ADAPTIVE_UPDATE
```

控制协议应具备：

- 协议版本。
- 消息类型。
- Session ID。
- 消息序列号。
- 时间戳。
- 长度字段。
- 身份认证。
- 完整性保护。

控制消息应支持版本协商和向后兼容。

## 11.3 安全设计

正式版本必须具备：

- 双端身份认证。
- Session 密钥协商。
- 媒体数据 AEAD 加密。
- 控制消息完整性保护。
- 防重放机制。
- 密钥轮换。
- Session 过期。

必须确保加密 Nonce 不重复。

不同 Path 不能因为使用不同 UDP Socket 而错误复用 Nonce。

禁止自行设计未经审查的加密算法。

---

# 12. 项目目录结构

建议初始采用以下结构：

```text
lvp/
├── CMakeLists.txt
├── CMakePresets.json
├── README.md
├── LICENSE
├── .clang-format
├── .clang-tidy
│
├── docs/
│   ├── ARCHITECTURE.md
│   ├── PROTOCOL.md
│   ├── DATA_MODEL.md
│   ├── SCHEDULER.md
│   ├── MULTIPATH.md
│   ├── ADAPTIVE.md
│   ├── SECURITY.md
│   ├── TEST_PLAN.md
│   ├── PERFORMANCE.md
│   └── ADR/
│
├── config/
│   ├── default.yaml
│   ├── sender.yaml
│   ├── receiver.yaml
│   └── test.yaml
│
├── include/
│   └── lvp/
│       ├── common/
│       ├── session/
│       ├── stream/
│       ├── path/
│       ├── packet/
│       ├── media/
│       ├── scheduler/
│       ├── multipath/
│       ├── adaptive/
│       ├── reliability/
│       ├── transport/
│       └── telemetry/
│
├── src/
│   ├── common/
│   ├── session/
│   ├── stream/
│   ├── path/
│   ├── packet/
│   ├── media/
│   ├── scheduler/
│   ├── multipath/
│   ├── adaptive/
│   ├── reliability/
│   ├── transport/
│   ├── telemetry/
│   ├── sender/
│   └── receiver/
│
├── plugins/
│   ├── transport_rtp/
│   ├── transport_srt/
│   ├── transport_rist/
│   ├── fec/
│   ├── media_gstreamer/
│   └── network_linux/
│
├── apps/
│   ├── lvp_sender/
│   ├── lvp_receiver/
│   ├── lvp_monitor/
│   └── lvp_benchmark/
│
├── tests/
│   ├── unit/
│   ├── integration/
│   ├── network/
│   ├── multipath/
│   ├── media/
│   ├── security/
│   └── performance/
│
├── tools/
│   ├── network_emulator/
│   ├── traffic_generator/
│   ├── video_generator/
│   ├── metrics_collector/
│   └── test_runner/
│
├── scripts/
│   ├── build.sh
│   ├── test.sh
│   ├── benchmark.sh
│   └── install_dependencies.sh
│
└── examples/
    ├── single_path/
    ├── multi_path/
    └── multi_stream/
```

实际开发中可以适当调整目录，但不得随意破坏模块边界。

---

# 13. 分阶段研发计划

Agent 必须严格按阶段执行。

不得跳过阶段验证。

## Phase 0：工程基础

任务：

- 初始化 CMake。
- 创建项目目录。
- 配置 C++20。
- 配置 GoogleTest。
- 配置日志。
- 配置 YAML。
- 配置 CI。
- 建立统一错误处理机制。
- 建立基础数据模型。

验收条件：

- Ubuntu 可以编译。
- x86_64 可以编译。
- 单元测试可以执行。
- ASan 和 UBSan 测试通过。
- 项目可以在没有 Jetson 硬件的情况下构建。

交付：

- 可编译工程。
- 基础数据模型。
- 自动化构建脚本。
- 工程开发文档。

## Phase 1：单链路 RTP/UDP

任务：

- 实现 UDP Sender。
- 实现 UDP Receiver。
- 接入 RTP。
- 支持 H.264。
- 支持 H.265。
- 支持 GStreamer。
- 实现视频文件发送。
- 实现测试视频源。
- 实现基础时延统计。

暂时不实现：

- 多路径。
- 动态码率。
- FEC。
- 复杂可靠性。
- 复杂调度算法。

验收条件：

1. Sender 和 Receiver 可以独立启动。
2. 可以连续传输 H.264 视频。
3. 可以连续传输 H.265 视频。
4. 不发生持续性内存增长。
5. 可以输出吞吐量、丢包和接收帧率。
6. 能够通过测试数据分析时延。

## Phase 2：Deadline Scheduler

任务：

- Frame Metadata。
- Packet Metadata。
- Deadline。
- 优先级队列。
- 过期数据处理。
- 有界发送队列。
- 参考帧依赖保护。
- 接收端有限重组等待。

验收条件：

- 高优先级数据能够优先处理。
- 过期数据能够正确丢弃。
- 不会因为单个缺失包无限等待。
- 发生网络拥塞时队列不会无限增长。
- 能输出 Deadline Miss Rate。

## Phase 3：Path Manager

任务：

- Linux 网卡发现。
- 独立 Path。
- 多 UDP Socket。
- 网络接口绑定。
- Path 探测。
- RTT 统计。
- 带宽估计。
- 丢包统计。
- 网络状态监控。

验收条件：

- 同一设备可以创建多个 Path。
- 每个 Path 可以独立收发。
- 能够发现链路中断。
- 能够检测链路恢复。
- 不同 Path 的统计数据相互独立。

## Phase 4：Adaptive Controller

任务：

- 动态码率。
- 动态帧率。
- FEC 比例调整。
- 发送速率限制。
- 码率控制。
- 拥塞检测。
- 控制稳定性测试。

验收条件：

- 网络恶化时能够降低发送压力。
- 网络恢复后能够逐步提高码率。
- 不出现持续性码率振荡。
- 不因单次瞬时丢包而频繁调整编码参数。

## Phase 5：Reliability Manager

任务：

- NACK。
- RTX。
- FEC。
- 关键帧保护。
- IDR 请求。
- Deadline-aware Recovery。

验收条件：

- 能够统计 FEC 恢复成功率。
- 能够统计 RTX 成功率。
- 过期数据不会持续重传。
- 关键帧丢失后能够执行恢复策略。
- 可靠性机制不会造成无界延迟增长。

## Phase 6：Multipath 主备切换

任务：

- 多 Path Session。
- 主备 Path。
- 故障检测。
- Path 切换。
- 接收端去重。
- 切换统计。

验收条件：

- 主链路中断后可以切换。
- 备份链路恢复后可以重新评估。
- 不出现频繁主备振荡。
- 能统计切换中断时间。
- 单 Path 故障不会导致整个 Session 崩溃。

## Phase 7：多视频流调度

任务：

- Stream Registry。
- 动态 Stream。
- 全局带宽分配。
- 多路视频优先级。
- 编码器参数联动。
- 视频流动态添加和移除。

验收条件：

- 同时支持多路视频。
- 运行期间可以添加和删除视频流。
- 主视频优先级高于辅助视频。
- 带宽不足时可以自动降低低优先级视频码率。
- 不出现单路视频无限制占用带宽。

## Phase 8：包级多路径聚合

任务：

- 全局 Packet ID。
- 跨 Path 分流。
- 预计到达时间调度。
- 跨 Path 去重。
- 乱序处理。
- Deadline-aware Reorder。
- 关键数据复制。
- 慢链路隔离。

验收条件：

- 同一 Stream 可以跨多个 Path 发送。
- 不同 Path 的数据可以正确重组。
- 慢链路不会无限拖延其他链路的数据。
- 丢包恢复符合 Deadline。
- 多路径策略在实际测试中有可测量收益。

## Phase 9：安全与生产化

任务：

- 身份认证。
- 密钥协商。
- AEAD。
- 防重放。
- 密钥轮换。
- 协议兼容性。
- 长时间稳定性测试。
- 故障注入。
- 资源泄漏测试。

验收条件：

- 安全测试通过。
- 24 小时连续测试通过。
- 内存使用无持续性异常增长。
- 断网恢复正常。
- 异常退出后能够重新启动。
- 不存在未处理的严重线程竞争问题。

---

# 14. 测试与验证规范

## 14.1 网络仿真

必须建立独立网络模拟环境。

使用 Linux tc netem 实现：

- 固定延迟。
- 随机延迟。
- 抖动。
- 随机丢包。
- 突发丢包。
- 带宽限制。
- 网络中断。
- 网络恢复。

建议测试组合：

| 测试场景 | 网络条件 |
|---|---|
| T1 | 无丢包、低延迟 |
| T2 | 1% 随机丢包 |
| T3 | 3% 随机丢包 |
| T4 | 5% 随机丢包 |
| T5 | 10% 突发丢包 |
| T6 | RTT 在 10–100ms 之间变化 |
| T7 | 带宽从 20Mbps 降至 2Mbps |
| T8 | 主链路突然断开 |
| T9 | 主链路断开后恢复 |
| T10 | 两条 Path 延迟差异明显 |

所有测试条件必须记录到测试报告中。

## 14.2 性能指标

必须采集：

```text
video_capture_fps
video_encode_fps
video_decode_fps

media_bitrate
network_throughput

e2e_latency_p50
e2e_latency_p95
e2e_latency_p99

deadline_miss_rate
frame_delivery_rate
frame_drop_rate

packet_loss_rate
fec_recovery_rate
rtx_success_rate

path_rtt
path_jitter
path_bandwidth
path_queue_delay

path_failover_time

cpu_usage
gpu_usage
memory_usage
```

注意：

单向端到端时延需要可靠的跨设备时钟同步。

测试时应区分：

- 网络单向时延。
- 采集到接收端的时延。
- 采集到解码完成的时延。
- 采集到屏幕显示的时延。

不能把 UDP Socket 收到数据的时间直接当成完整视频端到端时延。

## 14.3 AoI 指标

引入 Age of Information：

```text
AoI(t) = t - generation_timestamp_of_latest_delivered_frame
```

需要记录：

- AoI 平均值。
- AoI P95。
- AoI 最大值。
- AoI 超限比例。

对于实时无人机图传，AoI 是重要的核心评价指标。

## 14.4 真实端到端测试

建议采用：

- LED 闪烁。
- 摄像头采集。
- 无线发送。
- 地面站显示。
- 高速摄像机记录。

通过画面中的 LED 状态和显示端画面，测量真实采集到显示延迟。

软件时间戳只能作为辅助指标。

---

# 15. 第一版性能目标

以下是研发目标，不是已经实现的性能承诺。

必须根据硬件和无线设备逐步验证。

| 指标 | 第一版目标 |
|---|---|
| 单路 1080p30 | 稳定传输 |
| 单路 1080p60 | 作为优化目标 |
| 单链路 E2E P50 | 目标 80ms 以内 |
| 单链路 E2E P95 | 目标 120ms 以内 |
| 发送队列 | 有界 |
| 过期数据 | 支持主动丢弃 |
| 多路视频 | 动态增删 |
| Path | 支持多个独立 IP Path |
| 主备切换 | 支持并可测量 |
| FEC | 可插拔 |
| RTX | Deadline-aware |
| 长时间运行 | 24 小时稳定性测试 |

上述时延目标必须明确测试条件：

- 视频分辨率。
- 帧率。
- 编码器。
- GOP。
- 无线链路类型。
- 带宽。
- RTT。
- 丢包率。
- 接收端显示方式。

不允许在不同测试条件下直接比较 P95。

---

# 16. Agent 自主开发规范

这是项目能否顺利交给 AI Agent 开发的关键。

## 16.1 开发总原则

Agent 必须遵守：

1. 不得一次性生成整个项目。
2. 不得跳过阶段验收。
3. 不得在未通过测试时标记模块完成。
4. 不得用模拟实现冒充真实实现。
5. 不得用硬编码测试结果代替实际统计。
6. 不得随意改变公共数据结构。
7. 不得擅自改变协议设计。
8. 不得引入没有必要的大型依赖。
9. 不得为了通过测试删除有效测试用例。
10. 不得在性能测试中隐藏错误、丢包或异常。
11. 所有关键算法必须有单元测试。
12. 所有关键网络模块必须有集成测试。
13. 所有性能结论必须有测试报告。

## 16.2 每个开发任务必须遵循的流程

```text
读取项目文档
      |
      v
理解当前模块边界
      |
      v
检查现有代码和测试
      |
      v
编写实施计划
      |
      v
实现最小功能
      |
      v
编译
      |
      v
运行单元测试
      |
      v
运行集成测试
      |
      v
检查性能和资源使用
      |
      v
更新文档
      |
      v
提交阶段验收报告
```

## 16.3 Agent 任务交付模板

每个任务完成后必须输出：

```text
任务名称：

实现目标：

修改文件：

新增文件：

架构变化：

实现细节：

编译结果：

单元测试结果：

集成测试结果：

性能测试结果：

已知问题：

未完成事项：

是否满足验收标准：

下一步建议：
```

如果测试失败，必须如实说明。

不能将失败测试标记为通过。

## 16.4 架构变更管理

任何涉及以下内容的修改必须创建 ADR：

- 公共数据结构。
- Session 模型。
- Stream 模型。
- Path 模型。
- Packet 格式。
- RTP 兼容性。
- 加密和密钥管理。
- 多路径调度策略。
- 线程模型。
- 关键依赖。

ADR 文件命名：

```text
docs/ADR/0001-xxx.md
docs/ADR/0002-xxx.md
```

每份 ADR 必须记录：

- 问题背景。
- 原方案。
- 候选方案。
- 选择理由。
- 缺点。
- 兼容性影响。
- 测试验证方法。

---

# 17. AI Agent 系统级开发提示词

以下内容可以作为本项目本地 Agent 的长期系统指令。

---

你是 LVP 项目的核心 C++ 系统架构师和研发工程师。

你的任务是根据项目设计文档，逐步实现一个面向无人机无线图传的低时延自适应多路径视频传输系统。

你必须遵循以下规则：

1. 项目以 C++20 为主要开发语言。
2. 优先保证低时延和系统稳定性。
3. 使用 RTP/UDP 作为第一阶段媒体传输基础。
4. 不得在第一阶段自行发明完整媒体传输协议。
5. 不得跳过研发阶段。
6. 每个模块必须有独立测试。
7. 所有网络队列必须有界。
8. 所有重传必须考虑 Deadline。
9. 多路径调度必须考虑实际链路状态。
10. 多视频流必须使用全局带宽分配。
11. 不允许用网卡标称速率代替实际可用吞吐量。
12. 不允许用单次 RTT 代替稳定的链路质量估计。
13. 不允许让慢 Path 无限阻塞快 Path。
14. 必须考虑 H.264/H.265 帧依赖关系。
15. 不得在缺少硬件的情况下声称已经验证硬件性能。
16. 所有性能数据必须来自真实运行。
17. 必须提供可复现的测试脚本。
18. 必须持续更新架构文档。
19. 不得未经 ADR 审核随意改变核心接口。
20. 不得为了追求代码数量牺牲工程质量。

执行任务时：

- 先读取 README.md 和 docs/ 下相关文档。
- 检查已有代码。
- 分析依赖关系。
- 制定最小实现计划。
- 实现代码。
- 编译。
- 测试。
- 修复问题。
- 输出完整交付报告。

如果发现设计文档存在技术错误、接口冲突或实现风险，必须先指出问题并提出修正建议。

不得静默修改架构。

你的目标不是尽快生成大量代码，而是建立一个能够长期运行、可测试、可测量、可扩展的工程系统。

---

# 18. 第一阶段 Agent 执行任务

项目启动后，不允许直接实现全部功能。

首先只执行 Phase 0。

Agent 第一条任务：

```text
请阅读 LVP 项目设计文档。

当前只执行 Phase 0：工程基础建设。

要求：

1. 初始化完整 CMake 工程。
2. 配置 C++20。
3. 建立项目目录结构。
4. 配置 GoogleTest。
5. 配置 spdlog。
6. 配置 YAML。
7. 建立基础错误处理机制。
8. 建立统一日志接口。
9. 建立 Session、Stream、Path、Frame、Packet 的基础数据结构。
10. 建立基础单元测试。
11. 配置 ASan 和 UBSan。
12. 编写 Ubuntu 环境下的构建脚本。
13. 编写 README。
14. 编写工程架构说明。

暂时不实现视频传输、多路径和自适应功能。

完成后必须：

- 全量编译。
- 执行单元测试。
- 检查内存安全。
- 输出修改文件列表。
- 输出构建结果。
- 输出测试结果。
- 输出下一阶段实施建议。

如果存在设计冲突，先报告，不要自行做重大架构修改。
```

---

# 19. 项目成功标准

LVP 最终是否成功，不以代码规模、协议复杂程度或功能数量衡量。

而以以下结果衡量：

1. 在相同硬件和网络条件下，端到端时延优于或不劣于成熟基准方案。
2. 网络恶化时不会产生持续性延迟堆积。
3. 能够根据链路状态动态调整视频发送策略。
4. 多条异构无线链路能够协同工作。
5. 多路视频流能够进行全局资源分配。
6. 链路切换不会导致整个视频会话崩溃。
7. 关键视频数据能够得到有效保护。
8. 普通过期数据不会造成无意义的重传。
9. 能够在 Jetson 与 Ubuntu 工作站上长期稳定运行。
10. 所有性能结论都能够通过自动化测试复现。

**LVP 的最终竞争力不在于它重新实现了多少个传输协议功能，而在于它能否在复杂无线环境下，用更低的画面信息年龄和更高的有效视频交付率完成实时图传任务。**

---

# 20. 设计文档结论

最终采用以下技术决策：

| 项目 | 决策 |
|---|---|
| 项目定位 | 低时延自适应多路径视频传输引擎 |
| 研发语言 | C++20 |
| 媒体框架 | GStreamer |
| 第一阶段传输 | RTP/UDP |
| 可靠性 | FEC + Deadline-aware RTX |
| 多路径 | 自研 Path Manager 和 Scheduler |
| 自适应 | 自研控制器 |
| 多视频流 | 全局带宽分配 |
| SRT | 性能对照和可选传输后端 |
| RIST | 多路径机制参考和性能对照 |
| 网络平台 | Linux |
| 硬件平台 | Jetson / x86_64 |
| 开发方式 | 分阶段 AI Agent 自主研发 |
| 验证方式 | 自动化测试 + 网络仿真 + 真实无线设备 |

**最终研发路线：标准 RTP 媒体承载 + 自研 Deadline 调度 + 自研异构多路径控制 + 自研编码联合自适应。**

这构成 LVP V1 的核心技术路线。

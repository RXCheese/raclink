# LVP — Low-latency Video Platform
# SRT 底座 + LVP 双端控制器的低时延自适应视频传输平台

**文档类型：** 软件系统架构设计与 AI Agent 研发实施规范  
**文档版本：** V3.0（SRT 路线评审修订版，替代 V2.1）  
**上游原始对象：** `design.md` V1.0、`design-v2.md` V2.1（归档为需求与测试资产）  
**项目代号：** LVP  
**目标平台：** Linux / Ubuntu / NVIDIA Jetson / x86_64  
**主要开发语言：** C++20  
**媒体与传输技术：** GStreamer / libsrt（SRT）/ H.264 / H.265  
**研发模式：** AI Agent 分阶段自主开发、自动化测试与持续验证  

---

## 0. 评审结论与 V1 技术路线

### 0.1 路线调整结论

V2.1 的核心问题是：Phase 0–6 需要从零冻结并实现 RTP 扩展、自研 ARQ/TSBPD、全包 FEC、RTX 子流、Noise 安全套件和密钥轮换，几乎是在重造 SRT 已长期部署的传输栈；而真正形成产品差异化的能力（帧级 Deadline 管理、单一预算到编码码率控制、多流全局调度、弱网恢复策略、可复现验证）并不依赖自研协议。

**V1 路线重新定义为：**

> **LVP V1 = SRT-based Intelligent Video Transport Platform**  
> **libsrt 作为传输底座，LVP Sender/Receiver Controller 作为控制器与差异化层。**

职责分工：

- **libsrt（底座）**：连接握手、数据包级 ARQ/NAK/选择性重传、包重排、TSBPD 时延缓冲、TLPKTDROP 迟到丢弃、传输层加密、连接级统计、可用的 FEC/连接组能力。
- **LVP Controller（双端控制器）**：帧级准入与过期丢弃、帧封装与重组、完整帧与依赖链门控、单一预算到编码码率映射、多流全局带宽分配、latency 策略与连接/重连管理、IDR 限速与恢复、接收端遥测回传、可观测性与测试基线。

**删除或后移（V1 不实现）：** 自研 RTP/UDP 线格式与 two-byte 扩展、LVP-Meta/LVP-Sec/AAD、自研 Noise XX 套件、自研 NACK/RTX 与 RTX 子流、自研块式 FEC、六态主备 FSM、四因子评分、DRR/WFQ、跨帧 FEC、Path 专属 MTU 重打包、`SO_TXTIME/ETF` 主路径、Prometheus 作为首期门槛。

**从 V2.1 保留（继续有效）：** 有界队列与缓冲池、单一写者、单一预算控制器、编码器串行命令队列与生效回执、本地时钟优先、`send_by` 显式预算、接收端完整帧门控、帧依赖保守规则、无慢 Path 全局 HOL、测量口径与 netns/netem 测试矩阵、恢复风暴防护、失败关闭、ADR 与分阶段验收规范。

### 0.2 能力边界（权威声明）

| 能力 | SRT 底座 | LVP Controller | 边界与红线 |
|---|---|---|---|
| 可靠传输/重传 | 包级 ARQ、NAK、选择性重传、去重、乱序重排 | 不参与 | Controller 不实现第二套 NACK/RTX；不能逐包调度 SRT 重传优先级 |
| 时延缓冲 | TSBPD：按发送时间戳 + 连接级固定 `latency` 交付 | 选择 latency 策略；在送入 SRT 前按 `send_by` 丢弃 | **TSBPD 是连接级固定延迟，不是逐帧动态 Deadline**；不得假设可按帧修改 SRT 内部交付时间 |
| 迟到丢弃 | TLPKTDROP 丢弃超过 latency 窗口的包 | 统计丢帧、门控不完整帧、限速请求 IDR | “过期不重传”由 SRT 窗口 + Controller 预丢弃共同实现；过期数据的粒度是包/消息 |
| 加密 | SRT AES-CTR/GCM（以锁定版本为准）与口令派生密钥 | 控制通道独立认证；生产安全包装层决策 | **SRT 加密不等于 Noise 级双向身份/前向保密**；CTR 完整性需核实，生产必须补安全 ADR |
| 主备/多路径 | 连接组（bonding）可用能力以锁定版本为准，公开形态为 backup/broadcast | 连接健康、偏好、重连、会话存活、切换指标 | **bonding 不等于加权多路径聚合**；包级多路径聚合/容量叠加不属 V1 |
| FEC | 若锁定版本支持 SRT FEC 包过滤器可实验 | 收益/开销 Go/No-Go 裁决 | V1 默认依赖 ARQ；不实现应用层自研 FEC；FEC 不作 V1 硬门槛 |
| 拥塞控制/码率 | 无面向丢包的拥塞控制；按 `maxbw` 发送并有内部发送缓冲 | 单一全局预算 → 每流码率 → 编码器 | Controller 是唯一预算裁决者；不得让 SRT 发送缓冲成为第二层延迟队列 |
| 多流 | 一条连接承载一条流 | 全局分配器、优先级、最小保障、暂停/恢复 | 跨流优先级与总预算只在 Controller 中完成；多流即多连接 |
| 一对多分发 | 不提供组播/一对多；SRT 组仅 backup/broadcast | 方案 A：发送端多目的地独立 SRT 连接扇出；方案 B：Relay 重组后 N 路独立 SRT 下发 | 异址独立链路同时操控用方案 A；同址/边缘分发用方案 B；不做网络层组播 |
| 媒体接入/输出 | 不解析流媒体协议、不做协议转封装/转码、不提供 RTSP/HLS 等拉流服务器 | 可插拔 Source/Sink 适配器：Embedded SDK 直接推/回调；独立端拉外部流转换发 SRT，接收端 Egress 重封装/转码后对外提供标准拉流服务 | LVP Core 媒体无关；协议解析/转码/拉流服务由适配器与 GStreamer/成熟媒体组件承担；标准客户端不能直接解码 LVP 私有封装；V1 以视频为主；V3.1 音频扩展支持 AAC/Opus 访问单元（LVP 帧头 bit3 audio 标志 + 独立 stream_id），不承诺精确 A/V 同步，见 §2.7、§10.8、ADR-0016 |
| 帧边界/依赖 | 不感知帧、GOP、关键帧与依赖链 | 帧头封装、完整帧组装、依赖链门控、IDR 策略 | SRT 消息边界仅保证应用消息顺序；帧语义完全由 Controller 定义 |
| 遥测 | 本端 SRT 统计 | 接收端帧级遥测回传（最小控制通道） | 发送端不能假设看到全部接收端指标；跨端报告需显式控制通道 |
| 身份/密钥轮换 | 口令派生共享密钥；重连重新握手 | 会话存活与重连编排；安全包装决策 | 若要求设备身份与密钥轮换，使用 WireGuard 等包装层或独立控制认证，先 ADR |

### 0.3 三条红线

1. **传输归属红线：** 包级传输、重传、重排、TSBPD、TTLP/DROP 语义归 libsrt；LVP 不修改 libsrt 源码、不依赖未公开内部结构、不注入第二套包级协议。
2. **控制归属红线：** 编码器与连接参数只由 Controller 通过串行命令队列/配置接口修改并等待生效回执；预算只由全局分配器裁决；任何模块不得绕过分配器直接提码率。
3. **安全红线：** 生产禁止明文回退；控制通道必须认证与加密；密钥不入日志/指标/转储；安全能力和版本必须在 ADR-0013 中核实，未核实前不得写入承诺。
4. **媒体边界红线：** LVP Core 只处理编码访问单元与帧语义，不解析 RTSP/RTMP/HLS/WebRTC 等媒体协议、不内建转码器与对外流媒体服务器；任何 Source/Sink 适配器不得绕过帧门控/预算控制器，不得改变 LVP 帧封装语义；V3.1 音频以独立访问单元/stream_id 承载（帧头 audio 标志，AAC/Opus），必须显式配置音频管线/轨道，不承诺精确 A/V 同步，标准拉流需经 Egress 重封装。

### 0.4 编码前必须冻结的 ADR

| ADR | 主题 | 截止时间 |
|---|---|---|
| ADR-0001 | SRT 消息内 LVP 帧头布局、消息边界、分片规则、版本与兼容 | Phase 0 完成前 |
| ADR-0002 | GStreamer MediaAdapter 契约：缓冲租约、NAL 视图、编码器命令队列与生效回执 | Phase 1 前 |
| ADR-0003 | 发送所有权：Controller 帧门控、非阻塞 SRT 发送、有界重试、SRT 发送缓冲约束 | Phase 2 前 |
| ADR-0004 | 安全模型：SRT 加密模式/完整性核验、包装层（WireGuard/控制认证）、密钥分发与轮换、失败关闭 | Phase 0 定义，Phase 6 前冻结 |
| ADR-0005 | 连接/延迟策略：latency 选择与重连生效、bonding 模式、偏好与回切、会话存活 | Phase 4 前（Phase 0 出草案） |
| ADR-0006 | 可靠性边界：ARQ/TLPKTDROP 口径、SRT FEC Go/No-Go、IDR 限速与依赖恢复 | Phase 3 前 |
| ADR-0010 | 最小控制通道：控制头、消息集、AAD/认证、去重、退避、状态机 | Phase 1 前 |
| ADR-0012 | Session/Stream/Connection 映射、streamid、重连与 epoch 语义、资源上限 | Phase 1 前 |
| ADR-0013 | 锁定 libsrt 版本能力矩阵与 API 签名核实（统计字段、bonding、FEC、GCM、消息控制、epoll、许可证） | Phase 0 完成前 |
| ADR-0014 | 多流全局分配与共享瓶颈组 | Phase 5 前 |
| ADR-0015 | 方案 A：发送端多目的地双路/多路独立编码、接口绑定、每 lane 自适应/手动码率、独立 IDR、数控隔离 | Phase 1（已接受） |
| ADR-0016 | 媒体接入/输出适配器与流媒体网关边界：Embedded SDK / 独立端双形态、IFrameSource/IFrameSink/IEncoderControl、passthrough/decode-encode 模式、Egress 对外拉流、时延/安全/测试要求 | Phase 1 设计边界冻结（随 Phase 1/1b 分步实现） |

---

## 1. 项目概述

### 1.1 目标

LVP 面向无人机、移动机器人和无线视频传输场景，在链路质量持续变化时尽可能保证最新视频画面在有效时间内送达接收端。

首要目标：**在无线链路质量持续变化的情况下，尽可能保证最新视频画面在有效时间内送达接收端，并把可量化的增益建立在成熟 SRT 底座之上。**

LVP 不以文件传输意义上的完整可靠交付为目标。超过有效时间的数据可以主动放弃，而不是无限制重传。

### 1.2 定位与非目标

定位：**SRT-based Deadline-aware、Adaptive、Multi-stream 实时视频控制器与编排平台；以 Embedded SDK 与独立源/宿网关两种落地形态共享同一 LVP Core。**

V1 非目标：

- 不实现新的传输协议、RTP 线格式或包级加密/重传/FEC 算法。
- 不实现新的 H.264/H.265 编码器。
- 不实现 RTSP/RTMP/HLS/WebRTC 等流媒体协议栈与对外流媒体服务器；外部流接入与对外拉流由 Source/Sink 适配器对接 GStreamer/成熟媒体组件完成（ADR-0016），LVP Core 不承担协议解析、转码或媒体分发。
- 不在 V1 内建视频转码算法；独立网关 `decode-encode` 模式只是调用现有硬件/软件编码器。
- V1 以视频为主；V3.1 扩展音频访问单元传输（AAC/Opus，独立 stream_id，GStreamer 音频管线/MPEG-TS 音频轨可选），不承诺精确 A/V 同步；未配置音频时含音频外部流需显式丢弃并记录，不得虚报音视频能力。
- 不在 V1 实现加权多路径聚合或包级多路径调度；只做连接级主备/冗余验证。
- 不实现通用可靠文件传输。
- 不在第一阶段支持 UART/TTL/RS485 串口透明传输。
- 不实现远程管理平面。
- 不承诺标准 SRT 端点可直接解码 LVP 私有帧封装；标准互操作模式需另行 ADR。

### 1.3 优先级

| 优先级 | 目标 | 核心能力 |
|---|---|---|
| P0 | Latency | 帧级 `send_by` 预丢弃、有界队列、latency 策略、SRT 发送缓冲约束、接收端完整帧门控 |
| P1 | Path resilience | 连接健康与偏好、重连、SRT bonding 主备/冗余验证、会话存活 |
| P2 | Adaptive | 单一全局预算 → 编码码率映射、变化率/滞回/最小间隔 |
| P3 | Reliability | 依赖 SRT ARQ/TLPKTDROP；关键帧保护与 IDR 限速；FEC 仅按 Go/No-Go 实验 |

可靠性不得破坏低时延目标。过期数据不重传、不无限等待、不阻塞新帧。

### 1.4 设计原则

1. **标准优先。** 传输使用锁定版本的 libsrt；媒体使用 GStreamer；不手写传输、加密原语、ARQ、FEC 或时钟同步。
2. **薄底座、厚控制器。** 传输能力交给 SRT；LVP 的价值集中在帧级预算、编码联动、多流调度、恢复和验证。
3. **本地时钟优先。** 调度使用本端单调时钟；跨设备时间只用于显式标注的同步测量。
4. **单一写者、单一预算控制器。** 每个状态和每个预算只有最后一个明确决策者。
5. **无额外热路径排队。** 帧经门控与封装后非阻塞送入 SRT；禁止无界预发送队列与依赖 SRT 内部大缓冲吸收陈旧帧。
6. **有界资源。** 队列、缓冲池、重组表、遥测队列、去重表都有明确上限。
7. **可测量。** 所有结论必须附条件、样本数、测量点和可复现脚本；控制器增益以“同参数 vanilla SRT”为强制对照。
8. **失败关闭。** 安全失败不得回退明文；连接/编码器异常不得拖垮整个进程。

---

## 2. 系统架构

### 2.1 系统拓扑

```text
       两种接入形态（共享同一 LVP Core）：
       A) Embedded SDK：流媒体程序/编码器 → pushEncodedFrame()
       B) Standalone：外部流（RTSP/RTMP/RTP/UDP/MPEG-TS/SRT/相机/文件）
                        → Source Adapter（GStreamer/自定义：解复用、AU 解析、可选解码/转码）
                              │ 统一 EncodedFrame（codec/AU/keyframe/PTS/DTS）
                              ▼
                    LVP Sender Core（每 lane 独立编码/帧门控/封装/Tx/SRT/控制）
                              │
                       SRT Connection / Bonding Group / 无线 IP 网络
                              │
                    LVP Receiver Core（重组/完整帧门控/遥测）
                              │  CompleteFrame（完整 AU + 元数据）
                              ▼
       两种输出形态（共享同一 LVP Core）：
       A) Embedded SDK：onCompleteFrame() → 业务解码/显示/录像/AI/ROS
       B) Standalone Sink/Egress：解码显示/录像；或 Egress Adapter（MPEG-TS 重封装/必要时转码）
            → 标准拉流服务：SRT MPEG-TS / UDP / RTSP / RTMP / HTTP-FLV / HLS / WebRTC
               （由 GStreamer RTSP Server、MediaMTX、SRS 等成熟组件承载，不自行实现媒体服务器）

  Control / Telemetry（独立有界通道）:
  Sender Controller ⇄ ControlChannel ⇄ Receiver Controller
  (SESSION / STREAM / CONNECTION / KEYFRAME_REQUEST / FRAME_REPORT / KEEPALIVE / BITRATE_COMMAND)
```

每条 SRT 连接或连接组有独立配置、统计与生命周期；视频流不绑定物理网卡，而通过 `ConnectionId`/`GroupId` 关联。Controller 控制的是“给哪条连接、以什么码率、带什么延迟策略送帧”，不控制 SRT 内部的逐包行为。Source/Sink 适配器只负责把外部媒体规范化为 `EncodedFrame` / 把 `CompleteFrame` 输出为标准协议或业务回调，详见 §2.7 与 ADR-0016。

### 2.2 分层

| 层 | 职责 |
|---|---|
| Application | 流管理、AI 订阅、显示、录像、ROS 集成、应用优先级 |
| Media Ingress/Egress Adapters | Source/Sink 适配器：外部流拉取与解复用、访问单元解析、可选解码/转码、Egress 重封装/对外拉流（RTSP/MPEG-TS 等）；Embedded 模式直接 push/回调（契约见 §2.7、ADR-0016） |
| Media Processing | GStreamer 采集/编码/解码，NAL 单元提取，编码器控制 |
| LVP Controller | 帧级门控、帧封装/重组、依赖与 IDR、连接/延迟策略、单一预算、全局分配、遥测 |
| SRT Transport Adapter | libsrt 连接封装、非阻塞发送、统计采集、bonding 组、重连 |
| SRT Base | 握手、ARQ/NAK/RTX、重排、TSBPD、TLPKTDROP、传输加密、包级统计 |
| Network Adapter | Ethernet、Wi-Fi、具备 IP 能力的无线图传设备、其他 UDP/IP 网络 |

### 2.3 线程模型

| 线程/上下文 | 归属 | 职责 | 禁止事项 |
|---|---|---|---|
| GStreamer 媒体线程 | GStreamer | 采集、编码、解码、显示 | 回调中禁止 map/解析/分配/阻塞/等待锁；只允许取引用并入队 |
| MediaWorker | LVP | 取 `GstBuffer` 引用，map 并提取 NAL 视图和 PTS/DTS，构造 `EncodedFrame`；执行编码器命令队列 | 不得阻塞 GStreamer 回调；不得从任意线程修改 GStreamer 属性 |
| TxController | LVP | 从 `EncodedFrameQueue` 取帧；`send_by` 准入/过期丢弃；封装 LVP 帧头；流令牌与轮转；非阻塞调用 SRT 适配器发送；有界重试 | 不得阻塞在 SRT 发送或编码器设置上；不得创建无界预发队列 |
| TransportIo | LVP | 管理 SRT 连接/组长生命周期；轮询或回调读取 SRT 统计；重连与事件投递；不处理媒体重组 | 不得做帧重组/解码；不得在回调中做重活 |
| ControlLoop | LVP | 慢环控制：会话控制、连接/容量快照、全局预算、码率映射、latency 策略、指标快照 | 不得直接修改媒体发放顺序；不得直接改 GStreamer 属性 |
| RxAssembler | LVP | 从 SRT 接收消息，解析帧头、按帧重组、依赖链门控、限速生成 IDR 请求、生成遥测事件 | 不得等待缺失分片；不得把不完整帧送入解码器；不实现包级重传 |
| TelemetryWorker | LVP | 汇总本端统计与接收端报告，JSONL/快照输出，控制通道发送 | 不得阻塞数据路径；不得同步刷盘 |
| GStreamer 解码线程 | GStreamer | 从 `FrameQueue` 取完整帧，推送 `appsrc`，解码显示 | 不得等待网络 |
| Source/Sink Adapter 线程（独立端） | GStreamer/适配器 | 外部流拉取、解复用、AU 解析、（可选）解码/转码；Egress 重封装/转码与对外拉流服务；只通过有界队列/接口与 Core 交互 | 不得绕过 Core 帧门控/预算；不得吞掉不完整帧或伪造关键帧；不得阻塞媒体/控制线程；不得自行实现协议级重传或私有 LVP 帧修改 |

说明：

- **libsrt 内部线程**由库自行创建/管理，不归属 LVP 线程表；LVP 不得在持有自身锁时调用可能阻塞的 SRT API。
- **快速 IDR 反馈**走控制通道独立队列，不经过 ControlLoop 慢周期；控制通道只承载 Controller 语义，不承载包级 NACK（由 SRT 内部完成）。
- 如果实测 TxController 单帧处理 p99 超过 1ms，可将封装拆成独立 Worker，但发送归属、流令牌与门控仍由 TxController 唯一持有，拆分需 ADR。

### 2.4 GStreamer MediaAdapter 契约

1. `appsink` 回调只调用 `gst_buffer_ref` 后 `try_push` 到 `MediaIngressQueue`；队列满时立即 `unref` 并计数，不 map、不解析、不分配。
2. MediaWorker 在工作线程中 map `GstBuffer`，提取规范化 NAL 视图、采集 PTS/DTS 并映射到发送端 `CLOCK_MONOTONIC`；写入 `BufferPool` 或平台允许的 dmabuf 视图。
3. `EncodedFrame` 的生命周期由 `BufferRef` 管理；最后一个消费者释放时才归还 GStreamer 缓冲或缓冲池。
4. `appsrc` 只允许一个串行线程推送完整访问单元及 PTS/DTS，禁止多个线程并发 push。
5. 编码器属性（码率、GOP、强制 IDR）通过 `EncoderCommandQueue` 提交到 GStreamer 所属串行上下文执行，并返回生效回执；ControlLoop 不得直接调用 `g_object_set`。
6. 帧率/分辨率/管线重配置属于显式控制面动作，必须重建或重配管线并等待生效；V1 不自动执行此类动作。
7. V1 主路径使用 libsrt 直接收发应用帧，不使用 GStreamer `srtsink/srtsrc` 作为主收发路径；`srtsink/srtsrc` 仅可作为 Phase 0 快速验证/对照，需 ADR 记录。

### 2.5 有界队列

| 队列 | 生产者 → 消费者 | 容量 | 满队列策略 |
|---|---|---|---|
| `MediaIngressQueue` | GStreamer → MediaWorker | 帧/字节双限 | 丢弃最旧引用，计数 |
| `EncodedFrameQueue` | MediaWorker → TxController | 4 帧 / 8MB 起 | 丢弃最旧帧，保留最新画面；丢弃 IDR 时记录并请求新 IDR |
| `TxRetryRing` | TxController 自身 | 每连接字节/时间双限 | 超限或过 `send_by` 丢弃，计数 |
| `ControlQueue` | TransportIo/ControlLoop/RxAssembler → TelemetryWorker | 有界 | 优先保留会话关键消息与当前 IDR 请求，丢弃过期报告 |
| `FrameQueue` | RxAssembler → 解码器 | 2–4 帧 | 丢弃不完整/过期旧帧；只交完整帧 |
| `RxAssemblyMap` | SRT 适配器 → RxAssembler | 帧/字节双限 | 过期/被新完整帧淘汰，计为不完整并请求 IDR |

**SRT 发送缓冲约束（强制）：** Controller 必须配置合理的 SRT 发送缓冲与 `maxbw`，并在 `send_by` 前丢弃陈旧帧；SRT 内部缓冲只用于短时突发与重传，不得作为吞吐队列。Phase 0 必须实测发送缓冲水位与端到端延迟的关系；若无法读取水位，采用严格的预发送门控 + `maxbw` 上限 + 实发速率约束。

### 2.6 并发与内存规则

- 共享数据不可变；编码帧缓冲用 `BufferRef`；连接健康/统计快照用不可变对象发布。
- 热路径不持有长临界区锁；使用有界 SPSC/MPSC 队列和原子计数；互斥锁只用于生命周期和低频控制面。
- 数据路径不隐式拷贝；GStreamer 映射/拷贝边界按 ADR-0002；接受 GStreamer → libsrt 发送缓冲的一次必要拷贝，其成本计入 Phase 0/2 实测。
- 缓冲池按大小分级，设总内存上限、水位和回收策略；池耗尽时丢帧/计数/必要时请求 IDR。
- 数据路径使用 `Result<T, Error>` 或错误码；异常只用于初始化不可恢复错误；线程必须可 join，禁止 detached。
- 所有队列和缓存必须有满队列策略和统计；不得静默丢弃。

### 2.7 Source/Sink 适配器与双形态部署契约（ADR-0016）

**双形态共用同一核心：** LVP 提供两种部署形态，底层共享 `LvpSenderCore` / `LvpReceiverCore`，不维护两套传输/控制实现：

| 形态 | 接入方式 | 适用场景 | 关键特点 |
|---|---|---|---|
| Embedded SDK | 流媒体程序/编码器直接链接 `liblvp`：`pushEncodedFrame(EncodedFrame)` 进 LVP；接收端 `onCompleteFrame(CompleteFrame)` 回调 | 自研机载/地面业务、ROS、AI、已有 GStreamer 管线 | 无额外进程跳数、时延最低；需 C++ 集成 |
| Standalone Gateway | 独立 `lvp_sender` / `lvp_receiver` 进程 + 可插拔 Source/Sink 适配器 | 对接现有 RTSP/RTMP/UDP/编码盒/摄像机；地面站向 VLC/播放器/Web 系统提供标准拉流 | 零代码接入、运维友好；多一跳进程/适配开销；转码需硬件/软件编码资源 |

**适配器接口（Phase 1 契约冻结，随后分步实现）：**

- `IFrameSource`：产出/推送规范化编码访问单元 `MediaFrame`（入 Core 时映射为 `EncodedFrame`）：`codec`（V1 支持 H.264/H.265；适配器测试可用 VP8）、访问单元字节（Annex-B 或长度前缀，边界按 ADR-0002）、`keyframe/IDR`、`PTS/DTS`、分辨率/帧率、`stream_id` 及本端到达时间戳；可选暴露编码参数供 `IEncoderControl` 使用。
- `IFrameSink`：接收 `CompleteFrame`（完整访问单元 + 元数据），交给业务回调、解码显示、录像或 Egress；不得收到不完整帧或依赖链断裂帧。
- `IEncoderControl`：仅作用于某 lane 的编码器（码率/GOP/强制 IDR），通过串行命令队列与生效回执实现，遵守 ADR-0015 的每 lane 独立预算。
- LVP Core 媒体无关：只依赖访问单元边界、关键帧/依赖标记与 `PTS/DTS`；不解析 RTSP/RTMP/HLS/FLV 等容器/协议，不内建转码算法或对外媒体服务器；V1 不处理音频（音频必须显式丢弃并记录，A/V 同步另立 ADR）。

**发送端 Ingress 模式（必须显式配置并在指标中标记，禁止静默切换）：**

| 模式 | 流程 | 能力与限制 | 适用 |
|---|---|---|---|
| `passthrough`（压缩流直通/重封装） | 外部 H.264/H.265 流 → GStreamer/自定义解复用 + `h264parse/h265parse` 切分访问单元 → 直接送 LVP lane | 不解码/不转码，时延最低；**码率由源编码器固定，不能按链路自适应/手动调整码率**；多 lane 只能是同一码流（无法形成不同码率双路） | 单路或源端已有 ABR 的接入 |
| `decode-encode`（解码后每 lane 重编码） | 外部流解码一次 → `tee` → 每 lane 独立编码器（各自码率/GOP/可选分辨率）→ 对应 LVP lane | 可满足双路/多路独立自适应与手动调整（§10.7/ADR-0015）；需 GPU/NVENC 双路实时编码能力实测，CPU/GPU 开销与延迟计入 `ingress_latency_ms` | 外部流 + 双路自适应/双控异址 |
| `capture`（本地采集） | 相机/SDI/HDMI/文件 → 每 lane 编码器 → LVP lane | 当前 `--source gst` 的扩展；与 `decode-encode` 共享每 lane 编码器控制 | 机载直接采集 |

- GStreamer Source 适配器可用元素与依赖（以锁定版本/插件矩阵为准）：`rtspsrc / rtmpsrc / udpsrc / srtsrc / tsdemux / flvdemux / qtdemux / h264parse / h265parse / v4l2src / nvarguscamerasrc / filesrc`；`h264parse/h265parse` 等位于 `gst-plugins-bad` 生态，部署必须锁定插件与硬件编码器版本并在环境清单中记录；
- 访问单元与时间戳：必须按 codec 规则切分 AU、保留 SPS/PPS/IDR 边界并处理参数集重复；`PTS/DTS` 从源时间域映射到本地单调时钟并单独记录源 PTS（不得假设跨设备绝对时间同步）；解码/转码引入的固定延迟必须可测量并计入预算。

**接收端 Sink/Egress 模式：**

- **标准互操作必须经过 Egress Adapter：** LVP 私有帧封装标准 SRT 客户端不能直接解码（§6.4）；Embedded 模式回调给业务自解码不属于标准拉流。
- **优先低 CPU 的 MPEG-TS 重封装：** 完整 H.264/H.265 AU → `mpegtsmux` → 输出 SRT(MPEG-TS)/UDP 组播/HTTP-TS/RTSP；H.265 需确认目标播放器/协议兼容性；
- **媒体服务器不自研：** RTSP 服务由 GStreamer RTSP Server / MediaMTX / SRS 等成熟组件承载，RTMP/HTTP-FLV/HLS/WebRTC 亦通过成熟媒体服务器桥接；LVP 接收端只负责向这些组件提供完整帧/重封装流；
- **MPEG-TS over SRT 实现约束：** 使用 GStreamer `mpegtsmux`（`alignment=7`）重封装 + 锁定版本 libsrt 的 listener-sender（`SrtListenerSender`）直接发送，不加载 GStreamer `srtsink` 插件，以避免 LVP 与 GStreamer 插件链接不同 libsrt 版本时的进程内 ABI/符号冲突；标准客户端以 SRT caller（如 GStreamer `srtsrc`/ffmpeg）拉流；
- **转码策略：** 默认只重封装不转码；仅当目标协议/浏览器/分辨率/码率硬性要求时才允许显式开启 `transcode`（记录 `transcode_active=true` 与资源/延迟）；禁止静默转码或静默降级；
- **多客户端拉流与背压：** Egress 输出按 sink 独立有界队列；慢客户端不得阻塞 LVP 接收/其他 sink；满队列策略为丢弃旧帧/断流并计数（按协议能力）；对外服务必须加认证/TLS/访问控制，不得成为开放中继；
- **音频边界：** 若外部输入含音频或拉流客户端要求音频，V1 明确不支持/丢弃音频并记录，不得声称音视频同步；音频属独立 ADR。

**时延与资源配置：**

- 指标拆分 `ingress_latency_ms`（源到达/源 PTS → 规范化 EncodedFrame 或 encode_done）、`lvp_transport_latency`（encode_done → decode_input_ready，口径不变）、`egress_latency_ms`（CompleteFrame → Egress 输出拿流/解码显示）；`glass_to_glass_latency` 覆盖全链路；
- 独立网关模式下总预算需显式加入 `ingress` 与 `egress` 预算项（§4.2），不得只按嵌入式模式的 `encode_budget + srt_latency` 估计总时延；
- 转码/双路编码/解码必须在目标硬件（Jetson/x86）上实测资源占用与 p95/p99 延迟，无实测不得对外承诺性能。

> **当前实现状态（2026-12-31）：** Phase 1 SDK 与 Phase 1b 基础适配器已实现并测试：
> - 正式接口与 SDK：`media_adapter.hpp`（`MediaFrame`/`CompleteFrame`/`IFrameSource`/`IFrameSink`/`IEncoderControl`）、`LvpSender`（嵌入式多 lane push、每 lane SRT/控制、预算与 `IEncoderControl` 命令）、`LvpReceiver`（监听/callback/遥测/远端码率与 IDR 命令）；
> - 独立端 Ingress：`lvp_sender --ingest-mode passthrough|decode-encode|capture`，支持外部压缩流直通与单解码 + tee 双 lane 重编码（`GstMultiEncodedSource`），指标输出 `ingest_mode`/`transcode_active`；
> - 独立端 Egress：`lvp_receiver --egress` 支持 `protocol=udp`、`mpegts_udp`、`mpegts_srt` 与任意 `caps/pipeline`；`mpegts_srt` 采用 `mpegtsmux alignment=7` + 锁定 libsrt listener-sender，不加载 GStreamer `srtsink`（避免 libsrt ABI 冲突）；
> - 目标机插件验证（2026-12-31）：系统安装 `gstreamer1.0-plugins-bad/ugly/libav` 后 `h264parse/h265parse/mpegtsmux/tsdemux/x264enc/x265enc/avdec_h264/avdec_h265/srtsrc` 均可加载，`ctest` 7/7 通过；H.264/H.265 外部 RTP 流 → LVP passthrough → MPEG-TS over UDP 拉流、H.264 → MPEG-TS over SRT 拉流均通过（`tests/gateway_codecs_e2e.sh`），拉流端经 `tsdemux + h264parse/h265parse` 还原出 Annex-B NAL；
> - **进程内解码 ABI 边界：** 系统 `libgstlibav.so` → `libavformat` 依赖 `libsrt-gnutls.so.1.4`，与 LVP 锁定的 `libsrt.so.1.5.7` 同进程加载 `avdec_h264/avdec_h265` 会因符号/ABI 冲突崩溃；`libde265dec` 本机版本独立运行即崩溃；故 H.264/H.265 `decode-encode` 需改用非 libsrt 依赖解码器（如 `openh264dec`/硬件解码器）或独立解码进程/对齐 libsrt，当前已验证 VP8 decode-encode；RTSP 服务仍需目标机安装 GStreamer RTSP Server/MediaMTX；
> - 测试：`sdk_tests`（含音视频同连接传输与编码器命令队列串行化）、`phase1_tests`（含 `EncoderCommandQueue` 单测）、`gateway_e2e.sh`（VP8 外部流 passthrough/decode-encode/Egress UDP）、`gateway_codecs_e2e.sh`（H.264/H.265 外部流 passthrough、H.264/H.265 decode-encode（隔离进程）、MPEG-TS UDP/SRT 拉流）、`audio_e2e.sh`（视频+AAC → LVP → MPEG-TS/SRT 与 UDP 拉流并离线分离 H.264/AAC 轨）、`rtsp_multiclient_e2e.sh`（RTSP 服务 + 4 并发客户端/慢客户端隔离）、`hardware_codec_matrix.sh`（软件/硬件编解码器矩阵探测）。

---

## 3. 技术选型

| 模块 | 选择 | 说明 |
|---|---|---|
| 语言/构建 | C++20、CMake ≥ 3.25、Ninja | 版本锁定，CI 可复现 |
| 媒体 | GStreamer | 采集、编码、解码、显示；V1 主路径不使用 RTP 元素与 gst srt 元素 |
| 传输 | libsrt（锁定版本，建议 1.5.x 并记录精确版本） | 通过公开 C/C++ API 集成；不得修改库源码；许可证需核对并记录（MPL-2.0） |
| 帧封装 | LVP 24B 帧头 + 标准 H.264/H.265 负载 | 位于 SRT 消息负载内部；完全由 ADR-0001 冻结 |
| 控制通道 | 独立 UDP + 固定控制头 + Protobuf proto3 | 最小消息集；认证加密；去重与退避；不能依赖 SRT 连接存活 |
| 安全 | SRT 加密（优先核验 AES-GCM 完整性）+ 控制通道 AEAD；按 ADR-0004 决定是否叠加 WireGuard | 不手写原语；不默认明文 |
| FEC | SRT 版本自带 FEC（若可用）作为实验项 | Go/No-Go；V1 不实现应用层块式 FEC |
| 配置/日志/测试 | yaml-cpp / spdlog / GoogleTest / libFuzzer | 按实际环境锁定；数据路径禁止同步刷盘；缺失依赖构建必须显式失败 |
| 检测 | ASan/UBSan/TSan | 单元 + 小集成；TSan 限并发子集；性能测试不开 sanitizer |

V1 不引入 Go 控制面、不引入独立管理服务；单进程模块化。libsrt 以源码包或系统包构建并锁定哈希/版本号写入 ADR-0013。

---

## 4. 时间、时钟与标识

### 4.1 时钟域

- **调度时钟：** 发送端/接收端各自的 `CLOCK_MONOTONIC`。发送端 Deadline 只在发送端本地计算；接收端重组使用本地计时器。
- **SRT TSBPD 时基：** 由 SRT 握手在两端建立并做漂移估计，仅用于 SRT 内部 TSBPD；LVP 不得把它当作精确跨设备绝对时间，也不得用捕获时间直接替代 SRT 时间戳。
- **测量时钟：** 单机 netns/loopback 场景可共享同一内核单调时钟；跨机场景必须使用 PTP/chrony 等同步时基并记录同步不确定度。内核接收时间戳的时钟域必须显式转换到测量时基。
- **墙钟：** 仅用于日志/控制/外部观测，不参与调度。
- 提供 `IClock`，生产实现读取本端单调时钟，测试注入虚拟时钟。

### 4.2 Deadline 与预算划分

端到端预算：

```text
B = capture → decoder input ready（每 Stream 配置）
frame_deadline_ns = capture_ns + B
```

必须显式划分预算：

```text
B = encode_budget + controller_gate_budget + srt_latency_ms + receiver_gate_budget + safety_margin
send_by_ns = frame_deadline_ns - srt_latency_ms - receiver_gate_reserve_ns - safety_margin_ns
```

- `srt_latency_ms` 是当前连接的 SRT `latency` 配置；**同一连接内所有帧共享**，不能在帧间动态变化。
- **latency 策略：** Controller 在连接建立/重连时根据链路画像（RTT、丢包、目标预算、目标恢复窗口）选择 latency；变更 latency 需要重建/重连（具体能力以 ADR-0013 核实）。V1 不允许在飞行中逐帧改 latency。
- **发送门控：** `now >= send_by_ns - drop_guard` 的帧不得送入 SRT；剩余时间不足以完成分片/拷贝/在途传输的帧同样丢弃。
- **接收端门控：** SRT 在 `timestamp + latency` 时间点后按序交付消息；接收端不使用发送端绝对时间，而使用本地 `assembly_window_ms`（从该帧首分片到达开始计时）。收到更新完整帧时立即淘汰旧的不完整帧。
- TSBPD 是固定延迟，因此无丢包时“运输段 ≈ 单向网络时延 + latency + 少量处理/突发整形开销”；latency 必须按性能目标倒推上限，Phase 0 实测校准。低 latency（例如小于单帧突发在 `maxbw` 下的发送跨度）时，SRT 发送节奏会额外增加时延，必须在 latency 策略与 `send_by` 中计入。TLPKTDROP 造成的是**丢帧**而不是延迟继续增长。
- **适配器时延与总预算（ADR-0016）：** 嵌入式模式 `B` 覆盖 encode → decoder input ready；独立网关模式必须显式拆分并计入 `ingress_budget`（外部流拉取/解复用、可选解码/转码）与 `egress_budget`（接收端解码显示或 MPEG-TS 重封装/转码/对外协议栈）。`transport_latency` 口径仍固定为 `encode_done → decode_input_ready`，适配器延迟单独以 `ingress_latency_ms` / `egress_latency_ms` 记录，不得混入 transport 指标后不单列，也不得用嵌入式模式预算替代网关模式总预算。

### 4.3 测量时钟与同步

- 提供 `ClockSyncState`：`UNSYNCHRONIZED`、`SYNCHRONIZED`、`DEGRADED`，记录偏移、不确定度和来源。
- `UNSYNCHRONIZED` 时不输出精确单程时延/AoI，只输出发送端/接收端本端 sojourn 和 RTT 估计。
- 跨机同步不确定度必须随测试样本落盘；建议要求 ≤1ms 才输出精确 E2E/AoI。
- 真实玻璃到玻璃时延优先使用 LED + 高速摄像机（≥240fps）测量，软件时间戳辅助。

### 4.4 标识

| 标识 | 定义 |
|---|---|
| `SessionId` | 128-bit 随机；控制头携带；映射到 SRT streamid 中的稳定标识 |
| `StreamId` | 16-bit，Session 内唯一；V1 一 Stream 对应一条活动 SRT 连接（或连接组） |
| `ConnectionId` | Session 内唯一；标识一条 SRT 连接；重连后新 `ConnectionId`，Session 不变 |
| `GroupId` | 连接组/bonding 组标识；成员连接共享组配置 |
| `PathId` | 物理/逻辑网络路径标识；只作连接绑定属性与统计归属，不承担包级选路 |
| `FrameId` | 64-bit，Stream 内递增；跨重连保持单调 |
| `FragmentId` | 由 `(FrameId, fragment_index)` 唯一确定；不设独立随机 ID |
| `ControlMessageId` | 控制消息幂等/去重键 |

强类型封装所有 ID。SRT 自身序号/时间戳不回传为业务标识；应用层不依赖 SRT 序列号做帧重组。

---

## 5. 核心数据模型

### 5.1 基础类型与测量值

```cpp
template <typename Tag, typename T> class StrongId;
using SessionId   = StrongId<struct SessionTag, std::array<uint8_t,16>>;
using StreamId    = StrongId<struct StreamTag, uint16_t>;
using ConnectionId= StrongId<struct ConnTag, uint16_t>;
using FrameId     = StrongId<struct FrameTag, uint64_t>;

using TimestampNs = int64_t;   // 本端 CLOCK_MONOTONIC
using DurationUs  = uint32_t;

template <typename T>
struct Metric {
    bool valid = false;
    T value{};
};
```

不可用指标用 `Metric.valid=false`，不得用 0/默认值冒充。

### 5.2 Session 与 Stream

```cpp
enum class SessionState : uint8_t {
    IDLE, AUTHENTICATING, NEGOTIATING, ACTIVE, DEGRADED, RECONNECTING, CLOSING, CLOSED, FAILED
};

struct SessionConfig {
    SessionId id;
    uint16_t protocol_version;
    std::string local_device_id;
    std::string remote_device_id;
    uint32_t control_reserve_bps;
};

enum class StreamRuntimeState : uint8_t {
    ACTIVE, PAUSED_BY_BANDWIDTH, PAUSED_BY_CONTROL, STOPPED
};

struct StreamConfig {
    StreamId stream_id;
    std::string name;
    uint16_t width = 0, height = 0, fps = 0;
    uint32_t min_bitrate_bps = 0;
    uint32_t target_bitrate_bps = 0;
    uint32_t max_bitrate_bps = 0;
    CodecType codec = CodecType::H264;
    StreamPriority priority = StreamPriority::P3;
    uint32_t max_transport_latency_ms = 100;
    uint16_t gop_ms = 1000;
    bool closed_gop = true;
    bool allow_b_frames = false;
    bool enabled = true;
};

struct StreamRuntime {
    StreamRuntimeState state = StreamRuntimeState::STOPPED;
    uint32_t allocated_wire_bps = 0;
    uint32_t allocated_media_bps = 0;
    uint32_t measured_bitrate_bps = 0;
    uint32_t encoded_fps = 0;
    uint64_t dropped_frames = 0;
};
```

V1 约束：关闭 B 帧、闭 GOP；运行期支持流增删改/暂停/恢复；编码器资源不足必须返回明确错误；不得假设流数量固定。

### 5.3 连接与路径

```cpp
enum class ConnectionState : uint8_t {
    INITIALIZING, CONNECTING, AVAILABLE, DEGRADED, UNAVAILABLE, RECONNECTING, CLOSED, FAILED
};

enum class BondingMode : uint8_t {
    NONE, BACKUP, BROADCAST   // 以锁定 libsrt 版本实际支持为准
};

struct ConnectionConfig {
    ConnectionId connection_id;
    GroupId group_id{};                 // 0 = 单连接
    StreamId stream_id;
    std::string interface_name, local_ip, remote_ip;
    uint16_t local_port = 0, remote_port = 0;
    std::string streamid;               // 绑定 SessionId/StreamId/角色，禁止包含密钥
    uint16_t mtu = 1200;
    uint16_t payload_size = 1316;       // 以 ADR-0013 核实后的 SRT 消息负载上限为准
    uint32_t latency_ms = 0;            // 连接建立时选定；修改需重连
    uint32_t maxbw_bps = 0;
    uint32_t send_buffer_bytes = 0;
    uint32_t recv_buffer_bytes = 0;
    uint32_t initial_capacity_bps = 0;
    uint16_t shared_group_id = 0;       // 共享瓶颈组；0 = 独立
    BondingMode bonding_mode = BondingMode::NONE;
    bool is_preferred = false;
    bool enabled = true;
};

struct SrtStatsSnapshot {
    TimestampNs sampled_ns = 0;
    Metric<double> rtt_ms, loss_rate, retrans_rate, delivery_rate_bps, bandwidth_estimate_bps;
    Metric<double> send_buffer_bytes, recv_buffer_bytes, delivery_delay_ms;
    Metric<uint64_t> packets_sent, packets_received, packets_lost, packets_retransmitted;
    Metric<uint64_t> packets_dropped_too_late;
};
```

- `ConnectionState` 由 TransportIo 独占写入，其他模块只读不可变快照。
- `SrtStatsSnapshot` 的具体字段以锁定 `srt.h`/统计结构为准，`ADR-0013` 记录精确字段与换算；缺失字段标 `valid=false`，不得臆测。
- `is_preferred` 只是连接偏好，不引入独立六态主备 FSM。

### 5.4 Frame / Fragment

```cpp
enum class FrameType : uint8_t { UNKNOWN = 0, IDR = 1, I = 2, P = 3, B = 4 };

struct EncodedFrame {
    StreamId stream_id;
    FrameId frame_id;
    TimestampNs capture_ns = 0;       // 发送端单调时钟
    TimestampNs encode_done_ns = 0;
    TimestampNs frame_deadline_ns = 0;
    TimestampNs send_by_ns = 0;
    FrameType type = FrameType::UNKNOWN;
    bool is_reference = true;
    bool disposable = false;
    uint32_t size_bytes = 0;
    uint16_t fragment_count = 0;
    BufferRef payload;
};

struct WireFragment {
    FrameId frame_id;
    StreamId stream_id;
    uint16_t fragment_index = 0, fragment_count = 0;
    FrameType type = FrameType::UNKNOWN;
    bool keyframe = false;
    bool disposable = false;
    BufferRef frame_buffer;
    uint32_t payload_offset = 0, payload_length = 0;
    TimestampNs send_by_ns = 0;       // 仅发送端使用，不写入线格式
};
```

- `WireFragment` 不包含 RTP 序号、SSRC、时间戳；这些属于 SRT 内部或完全不需要。
- SRT 重传/重排由 libsrt 负责；Controller 不为重传创建新子流或新加密动作。
- 同一帧的 `frame_id/fragment_count/type` 一致；`fragment_index` 同帧连续。
- 多路径复制（若使用 broadcast 组）由 SRT 连接组语义处理；应用层不自行复制发送。

### 5.5 缓冲所有权

```cpp
class BufferRef;
class BufferPool {
public:
    Result<BufferRef> allocate(uint32_t size);
    void setLimitBytes(uint64_t limit);
    BufferPoolStats stats() const;
};
```

`BufferRef` 发布后只读；分片使用 `frame_buffer + offset/length` 视图；GStreamer 映射/拷贝边界按 ADR-0002；缓冲池上限包含帧、待发消息、重组缓冲与遥测缓冲。送入 libsrt 的消息由其内部拷贝/缓冲，Controller 侧不保留第二份无界副本。

### 5.6 帧依赖

V1 保守规则：

- 关闭 B 帧，使用闭 GOP。
- P 帧全部视为参考帧；丢失其任意必要分片时，该帧及后续直到下一个 IDR 的帧不可解码。
- 接收端只向解码器提交完整且依赖链完整的帧；不完整帧不送解码器。
- 依赖链中断后显示最后一个完整帧，限速请求 IDR。
- 发送端丢弃参考帧后进入 `dependency_broken` 状态：后续帧不得标记为可独立解码，直到新 IDR 生效；不得继续把已知不可解码的 P 帧当有效帧发出。是否继续发送由策略决定，但状态必须显式。
- 不解析完整参考帧列表；后续 `IDependencyAnalyzer` 作为可选增强，不得阻塞 V1。

### 5.7 配置与运行态

`*Config` 会话启动后不可变；`*Runtime` 由单一模块独占更新；控制面发布不可变快照；热路径不拷贝整个配置。

---

## 6. 媒体处理与 SRT 帧封装

### 6.1 GStreamer 与 NAL 规范

- GStreamer 只负责采集、编码、解码、显示；V1 LVP 主路径与线格式不使用 `rtph264pay/rtph265pay` 或 RTP 封装/解析。独立端 Ingress 适配器可借助 GStreamer RTP depayloader 接收外部 RTSP/RTP 源并转换为规范化访问单元，但不得把 RTP 带入 LVP 线格式或 SRT 主路径（ADR-0016）。
- 内部规范化访问单元为长度前缀的 NAL 列表；适配器在 GStreamer 输出/外部流解析结果与规范化形式之间转换。
- 编码输出保持 Annex-B 或长度前缀视图；边界以 ADR-0002 冻结。
- 默认不使用 STAP-A/AP 聚合；分片在应用层按 SRT 消息负载上限切分。
- `appsink/appsrc` 遵守 2.4 节 MediaAdapter 契约。

### 6.2 LVP 帧头（SRT 消息负载内部）

**一条 LVP 分片 = 一条 SRT 消息**（SRT message mode/消息边界保持语义，以 ADR-0013 核实的 `srt_sendmsg`/`SRT_MSGCTRL` 为准）。帧头位于 SRT 消息负载最前，随 SRT 传输加密一起受保护。

| 偏移 | 长度 | 字段 | 说明 |
|---|---|---|---|
| 0 | 1B | `version(4) + flags(4)` | `version=1`；flags：bit0 keyframe、bit1 disposable、bit2 reference；其余保留必须为 0 |
| 1 | 2B | `stream_id` | 大端 |
| 3 | 1B | `frame_type` | `FrameType` 稳定数值 |
| 4 | 2B | `fragment_index` | 从 0 开始 |
| 6 | 2B | `fragment_count` | 本帧分片总数 |
| 8 | 8B | `frame_id` | 大端 |
| 16 | 8B | `reserved` | 必须为 0；为后续扩展（如依赖标识）保留，不得用于承载发送端绝对时间 |

帧头共 24 字节；具体布局、保留位与 golden 测试向量由 ADR-0001 冻结。帧头**不携带**跨设备绝对时间、发送端 Deadline 或密钥信息。

**消息边界与顺序：** SRT 保证单连接内消息按序号有序交付（迟到消息按 TLPKTDROP 规则丢弃）。Controller 在接收端依据 `(frame_id, fragment_index, fragment_count)` 重建；任何缺失分片导致该帧不完整，必须被门控丢弃并触发 IDR 策略。Phase 0 必须核实：TLPKTDROP 丢包后接收端消息边界/序号缺口是否可见，以及“整条消息丢弃”与“消息内丢包”的表现。

### 6.3 分片与消息大小

1. SRT 消息负载上限 `payload_size` 以锁定版本与 `SRTO_PAYLOADSIZE`（或等价选项）为准，考虑 IP/UDP/SRT 自身开销，默认不超过 1316B；由 ADR-0013 记录并复核。
2. 分片按 `payload_size - sizeof(LvpFrameHeader)` 切分，保证不触发 IP 分片。
3. 合并链路 session payload 取所有启用连接的最小值；更小 MTU 的连接不得承载超限消息，应标记降级或不被该帧使用。
4. 禁止依赖 SRT 分片应用消息；一条 SRT 消息即一个完整 LVP 分片。

### 6.4 SRT FEC 与加密边界

- **加密：** SRT 负责传输负载加密；LVP 帧头位于加密负载内，因此帧元数据机密性随 SRT 加密生效；SRT 包头与端口等元数据可见。不得在 SRT 之外再叠一套自研包级 AEAD；如需额外保护，按 ADR-0004 选择 WireGuard 等成熟包装层。
- **FEC：** V1 默认只依赖 SRT ARQ；SRT FEC 包过滤器（若锁定版本支持且与加密/TLPKTDROP 兼容）作为 Phase 3 实验项，必须通过收益/开销/稳定性门槛。V1 不实现应用层块式 FEC；若 SRT FEC 不可用或收益不达门槛，记录结论并保持 ARQ + 关键帧/IDR 策略。
- **互操作边界：** LVP 帧封装为私有格式；标准 SRT 播放器/ffmpeg/srt-live-transmit 无法直接解码 LVP 消息，LVP 本身不承诺标准互操作。标准互操作必须由独立接收端 Egress/Sink 适配器完成：MPEG-TS 重封装（优先低 CPU）或显式转码后输出 SRT(MPEG-TS)/UDP/RTSP/RTMP/HTTP-FLV/HLS/WebRTC（见 §2.7、§10.8、ADR-0016）；不得把私有帧封装与标准 MPEG-TS over SRT 模式混用或冒充原生互操作。

---

## 7. 控制通道与会话管理

### 7.1 通道定位

SRT 只提供媒体连接与传输统计，不提供“接收端帧级交付/解码队列/IDR 请求/跨流协调”语义。因此 LVP 需要一个**独立的、最小的、有界的控制通道**（UDP），不承载包级 NACK，不替代 SRT 握手；即使 SRT 连接重建，控制通道也可用于会话存活与重连协调。

控制消息使用固定 48 字节控制头（大端，布局由 ADR-0010 冻结）：

| 字段 | 长度 | 说明 |
|---|---|---|
| magic | 2B | 控制帧魔数 |
| version | 1B | 协议版本 |
| type | 1B | 消息类型 |
| flags | 2B | 请求/响应/ACK/安全标志 |
| session_id | 16B | 会话标识 |
| message_id | 8B | 幂等/去重键 |
| key_epoch | 2B | 密钥 epoch（若启用控制加密） |
| tx_counter | 8B | 安全计数器（若启用控制加密） |
| payload_len | 4B | Protobuf 负载长度 |
| reserved | 4B | 对齐/扩展 |

规则：

- 控制消息负载后附 16B AEAD 标签（实验室 TestKey/生产按 ADR-0004）；AAD 覆盖完整 48B 头、域标签和长度；`payload_len` 与实际长度不符则拒绝。
- 控制最大长度小于保守 MTU；V1 不支持控制分片；超限返回明确错误。
- 控制消息逻辑上是会话级的，不绑定 SRT 连接；源地址仅作辅助校验，认证以消息密钥为准。
- 控制消息必须认证；未认证消息不得改变状态。

### 7.2 会话与 SRT 连接生命周期

```text
IDLE
  |  控制通道认证（或外层安全包装建立）
  v
AUTHENTICATING
  |  认证成功，派生控制密钥
  v
NEGOTIATING
  |  SESSION_CREATE/ACCEPT + SRT 连接握手（streamid 绑定 SessionId/StreamId）
  v
ACTIVE  <----> DEGRADED
  |                 |  SRT 连接断开/健康恶化
  |                 v
  |           RECONNECTING（Session 保留，重建 SRT 连接，新 ConnectionId）
  |                 |
  | SESSION_CLOSE   | 重连成功 → 强制 IDR → ACTIVE
  v
CLOSING → CLOSED
FAILED（仅允许重新认证/重新握手恢复）
```

- 认证前不得创建会话大对象；服务端使用源地址限速、随机 cookie（若控制握手需要）和状态上限防止洪泛。
- `SESSION_CREATE_REQ` 在控制认证完成后发送；SRT 连接握手必须绑定协商出的 Session/Stream 标识（写入 streamid）；两者都成功才进入 `ACTIVE`。
- `RECONNECTING` 不销毁 Session、不清空安全密钥材料；SRT 重连产生新连接层密钥/epoch，需按 ADR-0012 明确接收端重置与旧连接清理；新连接可用后强制 IDR 再恢复媒体。
- `FAILED` 只能通过重新认证/重新握手恢复，不得自动明文回退或复用旧密钥。
- `CLOSING` linger 时间有上限；超时强制释放 Socket、缓冲与密钥。

### 7.3 消息集与语义

| 消息 | 方向 | 语义 |
|---|---|---|
| `SESSION_CREATE_REQ/RSP` | 双向 | 认证后；可靠、幂等；协商版本、能力、初始 Stream 与连接配置 |
| `SESSION_UPDATE_REQ/RSP` | 双向 | 可靠、幂等；不得降低安全要求 |
| `SESSION_CLOSE` | 双向 | 可靠、幂等、有界 linger |
| `STREAM_ADD/UPDATE/REMOVE/PAUSE/RESUME` | 双向 | 可靠、幂等；参数在帧边界生效；错误码明确 |
| `CONNECTION_CONFIG` | 双向 | 协商/确认连接端点、latency 策略、maxbw 上限、bonding 组角色；变更需重连 |
| `KEYFRAME_REQUEST` | 接收 → 发送 | 事件、不可靠、限速、合并；用于依赖断裂/解码错误恢复 |
| `FRAME_REPORT` | 接收 → 发送 | 事件/周期；帧级交付与不完整统计（不承载包级 NACK） |
| `STREAM_REPORT` | 接收 → 发送 | 周期；交付完整帧率、解码输入队列、错误、接收端观测 |
| `SESSION_KEEPALIVE` | 双向 | 周期、不可靠；会话存活与 RTT 辅助 |
| `BITRATE_COMMAND` | 接收 → 发送 | 事件；按 lane 设置手动固定码率（mode 0）或恢复自适应（mode 1）；仅作用于该 lane 编码器，不改飞控/数传 |

不保留跨端 `ADAPTIVE_UPDATE` 强制指令；发送端预算由本地分配器决定，接收端只报告观测和请求。包级重传状态由 SRT 内部维护，不在此通道复制。

### 7.4 可靠控制规则

- 可靠消息按 `message_id` 去重；重传保留 `message_id`，使用新 `tx_counter` 重新加密；重复请求返回相同 ACK，不重复执行。
- 请求方必须设置超时、指数退避和最大重试次数；超时返回明确失败。
- 去重表有数量和时间上限；不得无限保存历史 `message_id`。
- 控制通道预留带宽上限；媒体流量不得饿死控制消息；控制队列满时优先保留会话关键消息与当前 IDR 请求。
- 控制消息不得成为第二套媒体调度或包级重传通道。

### 7.5 版本与兼容

- 固定头版本 + 会话协商；只增字段不改语义，删除字段保留编号；未知消息返回 `UNSUPPORTED` 或忽略并计数。
- 安全能力不可静默降级；生产配置拒绝明文模式。
- 帧头、控制头、状态机与连接映射变更必须先 ADR 并更新 golden tests。

---

## 8. 安全设计

### 8.1 威胁模型

防护：媒体窃听（SRT 加密）、控制通道窃听/篡改、传输包篡改/伪造/重放（SRT ARQ 与加密层按能力覆盖）、控制消息重放、伪造探测/重连、降级、握手/控制洪泛、畸形帧头/控制消息资源耗尽、密钥泄露到日志/指标/转储。

不在范围：物理层干扰、设备被攻破后的密钥提取、侧信道、供应链攻击。

### 8.2 SRT 加密与完整性边界

- 生产配置必须启用 SRT 加密；Phase 1–5 实验室允许固定测试口令/密钥（真实加密算法、显式测试配置），必须标记 `SECURITY=TEST_KEY`，不得把实验室结果当生产安全结论。
- Phase 0 必须核实锁定 libsrt 版本的加密模式能力：
  - 若支持 AES-GCM（AEAD/完整性）并可与所需 FEC/bonding 组合：优先采用；
  - 若只有 AES-CTR 且数据完整性不足：必须评估风险并通过外层包装（如 WireGuard/DTLS）或明确的产品风险接受记录（ADR-0004），不得默不作声；
  - 核实密钥刷新/轮换能力；若仅支持握手/重连轮换，则由 Controller 重连编排执行，并在会话状态机中显式处理。
- SRT 口令/密钥不得写入配置文件明文提交、日志、指标或崩溃转储；通过安全注入/权限受限文件提供。
- SRT `streamid` 仅包含 Session/Stream/角色等非机密标识；不得包含口令或密钥。

### 8.3 身份认证与前向保密

SRT 的口令派生于共享密钥，默认不等于 Noise XX 级“设备身份 + 双向认证 + 前向保密”。生产安全 ADR 必须在以下方案中明确选择并验证：

1. **外层 WireGuard（推荐评估）**：在两端建立 WireGuard 隧道，设备身份/公私钥认证与密钥轮换由成熟实现完成；SRT 在隧道内运行，控制器控制通道同样受隧道保护或叠加自身 AEAD。
2. **控制通道独立认证 + 媒体 SRT GCM**：控制通道使用设备身份认证与 AEAD（mTLS/Noise 类成熟实现）；媒体由 SRT GCM 保护；需核实缺少外层时媒体身份的威胁差异。
3. **仅 SRT 共享口令**：只允许在明确接受“共享口令、无逐设备身份、无前向保密”的场景作为降级配置，必须由产品安全评审确认，禁止默认。

无论选择哪种方案，都必须失败关闭、无明文回退、密钥可轮换、重放受控。

### 8.4 控制通道加密与重放

- 控制通道使用独立方向密钥域与计数器；Nonce 不得复用；密钥由握手/包装层/ADR-0004 定义的机制派生。
- 重放保护采用时间下界 + 已见 `message_id`/计数器集合，窗口有界；认证失败不得写入已见集合。
- 控制头与 Protobuf 必须做长度/字段校验与 fuzz；未知字段/消息安全忽略并计数。

### 8.5 安全处理顺序

发送：帧头封装 → 送入 SRT（SRT 负责传输层加密）→ 控制消息独立 AEAD 加密。  
接收固定顺序：SRT 层完整性/解密（由 libsrt 完成）→ 控制消息语法/认证/重放 → 帧头语法与一致性 → 去重/重组（SRT 已保证有序，主要处理不完整与迟到）。任何安全失败均失败关闭并计数，不得将明文或未认证数据送入解码器。

### 8.6 安全门禁

- Phase 1–5 允许 TestKey/测试口令，但必须显式标记并禁止外场/多机真实部署。
- Phase 6 完成 ADR-0004 选定的生产安全方案、身份与密钥管理、轮换、无明文回退验证后，才允许真实无线外场、对外演示与跨机多机联调。
- 测试报告必须写明安全模式、是否启用包装层、SRT 版本与加密模式；不得把实验室结果写成生产安全结论。

---

## 9. Deadline-aware 发送门控与接收门控

### 9.1 目标与不变量

目标：按 `send_by`、优先级、流预算和连接健康状态决定帧的准入、丢弃与送往哪条 SRT 连接；过期即丢，控制不饿死，SRT 内部不形成陈旧帧积压。

不变量：

- 所有队列有界；所有帧有 Deadline；送入 SRT 前超过 `send_by` 不再发送。
- 不经过独立异步大队列；封装后直接非阻塞送入 SRT 适配器。
- 控制消息严格优先且受独立上限约束。
- 没有单帧缺失阻塞新帧；没有慢连接导致全局 HOL（连接级隔离，SRT 每条连接独立）。
- 所有丢弃、重试、超时、重连都有计数。

### 9.2 准入与丢弃

```text
frame_deadline = capture + B
send_by = frame_deadline - srt_latency_ms - receiver_gate_reserve - safety
if now >= send_by - drop_guard: drop
```

- 过期或剩余时间不足以完成分片/拷贝/发送的帧不得进入 SRT。
- 发送端丢弃任何参考帧后进入依赖断裂状态：后续 P 帧不得被当作可解码有效帧继续无限发送；按策略丢弃或标记依赖断裂，并限速请求 IDR。
- IDR 优先保留；若必须丢弃，记录并请求新 IDR，但不得延长 Deadline 无限排队。
- 流/连接/全局预算不足时，按分配器结果暂停低优先级流；不得在发送前绕过分配器。
- SRT 发送缓冲配置为有界且足够小；若实测发送缓冲持续堆积或发送接口长期 EAGAIN，必须降低注入速率/丢弃过期帧并记录，不得让 SRT 缓冲越积越长。

### 9.3 发送调度算法

V1 简化实现，不引入 DRR/WFQ，不做包级路径选择：

1. **控制消息**严格优先，独立令牌桶限制最高速率。
2. **每 Stream 令牌桶**按全局分配器输出的 `allocated_wire_bps` 补充；无令牌的流不参与本轮。
3. **优先级类** P1–P4：高优先级类先获得机会；每类受自身令牌和最大上限约束。
4. **类内 EDF**：选 `send_by` 最早的帧；同 Deadline 按 `frame_id`，再按入队顺序。
5. **同优先级流间**：简单轮转（round-robin）；后续有多流证明不公平再加权重。
6. **连接约束**：每连接发送速率不超过分配上限与 `maxbw`；V1 一个 Stream 绑定一条活动连接（或同一 bonding 组）；连接组切换/主备由 SRT bonding 与 Controller 重连策略处理，不做逐包换连接。
7. **送入 SRT**：选中后封装帧头并调用 TransportAdapter 非阻塞发送；成功入队即视为交给 SRT；`EAGAIN`/错误进入有界重试环，超 `send_by` 丢弃并计数。
8. **预算协调**：发送速率必须与 `budget/allocator` 一致；SRT `maxbw` 是上限保护而非速率控制替代，码率控制由编码器执行器完成。

### 9.4 发送伪代码

```text
onFrameReady(frame):
    frame.frame_deadline = frame.capture + stream.budget
    frame.send_by = frame.frame_deadline
                    - conn.latency_ms
                    - receiver_gate_reserve
                    - safety
    if now >= frame.send_by - drop_guard:
        dropFrame(frame); markDependencyBrokenIfReference(frame); maybeRequestIdr(); return
    fragments = framing.split(frame, conn.payload_size)
    enqueue(fragments)

onTxWakeup(now):
    refillStreamTokens(allocator.snapshot())
    candidates = collectReady(now)
    for fragment in orderBy(priorityClass, send_by, frame_id, roundRobin):
        if now >= fragment.send_by: drop(fragment); count; continue
        if !streamHasToken(fragment.stream): continue
        if !connHasCapacity(fragment.conn, now): continue
        wire = encodeFrameHeader(fragment) + payload
        result = transport.sendMessageNonBlocking(conn, wire)
        if result == EAGAIN: retryRing.pushBounded(conn, wire) or drop
        consumeTokens(fragment)
```

### 9.5 接收门控与组装

- 接收端只在本地 `assembly_window_ms` 内等待缺失分片；窗口必须覆盖 SRT 在途重传/迟到交付上限且不超过 Stream 预算；具体默认值与 latency 策略一起由 ADR-0001/0005 校准。
- `RxAssemblyMap` 按 `frame_id` 组装，并发帧数/字节数有上限；超限淘汰最旧不完整帧。
- 收到新完整帧时立即淘汰旧的不完整帧，不等待固定帧间隔。
- 完整且依赖链完整的帧按顺序进入 `FrameQueue`；不完整帧不送解码器，计入 `receiver_incomplete_frames`。
- 依赖链中断后显示最后完整帧，清空/标记后续帧，限速请求 IDR；IDR 到达后重新开始。
- 解码器错误/积压按恢复策略清空 `FrameQueue`、请求 IDR，并记录事件。
- 不完整帧等待不得阻塞新帧；不得把旧帧拼接到新 IDR。

---

## 10. 连接/路径管理与容量估计

### 10.1 连接健康状态

```text
INITIALIZING → CONNECTING → AVAILABLE ⇄ DEGRADED
                  │             │          │
                  ▼             ▼          ▼
                FAILED     RECONNECTING ←─ UNAVAILABLE
                               │
                               ▼
                          AVAILABLE（新 ConnectionId）
```

- TransportIo 是连接状态唯一写者；其他模块只读不可变快照。
- `AVAILABLE` 需要 SRT 握手成功、streamid 校验通过、初始统计窗口可用。
- `DEGRADED` 由持续 RTT/丢包/重传率/发送缓冲等阈值触发，不由单次尖峰触发。
- `UNAVAILABLE` 由连接断开/错误/对端报告超时触发；`RECONNECTING` 由 Controller 按退避策略重建连接。
- 阈值、窗口、探测周期全部配置化；Phase 0 先确认 SRT 统计采样周期与可用字段，不得凭空设计字段。

### 10.2 统计与遥测输入

- **本端 SRT 统计**：RTT、丢包/重传、交付速率、带宽估计、发送/接收缓冲、TLPKTDROP、包量等（以 ADR-0013 核实字段为准）；由 TransportIo 周期采样发布。
- **对端帧级遥测**：`FRAME_REPORT`/`STREAM_REPORT` 提供完整帧交付率、接收端解码队列时延、IDR 请求、不完整帧数、接收端观测等；控制通道周期/事件上报。
- 不使用自研 `PATH_PROBE_REQ/RSP` 作为 V1 必需路径探测；若 SRT 统计不足以支撑链路画像，再以 ADR 引入最小认证探测，不得把探测消息与媒体包级调度耦合。
- 发送端与接收端指标不得混为同一时钟域；接收端报告携带本地观测区间，不携带未经同步的绝对时间。

### 10.3 容量估计

以**瓶颈组**为估计单位，组内只维护一个估计器：

- `ConnectionConfig.shared_group_id` 标记共享组；`0` 表示独立。同一组只汇总组总容量，不把各连接容量相加。
- 反馈按 Stream/Frame 级去重，不重复计费；SRT 重传流量计入发送开销与交付速率折算，具体口径在 ADR-0014 冻结。
- 估计器维护发送/接收字节窗口、交付速率、丢包、RTT 趋势、`confidence` 和 `valid_until`。
- 初始未收敛或样本不足：使用配置的 `initial_capacity_bps`，`valid=false/confidence=LOW`，不得按 0 或网卡标称速率处理。
- 控制规则：丢包/重传/发送缓冲持续恶化时乘性下调；稳定保持后才加性探测上升；单次成功不暴涨。
- `available_bps = min(capacity_estimate, configured_max, current_cap) - safety_margin`；估计误差/收敛时间进入报告。

### 10.4 偏好、主备与重连

- 不引入独立六态主备 FSM；`is_preferred` 为偏好。
- **单连接模式：** 健康可用时持续使用；不可用时进入 `RECONNECTING`，按退避重建；Session 保持；重连成功强制 IDR。
- **SRT Bonding backup（若锁定版本支持并验证可用）：** 由 libsrt 连接组执行成员故障切换；Controller 观测组统计与成员健康，负责会话存活、重连与回切策略；不得同时再用第二套选路控制器直接改媒体路径，避免两个决策者。
- **SRT Bonding broadcast（若支持并验证）：** 双发冗余，用于验证关键流/关键帧冗余容量代价；是否用于生产由 ADR-0005 决策。
- **V1 明确不支持：** 加权多路径聚合与逐包分摊；如果 Phase 4 发现产品硬需求，单独立项（Phase 7）评估，而不是默认纳入。
- 记录 `t0`（断链注入/首次连续失败）、`t_detect`、`t_reconnect_start`、`t_connected`、`t_first_complete_frame`、`t_first_display` 和可见中断；切回/回切需粘性与健康窗口，防止抖动。
- 无健康连接时会话进入 `DEGRADED`，继续重连；不销毁会话，不重置安全材料（除非安全 ADR 要求）。

### 10.5 延迟策略

- `latency_ms` 选择输入：Stream 预算、RTT 分位、丢包/突发画像、目标恢复窗口、SRT ARQ 行为实测。
- 策略约束：`latency_ms` 必须 ≤ `B - receiver_gate_reserve - safety` 倒推上限；不得为了追求恢复率把延迟堆到超出运输段目标。
- latency 选择发生在连接建立/重连；变更通过控制通道协商/确认后重建连接，记录原因与新值。
- 必须报告“配置 latency vs 实测运输段 P50/P95/P99 vs 完整帧交付率/丢帧”的联合曲线，作为 ADR-0005 与性能目标校准依据。

### 10.6 统计

每连接独立统计发送/接收字节包、SRT RTT/抖动/丢包/重传/交付速率、发送缓冲水位、TLPKTDROP、重连次数、状态持续时间；不得跨连接合并后再判断单连接健康。组级统计单独汇总。

### 10.7 一对多分发：方案 A（发送端多目的地）与方案 B（Relay 扇出）

一机多接收端存在两种不可混用的部署形态，选型规则如下：

| 条件 | 方案 | 说明 |
|---|---|---|
| 接收站**异址**、各自有**独立无线链路/射频**、多站**同时操控**（如异址双控） | **方案 A：发送端多目的地扇出** | 每站独立 SRT 连接走各自无线链路；不经过对方站 Relay，单站/单链路故障不影响其他站 |
| 接收站同址/局域网、共用一条机地无线链路，或集中式边缘分发 | **方案 B：Relay 扇出** | 上行只一份，地面 Relay 重组后扇出 N 路，避免同一空口重复占用 |

**方案 A 拓扑：**

```text
Sender (双路/多路独立编码 lane)
 ├─ Lane A：编码器 A → SRT 连接 A（射频/网卡 A）→ Receiver A（独立 latency/ARQ/TSBPD/控制会话）
 └─ Lane B：编码器 B → SRT 连接 B（射频/网卡 B）→ Receiver B（独立 latency/ARQ/TSBPD/控制会话）
```

- **每目的地独立编码 lane（双路编码）：** 每个目的地拥有独立编码器/lane、独立 `target/min/max` 码率、`fps`、`gop_frames`、`stream_id/frame_id`、`StreamSender`、SRT 连接与视频控制会话；各路码流内容和码率可完全不同，慢/断链路只影响自身 lane，不阻塞其他 lane。Synthetic 模式每 lane 独立按目标码率生成载荷；GStreamer 模式每 lane 独立编码管线（`gst_pipeline_file` 或单目的地时 `--gst-pipeline`），共享同一采集源的硬件双编/tee 多输出适配留作 MediaAdapter 后续扩展。
- **每 lane 自适应或手动调整：** 每个 lane 独立 `BudgetController`，只依据该 lane 自己的 SRT 统计（RTT/丢包/重传/发送缓冲）调整自身码率；可通过 `adaptive=0, bitrate_bps=<固定值>` 手动固定，也可在运行期通过接收端控制消息 `BITRATE_COMMAND`（mode 0 手动切到指定码率并关闭自适应；mode 1 恢复自适应）动态切换某一路而另一路不受影响。lane 级 `min/max` 作为自适应与手动命令的边界。
- **接口绑定（强制）：** 每个 lane 的媒体 SRT socket 与视频控制 UDP socket 必须通过 `SRTO_BINDTODEVICE`/`SO_BINDTODEVICE` 绑定到对应射频网卡/接口；不得依赖默认路由。绑定失败必须显式报错，不能静默回落到单网卡。部署需要相应网络权限（ROOT/CAP_NET_RAW 级别），现场与 Jetson 上验证。
- **每 lane 独立 IDR：** 某 lane 接收端的 `IdrRequest`、依赖断裂或重连只触发该 lane 编码器的关键帧请求（合成源 ≥200ms 限速；GStreamer 编码元素 force-key-unit/≥100ms），不影响其他 lane 的编码与关键帧节奏；不再存在共享 IDR 聚合。
- **控制通道隔离：** 每目的地独立控制会话（Side A）与接收端视频控制遥测（`FrameReport`/`IdrRequest`/`Keepalive`/`BitrateCommand`），按接口绑定。LVP 控制通道仅服务视频层闭环，**不承载飞控/数传指令，不做双控仲裁**；同时操控的权限与命令互锁由飞控/数传或独立控制面负责。
- **实现：** `lvp_sender` 重复 `--destination`（含 `bind_device`、`adaptive`、`bitrate_bps`、`min_bitrate_bps`、`max_bitrate_bps`、`fps`、`gop_frames`、`stream_id`、`gst_pipeline_file`、`latency_ms`、`maxbw_bps`、`payload_size`、`session`）；`lvp_receiver --stdin-control` 可发送 `bitrate <bps>` / `auto` 控制命令；端到端测试 `tests/plan_a_e2e.sh` 覆盖双路无损分发、B 路断连/重连隔离、双路手动不同码率、运行期单路切手动码率而另一路保持自适应。

**方案 B（Relay）保留规则：**

- 上游单 SRT 会话到 Relay，Relay 按上游 `FrameAssembler` 重组后向 N 路下游独立 `StreamSender` 扇出；每路独立 `latency`/ARQ/TSBPD/有界队列；聚合下游 IDR 限速转上游。
- Relay 为同码率转发（单次编码），不做转码或每接收端独立码率；下游接收端需在 Relay 可达 UDP 网络监听；Relay 作为 SRT caller 主动连接各 receiver listener。
- Relay 增加一跳延迟（上游预算 + 下游 latency），应部署在地面边缘或同址侧，不用于异址独立链路的双控场景。
- 实现：`lvp_relay` + `lvp_sender` 单目的地兼容路径；测试 `tests/plan_b_e2e.sh`。

### 10.8 媒体接入/输出部署形态与对外拉流网关（ADR-0016）

本节定义视频流如何进入发送端与接收端如何对外提供拉流服务，核心原则：**LVP Core 媒体无关；媒体协议/转码/流媒体服务全部落在可插拔 Source/Sink 适配器**。

**两种落地形态（共用 LVP Core）：**

1. **Embedded SDK 形态：** 流媒体程序直接链接 SDK；应用自有的编码器通过 `pushEncodedFrame` 送入 LVP；接收端通过 `onCompleteFrame` 回调完整帧，自行解码/显示/录像/送 AI 或 ROS。没有额外网关跳数，总时延最低。
2. **Standalone Gateway 形态：**
   - `lvp_sender` 独立启动，Source Adapter 接收外部流/相机：RTSP、RTMP、RTP、UDP、MPEG-TS、SRT（外来）、文件、本地采集；经解复用/解析为访问单元，按需解码+每 lane 重编码后，用 SRT 发送 LVP 码流；
   - `lvp_receiver` 独立启动，Sink/Egress Adapter 完成解码显示/录像，或把完整帧重封装（MPEG-TS 优先）/必要时转码后，通过成熟组件对外提供可拉流服务：SRT(MPEG-TS)、UDP 组播、HTTP-TS、RTSP、RTMP、HTTP-FLV、HLS、WebRTC；常用承载为 GStreamer RTSP Server、MediaMTX、SRS 等，**不自行开发媒体服务器**。

**发送端接入模式（显式配置、指标标记、禁止静默切换）：**

| 模式 | 说明 | 能力边界 |
|---|---|---|
| `passthrough` | 已压缩 H.264/H.265 外部流解析访问单元后直接送 LVP lane，不解码不转码 | 时延最低；码率由源固定，不能按链路自适应/手动改码率；双路不同码率不适用（需 `decode-encode`） |
| `decode-encode` | 外部流解码一次 → 每 lane 独立编码器（码率/GOP/分辨率独立）→ 双路 LVP lane | 支持双路自适应/手动（§10.7）；依赖 GPU/NVENC 能力并实测资源与延迟 |
| `capture` | 本地相机/采集卡/文件直接每 lane 编码 | 机载直接采集路径；等同现有 `--source gst` 扩展 |

- 外部流必须正确处理访问单元边界、SPS/PPS/IDR、源 PTS/DTS 映射到本端单调时钟；不得依赖跨设备绝对时间。
- 音频不属 V1：外部流含音频时显式丢弃并记录/标注不支持，不声称 A/V 同步。

**接收端 Egress/拉流服务：**

- LVP 私有封装不能被标准客户端直解，Egress 是协议网关：优先 `mpegtsmux` 重封装 H.264/H.265 输出 SRT(MPEG-TS)/UDP/HTTP-TS/RTSP；RTMP/HTTP-FLV/HLS/WebRTC 由 GStreamer/MediaMTX/SRS 等成熟组件承接；
- 默认仅重封装、不转码；目标协议/浏览器兼容性（如 H.265）确实需要时才显式开启转码，并记录 `transcode_active` 及资源/延迟；
- 多客户端拉流在 Egress/sink 层扇出，按 sink 独立有界队列与丢弃策略，慢客户端不得反压 LVP 接收与其它 sink；对外服务必须认证/TLS/访问控制，禁止作为开放中继；
- 适配器失败显式报错，禁止 passthrough 与 decode-encode、重封装与转码之间静默切换。

**时延与测试：** 指标拆分 `ingress_latency_ms`、`transport_latency`、`egress_latency_ms`，总预算在网关模式下显式加入 ingress/egress 项（§4.2、§2.7）；测试矩阵新增 T24–T27 覆盖外部流 passthrough、双路 decode-encode、Egress 拉流与失败边界。

---

## 11. 编码器控制与单一预算控制器

### 11.1 单一预算原则

- **Global Bandwidth Allocator** 是唯一预算裁决者：输入连接/组容量、控制预留、安全余量、流 min/target/max、优先级和开销，输出每 Stream 的 `wire_budget_bps`。
- **Adaptive Controller** 不再独立决定总上限；它只把 `wire_budget_bps` 映射为编码器 `media_bitrate`，执行变化率/滞回/最小间隔，并回报实际生效值。
- V1 自动控制只改码率。帧率、分辨率、GOP 变更仅通过 `STREAM_UPDATE` 手动/控制面执行，且在帧边界/管线安全点重生效；不得自动触发编码器重启风暴。
- 只有分配器按网络和全局竞争调整预算；编码器控制不得绕过分配器直接提升码率。
- **方案 A 多编码 lane 例外：** 每个目的地 lane 是独立编码器/独立预算，输入只取本 lane 的 SRT 统计与本 lane `min/max`；不存在跨 lane 共享码率或“取最小码率”约束；跨 lane 全局唯一裁决不再适用（各 lane 编码器独立）。
- 同时提供给分配器的入口还有 `maxbw` 上限与 latency 策略联动：预算不得让 `maxbw` 成为长期约束瓶颈，也不得让预算超出 `maxbw` 导致 SRT 缓冲堆积。

### 11.2 映射与稳定性

```text
media_bitrate = floor(wire_budget / (1 + measured_overhead_ratio))
```

- 开销包括 SRT 包头、UDP/IP、帧头、分片、重传开销与可能的 FEC/冗余开销；用运行期 EWMA 校正，初值配置化。
- 降码率单次最大 20%，升码率单次最大 10%；最小间隔 ≥500ms；滞回 5%；下降快于上升。
- 连续拥塞或低于下限时由分配器暂停最低优先级流；不自动改分辨率/帧率。
- 升码率前需稳定窗口（`stable_hold_ms`）；变化后观察窗口恶化则回退。
- 记录请求值、实际生效值、调整次数、超调、恢复时间和编码器错误。

### 11.3 编码器执行器

```cpp
class IEncoderController {
public:
    virtual ~IEncoderController() = default;
    virtual Result<EncoderCapabilities> capabilities() const = 0;
    virtual Result<void> setBitrate(uint32_t bps) = 0;
    virtual Result<void> setFrameRate(uint16_t fps) = 0;
    virtual Result<void> setResolution(uint16_t width, uint16_t height) = 0;
    virtual Result<void> setGop(uint16_t gop_ms) = 0;
    virtual Result<void> requestIdr() = 0;
};
```

实现通过串行命令队列提交到 GStreamer 所属上下文并返回生效回执；能力不支持时返回明确错误，不得假装成功。V1 自动只调用 `setBitrate` 和 `requestIdr`。

### 11.4 与 SRT 的连接参数联动

- Controller 为每连接提供 `maxbw_bps` 与发送缓冲上限；分配器输出变化时同步更新连接上限（不得将 `maxbw` 设得低于目标码率与重传余量，除非明确选择主动丢弃）。
- SRT 无自动拥塞回退，Controller 必须在编码器侧执行码率控制；不得把 SRT 当作自动速率控制源。
- 连接争用/共享瓶颈的容量裁决只在分配器进行；每连接 `maxbw` 与每流编码码率必须来自同一份分配快照。

---

## 12. Reliability 策略边界

### 12.1 分工声明

- **包级重传/恢复：** 由 SRT ARQ（接收端内部生成 NAK/ACK，发送端内部重传）完成；LVP 不发送 `PACKET_NACK`、不维护 RTX 缓存、不创建 RTX 子流、不逐包加密重传。
- **迟到处理：** SRT TLPKTDROP 丢弃超过 latency 窗口的包/消息；接收端按不完整帧门控丢弃整个帧并请求 IDR；Controller 统计并报告。
- **帧级恢复：** Controller 负责完整帧判定、依赖链门控、IDR 请求限速、发送端依赖断裂标记与恢复。
- **FEC：** V1 只评估 SRT 自带 FEC 能力（若可用）；不实现应用层块式 FEC。

### 12.2 SRT ARQ 与 TLPKTDROP 口径

- 丢失源包恢复率以 SRT 统计（重传成功/丢失）与帧级观测联合报告；必须区分“ARQ 恢复成功”“在 latency 窗口内到达”“TLPKTDROP 迟到丢弃”“未恢复导致帧不完整”。
- `latency_ms` 决定可用的 ARQ 恢复窗口；当 RTT 接近/超过 latency 时，重传无法在窗口内完成，会转为丢帧。该行为必须通过 T6/T13 测量并在 latency 策略中体现，不得承诺“显著超过 latency 仍能恢复”。
- 关键帧/依赖层丢失导致不完整时，控制器优先 `KEYFRAME_REQUEST` 或标记依赖断裂；IDR 请求合并、限速、限次数，同一 Stream 同时最多一个未完成请求。
- 不得配置 SRT 选项绕过 TLPKTDROP 造成无限等待旧包；不得关闭安全失败关闭逻辑。

### 12.3 SRT FEC Go/No-Go（Phase 3）

必须验证并记录：

1. 锁定 libsrt 版本中 FEC 包过滤器的可用性、配置方式、与加密/ bondings/TLPKTDROP 的组合行为、Jetson/x86 上的支持。
2. 在 T5（10% 突发丢包）及目标 latency/RTT 条件下，开启 FEC 对完整帧交付率、恢复时延、开销（带宽/CPU）的净收益。
3. 若净收益不达门槛或稳定性/组合约束不可接受：明确 No-Go，V1 依赖 ARQ + IDR 策略，不引入自研 FEC 替代；若 Go：由 ADR-0006 冻结配置范围与开销核算。

### 12.4 IDR 与依赖

- 发送端和接收端都可触发 IDR，但合并、限速；默认最小间隔 200ms 级别，具体配置化。
- 收到 IDR 清空旧依赖状态；旧帧在途数据不得拼接到新 IDR。
- 不完整帧不送解码器；依赖链中断显示最后完整帧并等 IDR；默认不做复杂解码器错误隐藏。
- 编码器不支持动态 IDR 时返回明确能力错误。

### 12.5 统计

统计：SRT 重传/丢失/TLPKTDROP、帧级不完整率、完整帧交付率、IDR 请求/实际触发/拒绝、依赖断裂次数、恢复时延 P50/P95/P99、恢复流量/源字节比（重传+FEC+冗余）、FEC 开关对比结果（若启用）。

---

## 13. 全局带宽分配器

### 13.1 输入输出

输入：连接/瓶颈组容量与置信度、控制预留/安全余量、Stream 优先级与 min/target/max、开销估计、编码器能力、当前实际吞吐、SRT 统计与接收端遥测。

输出：

```cpp
struct StreamAllocation {
    StreamId stream_id;
    uint32_t wire_budget_bps = 0;
    uint32_t media_bitrate_bps = 0;
    StreamRuntimeState state = StreamRuntimeState::STOPPED;
    bool allocation_limited = false;
};
```

### 13.2 预算

```text
B_control_reserved = min(configured_control_reserve_bps, control_max_bps)
B_media = max(0, capacity_estimate - B_control_reserved - safety_margin)
```

- 单连接使用连接/共享组容量；共享组只计一次；未收敛/低置信度用保守下界；估计不可用不无节制发送。
- 开销折算使用 `(1 + overhead_ratio)`；不得只按裸视频码率分配。
- 控制消息预留有上限也是保护区；超限时关键会话消息与当前 IDR 请求优先于探测/周期报告。

### 13.3 分配规则

1. 控制预留优先。
2. 按优先级从高到低分配最小码率；总最小需求超预算时，从最低优先级开始暂停 Stream，直到可满足。
3. P1 主视频最小需求无法满足时报告 `INSUFFICIENT_SERVICE`，不得静默超卖。
4. 剩余按目标码率和优先级分配，超过 max 截断，再分配给可增长的高优先级流；同优先级用简单轮转/权重，不按流数量平均。
5. 定期更新，带最小间隔、幅度上限和滞回；分配结果驱动流令牌桶、编码器码率映射与连接 `maxbw` 预算。
6. 被暂停流输出 `PAUSED_BY_BANDWIDTH`；恢复前等待稳定窗口并请求 IDR。

### 13.4 动态流

- `STREAM_ADD` 检查编码器资源、最小带宽和优先级；P1/P2 无法满足最小需求则拒绝；低优先级可按策略暂停加入。
- `STREAM_REMOVE` 释放编码器、队列、缓冲、SRT 连接与接收端状态。
- 流参数变更在帧边界/管线安全点生效；任何流不得绕过分配器争抢带宽。
- V1 每条 Stream 绑定至少一条 SRT 连接/组；连接增删与流调度解耦，连接重建不导致 Stream 配置丢失。

---

## 14. 可观测性与指标

### 14.1 指标分层

Session（状态、版本、epoch、重连）、Stream（采集/编码/发送/接收/解码帧率、码率、完整性、暂停）、Connection/Path（SRT 统计、状态、重连、组角色、容量/置信度）、Controller（准入丢弃、依赖断裂、IDR、预算稳定度、编码器回执、发送重试）、Recovery（SRT 重传/TLPKTDROP/不完整帧/恢复时延）、Adapter（ingest_mode、transcode_active、ingress/egress 延迟、适配器队列丢弃、Egress 拉流客户端与认证状态）、System（CPU/GPU/内存/池/队列/线程/FD）。

### 14.2 指标口径

| 指标 | 固定口径 |
|---|---|
| `sender_sojourn` | capture → encode_done → 送入 SRT 成功，发送端本端时钟 |
| `ingress_latency_ms` | 外部流源到达/源 PTS → 规范化 EncodedFrame 就绪（Ingress Adapter 完成解复用/解析或解码/重编码）；嵌入式模式记录 capture → encode_done；按 lane/输入源分列 |
| `egress_latency_ms` | CompleteFrame 就绪 → Sink/Egress 输出（解码显示或重封装/转码/对外协议栈输出）；按 sink 分列 |
| `adapter_mode` / `transcode_active` | `passthrough` / `decode-encode` / `capture`；是否发生重编码/转码（true/false），按 lane/sink 记录；禁止静默切换 |
| `adapter_drops` / `egress_clients` | 适配器有界队列丢弃计数；当前 Egress 拉流客户端数（以承载媒体组件能提供为准，不可得标 invalid） |
| `receiver_sojourn` | SRT 首分片到达 → decode_input_ready，接收端本端时钟 |
| `transport_latency` | encode_done → decode_input_ready，包含 SRT 配置 latency 与接收门控；仅同步时计算；未送达帧单列 timeout/loss，不进入 P95 分母，同时报告交付率 |
| `srt_configured_latency_ms` | 连接建立时选定的 SRT latency；随连接/重连配置记录 |
| `srt_rtt_ms` / `srt_loss_rate` / `srt_retrans_rate` / `srt_delivery_rate_bps` | 来自锁定的 SRT 统计字段及采样周期；记录 libsrt 版本与字段换算 |
| `srt_tlpktdrop_count` / `srt_send_buffer_bytes` | 迟到丢弃计数与发送缓冲水位（以版本支持为准；不可得标 invalid） |
| `glass_to_glass_latency` | LED/高速摄像机测量，显示刷新与 LED 同框；报告样本数、相机 fps、曝光/刷新不确定度；软件时间戳辅助；独立网关模式下包含 ingress/egress 适配器时延，报告必须注明部署形态与是否转码 |
| `aoi_ms` | 显示刷新时刻 `t_display` 减去该显示帧 `capture_ts`；无新帧时 AoI 继续增长并计入冻结；报 P50/P95/P99/max、超预算比例、最长冻结 |
| `sender_deadline_drop` | 发送前因剩余时间不足丢弃帧数 ÷ 编码帧数 |
| `receiver_incomplete_frames` | 本地 `assembly_window` 内未完整送达帧数 ÷ 期望帧数（按 frame_id 区间核对） |
| `frame_delivery_rate` | 完整且依赖链完整交付到解码输入的帧数 ÷ 采集帧数 |
| `e2e_deadline_miss` | 仅同步测量模式定义；未同步不输出 |
| `idr_recovery_time` | 依赖断裂/请求时刻 → 下一完整 IDR 送入解码输入时刻 |
| `path_failover_time` | 分别记录 t0、t_detect、t_reconnect_start、t_connected、t_first_complete_frame、t_first_display 与可见中断 |
| `path_estimation_error` | 估计容量与测试配置/实际交付的偏差，按窗口统计 |
| `budget_stability` | 请求/生效码率变化次数、超调、方向反转、恢复时间 |

### 14.3 采集与导出

- 数据路径使用原子计数/直方图采样，不逐包格式化日志；周期性 JSONL/快照，Prometheus 导出可后置。
- 每帧 trace 包含 `run_id`、git SHA、配置哈希、SRT 版本与关键选项、ifindex、同步不确定度；pcap 与 trace 使用同一 `run_id`。
- 信号触发调试快照；日志/指标/转储不得含密钥、明文媒体或 SRT 口令。

---

## 15. 测试与验证

### 15.1 测试层次

单元（虚拟时钟、无真实网络依赖）、属性/边界（帧头回绕、分片边界、过期、极端水位）、模糊（LVP 帧头、控制头/Protobuf、配置解析、分片长度恶意值）、集成（loopback/veth + 真实 libsrt）、网络仿真、性能/soak、安全、真实硬件、适配器契约（Source/Sink 接口、外部流访问单元解析、passthrough/decode-encode 显式模式、Egress 重封装与对外拉流）。SRT 内部协议行为通过真实 libsrt 对测，不在单元层伪造替代库行为。

### 15.2 网络仿真拓扑

```text
ns_sender -- veth_s0/s1 --(netem A/B)--> ns_router --(netem A/B)--> ns_receiver
```

- 三条 netns（sender/router/receiver）；每连接/路径两段 veth，**发送端和路由器两侧 egress 都配置 netem**，保证双向延迟/丢包。
- 共享瓶颈通过两条连接汇聚到同一个 router→receiver qdisc 模拟。
- 禁用 GSO/TSO/GRO，统一 MTU；用 `tc -s` 和 pcap 校验 qdisc 实际生效；记录拓扑、qdisc 参数、t0、SRT 选项。
- T13 使用上下行不对称参数；断链通过 `ip link`/100% 丢包注入，记录恢复时刻。
- 若运行环境权限不足以创建 netns，需显式配置专用 runner 能力；不得用 loopback 结果冒充弱网结论。

### 15.3 测试矩阵

| 场景 | 条件 | 主要验证 |
|---|---|---|
| T1 | 无丢包、低延迟；latency 策略扫 L | 基线、时延、吞吐、完整帧率、无资源增长 |
| T2 | 1% 随机丢包 | SRT ARQ 恢复、完整帧、过期丢弃 |
| T3 | 3% 随机丢包 | 预算稳定与恢复 |
| T4 | 5% 随机丢包 | 依赖链、重传开销、完整帧率 |
| T5 | 10% 突发丢包 | SRT ARQ/TLPKTDROP、FEC 实验、不阻塞新帧 |
| T6 | RTT 10–100ms 变化 | latency 策略、ARQ 窗口、重排、时钟域 |
| T7 | 20Mbps → 2Mbps | 预算控制、队列有界、收敛、发送缓冲不堆积 |
| T8 | 主链路突断 | 连接健康、重连/bonding backup、会话存活 |
| T9 | 主链路恢复 | 回切粘性、防抖、强制 IDR |
| T10 | 异构双链路 | bonding backup/broadcast 行为、延迟差、冗余代价；明确不验证聚合 |
| T11 | 双连接共享瓶颈 | 共享组不重复计算容量 |
| T12 | 接收端重排/乱序/迟到 | SRT 有序交付、组装窗口、无 HOL、不完整帧门控 |
| T13 | 上下行不对称 | 反馈方向、估计口径、latency 选择 |
| T14 | 链路反复抖动 | 重连/回切频率、退避、无风暴 |
| T15 | 关键帧丢失/损坏 | IDR 限速、依赖恢复、恢复时延 |
| T16 | 时钟未同步/偏移 | 禁止伪精确 E2E/AoI |
| T17 | 帧头/控制字段逐字段篡改、截断 | SRT 加密完整性（若可用）、控制 AEAD、语法拒绝 |
| T18 | 重连/密钥刷新/epoch 切换 | 旧连接清理、安全失败关闭、无明文回退 |
| T19 | 控制洪泛、重放、streamid 碰撞、超大控制消息 | 认证、限速、去重、资源上限 |
| T20 | 标准 SRT 端点互操作边界 | 标准客户端无法按 LVP 帧封装解码；边界表述准确，不冒充互操作 |
| T21 | SRT 重传/FEC/TLPKTDROP 竞争（若启用 FEC） | 统一恢复口径、无重复/无绕过验证 |
| T22 | 认证前畸形控制包/超限资源 | 预认证零大对象、限流 |
| T23 | 帧号/连接重连/统计回绕与重置 | 标识连续、统计正确、会话不崩溃 |
| T24 | 外部 H.264/H.265 流（RTSP/RTMP/MPEG-TS/UDP/文件）`passthrough` 接入 | AU 边界、SPS/PPS/IDR、PTS/DTS 映射、无转码、ingress 时延可测、不静默进入重编码 |
| T25 | 外部流 `decode-encode` 双 lane 接入 | 解码一次 + 每 lane 独立编码、双路不同码率/自适应/手动、硬件编码资源与 p95/p99 时延、无静默降级 |
| T26 | Egress 对外拉流：MPEG-TS over SRT/UDP/HTTP-TS、RTSP（GStreamer RTSP/MediaMTX/SRS） | 标准播放器可拉流、完整帧/时延、多客户端扇出、慢客户端隔离、认证/TLS 有效、音频能力/同步边界声明准确 |
| T27 | 适配器失败与边界：源协议中断/错误码流/队列满/模式切换尝试/凭证与日志 | 显式错误、队列有界、不静默切换 passthrough↔decode-encode 或重封装↔转码、凭证不落日志、音频丢弃有记录 |

### 15.4 指标测量点

每帧记录：采集/源到达 PTS、`encode_done`、`send_by`、送入 SRT 成功、接收端首分片到达、完整帧组装完成、incomplete 丢弃、`appsrc/解码输入`、显示；独立网关模式额外记录源流进入适配器、AU 规范化完成、解码/转码完成、重封装/拉流输出等适配器边界时刻与 `ingress_latency_ms`/`egress_latency_ms`；SRT 统计按周期采样并关联连接/重连事件；跨机时间戳写入测量时基和不确定度；禁止把 Socket 收到时间当作完整视频时延。每项结果必须注明实测点、部署形态（Embedded/Standalone）、是否转码与是否同步。

### 15.5 性能目标

基线条件示例（报告必须逐项列出）：Ubuntu x86_64 或 Jetson 指定型号；NVIDIA 硬件编码器；1080p30，H.264 High，闭 GOP，无 B 帧，目标 4Mbps，GOP 1s；单连接 RTT 20ms、0% 丢包；本机显示；SRT 版本、latency、maxbw、payload_size 明确；测量点明确。

目标拆分：

| 指标 | 第一版目标 | 口径 |
|---|---|---|
| 1080p30 | 稳定传输 | 上述基线，连续运行 |
| 1080p60 | 优化报告，不作 V1 硬门槛 | 单独报告条件 |
| 运输段 P95 | ≤ 60ms 初始目标 | 编码完成 → 解码输入就绪；跨机同步 |
| 运输段 P99 | ≤ 100ms 初始目标 | 同上 |
| 玻璃到玻璃 P50 | ≤ 80ms 初始目标 | LED/高速摄像机 |
| 玻璃到玻璃 P95 | ≤ 120ms 初始目标 | 同上 |
| 24h soak | 通过 | Phase 6/周任务 |

**校准规则：** 运输段目标与 SRT `latency_ms` 直接耦合。Phase 0 必须给出 latency 扫参与 RTT/丢包矩阵的实测曲线；若初始目标在基线硬件/链路上不可达，必须以实测数据和明确权衡报告重新校准，不得静默放宽或只报均值。禁止：不同条件直接比较 P95；用均值替代分位；未同步声称精确 E2E/AoI；没有基线声称优于 SRT。独立网关模式报告必须额外列出 ingress/egress 适配器延迟、是否转码及编码器资源占用，不得将其隐藏进“运输段”或以嵌入式模式结果替代。

### 15.6 对照基线

- **强制基线：** 同硬件、同编码器、同视频参数、同网络、同 latency/maxbw/payload_size、同测量脚本的 **vanilla SRT（libsrt 默认集成，无 LVP Controller 帧门控/预算/多流）**，用于量化 LVP Controller 的增益与代价。
- 原始 RTP/UDP 或 GStreamer srt 元素可作为补充对照；不要求 V1 实现自研 RTP 栈。
- 每场景预热 30s、有效至少 5min、至少 3 次运行取中位数；报告 P50/P95/P99、丢帧、样本数、基线差值和配置；未做对照必须明说。

### 15.7 CI、夜间与 soak

- **PR CI（≤15min）：** GCC/Clang（按环境可用性）；单测；帧头/控制头 golden；队列/状态机；每个解析器 fuzz smoke 30–60s；ASan/UBSan；TSan 并发子集；本地 libsrt loopback 冒烟（不要求 CAP_NET_ADMIN）。
- **夜间：** 专用性能机，固定频率、无并发负载；T1/T2/T5/T6/T7/T8/T10/T12 各 3–5min ×3；指标 JSON 与基线回归（P95 恶化 >10% 或 >5ms 报警）；2h soak（T1，周期注入 T2/T8/T9）；长 fuzz 1h；Jetson 自托管 runner 可选。
- **24h soak（Phase 6/周任务）：** 完整链路，30min 预热后每 10s 采样 RSS/FD/线程/池/队列高水位/SRT 缓冲；RSS 斜率 <2MB/h 且 FD/线程无单调增长；记录 `run_id`、配置、tc 统计、SRT 统计曲线。
- 真实硬件：Phase 0/1/5/6 在 x86/Jetson 台架做 bring-up、G2G 和无线断链切换；跨机记录同步不确定度。

---

## 16. 分阶段研发计划

### 16.1 阶段原则

- Agent 按阶段执行，不跳过验收；每阶段只实现声明的最小闭环。
- Phase 0 先完成 SRT 能力实测与 API 核实，未核实的选项/字段/行为不得写入后续 ADR 或代码假设。
- Phase 1–5 允许 TestKey/测试口令，但必须显式标记；Phase 6 完成生产安全与包装层后，才允许外场和真实多机测试。
- 所有阶段必须编译、单测、必要的集成/内存/并发检查和指标输出。
- Go/No-Go 触发项（FEC、bonding、加权多路径）必须有书面结论，不得无限期悬而未决。

### 16.2 阶段总览

| 阶段 | 目标 | 核心任务 | 退出条件 |
|---|---|---|---|
| Phase 0 | SRT 能力验证与工程基础 | 锁定 libsrt 版本/构建；ADR-0001/0002/0003/0004 草案/0005 草案/0006 草案/0010/0012/0013；CMake/C++20；强类型、缓冲池、虚拟时钟、有界队列；LVP 帧头 golden；最小控制头；SRT TransportAdapter 冒烟（非阻塞发送、统计采样、epoll/回调）；能力矩阵实验（latency 扫参、ARQ/TLPKTDROP、FEC、GCM/CTR、bonding、统计字段、消息 TTL、运行时配置、许可证） | 能力矩阵报告含版本/字段/API 签名；latency 与目标初判；Go/No-Go 记录；编译/单测/ASan/UBSan/fuzz smoke 通过；无未决 ADR 阻塞 Phase 1 |
| Phase 1 | 单连接控制器垂直闭环 | GStreamer MediaAdapter（或先虚拟源）；NAL 规范化；帧头 v1；TxController 帧门控；RxAssembler 完整帧门控；最小控制通道与遥测；单连接重连；指标 | 1080p30 H.264/H.265 连续 30min；不完整帧进解码=0；丢帧 <0.1%；无持续 RSS 增长；时延/吞吐/丢包可输出 |
| Phase 1b（按需后置） | 媒体接入/输出适配器与对外拉流（ADR-0016） | 冻结并落地 `IFrameSource/IFrameSink/IEncoderControl`；独立端外部流接入 `passthrough` 与 `decode-encode`；Egress MPEG-TS over SRT/UDP/HTTP-TS 与 RTSP（承载于 GStreamer RTSP Server/MediaMTX/SRS 等）；适配器时延/资源/指标与显式模式标记；T24–T27 | 标准播放器可拉流；passthrough 确认无转码；双 lane 重编码可独立自适应/手动且硬件资源实测；适配器时延/吞吐/丢弃可测；无静默切换；音频能力与同步边界声明明确（已支持 AAC/Opus 访问单元与 MPEG-TS 音频轨） |
| Phase 2 | Deadline、latency 策略与预算控制 | `send_by` 计算与强制预丢弃；latency 策略与连接配置；SRT 统计→容量→单一预算→编码器码率；变化率/滞回/最小间隔/生效回执；发送缓冲与 `maxbw` 约束；T7/T12 | T7：2s 内降码率、10s 内稳定；稳态 60s 变化 ≤6 次/min、2s 反转 ≤2；无编码器重启风暴；SRT 发送缓冲不持续堆积；不完整帧进解码=0 |
| Phase 3 | 可靠性验证与 FEC Go/No-Go | ARQ/TLPKTDROP 口径与统计；IDR 限速/依赖断裂恢复；SRT FEC 实验（若可用）与收益/开销评估；T2/T5/T13/T15 | 过期数据不被应用层重发；恢复率/恢复时延/丢帧可统计；FEC Go/No-Go 书面结论；无内存/FD 泄漏 |
| Phase 4 | 主备/连接组能力验证 | 多连接/共享瓶颈；SRT bonding backup/broadcast（以版本能力为准）；重连/回切/退避；延迟策略矩阵；T8/T9/T10/T14 | 检测/切换/回切可测；无抖振风暴；会话存活；明确 V1 主备/冗余交付边界与加权多路径结论 |
| Phase 5 | 多流全局调度 | Stream Registry；动态增删；全局分配器最小保障/暂停恢复；N 连接与 `maxbw` 联动；共享瓶颈组；编码器联动；开销核算 | 3 路流 + 20 次动态增删；P1 最小保障；总分配不超容量 ±5%；无 FD/线程/内存泄漏；错误码明确 |
| Phase 6 | 生产安全与加固 | ADR-0004 落地（SRT GCM/CTR 核验、包装层/控制认证、身份、密钥分发与轮换、无明文回退）；24h soak；故障注入；资源审计；真实硬件 G2G；安全复核/文档 | 安全矩阵 T17–T20/T22 通过；无明文回退；性能下降/CPU 增量可接受并有报告；24h 通过；RSS/FD/线程无单调增长；G2G 报告含样本数/不确定度；部署可复现 |
| Phase 7（条件触发） | 受控自研传输/多路径研究 | 仅当 Phase 0/3/4 证明 SRT 无法满足硬性需求（如必须聚合多路径/必须逐帧动态 Deadline）时，针对失败项做原型与对比 | 有失败证据、明确验收指标、ADR 批准；不得预先重写完整协议栈 |

### 16.3 Go/No-Go 门槛

| 门槛 | 时点 | 条件 | 不通过时的动作 |
|---|---|---|---|
| G0：底座能力 | Phase 0 结束 | 锁定 libsrt 可完成消息模式收发、非阻塞集成、统计与帧头封装；latency/ARQ 行为可量测；安全与许可证风险明确；目标 latency 下具备初步可行性 | 调整版本/构建或更换包装方案；不得带着未核实能力进入 Phase 1 |
| G1：FEC | Phase 3 结束 | 若启用 SRT FEC，必须证明相对 ARQ 的完整帧率/恢复收益覆盖带宽/CPU 开销且稳定 | No-Go：V1 依赖 ARQ + IDR；不做自研 FEC |
| G2：主备/连接组 | Phase 4 结束 | bonding 行为可测、切换指标达标、无会话/安全回归 | 退回 Controller 单连接重连方案；不假称覆盖聚合多路径 |
| G3：多路径聚合需求 | Phase 4 结束 | 产品是否需要加权/聚合多路径 | 是：单独立项 Phase 7 研究；否：V1 明确不做 |

### 16.4 安全门禁

同 8.6：Phase 1–5 允许实验室 TestKey/测试口令，必须显式标记；Phase 6 前禁止真实无线外场、对外演示、跨机多机联调；单机 netns 实验室联调允许。任何测试报告必须写明安全模式、是否启用包装层、SRT 版本与加密模式；不得把实验室结果当生产安全结论。

### 16.5 Agent 交付模板

```text
任务名称 / 阶段编号 / 实现目标
修改文件 / 新增文件 / ADR 变化
实现细节
libsrt 版本与使用选项（含 API 核实引用）
编译结果
单元测试结果
集成测试结果
内存/并发检测结果
性能/指标结果（含条件、样本、测量点、对照组）
已知问题 / 失败测试及原因
未完成事项
Go/No-Go 结论（若适用）
是否满足本阶段验收门槛
下一步建议
```

测试失败必须如实说明；不得删除有效用例、不得硬编码统计、不得把失败标记为通过。

---

## 17. Agent 研发规范

1. 不得一次性生成整个项目；不得跳过阶段验收。
2. 不得用 mock 冒充生产实现；测试替身不得进入生产二进制；SRT 行为以真实 libsrt 对测为准。
3. 不得未经 ADR 修改帧头、控制语义、安全方案、线程模型、发送所有权、预算控制器、连接映射。
4. 不得修改 libsrt 源码或依赖其未公开内部结构；只能通过公开 API；每个使用的选项/字段/函数签名必须来自锁定版本头文件或官方文档并记录在 ADR-0013。
5. 不得手写传输协议、ARQ、FEC、加密原语、时钟同步；不得在 SRT 外叠加第二套包级加密/重传。
6. 不得删除或弱化有效测试；不得静默忽略失败。
7. 修改前读取真实代码并核实依赖实际 API 签名，禁止凭印象臆测。
8. 所有队列/缓存/组装表/去重表/缓冲池有界；满队列策略明确。
9. 所有帧前检查 `send_by`；禁止无限等待缺失分片；不完整帧不进解码器。
10. 媒体不得阻塞控制；IDR 请求走快速控制路径；SRT 发送调用不得阻塞热路径。
11. 安全失败关闭；禁止明文回退、密钥入日志、输出明文媒体。
12. GStreamer 回调只取引用入队；编码器属性只通过串行命令队列修改并等待回执。
13. 并发代码通过 TSan/专家审查；线程可退出、可 join、可观测。
14. 性能结论必须附条件、样本、测量点、对照组和脚本；不得声称未验证的硬件性能；必须包含与 vanilla SRT 的对照。
15. 关键变更（帧头/安全/调度/线程/预算/连接映射）必须写 ADR 并更新 golden tests。
16. 媒体协议解析、转封装/转码和对外拉流服务器不得引入 LVP Core；只能按 ADR-0016 通过 Source/Sink 适配器与成熟媒体组件接入；不得声称未验证的外部流/拉流协议支持或音频能力。

---

## 18. 成功标准与结论

### 18.1 成功标准

1. 基于锁定版本 libsrt 的传输链路可复现运行，运输段与玻璃到玻璃时延/完整帧率有明确条件、样本与 vanilla SRT 对照。
2. 网络恶化时队列有界，SRT 发送缓冲不形成持续延迟堆积，不产生长期陈旧帧。
3. 预算控制不出现持续码率震荡；编码器不出现重启风暴；生效值有回执。
4. 连接断开/重连/主备切换会话存活，检测/恢复/回切可测，不出现抖振风暴；V1 不虚称加权多路径聚合。
5. 多流全局分配保障高优先级最小需求，低优先级可降级/暂停，总分配不超容量。
6. 关键帧/依赖链受控，不完整帧不进入解码器，IDR 请求限速且可恢复。
7. SRT FEC 是否有收益有书面 Go/No-Go 结论；无自研包级传输栈残留。
8. 接收端不无限等待、不显示不完整帧、不因慢连接阻塞新帧。
9. Jetson 与 Ubuntu 工作站可长期稳定运行。
10. 所有性能结论可通过自动化测试复现，包含 SRT 版本、选项与同步不确定度。
11. 安全可验证：生产配置无明文回退、控制消息认证/重放受控、密钥可轮换、失败关闭。
12. 媒体接入/输出双形态可复现：Embedded SDK 直接推/回调与独立端外部流接入/对外拉流均可用；LVP Core 未被协议/转码逻辑污染；适配器延迟、模式与转码状态单列，标准客户端通过 Egress 可稳定拉流。

### 18.2 最终技术路线

**锁定版本 libsrt（SRT ARQ/TLPKTDROP/传输加密/连接组）+ LVP 24B 帧头封装与完整帧门控 + 单一全局预算到编码码率控制（方案 A 为每 lane 独立编码与预算）+ 连接健康/重连/延迟策略 + 最小认证控制与遥测通道 + 可插拔 Source/Sink 适配器（Embedded SDK / 独立源宿网关 + Egress 标准拉流，ADR-0016）+ 可复现基线与 vanilla SRT 强制对照。**

LVP 的竞争力不在于传输协议功能数量，而在于复杂无线环境下以更低的画面信息年龄、更高的有效完整帧交付率和可复现的稳定性完成实时图传，并且这些增益相对成熟 SRT 底座可被量化验证。

---

## 附录 A：初始配置建议

以下仅作初始建议，必须由 Phase 0/2 测试校准，禁止硬编码；SRT 选项名与单位以 ADR-0013 核实为准：

```yaml
session:
  control_reserve_bps: 262144
  protocol_versions: [1]

srt:
  version: "<locked>"
  payload_size: 1316
  latency_policy_ms:
    min: 20
    default: 40
    max: 80
  maxbw_bps: 6000000
  send_buffer_bytes: 65536
  recv_buffer_bytes: 262144
  mtu: 1200
  cipher: "aes-gcm-or-verified-default"
  bonding_mode: "none"   # 实验: backup / broadcast

controller:
  encoded_frame_queue_frames: 4
  encoded_frame_queue_bytes: 8388608
  assembly_window_ms: 60
  drop_guard_ms: 5
  reconnect_backoff_ms: [100, 250, 500, 1000, 2000]
  dependency_broken_after_drop: true

allocator:
  control_reserve_bps: 262144
  safety_margin_bps: 524288
  update_period_ms: 100
  decrease_max_percent: 20
  increase_max_percent: 10
  hysteresis_percent: 5
  min_change_interval_ms: 500
  stable_hold_ms: 3000

reliability:
  idr_min_interval_ms: 200
  idr_max_retries: 3
  assembly_window_ms: 60
  srt_fec: "disabled"    # Phase 3 Go/No-Go 后按 ADR-0006

security:
  test_key_mode: true    # 仅实验室；生产必须 false 且有包装层/生产密钥
  key_rotation: "reconnect-or-verified-refresh"
  streamid_contains_secret: false

adapters:
  deployment: "embedded"      # embedded | standalone（ADR-0016）
  ingest:
    mode: "passthrough"       # passthrough | decode-encode | capture；按 lane 显式配置，禁止静默切换
    # GStreamer 外部流源示例（版本与插件矩阵锁定后填写）
    gst_source_pipeline: "<locked>"
    audio: "drop"             # V1 视频专用；音频显式丢弃并记录，不支持 A/V 同步
  egress:
    enabled: false            # 独立接收端对外拉流服务
    remux: "mpegts"           # 优先重封装；不默认转码
    transcode: "only-if-required"
    protocols: []             # srt | udp_multicast | http_ts | rtsp | rtmp | http_flv | hls | webrtc
    auth_tls: true            # 对外拉流必须认证/TLS/访问控制，禁止开放中继
```

## 附录 B：ADR 索引

- ADR-0001：SRT 消息内 LVP 帧头布局、消息边界、分片、版本与兼容。
- ADR-0002：GStreamer MediaAdapter 缓冲与编码器命令契约。
- ADR-0003：Controller 发送所有权、非阻塞 SRT 发送、有界重试、发送缓冲约束。
- ADR-0004：安全模型：SRT 加密模式核验、包装层/控制认证、身份、密钥分发与轮换、失败关闭。
- ADR-0005：连接/延迟策略：latency 选择与重连、bonding 模式、偏好/回切、会话存活。
- ADR-0006：可靠性边界：ARQ/TLPKTDROP 口径、SRT FEC Go/No-Go、IDR 限速与依赖恢复。
- ADR-0010：控制头、Protobuf 最小消息集、认证、去重/退避、会话状态机。
- ADR-0012：Session/Stream/Connection 映射、streamid、重连与 epoch、资源上限。
- ADR-0013：锁定 libsrt 版本能力矩阵与 API 签名核实。
- ADR-0014：多流全局分配与共享瓶颈组。
- ADR-0015：方案 A：发送端多目的地双路/多路独立编码、接口绑定、每 lane 自适应/手动码率、独立 IDR、数控隔离。
- ADR-0016：媒体接入/输出适配器与流媒体网关边界：Embedded SDK / 独立端双形态、IFrameSource/IFrameSink/IEncoderControl、passthrough/decode-encode 模式、Egress 对外拉流、时延/安全/测试要求。

## 附录 C：V2.1 归档说明

V2.1 中以下内容归档，不再作为 V1 实现依据：RTP two-byte 扩展与 LVP-Meta/LVP-Sec/AAD 精确字节、Noise XX 单套件与自研密钥轮换、自研 NACK/RTX 子流、全字节块式 FEC、六态主备 FSM 与四因子评分、自研控制探测与 Path 报告语义。  
归档不代表丢弃：其中的有界队列、单一预算、编码器命令队列、本地时钟与测量口径、测试矩阵与恢复风暴防护已在本版保留并适配到 SRT 底座；若 Phase 7 受控研究需要，可从原 V2.1 提取测试资产与需求，但必须重新 ADR 与验证。

# LVP vNext：面向 OcuSync-like 图数传的 WebRTC/RTP+UDP 混合实现方案

**状态：** 方案待接入（主 Agent 完成当前 SRT 路线任务后再进入 Phase 0 验证与实施）  
**定位：** 新路线设计输入文档，不直接修改现有 `design-v2.md` 的 SRT V1 内容；接入时再新增 ADR 与更新设计文档  
**关联资产：** `design-v2.md`（现有 SRT 控制器/适配器设计）、`docs/sdk-gateway-usage.md`、`ADR-0015`、`ADR-0016`

---

## 0. 决策摘要

面向开源“类似 DJI OcuSync 的图数传一体化系统”，推荐采用：

> **标准 WebRTC/RTP+UDP 骨架（ICE + DTLS-SRTP + RTP/RTCP + DataChannel 或自定义数据通道）+ 自研 LVP 链路/帧控制器 + 可插拔 Source/Sink/Egress 网关（含 SRT/MPEG-TS 兼容出口）**

关键决策：

1. **主数据面从 SRT 切换为 WebRTC/RTP+UDP**：不再以 SRT 作为图数传核心；SRT 保留为兼容/录制/外部播放器/长途回传网关。
2. **不重写 WebRTC 标准协议**：ICE、DTLS-SRTP、RTP/RTCP、SCTP DataChannel、NACK/RTX 等优先用成熟实现；自研集中在专用无线链路适配、帧级 Deadline/IDR、多链路、图数传 QoS 仲裁和网关适配。
3. **H.265 支持走原生客户端路线**：RTP（RFC 7798）承载 H.265 可行；浏览器标准 WebRTC 基本不支持 H.265，浏览器端采用 H.264/AV1 或地面网关转码/双编码；需评估 HEVC 专利许可。
4. **分阶段验证，不先写死技术栈**：Phase 0 必须核实候选栈的 H.265 RTP/SDP、DataChannel、拥塞控制可定制性、Jetson/x86 资源，并完成纯 WebRTC vs 混合方案对比实验，再冻结 ADR。
5. **现有 LVP 控制器资产保留**：帧门控、每 lane 独立编码与自适应、IDR、双链路、SDK/适配器、GStreamer 管线与测试框架可复用。

---

## 1. 目标与非目标

### 1.1 目标

- 开源可演进的图数传系统：视频 + 遥测/控制双向，多端（原生客户端 + 可选浏览器客户端）。
- 面向移动/无线链路：丢包、抖动、带宽波动、断链、多链路、抗干扰下保持可用。
- 低延迟：支持 FPV/控制级交互视频；总时延预算可测量、可回归。
- H.265 主力编码能力（原生客户端），同时保留 H.264/AV1 浏览器兼容路线。
- 安全：设备身份、加密、防重放、控制命令授权与审计。
- 可插拔：Source（相机/外部流）、Sink/Egress（原生回调/显示/录像/SRT/RTSP/MPEG-TS/Web）。

### 1.2 非目标

- 不声称单靠 WebRTC 达到 DJI 射频/PHY 性能；射频、天线、频谱、SDR 基带是独立主战场。
- V1 不实现从零手写 RTP/RTCP/SRTP/ICE/拥塞控制/抖动缓冲；仅复用成熟库，必要时做适配扩展。
- 不默认提供开放中继/公网无认证拉流；对外网关必须有认证/TLS/访问控制。
- 音频与 A/V 同步不属首期；如后续需要单独 ADR。
- 不默认实现包级多路径带宽聚合；先做多链路独立会话/主备/双编码，再按需求决策是否引入自定义多路径层。

---

## 2. 总体架构

```text
无人机 / 移动端
  Camera / 外部流
      │
  Source Adapter（GStreamer / 自定义 / 嵌入式 push）
      │  MediaFrame（codec, AU, keyframe, PTS/DTS）
      ▼
  LVP Controller 层
    ├─ 每 lane 编码器控制（H.265 主力 / H.264/AV1 兼容；ABR、GOP、IDR）
    ├─ 帧级 Deadline/发送前门控、依赖链门控
    ├─ 多链路管理（LinkMonitor + 每链路预算/主备/双发策略）
    └─ 图数传 QoS 仲裁（视频 / 遥测 / 飞控指令优先级）
      │
  Media Transport 层（可替换适配器）
    ├─ WebRTC/RTP+UDP：ICE、DTLS-SRTP、RTP/RTCP、NACK/RTX/FEC、可选 GCC
    ├─ DataChannel（SCTP over DTLS）或独立 UDP/QUIC 数据通道
    └─ SRT Adapter（仅网关/兼容出口，非核心）
      │
  无线链路层：Wi-Fi / 4G/5G 模组 / 网桥 / SDR 链路与 IP 隧道
      │
地面站
  WebRTC 原生客户端（H.265 解码 + DataChannel 遥测/控制）
  ├─ 可选浏览器客户端（H.264/AV1，或网关转码 H.265→H.264/AV1）
  ├─ 可选 SRT/RTSP/MPEG-TS Egress 网关 / 录像 / 大屏分发
  └─ 飞控/任务管理：MAVLink 等控制桥接（独立优先级与安全边界）
```

**原则：**

- 标准 WebRTC 层负责：ICE/DTLS-SRTP、RTP/RTCP 基础、NACK/RTX、DataChannel、可选 jitter buffer/GCC。
- 自研层负责：射频/链路指标采集、编码码率/分辨率/FPS/GOP 自适应、帧级 Deadline/IDR、多链路、图数传优先级、编码器/硬件适配、网关出口。
- 每类机制只能有一个“最终裁决者”，禁止自研与 WebRTC 重复叠加两套重传/拥塞/抖动缓冲。

---

## 3. 上层协议与媒体设计

### 3.1 视频轨道与编码策略

| 编码 | 使用场景 | RTP/WebRTC 约束 | 说明 |
|---|---|---|---|
| **H.265 / HEVC** | 专用无线链路主力（原生客户端） | RTP 载荷按 RFC 7798；候选栈需实际核实 H.265 打包/SDP/fmtp 支持 | VPS/SPS/PPS 需随关键帧/入会时重复；低延迟配置评估 B 帧影响 |
| H.264 | 浏览器/第三方/硬件兼容 | WebRTC 标准主流支持 | 可作为浏览器旁路或双编码输出 |
| AV1/VP9 | 浏览器/开放编码备选 | 取决于浏览器/硬件支持 | 规避 HEVC 专利许可风险的选项，需评估编码耗时与硬件支持 |

**双编码/转码策略（按需选择）：**

- **H.265 主 + H.264/AV1 旁路双编码**：无人机侧每 lane/每消费者独立编码（沿用现有双 lane 独立编码控制器思路），H.265 给主力图传，H.264/AV1 给浏览器。
- **H.265 单编码 + 地面网关转码**：节省机载算力，但地面增加解码/重编码延迟与硬件成本。
- **浏览器优先**：直接选 H.264/AV1，不承诺 H.265 浏览器直连。
- HEVC 专利许可：开源分发 H.265 编码/解码需评估专利池合规；如不可接受，AV1/VP9 是候选但需验证链路效率与硬件能力。

### 3.2 RTP 封装与帧元数据

- 标准 WebRTC 互操作要求视频 RTP payload 为**标准 codec 载荷**，不把 LVP 私有 24B 帧头直接塞进标准解码器 payload；
- 原生客户端如需更丰富元数据，优先使用：
  - RTP 头扩展（abs-capture-time、transport-wide-cc、video orientation 等已有/自定义扩展）；
  - RTCP APP / DataChannel 侧车消息（frame_id、stream_id、依赖/关键帧信息、IDR 请求、帧级回报）；
  - 自定义 native-only 模式可使用私有帧头，但必须标记为非标准互操作路径，不应与浏览器模式混用。
- 接收端不以跨设备绝对时间为前提：使用本地到达时间 + 相对时间/同步状态；Deadline 预算仍按本地时钟计算，跨机 E2E 需 ClockSync 状态与不确定度。
- 接收端完整帧/依赖链门控尽量前置到编码器/发送前（编码前丢弃陈旧帧 → 降低带宽），RTP/WebRTC 栈的 jitter buffer 负责网络重排与短缓冲；避免两个重组层同时等待。

### 3.3 控制/遥测数据通道

两种候选实现，Phase 0/1 对比后选型：

| 方案 | 优点 | 风险/约束 |
|---|---|---|
| DataChannel（SCTP over DTLS） | WebRTC 原生、ICE/DTLS 复用、浏览器兼容、支持无序/部分可靠 | 与视频共享 DTLS/UDP 路径；可靠/有序模式有队头阻塞；优先级需应用层/链路层配合；SCTP 开销 |
| 独立 UDP/QUIC 数据通道（自定义认证/ACK） | 可独立 QoS/队列/端口、避免 SCTP 特性限制；QUIC 可提供加密/流/数据报 | 需自己做安全/重放/可靠性（或用 DTLS/WireGuard/QUIC 库）；与 WebRTC 不共享会话；仍共享无线队列 |

**图数传 QoS 要求（强制）：**

1. 飞控指令、遥测、视频分别有明确优先级与队列/带宽预留；不得让视频拥塞/重传饿死控制通道；
2. 遥测可用无序/部分可靠（最新值优先、旧数据可丢）；飞控指令必须具备应用层序号/幂等/去重/重放保护/ACK 或明确超时失败策略；
3. 双控/多操作员仲裁（控制权租约/epoch/互斥）在飞控/任务层完成，不混入视频控制器；若系统包含，需单独 ADR；
4. 控制通道心跳/看门狗/断链行为必须定义：失联即触发安全策略（悬停/返航/手动静默等由飞控决定）；
5. 关键控制消息与视频不能在同一个应用队列中等待；OS/Wi-Fi WMM/5G QoS 与无线驱动优先级需联调。

### 3.4 会话与信令

- 提供最小信令服务（开发/局域网可用本地 WSS/HTTPS；生产必须认证授权）：
  - 交换 SDP（含 H.265/H.264/AV1 codec、RTP 头扩展、ICE 候选、DTLS 指纹）；
  - 设备身份/房间/控制权信息（后续可扩展）。
- 无公网/无 STUN 场景：专用无线 IP 链路直接用本地 ICE 候选即可；仍需信令通道安全（预配置/本地局域网 mTLS/配对码等）；
- 信令不承载飞控指令（只做会话协商）；控制指令走媒体会话的数据通道或独立受保护通道。

---

## 4. 传输栈选型与集成

### 4.1 候选栈评估（Phase 0 必须实测核实，禁止凭印象写 API）

| 候选 | 语言/形态 | 视频 RTP/H.265 | DataChannel | 可定制性/集成 | 风险 |
|---|---|---|---|---|---|
| Pion | Go 库 | 需核实 H.265 packetizer/RTP 支持；可传标准 RTP | 完整 | 中高（可自定义 interceptor/feedback/CC） | 与现有 C++/GStreamer 代码跨进程/语言集成成本；嵌入式资源需测 |
| libdatachannel | C++17 库 | 需核实是否内置 H.265 RTP 打包/协商；支持原始 RTP 数据通道能力需验证 | 强 | 适合 C++ 嵌入式，定制自由度中高 | 视频媒体能力/编码协商成熟度需核实 |
| GStreamer webrtcbin | C++/GStreamer | 取决于 GStreamer 版本/插件对 H.265 的 RTP/SDP 支持，必须实测 | 支持（需确认状态） | 最利于复用现有 GStreamer MediaAdapter/Jetson 硬件编码管线 | webrtcbin 拥塞/低延迟调优与稳定性需实测 |
| libwebrtc | C++/Chromium 栈 | 需核实 H.265 编译/协商支持；浏览器堆栈 | 强 | 功能最全但体积大、编译/裁剪/定制难度高 | Jetson 资源、license/构建成本 |

**建议：** 以现有 C++20 + GStreamer 资产为基线，Phase 0 并行做 **libdatachannel** 与 **GStreamer webrtcbin** 两个最小 Spike；如果产品更偏 Go 生态或需要最全 WebRTC 特性，再评估 Pion/libwebrtc。选型冻结必须写 ADR，并记录每个实际使用的 API/选项来源。

### 4.2 与现有 LVP 代码的映射

**保留/复用：**

- `MediaFrame`/`CompleteFrame`/`IFrameSource`/`IFrameSink`/`IEncoderControl`（`media_adapter.hpp`）；
- 帧级 Deadline/依赖门控、IDR 策略、每 lane 独立编码与自适应控制器、双路编码与链路管理思想（`sdk_sender.hpp`、`tools/lvp_sender.cpp`）；
- BufferPool、有界队列、遥测/统计/测试脚本；
- SRT Egress/Ingress 适配器、MPEG-TS 重封装与 `SrtListenerSender`（保留为网关/兼容出口）；
- GStreamer 媒体适配器与硬件编解码管线。

**新增/替换：**

| 模块 | 内容 |
|---|---|
| `MediaTransport` 抽象 | 统一 `sendFrame/receiveFrame/control/telemetry/stats` 接口；实现 `WebRtcTransportAdapter`（主）与 `SrtTransportAdapter`（网关/对照） |
| `WebRtcTransportAdapter` | 封装所选栈：ICE/DTLS-SRTP/RTP/RTCP、DataChannel、发送/接收统计、线程与回调适配；提供 codec 协商（H.265/264/AV1）；不把栈回调直接阻塞媒体线程 |
| `RtpPacketizerAdapter`（如需要） | 当候选栈对 H.265 RTP 打包支持不足时，基于 GStreamer `rtph265pay/depay` 或库 packetizer 适配；需符合 RFC 7798 与 SDP fmtp 参数集协商 |
| `ILinkMonitor` | 抽象无线链路指标（Wi-Fi 驱动/5G 模组/SDR/链路层）；输出 SNR/信号质量/MCS/PER/RTT/带宽估计/链路可用性；提供事件 |
| `MediaController` | 将现有单预算/每 lane 预算控制器扩展为链路感知：接收 LinkMonitor + RTCP/接收端报告，裁决编码码率/分辨率/FPS/GOP/IDR、多链路策略 |
| `QosScheduler` | 控制/遥测/视频优先级队列、带宽预留、降级策略；对接 OS/无线 QoS |
| `MultiLinkManager` | 每无线链路一条独立 WebRTC 会话/轨道或独立编码 lane；主备、切换、回切、冗余；加权聚合需单独决策 |
| `CodecProfileManager` | H.265 profile/level/VPS/SPS/PPS/IDR 策略；H.264/AV1 兼容轨道；SDP fmtp 生成/校验；低延迟编码参数 |
| `SignalingClient`（+可选本地信令服务） | SDP/ICE/DTLS 指纹交换、设备认证；开发期 TestKey/配对，生产 mTLS/token |
| 原生地面客户端（参考实现） | 接收 WebRTC/RTP H.265（或无 H.265 用 H.264/AV1）、DataChannel 遥测/控制、显示/录像；用于性能验收与协议验证 |
| 可选浏览器客户端/转码网关 | 浏览器 H.264/AV1 轨道；或地面网关 H.265→H.264 转码；复用现有 Egress/MediaMTX/SRS 思路 |
| `ControlProtocol`（vNext） | 会话/流/链路/帧回报/IDR/码率/链路指标消息；编码用 Protobuf/紧凑二进制；认证与重放防护；优先走 DataChannel/独立数据通道 |

**现有 SRT 路线处理：**

- 不删除当前 SRT 实现与测试；SRT 从“核心传输”降级为 `SrtGateway`（Egress/Ingress/录制/兼容对照）。
- 现有 `design-v2.md` 的 SRT 内容保留作为网关/控制器历史基线；新方案通过新 ADR（如 ADR-0017）和新设计章节接入，避免格式化/大改已有稳定内容。
- 现有 plan_a/plan_b、sdk_tests、gateway_e2e 等测试保留为回归基线。

---

## 5. 链路自适应、多链路与拥塞控制归属

### 5.1 功能归属矩阵（防止重复建设）

| 能力 | 负责层 | 说明 |
|---|---|---|
| ICE/DTLS-SRTP/DataChannel | WebRTC 栈 | 不自研加密/NAT；设备身份/证书认证在业务层与信令层补齐 |
| RTP 打包/解包 | WebRTC 栈或 GStreamer payloader | 标准 H.265/264/AV1；自定义打包仅在栈不支持时启用并验证 RFC |
| NACK/RTX | WebRTC 栈 | 不叠加自研包级重传；如需链路级增强必须关闭/替换栈内对应机制并有 ADR |
| FEC | WebRTC 栈（ULPFEC/FlexFEC）优先 | 自定义 RTP FEC 仅作为后续对比实验，不与栈内 FEC 双重叠加 |
| Jitter buffer/重排 | 接收端媒体栈 | LVP 只做编码前丢弃与接收端帧级门控/显示策略；不在栈外再建等待缺失包的重排层 |
| 拥塞控制/带宽估计 | 模式化：默认 GCC / 专用链路模式用 LinkMonitor 控制器 | **同一链路只能一个最终码率裁决者**；切换模式显式配置并记录 |
| 编码器 ABR/GOP/IDR/分辨率/FPS | 自研 MediaController | 基于链路指标+接收端遥测+栈统计；保留现有稳定性规则（变化率/滞回/最小间隔/回执） |
| 多链路/主备/冗余 | 自研 MultiLinkManager + 多会话/多 lane | WebRTC 标准 ICE 不提供加权聚合；聚合需求另立项 |
| 图数传 QoS/飞控控制可靠性 | 自研 QosScheduler + 控制协议 | 独立优先级/队列/ACK/仲裁；不依赖视频栈的可靠性 |
| SRT/RTSP/MPEG-TS/Web 兼容 | Egress/Ingress 适配器与成熟媒体组件 | 不进入主数据面核心 |

### 5.2 链路感知自适应

- `ILinkMonitor` 数据来源：Wi-Fi NL80211/驱动、5G/LTE 模组 QMI/AT/WMI、SDR/图传链路遥测、网卡统计；
- 输入控制器：信号质量/SNR、MCS/调制速率、PER/重传、可用带宽、RTT、队列、链路状态；
- 控制输出：每 lane 编码目标码率/最小最大、分辨率/fps 档位、GOP/IDR、FEC/重传模式（若栈/链路支持）、链路切换策略；
- 启用无线控制器模式时需明确关闭/旁路 WebRTC GCC，避免两套带宽估计互相打架；验证切换模式和默认模式。

### 5.3 多链路方案

- **V1 推荐：多会话/多编码 lane 方案**：每条无线链路一个独立 WebRTC 轨道/会话（或独立 RTP 通道），地面原生客户端同时接收并选择/合并；主备切换、每链路独立码率/自适应、必要时双发冗余；复用现有双路独立编码控制器。
- **加权聚合多路径**：WebRTC 标准不支持；如未来硬性要求“两条低带宽链路叠加”，需在自定义 RTP/UDP/QUIC 多路径层做包级调度与重排，单独立项验证，不默认承诺。
- 多链路控制/遥测需避免与视频共用同一条受限队列；切换时需保证控制通道独立性（可独立数据通道/独立射频链路）。

---

## 6. 安全与身份

- **媒体与数据加密：** DTLS-SRTP（RTP/RTCP）与 DataChannel（DTLS/SCTP）加密；禁止明文回退；
- **设备身份：** 默认 WebRTC 自签证书仅提供加密，不等于设备认证；需：
  - 信令层 mTLS/Token/配对码，绑定设备证书/DTLS 指纹；
  - 固件预置或安全存储设备密钥；证书轮换/吊销；地面站准入白名单；
  - 控制指令额外认证/授权/审计，防重放（序号/epoch/nonce/时间窗）；
- **信令安全：** HTTPS/WSS；本地临时验证模式显式标记，禁止带入外场；
- **数据最小化：** 密钥、证书私钥、遥测敏感字段不入日志/指标；密钥管理、升级签名与安全启动由平台层另行设计；
- **网关出口：** SRT/RTSP/HTTP 等外部拉流必须有认证/TLS/访问控制，禁止无意暴露为开放中继。

---

## 7. 实施阶段与验收门禁

> 不包含时间估算；每阶段必须通过编译、单元/集成测试、资源和安全门禁后才进入下一阶段。

### Phase 0：栈能力核实与原型对照（硬门禁）

任务：

1. 核实候选栈（GStreamer `webrtcbin`、libdatachannel，必要时 Pion/libwebrtc）实际 API/版本能力：
   - ICE/DTLS-SRTP/RTP/RTCP、DataChannel；
   - H.265 RTP 打包/解包/SDP 协商/参数集、H.264/AV1；
   - NACK/RTX/FEC/GCC 可配置性、自定义 interceptor/反馈/CC 可行性；
   - 线程模型、许可证、Jetson/x86 构建与资源。
2. 搭建最小原型：外部 H.265 流（RTP/文件/相机）→ WebRTC/RTP 发送 → 原生客户端接收（H.265）+ DataChannel 遥测/控制；对照现有 SRT/MPEG-TS 基线。
3. 必测指标：G2G P50/P95/P99、transport 延迟、丢帧/恢复、控制通道 RTT/丢失、弱网码率收敛、CPU/GPU/内存、断链重连、H.265 参数集与 IDR 恢复。
4. 输出：选型 ADR 草案、能力矩阵、纯 WebRTC 默认配置 vs 混合控制器配置对比报告。

**退出条件：** 选定栈及版本；H.265 可实际收发/解码且 SDP/codec 参数验证；DataChannel/控制通道可用；无未核实 API 假设；性能基线可复现。

### Phase 1：混合核心 MVP（单链路）

任务：

- `MediaTransport` 抽象 + 所选 WebRTC 适配器；`MediaController` 接入现有 Deadline/帧门控、每 lane 编码与 IDR；
- 原生客户端最小实现（H.265 视频 + DataChannel 控制/遥测）；
- 信令最小流程 + 设备证书/指纹绑定基础；控制协议 vNext；
- 指标输出：transport/G2G、控制 RTT/丢失、帧交付、编码器回执；保留现有 SRT 网关。

**退出条件：** H.265 单链路连续运行（如 1080p30/实测条件）；控制/遥测与视频并发稳定；不完整帧进解码=0；无持续 RSS/线程/FD 增长；视频拥塞不影响控制通道；对比纯 WebRTC 有明显可量化收益或明确边界。

### Phase 2：链路感知与 Qos

任务：

- `ILinkMonitor` 对接目标无线模组/驱动/SDR（至少一类真实链路 + 仿真）；无线控制器模式与 GCC 模式切换；
- 控制/遥测优先级、带宽预留、慢路径隔离、飞控指令 ACK/防重放/看门狗；MAVLink/飞控桥接；
- 弱网测试：丢包/抖动/带宽突变/断链；验证码率收敛、IDR、控制通道稳定。

**退出条件：** 链路恶化下控制通道满足约定 SLA；视频无陈旧帧堆积；切换模式明确无双重 CC；测试证据完整（含 RF/仿真条件）。

### Phase 3：多链路/主备/双编码

任务：

- 每链路独立 WebRTC 会话/轨道 + MultiLinkManager（主备/切换/回切/双发）；复用双路独立编码；
- 原生客户端多链路接收/选择；评估是否需要包级聚合（若需要另立研究阶段）。

**退出条件：** 断链切换/回切可测，控制通道不中断或按策略安全降级；双链路互不影响；明确不虚称 WebRTC 原生聚合。

### Phase 4：浏览器/H.265 生态与网关

任务：

- 浏览器客户端 H.264/AV1 轨道（双编码或地面转码网关）验证；H.265→H.264 转码延迟/硬件成本评估；
- SRT/RTSP/MPEG-TS/Web 网关、录像、多客户端分发；认证/TLS/访问控制；
- H.265 专利许可合规评估记录。

**退出条件：** 原生 H.265 与浏览器 H.264/AV1 路径均可工作；转码/双编码成本可测；外部播放器/录像兼容；安全门禁通过。

### Phase 5：生产安全、射频联调与长稳

任务：

- 设备身份/mTLS/证书轮换/准入/审计；安全测试；长稳与故障注入；
- 目标射频平台联调（Wi-Fi/5G/SDR/OpenHD/WFB-ng 类链路评估）；外场测试；
- 开源许可/专利合规审查与文档。

**退出条件：** 安全矩阵通过；24h/长稳通过；外场可复现基线；已知限制明确。

### Phase 6（条件触发）：链路层/多路径深度研究

仅当性能门禁证明标准栈/多会话无法满足硬性需求时，研究自定义 RTP/UDP/QUIC 多路径、FEC/ARQ/Congestion 联合设计或 SDR MAC/PHY；先写 ADR 与验收指标，不预设重写完整协议栈。

---

## 8. 测试矩阵（新增/需覆盖）

| 编号 | 场景 | 验证点 |
|---|---|---|
| W1 | 单链路无损 loopback/LAN | H.265/H.264 RTP 互通、帧完整、延迟基线、DataChannel |
| W2 | 丢包/抖动/乱序/带宽突变 | 编码前丢帧、NACK/RTX/FEC、抖动缓冲、控制通道稳定 |
| W3 | 断链/重连/切换 | 会话恢复、IDR、控制看门狗、无陈旧帧 |
| W4 | 双链路/异构链路 | 每链路独立 ABR/主备/双发；控制通道独立性 |
| W5 | 链路感知模式 vs GCC 模式 | 码率收敛/稳定性、无双 CC 冲突、指标一致 |
| W6 | H.265 参数集/IDR/profile | SDP/VPS/SPS/PPS、关键帧恢复、原生解码验证 |
| W7 | 浏览器 H.264/AV1 或转码网关 | 浏览器播放、延迟、转码资源与质量 |
| W8 | DataChannel/独立控制通道安全 | 认证、防重放、序号/幂等、洪泛、队头阻塞、优先级 |
| W9 | 安全：DTLS/指纹绑定/重放/证书 | 无明文回退、错误证书拒绝、密钥不落日志 |
| W10 | 性能/资源/长稳 | CPU/GPU/内存/线程/FD、p95/p99、24h soak |
| W11 | 对照基线 | 同链路同编码：纯 WebRTC 默认 vs 混合控制器 vs SRT 网关 |
| W12 | 射频/外场 | 真实模组/SDR 或 Wi-Fi 衰减、距离/干扰/移动场景（条件可复现） |

---

## 9. 风险与开放问题

1. **H.265 在候选 WebRTC 栈中的实际支持未验证**：必须 Phase 0 查实际头文件/源码/运行验证，不能假设；浏览器无 H.265，需双编码/转码/原生客户端策略。
2. **HEVC 专利许可**：开源项目使用 H.265 需法务/许可评估，AV1/VP9 为替代方向但需评估链路效率与硬件生态。
3. **GCC/自研控制器冲突**：默认 GCC 对无线链路不一定合适；需要明确模式与单裁决者，避免双重拥塞控制/重传/抖动缓冲。
4. **DataChannel QoS/队头阻塞**：SCTP over DTLS 与视频共享传输，严格 QoS 需独立控制通道/OS/WMM 联调；控制指令可靠性需专门设计。
5. **多路径聚合**：WebRTC 不原生聚合带宽；OcuSync 的链路聚合在 PHY/MAC；IP 层多链路需额外研究。
6. **资源**：libwebrtc 体积/CPU 大；Jetson 多路 H.265 编解码与 DTLS/SRTP 加解密需实测。
7. **射频差距**：开源 WebRTC 不能替代 SDR/射频/天线/频谱/抗干扰研发；需要明确项目阶段目标（Wi-Fi/5G 先行 vs SDR 长距离）。
8. **音频/AV 同步**：首期纯视频；后续如有音频需求需单独设计时钟/同步/RTP 音频轨道。
9. **信令/配对/外场无网环境**：需要离线/局域网配对、证书预置、应急恢复流程。
10. **许可证合规**：所选库（Pion/libdatachannel/GStreamer/libwebrtc）与编码/媒体组件许可需统一审查。

---

## 10. 待主 Agent 接入顺序

待主 Agent 完成当前 SRT 路线任务后，按以下顺序接入，**不要打乱/重写现有 SRT 稳定实现**：

1. **先读本方案并确认范围**：决定是否进入 WebRTC/RTP 混合路线（本文档不自动实施任何代码改动）。
2. **Phase 0 Spike 先行**：执行 §7 Phase 0 的栈能力核实与原型对照；产出能力矩阵与选型 ADR。
3. **新增 ADR（建议 ADR-0017）**：记录 WebRTC/RTP+UDP 主数据面决策、H.265 策略、纯 WebRTC vs 混合优势边界、SRT 降级为网关、GCC 模式切换、控制通道 QoS/安全、多链路边界。
4. **更新设计文档**：新增/扩展视频接入、HTTP/WebRTC 传输、图数传 QoS、H.265 与网关章节；现有 `design-v2.md` SRT V1 内容标注为“视频传输基线/SRT 网关路线”而非删除。
5. **代码新增优先而非大改现有**：先加 `MediaTransport` 抽象与新适配器模块，保留 SRT 类和测试；复用现有 GStreamer/双 lane/编码控制/适配器资产。
6. **测试先行**：先写 Phase 0/1 验收与对比脚本；沿用 `ctest` 基线，不弱化现有测试；记录每项 API/选项来源与版本。
7. **任何 H.265/SDP/DataChannel/拥塞控制实现前**：按项目规范先核实当前候选库真实 API 签名与行为，禁止凭印象编码。

---

## 11. Phase 0 必核实清单（摘录）

- [ ] 候选栈版本、许可证、C++/GStreamer/Jetson/x86 构建方式；
- [ ] H.265 RTP（RFC 7798）打包/解包、SDP fmtp（profile/level/VPS/SPS/PPS）、IDR 恢复；H.264/AV1 同理；
- [ ] DataChannel 可靠性模式（ordered/unordered/maxRetransmits）、消息大小/背压、与视频并发时的时延/丢包表现；
- [ ] NACK/RTX/FEC/GCC 开关与可配置参数；自定义拥塞控制/反馈接口是否可用；
- [ ] ICE 在专用 IP 无线链路/无 STUN 场景可用性；DTLS 指纹绑定/证书认证支持；
- [ ] 原生客户端（H.265）与浏览器（H.264/AV1）分别验证；
- [ ] 纯 WebRTC 默认、WebRTC+自研控制器、现有 SRT 基线三组对照数据；
- [ ] 资源/延迟/稳定性验收基线写入 ADR。

---

**一句话总结：** 先以 Phase 0 对比验证确认 WebRTC 栈与 H.265 能力，再以“标准 WebRTC 骨架 + 自研无线链路/图数传控制器 + SRT/媒体网关”作为 LVP 下一阶段主路线；SRT 当前成果完整保留为网关与对照基线。

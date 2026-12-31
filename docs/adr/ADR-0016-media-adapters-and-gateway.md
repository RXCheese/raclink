# ADR-0016：媒体接入/输出适配器与流媒体网关边界（Embedded SDK / 独立端）

**状态：** Accepted（设计边界冻结；实现按 Phase 1 / Phase 1b 分步落地，2026-12-31）  
**关联：** `design-v2.md` V3.0 §0.2/§0.3/§1.2/§2.1–§2.3/§2.7/§4.2/§6.1/§6.4/§10.8/§14/§15/§16.2；`docs/plan-a-usage.md`

## 背景

LVP 需要在不污染传输核心的前提下支持两类落地方式：

1. **Embedded SDK：** 流媒体程序直接集成 SDK，最低时延；
2. **Standalone Gateway：** 独立进程接入外部视频流（RTSP/RTMP/RTP/UDP/MPEG-TS/SRT/文件/相机），转换为 LVP 码流通过 SRT 发送；接收端除本地解码/录像外，可对外提供标准拉流服务（RTSP/MPEG-TS over SRT/UDP/HTTP-TS/RTMP/HTTP-FLV/HLS/WebRTC 等）。

核心约束：LVP 私有帧封装标准 SRT/播放器不能直接解码；LVP Core 应保持媒体无关，不承担媒体协议解析、转码算法与对外流媒体服务器。

## 决策

1. **双形态共用同一 LVP Core：** Embedded 与 Standalone 均基于同一 `LvpSenderCore`/`LvpReceiverCore`；独立端只是 Core + 默认适配器进程，不维护第二套传输/控制实现。
2. **冻结三类适配器接口：**
   - `IFrameSource`：产出/推送规范化编码访问单元 `MediaFrame`（入 Core 时映射为 `EncodedFrame`；V1 支持 H.264/H.265，测试适配器可用 VP8；含访问单元、keyframe/IDR、PTS/DTS、分辨率/帧率、stream_id、本端到达时间）；AU 边界按 ADR-0002。
   - `IFrameSink`：只接收 `CompleteFrame`（完整且依赖链完整的 AU + 元数据），交付回调、解码、录像或 Egress。
   - `IEncoderControl`：按 lane 串行提交码率/GOP/强制 IDR 并等待生效回执，遵守 ADR-0015 的每 lane 独立预算与 IDR 语义。
3. **媒体边界红线：** LVP Core 不解析 RTSP/RTMP/HLS/FLV 等协议，不内建转封装/转码器或媒体服务器；任何适配器不得绕过帧门控/预算，不得修改 LVP 帧头或伪造关键帧；V1 以视频为主。V3.1 音频扩展：以独立访问单元 + 独立 `stream_id` 复用同一 SRT 连接，帧头 v1 使用保留 `flags bit3`（`kFlagAudio`）标识，扩展 `CodecType::AAC/OPUS`；音频不参与视频依赖链/IDR 门控，`LvpReceiver::setAudioSink()` 独立路由；独立端 `--audio-pipeline*` 与 `mpegts_srt` Egress `audio_codec=aac|opus` 合入 MPEG-TS 音轨；未配置音频时含音频流必须显式丢弃并记录；不承诺精确 A/V 同步。
4. **发送端 Ingress 三种模式，显式配置并标记指标，禁止静默切换：**
   - `passthrough`：外部已压缩 H.264/H.265 流解复用/解析 AU 后直送 LVP lane；不转码、时延最低；码率由源固定，不能按链路自适应/手动改码率，不适用于双路不同码率；
   - `decode-encode`：外部流解码一次 → 每 lane 独立编码器（码率/GOP/分辨率独立）→ 各 LVP lane；支持双路自适应/手动（ADR-0015）；需实测硬件编码资源/时延；
   - `capture`：本地相机/采集卡/文件直接每 lane 编码；为现有 `--source gst` 的扩展。
   - 必须正确处理 AU 边界、SPS/PPS/IDR、参数集重复、PTS/DTS 从源时间域映射到本端单调时钟；不得假设跨设备绝对时间。
5. **接收端 Sink/Egress：**
   - 标准互操作必须经 Egress 适配器：优先 MPEG-TS 重封装 H.264/H.265（低 CPU）后输出 SRT(MPEG-TS)/UDP 组播/HTTP-TS/RTSP；H.265 需确认目标播放器/协议兼容；
   - RTSP 服务与 RTMP/HTTP-FLV/HLS/WebRTC 桥接由成熟媒体组件承载（GStreamer RTSP Server、MediaMTX、SRS 等），不自行实现媒体服务器；
   - 默认仅重封装；仅目标协议/浏览器/码率/分辨率硬性要求时显式开启转码，并标记 `transcode_active=true` 及资源/延迟；
   - MPEG-TS over SRT 使用 GStreamer `mpegtsmux alignment=7` + 锁定 libsrt listener-sender 发送，不加载 GStreamer `srtsink` 插件（避免进程内 libsrt ABI/符号冲突）；客户端以 SRT caller 拉流；
   - 多客户端拉流在 Egress 层扇出；按 sink 独立有界队列与丢旧/断流策略，慢客户端不得反压 LVP 接收与其他 sink；对外拉流必须认证/TLS/访问控制，不得作为开放中继。
6. **时延与指标：** 固定区分 `ingress_latency_ms`、`transport_latency`（encode_done → decode_input_ready，口径不变）、`egress_latency_ms`；`glass_to_glass_latency` 覆盖全链路并注明部署形态/是否转码。网关模式总预算在 §4.2 中显式加入 ingress/egress 项，不得用嵌入式预算替代。
7. **错误与降级：** 源/协议错误、队列满、目标不可达必须显式计数/报错；禁止 passthrough↔decode-encode、重封装↔转码的静默切换；适配器失败不得伪装成网络丢帧。
8. **测试要求：** 新增 T24–T27 覆盖外部流 passthrough、decode-encode 双 lane、Egress 拉流与认证/多客户端、适配器失败边界；不得用未验证插件/硬件性能作为承诺。

## 当前实现与落地计划

- **已实现（2026-12-31）：**
  1. Phase 1 SDK：`include/lvp/media_adapter.hpp`（`MediaFrame`/`CompleteFrame`/`IFrameSource`/`IFrameSink`/`IEncoderControl`）、`LvpSender`（多 lane 嵌入 push、每 lane SRT/控制/预算/编码器命令、`waitForConnection`/`setBitrate`/`requestKeyframe`）、`LvpReceiver`（监听/回调/遥测/`setRemoteBitrate`/`requestKeyframe`）；
  2. 独立端 Ingress：`lvp_sender --ingest-mode passthrough|decode-encode|capture`；`decode-encode` 为单解码 + `tee` + 每 lane 编码器（`GstMultiEncodedSource`），passthrough 不转码且跳过编码器码率控制；指标输出 `ingest_mode`/`transcode_active`；
  3. 独立端 Egress：`lvp_receiver --egress`（支持 `protocol=udp`、`mpegts_udp`、`mpegts_srt` 或任意 `caps/pipeline`）；`mpegts_srt` 采用 `mpegtsmux alignment=7` + 锁定 libsrt listener-sender（`SrtListenerSender`），不在进程内加载 GStreamer `srtsink`，输出 `egress_configs/egress_pushes/egress_failures/bytes_sent`；`mpegts_srt`/`mpegts_udp`/任意 GstSink 均支持可选第二路音频 appsrc（`audio_codec=aac|opus` 或 `audio_caps=`，普通 GstSink 要求 mux 命名 `lvpmux`），顶层 `--sink gst` 支持 `--gst-audio-codec/--gst-audio-caps`；
  4. 测试：`sdk_tests`（含视频+Opus 同连接/Sink 路由与编码器命令串行化）、`phase1_tests`（含 `EncoderCommandQueue` 并发/失败/满队列单测）、`gateway_e2e`（VP8 passthrough/decode-encode/Egress UDP）、`gateway_codecs_e2e`（H.264/H.265 外部 RTP 流 passthrough、H.264 双 lane/H.265 decode-encode、MPEG-TS over UDP/SRT 拉流并校验 Annex-B NAL）、`audio_e2e`（视频 + AAC → LVP → MPEG-TS/SRT 与 UDP 拉流并离线分离 H.264/AAC 轨）、`rtsp_multiclient_e2e`（LVP → mpegts_udp 双轨 → `lvp_rtsp_server` → 4 并发视频+音频客户端+慢客户端冻结隔离）、`hardware_codec_matrix`（软件/硬件编解码器矩阵探测）；
  5. RTSP 服务：可选工具 `lvp_rtsp_server`（基于 GStreamer RTSP Server 库，`gst_rtsp_media_factory_set_shared(TRUE)`，从 LVP `mpegts_udp` 双轨 TS 拉流并输出 `pay0` H.264/`pay1` AAC；CMake 通过 `-DRTSP_SERVER_PREFIX=` 或系统库探测，未找到则跳过构建与测试）。
- **目标机插件安装与验证（2026-12-31）：**
  - 本机无 root 密码，无法执行系统级 `sudo apt-get install`；通过 `apt-get download` 获取 `gstreamer1.0-plugins-bad`、`gstreamer1.0-plugins-ugly`、`libgstreamer-plugins-bad1.0-0`、`libx264-163`、`libx265-199`、`libsrt1.4-gnutls`、`libsrtp2-1` 并解包到 `/tmp/lvp-deps/gst-extra`，用 `GST_PLUGIN_PATH`/`LD_LIBRARY_PATH` 加载；`tests/gateway_codecs_e2e.sh` 自动识别该路径；
  - 实测结果：H.264 external RTP → passthrough LVP → TS-UDP pull：62 帧、61102 字节、384 个起始码；H.265：62 帧、59763 字节、156 个起始码；H.264 TS-SRT pull：62 帧、60534 字节、378 个起始码；
  - 目标机有 root 时应直接执行：`sudo apt-get update && sudo apt-get install -y gstreamer1.0-plugins-bad gstreamer1.0-plugins-ugly gstreamer1.0-libav`（RTSP 另装 `gstreamer1.0-rtsp` 或 MediaMTX/SRS）；
  - **系统插件安装后复测（2026-12-31）：** `gstreamer1.0-plugins-bad/ugly/libav` 安装完成后 `ctest` **10/10 通过**；H.264/H.265 外部流 passthrough、decode-encode 与 MPEG-TS over UDP/SRT 拉流、音视频 e2e、RTSP 多客户端与硬件矩阵全部通过；
  - **进程内解码 ABI 边界（已由隔离进程解决）：** 系统 `libgstlibav.so` 经 `libavformat` 依赖 `libsrt-gnutls.so.1.4`，与 LVP 锁定的 `libsrt.so.1.5.7` 在同一进程加载 `avdec_h264/avdec_h265` 会因符号/ABI 冲突崩溃；`libde265dec` 本机版本独立运行即崩溃。`decode-encode` 现由独立进程 `lvp_gst_bridge` 运行 GStreamer 管线（不链接 libsrt，经管道二进制帧协议与 `GstMultiEncodedSource` 交互，命令带 seq+ack 回执，父进程停止带超时+SIGKILL 兜底）；已验证 H.264 双 lane/H.265 decode-encode 与 TS-UDP 拉流、H.265 TS-SRT 拉流；
  - **RTSP/多客户端/硬件矩阵目标机验证（2026-12-31，本机 x86_64 TCM75Q）：** 本地解包 GStreamer RTSP Server 库构建 `lvp_rtsp_server`，实测 4 并发视频客户端 + 音频客户端 + SIGSTOP 慢客户端：receiver 视频 152/音频 236 帧，4 个快客户端各 133823 字节，慢客户端冻结期间快客户端仍从 28~32KB 增长到 64~67KB，音频客户端 35499 字节，`egress_failures=0`；硬件矩阵探测：`x264enc/x265enc/vp8enc/openh264enc` 与 `avdec_h264/avdec_h265/openh264dec/vp8dec` PASS，NVIDIA/V4L2/VAAPI/OMX 硬件元素均 NOT_AVAILABLE（本机无 NVIDIA GPU/对应插件；有 `/dev/dri/renderD128` 但无 VAAPI 元素）。RTSP 认证/TLS/访问控制及 Jetson 硬件编解码实测仍待目标硬件与后续安全实现。

## 后果与限制

- LVP Core 保持精简稳定；新增协议支持通过适配器扩展，不修改帧封装/控制语义。
- 独立网关会增加进程跳数与 ingress/egress 时延，可能需解码/双路重编码，必须按目标硬件实测资源与 P95/P99；
- 音频访问单元传输与 MPEG-TS 音频轨已作为 V3.1 扩展支持（AAC/Opus）；精确 A/V 同步、音频转码与复杂协议（如低延迟 WebRTC 细节）仍不属当前范围，需单独立项；
- 双路 `decode-encode` 的硬件并发编码能力（Jetson 各型号）未实测前不得承诺性能；
- Egress 对外服务引入安全面：必须认证/TLS/访问控制，默认不对外暴露。

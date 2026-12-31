# LVP SDK 与独立收发端使用说明（ADR-0016）

## 1. 嵌入式 SDK（Embedded）

### 1.1 发送端嵌入

应用拥有采集/编码器，编码后按 lane 推送 `MediaFrame`；SDK 负责 SRT/帧门控/控制/预算/IDR 编排：

```cpp
#include "lvp/sdk_sender.hpp"

class MyEncoder : public lvp::IEncoderControl {
public:
    lvp::Result<void> setBitrate(lvp::StreamId sid, uint32_t bps) override; // 调整对应 lane 编码器
    lvp::Result<void> requestKeyframe(lvp::StreamId sid) override;          // 强制 IDR
};

MyEncoder enc;
lvp::SdkLaneConfig laneA{};
laneA.name = "A";
laneA.session_name = "gsA";
laneA.srt.remote_host = "10.0.0.2";
laneA.srt.remote_port = 9000;
laneA.control_port = 9100;
laneA.stream_id = 1;
laneA.adaptive = true;
laneA.min_bitrate_bps = 1'500'000;
laneA.max_bitrate_bps = 6'000'000;
laneA.encoder_control = &enc;
laneA.bind_device = "wlan0";

lvp::LvpSenderConfig cfg{};
cfg.lanes = {laneA /* , laneB ... */};
lvp::LvpSender sender;
sender.start(cfg);
sender.waitForConnection(3000);

lvp::MediaFrame f{};
f.keyframe = true;
f.codec = lvp::CodecType::H264;
f.pts_ns = pts_ns;
f.payload = access_unit_bytes;
sender.pushEncodedFrame("A", f);
// 运行时：sender.setBitrate("A", 2'000'000, false); sender.requestKeyframe("A");
// 退出：sender.stop();
```

### 1.2 接收端嵌入

```cpp
#include "lvp/sdk_receiver.hpp"

class MySink : public lvp::IFrameSink {
public:
    lvp::Result<void> onCompleteFrame(const lvp::CompleteFrame& frame) override {
        // 只收到完整且依赖链完整的访问单元；推给解码/显示/录像/AI
        return {};
    }
};

MySink sink;
lvp::LvpReceiverConfig rcfg{};
rcfg.media_port = 9000;
rcfg.control_port = 9100;
rcfg.session_name = "gsA";
rcfg.codec = lvp::CodecType::H264;
lvp::LvpReceiver recv;
recv.start(rcfg, &sink);
// 运行时：recv.setRemoteBitrate(0, 2'000'000); // 手动固定本 lane 码率
//         recv.setRemoteBitrate(1, 0);         // 恢复自适应
//         recv.requestKeyframe(1);             // 请求 IDR
// 退出：recv.stop();
```

## 2. 独立发送端（Standalone lvp_sender）

### 2.1 外部流 passthrough（已压缩 H.264/H.265/VP8，不转码）

```bash
# GStreamer 源管线文件（不含 appsink，程序自动追加）
cat > /tmp/ingest.gst <<'EOF'
rtspsrc location="rtsp://cam/stream" latency=100 ! rtph264depay ! h264parse ! video/x-h264,stream-format=byte-stream
EOF

lvp_sender --source gst --ingest-mode passthrough \
  --destination "name=gsA,host=10.10.1.2,media_port=19101,control_port=19201,session=gsA,gst_pipeline_file=/tmp/ingest.gst,adaptive=0,bitrate_bps=4000000"
```

- 不解码/不转码；码率由源编码器固定，不能用自适应/手动码率控制；
- 指标中 `ingest_mode=passthrough`、`transcode_active=false`；
- 需要 `h264parse/h265parse`（`gst-plugins-bad` 等插件）与对应 depayloader/解复用器。

### 2.2 外部流 decode-encode（解码一次 + 每 lane 重编码；支持双路自适应/手动）

```bash
lvp_sender --source gst --ingest-mode decode-encode \
  --ingest-pipeline 'rtspsrc location="rtsp://cam/stream" latency=100 ! rtph264depay ! h264parse ! avdec_h264' \
  --destination "name=gsA,host=10.10.1.2,media_port=19101,control_port=19201,session=gsA,gst_encoder=nvmpi_h264enc,gst_encoder_element=lvp0enc,gst_bitrate_property=bitrate,adaptive=1,min_bitrate_bps=1500000,max_bitrate_bps=6000000,bitrate_bps=4000000" \
  --destination "name=gsB,host=10.20.1.2,media_port=19101,control_port=19201,session=gsB,gst_encoder=nvmpi_h264enc,gst_encoder_element=lvp1enc,gst_bitrate_property=bitrate,adaptive=1,min_bitrate_bps=800000,max_bitrate_bps=4000000,bitrate_bps=2500000"
```

- 程序构建 `<ingest-pipeline> ! videoconvert ! tee name=lvptee lvptee. ! queue ! <gst_encoder> name=lvpNenc ! appsink name=lvpNsink ...`（单次解码，多路编码）；
- 测试可用 VP8 替代 H.264/265：
  `--ingest-pipeline 'udpsrc port=32201 caps="application/x-rtp,media=video,encoding-name=VP8,payload=96,clock-rate=90000" ! rtpvp8depay ! vp8dec'` + `gst_encoder=vp8enc deadline=1 keyframe-max-dist=10`；
- 指标 `ingest_mode=decode-encode`、`transcode_active=true`；每 lane 独立编码码率/自适应/手动调整（包括接收端 `--stdin-control` 发 `bitrate`/`auto`）。

### 2.3 本地采集（capture）

`--source gst` 且不指定 `--ingest-mode`（默认 capture）；每 lane 独立 `gst_pipeline_file`，行为与之前双路采集编码一致。

## 3. 独立接收端与 Egress 对外拉流

`lvp_receiver --egress` 支持重复多个 sink；规格使用 `;` 分隔（`caps`/`pipeline` 内可含逗号与空格）：

```bash
# UDP 输出（当前环境可直接验证的拉流路径；payload 为完整帧）
lvp_receiver --session-name gsA --media-port 19101 --control-port 19201 \
  --codec vp8 \
  --egress "name=udp1;protocol=udp;codec=vp8;host=127.0.0.1;port=5000"

# MPEG-TS over UDP（需要目标机安装 mpegtsmux；当前测试机缺失）
lvp_receiver ... --codec h264 \
  --egress "name=tsudp;protocol=mpegts_udp;codec=h264;host=127.0.0.1;port=5000"

# MPEG-TS over SRT（使用 mpegtsmux + 锁定 libsrt listener，不加载 GStreamer srtsink）
# 客户端以 SRT caller 拉流，例如：
#   gst-launch-1.0 srtsrc uri="srt://127.0.0.1:5000" mode=caller ! tsdemux ! h264parse ! fakesink
lvp_receiver ... --codec h264 \
  --egress "name=tssrt;protocol=mpegts_srt;codec=h264;host=127.0.0.1;port=5000;latency_ms=60"

# 任意 GStreamer sink 管线（例如接 GStreamer RTSP Server/MediaMTX 路径）
lvp_receiver ... \
  --egress "name=custom;caps=video/x-h264,stream-format=byte-stream,alignment=au;pipeline=filesink location=/tmp/out.h264"

# 也可继续用现有 --sink gst --gst-caps ... --gst-pipeline ... / --output-dir
```

- 接收端 summary 输出 `egress_configs/egress_pushes/egress_failures` 与每路 egress 明细；
- 慢客户端/多客户端扇出/认证/TLS 需承载组件配合；当前 GStreamer sink 预设未内建认证，不作为开放中继；
- 标准互操作约束：LVP 私有封装标准客户端不能直解，必须经 Egress 重封装/转码；音频能力见 §3.3（AAC/Opus 访问单元与 MPEG-TS 音频轨）。

### 3.3 音频（AAC / Opus）

LVP V3.1 将音频作为独立访问单元复用同一条 SRT 连接/控制会话：

- **线协议：** 延续 LVP 帧头 v1，使用保留的 `flags bit3` 音频标志（`kFlagAudio=0x08`，旧视频帧字节不变）；音频使用独立 `stream_id`（默认 2），`FrameAssembler` 按 `(stream_id, frame_id)` 分别重组/去重/过期；音频访问单元不参与视频依赖链，不触发/不破坏视频 IDR 门控。
- **SDK：** `MediaFrame{kind=MediaKind::Audio, stream_id=StreamId(2), codec=CodecType::OPUS/AAC, keyframe=true, is_reference=false, sample_rate=48000, channels=1}` 推入与视频相同的 lane；接收端 `LvpReceiverConfig.audio_codec/audio_sample_rate/audio_channels` 决定 `CompleteFrame` 元数据，`setAudioSink()` 可注册独立音频回调（未设置时音频完整帧送主 sink，`CompleteFrame.kind==Audio`）。统计增加 `video_frames_completed/audio_frames_completed`。
- **独立端：** `lvp_sender` 增加 `--audio-pipeline` / `--audio-pipeline-file`（或 destination KV `audio_pipeline_file/audio_codec/audio_stream_id/audio_sample_rate/audio_channels`），当前为音频 passthrough（不转码），同一 lane worker 与视频共用一条 SRT 发送；`lvp_receiver` 的 `mpegts_srt`、`mpegts_udp` 及任意 GstSink Egress 均通过 `audio_codec=aac|opus`（或 `audio_caps=` 覆盖）启用第二路音频 appsrc，AAC 自动生成 AudioSpecificConfig（默认 48kHz 单声道 `0x1188`）；普通 GstSink 音频模式要求管线内 mux 元素命名为 `lvpmux`（`mpegts_udp` 自动生成），顶层 `--sink gst` 可用 `--gst-audio-codec`/`--gst-audio-caps`。
- **编码器命令队列（ADR-0002）：** 新增核心组件 `EncoderCommandQueue`（`include/lvp/encoder_command_queue.hpp`、`src/encoder_command_queue.cpp`）：有界队列 + 独立单工作线程串行执行 `SetBitrate/RequestKeyframe`，每条命令返回 `EncoderCommandReceipt`（seq/ok/error/applied_ns/apply_latency_ns），支持 `submitAsync`/`submitSync`/`waitReceipt` 与 `submitted/applied/failed/rejected/timeouts/max_apply_latency_ns` 统计。`GstEncodedSource`、`GstMultiEncodedSource`（每 lane 一条队列，隔离桥经管道 ack 回传生效回执）及 SDK `IEncoderControl` 均改由该队列执行；SDK 统计新增 `encoder_commands_applied`/`encoder_command_max_latency_ns`。
- **同步边界：** Egress 中视频/音频 PTS 均取接收端完整帧时间，未实现源时间戳/lip-sync 补偿，不承诺精确 A/V 同步。

示例（视频 RTP passthrough + AAC 音频，MPEG-TS/SRT 拉流）：

```bash
# 音频管线写入文件，避免 caps 逗号/引号被 KV 解析拆分
cat >audio.gst <<'EOF'
audiotestsrc is-live=true wave=sine ! audio/x-raw,rate=48000,channels=1 ! voaacenc bitrate=64000 ! aacparse
EOF
lvp_receiver --session-name avA --media-port 34611 --control-port 34612 --codec h264 --audio-codec aac \
  --egress "name=tsav;protocol=mpegts_srt;codec=h264;host=127.0.0.1;port=34631;audio_codec=aac"
lvp_sender --source gst --ingest-mode passthrough \
  --audio-pipeline-file audio.gst --audio-codec aac --audio-stream-id 2 \
  --destination "name=avA,host=127.0.0.1,media_port=34611,control_port=34612,session=avA,gst_pipeline_file=video.gst,audio_codec=aac,audio_stream_id=2"
```

## 4. 自动化测试

```bash
cd /tmp/lvp-build && ctest --output-on-failure
# 10 项：phase0_tests、phase1_tests、plan_b_e2e、plan_a_e2e、sdk_tests、gateway_e2e、gateway_codecs_e2e、
#        audio_e2e（SRT+UDP）、rtsp_multiclient_e2e、hardware_codec_matrix
```

RTSP 服务（可选，需 GStreamer RTSP Server 库/头文件）：

```bash
# 无 root 时可 apt-get download 解包 libgstrtspserver-1.0-0/-dev 到本地前缀并配置
cmake -S . -B /tmp/lvp-build -G Ninja -DSRT_PREFIX=/tmp/lvp-deps/prefix \
  -DOPENSSL_PREFIX=/tmp/lvp-deps/prefix -DGSTREAMER_ROOT=/tmp/lvp-deps/sysroot/usr \
  -DRTSP_SERVER_PREFIX=/tmp/lvp-deps/rtsp/usr
# 接收端先以 mpegts_udp 输出音视频 TS，再由 lvp_rtsp_server 拉取并对外提供 RTSP
lvp_receiver --session-name rtA --media-port 35211 --control-port 35212 --codec h264 --audio-codec aac \
  --egress "name=tsav;protocol=mpegts_udp;codec=h264;host=127.0.0.1;port=35231;audio_codec=aac"
lvp_rtsp_server --rtsp-port 35354 --ts-port 35231 --mount /lvp --audio
# 客户端：gst-launch-1.0 rtspsrc location=rtsp://127.0.0.1:35354/lvp protocols=tcp ! rtph264depay ! ...
```

`gateway_e2e` 实测（VP8 外部流）：

- Phase A passthrough：外部 RTP VP8 → LVP → 接收端：sender=62、receiver=62、`transcode_active=false`；
- Phase B decode-encode：外部 RTP VP8 解码一次 → 双 lane vp8enc：62/62 帧，目标码率 800k/400k，`transcode_active=true`；
- Phase C Egress：接收端完整帧 61 → Egress UDP 61 个报文/61000 字节，首包前缀与发送端载荷一致。

`gateway_codecs_e2e` 实测（H.264/H.265 外部流 + decode-encode + MPEG-TS 拉流）：

- H.264 external RTP → passthrough → MPEG-TS UDP 拉流：sender=62、receiver=62、egress_pushes=62；`tsdemux ! h264parse` 还原 61102 字节、384 个 Annex-B 起始码；
- H.265 external RTP → passthrough → MPEG-TS UDP 拉流：sender=62、receiver=62；还原 59763 字节、156 个起始码；
- H.264 → MPEG-TS over SRT 拉流：`srtsrc mode=caller ! tsdemux ! h264parse` 还原 60534 字节、378 个起始码；`egress_failures=0`、`bytes_sent=78960`；
- H.264 decode-encode（独立进程桥 `lvp_gst_bridge`，`avdec_h264` 解码一次 → 双 lane `x264enc` 800k/400k）：两接收端各 56/56 帧、`transcode_active=true`、`bitrate_apply_failures=0`，TS-UDP 拉流还原 56286 字节/354 起始码；
- H.265 decode-encode（`avdec_h265` → `x265enc` 600k）：55/55 帧、TS-UDP 拉流还原 56024 字节/122 起始码；
- H.265 → MPEG-TS over SRT 拉流：`srtsrc` 拉流还原 60647 字节/152 起始码。

`audio_e2e` 实测（视频 RTP passthrough + AAC 音频 → MPEG-TS over SRT）：

- sender 视频 62 帧、音频 95 帧；receiver `video_frames_completed=62`、`audio_frames_completed=95`、`parse_errors=0`、egress `audio_failures=0`；SRT TS 拉流 113176 字节；
- 离线 `tsdemux` 分离验证：H.264 61740 字节/392 起始码，AAC 15872 字节；`sdk_tests` 新增音视频同连接测试（视频 15 帧 + Opus 10 帧，音/视频 sink 独立路由、stream_id/codec 校验）；
- Opus 语音轨在 `mpegts_srt` Egress 亦经手工验证：视频 62 帧 + 音频 101 帧，SRT 拉流 TS 97384 字节，离线 `tsdemux ! opusdec ! wavenc` 还原 190136 字节 WAV（`channel-mapping-family=0`）；
- `audio_e2e` 同时覆盖 `mpegts_udp` 音频轨：sender 视频 62 / 音频 95；receiver 视频 62 / 音频 95；UDP 捕获 TS 113176 字节，离线分离 H.264 61740 字节（392 起始码）、AAC 15872 字节。

`rtsp_multiclient_e2e` 实测（本机目标机 x86_64 TCM75Q，GStreamer RTSP Server 1.20 本地解包）：

- 视频 H.264 + AAC 经 LVP → `mpegts_udp`（音视频双轨）→ `lvp_rtsp_server`（shared media）→ RTSP；
- 4 个并发视频客户端 + 1 个音频客户端 + 1 个被 SIGSTOP 冻结的慢客户端：sender 152 帧、receiver 视频 152 / 音频 236，`egress_failures=0`/`audio_failures=0`；
- 4 个视频客户端各收到 133823 字节；慢客户端冻结期间 4 个快客户端文件仍从 28822~32591 字节增长到 64919~67286 字节；音频客户端 35499 字节；验证 shared media 扇出与慢客户端隔离。

`hardware_codec_matrix` 实测（本机 x86_64 TCM75Q：无 NVIDIA GPU，有 `/dev/dri/card1`/`renderD128` 但无 VAAPI 插件）：

- 软件编码器：`x264enc`、`x265enc`、`vp8enc`、`openh264enc` PASS；软件解码器：`avdec_h264`、`avdec_h265`、`openh264dec`、`vp8dec` PASS；
- 硬件候选 `nvv4l2h264enc/nvv4l2h265enc/nvh264enc/nvh265enc/v4l2h264enc/v4l2h265enc/vaapih264enc/vaapih265enc/omxh264enc/omxh265enc` 与对应解码器均 `NOT_AVAILABLE (element missing)`；脚本已按平台自动探测，Jetson/NVIDIA 目标机安装对应插件后可直接复跑同一矩阵并报告实际硬件编解码结果。

## 5. 目标机插件安装与环境

目标机有 root 权限时：

```bash
sudo apt-get update
sudo apt-get install -y gstreamer1.0-plugins-bad gstreamer1.0-plugins-ugly gstreamer1.0-libav
# 可选 RTSP/媒体服务器：gstreamer1.0-rtsp、MediaMTX/SRS
```

当前验证机无 root 密码，采用本地解包安装（不修改系统目录）：

```bash
mkdir -p /tmp/lvp-gst-debs /tmp/lvp-deps/gst-extra
cd /tmp/lvp-gst-debs
for p in gstreamer1.0-plugins-bad libgstreamer-plugins-bad1.0-0 \
         gstreamer1.0-plugins-ugly libx264-163 libx265-199 \
         libsrt1.4-gnutls libsrtp2-1 gstreamer1.0-libav; do
  apt-get download "$p"
done
for f in /tmp/lvp-gst-debs/*.deb; do dpkg-deb -x "$f" /tmp/lvp-deps/gst-extra; done
export GST_PLUGIN_PATH=/tmp/lvp-deps/gst-extra/usr/lib/x86_64-linux-gnu/gstreamer-1.0
export LD_LIBRARY_PATH=/tmp/lvp-deps/gst-extra/usr/lib/x86_64-linux-gnu
```

- `gateway_codecs_e2e.sh` 在本机缺少系统插件时会自动使用 `/tmp/lvp-deps/gst-extra`；目标机安装系统插件后自动使用系统插件；都缺少时脚本显式输出 SKIP 并返回 0；
- **系统插件安装后实测（2026-12-31）：** `sudo apt-get install gstreamer1.0-plugins-bad gstreamer1.0-plugins-ugly gstreamer1.0-libav` 完成后，`h264parse/h265parse/mpegtsmux/tsdemux/x264enc/x265enc/avdec_h264/avdec_h265/srtsrc` 均可加载；`ctest` **10/10 通过**（含 H.264/H.265 passthrough、decode-encode、TS UDP/SRT 拉流、音频 SRT+UDP、RTSP 多客户端/慢客户端与硬件编码器矩阵探测）。
- **ABI 边界与隔离进程方案（已解决）：** 系统 `libgstlibav.so` 依赖 `libavformat` → `libsrt-gnutls.so.1.4`，而 LVP 锁定链接 `libsrt.so.1.5.7`；在同一进程加载 `avdec_h264/avdec_h265` 会因 libsrt 符号/ABI 冲突崩溃。`libde265dec` 在本机 GStreamer 版本中独立运行即崩溃。`openh264dec` 对 UDP RTP H.264 AVCC 输入协商失败（`not-negotiated`）。
  - 编码器命令现全部经 `EncoderCommandQueue` 串行执行并等待生效回执；隔离桥模式下父进程经管道命令 seq + 子进程 ack 记录（lane=0xFFFFFFFF）确认实际生效，不再只确认写入；单元测试覆盖并发提交串行化、失败回执、队列满拒绝、回执超时。
  - RTSP 服务使用本地解包的 `libgstrtspserver-1.0.so.0`（`BUILD_RPATH` 指向解包目录），不修改系统库；未安装 RTSP Server 开发/运行库的机器会跳过 `lvp_rtsp_server` 构建与 RTSP 测试。认证/TLS/访问控制尚未在 RTSP helper 中启用，生产部署前必须补齐。
  - H.264/H.265 `decode-encode` 现由独立进程桥 `lvp_gst_bridge` 执行完整 GStreamer 管线（源码 `tools/lvp_gst_bridge.cpp`，`lvp_gst` 不链接 libsrt；`GstMultiEncodedSource` 经管道二进制协议收发帧/码率/IDR 命令），LVP 主进程保持锁定 libsrt 干净；父进程 `stop()` 带 1s 超时后 SIGKILL 兜底，避免 GStreamer 关闭卡死；
  - 已验证 `avdec_h264`/`avdec_h265` + `x264enc`/`x265enc` 双 lane decode-encode（见上节指标），VP8 decode-encode 进程内路径仍保留；
  - `mpegts_srt` Egress 不加载 GStreamer `srtsink`，同样避免了该冲突；客户端可用 `srtsrc`/ffmpeg 以 SRT caller 拉流。

# LVP Plan B（Sender → Relay → N×Receiver）使用与验收说明

**对应设计：** `design-v2.md` V3.0 §10.7  
**交付版本：** Phase 1 垂直切片（Controller/SDK + 三个可执行程序）  
**日期：** 2026-12-31

---

## 1. 已交付的程序

| 程序 | 角色 | 关键能力 |
|---|---|---|
| `lvp_sender` | 机载发送端 | 合成源或 GStreamer 编码源；`send_by` 帧门控；24B 帧头分片；非阻塞 SRT；SRT 统计驱动的预算/码率控制；接收 IDR 请求；控制通道 Keepalive |
| `lvp_relay` | 地面/边缘 Relay | 上游单会话 `StreamReceiver` 重组；向 N 个下游独立 `StreamSender` 扇出；每路有界丢帧队列与依赖断裂检测；聚合下游 IDR 并限速转上游；下游重连 |
| `lvp_receiver` | 地面接收端 | 监听 SRT 并接受；完整帧/依赖门控；不完整帧请求 IDR；周期 `FrameReport`；可选 GStreamer 解码管线或输出目录落盘 |
| `liblvp_sdk` | SDK 静态库 | 帧头/重组/Deadline/预算、`ControlEndpoint`（TestKey AES-256-GCM）、`StreamSender`/`StreamReceiver` |
| `liblvp_gst`（可选） | GStreamer 适配 | `GstEncodedSource`（appsink 拉取编码帧、关键帧识别、码率属性、force-key-unit）与 `GstFrameSink`（appsrc 推帧） |

**SDK 方向性：** SRT 连接与控制/遥测通道双向；单条媒体流单向。全双工视频可在两端同时运行 Sender 与 Receiver（各自独立会话/连接）。

## 2. 构建

依赖：

- **libsrt 1.5.7**（`ENABLE_BONDING=ON`、`ENABLE_ENCRYPTION=ON`；前缀需包含 `include/srt/srt.h` 与 `lib/libsrt.so`）
- **OpenSSL** 开发头文件与 `libcrypto`（控制通道 TestKey AES-256-GCM）
- **GStreamer 1.20 开发头文件**（可选，`gstreamer-1.0`、`gstreamer-app/video-1.0`、`glib-2.0`）；未找到时自动关闭 GStreamer 适配，其余功能仍可构建

本地联调环境（无系统 dev 包时曾用）：

```bash
# 本地前缀由 /tmp/lvp-deps 提供（libsrt 源码构建 + 解压的 OpenSSL/GStreamer 开发头）
cmake -S /home/cheese/project/lvp -B /tmp/lvp-build -G Ninja \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DSRT_PREFIX=/tmp/lvp-deps/prefix \
  -DOPENSSL_PREFIX=/tmp/lvp-deps/prefix \
  -DGSTREAMER_ROOT=/tmp/lvp-deps/sysroot/usr
cmake --build /tmp/lvp-build -j
cd /tmp/lvp-build && ctest --output-on-failure
```

正常 Ubuntu/Jetson 环境安装 `libsrt`、`libssl-dev`、`libgstreamer1.0-dev`、`libgstreamer-plugins-base1.0-dev` 后，CMake 通过默认路径即可查找到依赖（可省略对应前缀参数）。

## 3. 运行：Synthetic 一对二（可立即验证）

```bash
# 1) 两个接收端先监听（端口示例：19101/19201、19102/19202）
lvp_receiver --session-name r1 --media-port 19101 --control-port 19201 \
  --latency-ms 40 --assembly-window-ms 80 --stats-interval-ms 1000
lvp_receiver --session-name r2 --media-port 19102 --control-port 19202 \
  --latency-ms 40 --assembly-window-ms 80 --stats-interval-ms 1000

# 2) Relay：上游监听 19000/19100，下游主动连接 r1/r2
lvp_relay --upstream-media-port 19000 --upstream-control-port 19100 \
  --upstream-session uav-1 --upstream-latency-ms 40 \
  --downstream "name=r1,host=127.0.0.1,media_port=19101,control_port=19201,session=r1,latency_ms=40,maxbw_bps=6000000,payload_size=1316" \
  --downstream "name=r2,host=127.0.0.1,media_port=19102,control_port=19202,session=r2,latency_ms=40,maxbw_bps=6000000,payload_size=1316"

# 3) 发送端：连接 Relay 上游
lvp_sender --relay-host 127.0.0.1 --relay-media-port 19000 --relay-control-port 19100 \
  --session-name uav-1 --fps 30 --bitrate-bps 4000000 --min-bitrate-bps 1500000 \
  --max-bitrate-bps 6000000 --gop-frames 30 --budget-ms 120 --latency-ms 40 \
  --maxbw-bps 6000000 --payload-size 1316
```

一键自动化验收（已在 CTest 中注册为 `plan_b_e2e`）：

```bash
cd /tmp/lvp-build && ctest --output-on-failure -R plan_b_e2e
# 或：/home/cheese/project/lvp/tests/plan_b_e2e.sh /tmp/lvp-build
```

实测（无损环回 5s，4Mbps/30fps）：`sender frames_sent=151`，`relay upstream completed=151`，`r1=151`，`r2=151`，两路 `queue_drops=0`、`send_drops=0`。

## 4. 运行：GStreamer 编码/解码链路（vp8 示例；H.264 使用对应编码管线）

发送端（`--source gst`，`appsink` 由程序追加；编码元素名 `lvpenc` 用于运行时码率调整）：

```bash
lvp_sender --relay-host 127.0.0.1 --relay-media-port 19000 --relay-control-port 19100 \
  --session-name uav-gst \
  --bitrate-bps 2000000 --min-bitrate-bps 600000 --max-bitrate-bps 3000000 \
  --budget-ms 150 --latency-ms 40 --maxbw-bps 5000000 \
  --source gst \
  --gst-pipeline "videotestsrc is-live=true pattern=ball ! video/x-raw,width=640,height=360,framerate=30/1 ! vp8enc deadline=1 target-bitrate=2000000 name=lvpenc" \
  --gst-encoder-element lvpenc --gst-bitrate-property target-bitrate --gst-bitrate-scale 1.0
```

接收端（`--sink gst`，`appsrc` 按配置 caps 推入完整帧）：

```bash
lvp_receiver --session-name r1 --media-port 19101 --control-port 19201 \
  --latency-ms 40 --assembly-window-ms 120 \
  --sink gst --gst-caps "video/x-vp8" --gst-pipeline "vp8dec ! videoconvert ! fakesink sync=false"
```

说明：

- `--gst-bitrate-property` / `--gst-bitrate-scale` 适配不同编码器的属性单位：`vp8enc` 的 `target-bitrate` 是 bit/s（scale 1.0）；x264enc 等为 kbps（scale 0.001）；NVIDIA `nvv4l2h264enc` 等按实际属性单位配置。
- 关键帧识别使用 GStreamer `DELTA_UNIT` 标志（codec 通用）；IDR 请求通过 downstream force-key-unit 事件发送给编码元素，若元素不支持则记录 `idr_request_failures`，不会伪造成功。
- 实测（vp8 640×360，5s）：152 帧完成，Relay 扇出 152/152，接收端 152 帧、无丢帧/解析错误；`setBitrate` 随预算变化生效。

## 5. 关键行为与统计

- **帧门控：** `send_by = deadline - latency - receiver_reserve - safety`，过期帧在进入 SRT 前丢弃；发送端/Relay 参考帧丢弃后进入依赖断裂，直到关键帧恢复，并触发 IDR 请求。
- **预算控制：** `BudgetController` 只用 SRT 统计（丢包/重传/发送缓冲趋势）调整目标码率，带 20% 降 / 10% 升、500ms 最小间隔、2s 稳定窗口；GStreamer 源通过编码元素属性执行并记录失败。
- **控制通道：** UDP 48B 头 + AES-256-GCM（TestKey 模式，按 `session-name` 派生会话 ID/方向密钥，1024 位计数器滑窗防重放）；消息为 Keepalive / FrameReport / IdrRequest。
- **输出：** 各进程周期性 stdout 输出单行 JSON（`role`、帧率/码率、丢弃、SRT 统计、控制收包、下游扇出统计等），结束时输出 `event:"summary"`。
- **实测弱网（netem delay 10ms loss 3%，10s 场景）：** 发送端目标码率由 4Mbps 降到 1.5Mbps（预算 5 次调整）；Relay 上游 147/151 完整，转发 12 次 IDR；r1 完成 138 帧/不完整 9，r2 完成 142 帧/不完整 5，两路各自发送 IDR 请求恢复。

## 6. 当前边界与后续项

1. **媒体：** Synthetic 源是确定性测试载荷（非真实码流）；真实视频需使用 GStreamer 管线（本机已验证 vp8；Jetson H.264/H.265 需现场验证编码器属性、force-key-unit 与硬件插件）。
2. **安全：** 控制通道为实验室 TestKey；SRT 默认 AES-CTR 无 GCM 完整性，生产身份/前向保密/密钥轮换需按 ADR-0004 落地（WireGuard 或控制面认证 + GCM 评估）。
3. **一对多能力边界：** Relay 为同码率扇出，不做转码/每接收端独立码率；不做网络层组播；接收端须在 Relay 可达的 UDP 网络监听（NAT 场景需 WireGuard 隧道或端口映射）。
4. **组播/聚合多路径：** 不在本实现内；多路径聚合与逐帧动态 Deadline 仍需 Phase 7 的受控研究门槛。
5. **状态持久/指标导出：** 当前为单行 JSONL 打点；Prometheus、结构化日志落盘、24h soak 在 Phase 6 前补齐。

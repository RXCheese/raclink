# LVP / raclink

LVP 是面向无人机/低空链路的视频传输实验工程，提供 **LVP over SRT** 传输栈、控制通道、GStreamer 媒体适配、RTSP/MPEG-TS 出口，以及原生 **WebRTC peer**（H.264/H.265、DataChannel、NACK/RTX/ULPFEC）。

## 能力概览

- **LVP over SRT**：帧分片/重组、控制通道（码率/IDR 请求/Keepalive）、多目的地 fan-out、中继 relay、延迟统计。
- **GStreamer 媒体路径**：外部流 ingest（passthrough / decode-encode）、多路编码、AAC/Opus 音频复用、MPEG-TS/SRT/UDP/RTSP 出口。
- **原生 WebRTC peer**：`webrtcbin` 双端收发器、H.264/H.265、TCP 行协议 SDP/ICE 信令、DataChannel PING/PONG、NACK + RTX + ULPFEC、帧内时间戳延迟测量与质量校验。
- **弱网验证**：`LD_PRELOAD` 出站确定性丢包/延迟注入、WebRTC baseline/完整 profile 对比、SRT 与 WebRTC 对比脚本。
- **Gate B 抓包验证**：RTCP PLI/FIR/NACK 与发送端 IDR/forced-keyframe 行为的自动化验证。
- **原生 RTP 最小可控路径**：H.264 + UDP RTP + LVP 加密控制通道（不含 ICE/DTLS/NACK/FEC），用于验证 GDR 刷新与可控 IDR 请求闭环。

## 依赖

Ubuntu 22.04 参考安装命令：

```bash
sudo apt update
sudo apt install -y build-essential cmake ninja-build pkg-config \
  libssl-dev \
  libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev libgstreamer-plugins-bad1.0-dev \
  gstreamer1.0-tools gstreamer1.0-nice \
  gstreamer1.0-plugins-base gstreamer1.0-plugins-good \
  gstreamer1.0-plugins-bad gstreamer1.0-plugins-ugly gstreamer1.0-libav \
  libgstrtspserver-1.0-dev
```

另需 **libsrt** 开发文件。如果不在系统默认路径，通过 `SRT_PREFIX` 指定；OpenSSL 非系统路径时通过 `OPENSSL_PREFIX` 指定。

GTK/WebRTC 快速自检：

```bash
pkg-config --modversion gstreamer-webrtc-1.0
gst-inspect-1.0 nicesrc >/dev/null && echo nicesrc-ok
gst-inspect-1.0 webrtcbin >/dev/null && echo webrtcbin-ok
```

## 构建

仓库使用 `build/` 目录存放全部编译产物（已加入 `.gitignore`，不入库）。

```bash
cmake -S . -B build -G Ninja \
  -DSRT_PREFIX=/tmp/lvp-deps/prefix \
  -DOPENSSL_PREFIX=/tmp/lvp-deps/prefix
cmake --build build -j
```

如果 libsrt 与 OpenSSL 已安装到系统默认路径，可省略两个 `*_PREFIX` 参数：

```bash
cmake -S . -B build -G Ninja
cmake --build build -j
```

### 构建产物位置

所有 SDK 与可执行文件均在 `build/` 下：

| 产物 | 说明 |
|---|---|
| `build/liblvp_core.a` | 核心库（时钟、缓冲、帧头/重组、码率控制、链路感知控制器） |
| `build/liblvp_srt.a` | SRT 传输库 |
| `build/liblvp_sdk.a` | LVP SDK（控制通道、发送/接收器、SDK 封装） |
| `build/liblvp_gst.a` | GStreamer 媒体适配库（启用 GStreamer 时生成） |
| `build/lvp_sender` | LVP/SRT 发送端（合成源或 GStreamer ingest） |
| `build/lvp_receiver` | LVP/SRT 接收端（GStreamer sink/MPEG-TS/RTSP 出口） |
| `build/lvp_relay` | LVP 中继/多路 fan-out |
| `build/lvp_rtsp_server` | RTSP 出口辅助程序 |
| `build/lvp_webrtc_peer` | 原生 WebRTC 双端 peer（`--role sender|receiver`） |
| `build/lvp_rtp_peer` | 最小可控原生 RTP peer（H.264 + UDP + LVP 控制通道 IDR） |
| `build/lvp_webrtc_probe` | WebRTC/GStreamer 能力探针 |
| `build/lvp_gst_bridge` | decode-encode 隔离桥 |
| `build/lvp_srt_probe` / `build/lvp_srt_spike` | SRT 能力与基线工具 |
| `build/liblvp_udp_impair.so` | 测试用出站丢包/延迟注入库 |

公共头文件位于 `include/lvp/`。

## 测试

```bash
ctest --test-dir build --output-on-failure
```

覆盖单元测试、Plan A/Plan B E2E、SDK、WebRTC 收发与弱网恢复、Gate B RTCP 验证、网关外部流 ingest/egress、音频、RTSP 多客户端和硬件编码器矩阵。

常用独立脚本：

```bash
# WebRTC 收发 + NACK/RTX/FEC 弱网对比
bash tests/webrtc_e2e.sh build build

# SRT 与 WebRTC 在弱网下的延迟/恢复对比
bash tests/srt_vs_webrtc_weak.sh build build

# Gate B：RTCP PLI/FIR 抓包与 webrtcbin 可控性验证
bash tests/gateb_pli_fir_e2e.sh build build

# 原生 RTP 最小可控路径：IDR/GDR/手动 IDR/QoE IDR 闭环
bash tests/native_rtp_e2e.sh build build

# GDR 收益对比：帧大小峰值、延迟、质量、弱网恢复与 IDR 回退
bash tests/gdr_benefit_e2e.sh build build

# GDR 刷新周期扫描：10/15/30 帧在 clean/10%/20% 丢包下的权衡
bash tests/gdr_period_scan_e2e.sh build build

# 自适应传输：反馈/无线电指标 -> MediaController -> 码率/fps/分辨率
bash tests/adaptive_transport_e2e.sh build build

# DTLS-SRTP 安全传输 + 证书指纹身份校验（GDR over DTLS-SRTP）
bash tests/dtls_srtp_e2e.sh build
```

## WebRTC peer 快速运行

```bash
# 终端 1：接收端
./build/lvp_webrtc_peer --role receiver --signal-host 127.0.0.1 --signal-port 39000 \
  --codec h265 --width 320 --height 180 --fps 30 --duration-s 8 \
  --nack --fec --fec-percentage 50 --latency-ms 100

# 终端 2：发送端
./build/lvp_webrtc_peer --role sender --signal-port 39000 \
  --codec h265 --width 320 --height 180 --fps 30 --bitrate-kbps 800 --duration-s 5 \
  --nack --fec --fec-percentage 50 --latency-ms 100
```

常用参数：

- `--codec h264|h265`
- `--key-int-max N`、`--bitrate-kbps N`、`--fps N`
- `--nack/--no-nack`、`--fec/--no-fec`、`--fec-percentage N`
- `--latency-ms N`、`--duration-s N`
- `--connected-marker PATH`：连接建立后写标记文件，用于弱网触发
- `--request-keyframes-ms M1,M2`：接收端 Gate B 测试钩子（发送上游 keyframe 请求）

## 原生 RTP 最小可控路径

`lvp_rtp_peer` 用于验证 GDR 与可控 IDR，不承担浏览器/标准 WebRTC 互操作：

- H.264 + UDP RTP（`x264enc` / `rtph264pay` / `rtpjitterbuffer` / `rtph264depay` / `avdec_h264`）；
- 不含 ICE/DTLS/SRTP、NACK/RTX/FEC，仅用于本机/私有链路闭环；
- 接收端通过现有加密 `ControlEndpoint` 发送 `IdrRequest`（手动测试或 QoE 损坏触发）；
- 发送端收到请求后向编码器发 `force-key-unit` 事件；没有 `webrtcbin` 自动 PLI→IDR 干扰；
- 支持 `--refresh-mode idr|gdr`：GDR 模式下 x264enc 使用 `intra-refresh=true`，输出 `idr_frames` 与 `recovery_point_frames` 供对比。

快速运行：

```bash
# 终端 1：接收端
./build/lvp_rtp_peer --role receiver --rtp-port 41000 --control-port 41002 \
  --peer-control-host 127.0.0.1 --peer-control-port 41001 --duration-s 8 --latency-ms 100

# 终端 2：发送端
./build/lvp_rtp_peer --role sender --rtp-port 41000 --control-port 41001 \
  --width 320 --height 180 --fps 30 --bitrate-kbps 800 --key-int-max 30 --duration-s 5
```

`tests/native_rtp_e2e.sh` 覆盖：IDR 基线、GDR 无周期 IDR（首帧 IDR + recovery point SEI）、手动 IDR 请求闭环、20% 丢包下 QoE 自动 IDR 与关闭 QoE 的对照。

`tests/gdr_benefit_e2e.sh` 进一步对比 IDR 与 GDR 在干净/10% 丢包/20% 丢包、QoE-IDR 开/关以及手动 IDR 回退下的帧大小峰值、延迟与有效帧率，并输出 `GDR_S1`~`GDR_S5` 判定和 `GDR_BENEFIT_VERDICT`。

### 自适应传输与 QoS（`--adaptive`）

`lvp_rtp_peer --adaptive` 在原生 RTP 路径上启用了独立的适配层：

- **反馈**：接收端通过加密 `ControlEndpoint` 每 200ms 发送 `TransportFeedback`（丢包/抖动/队列时延/接收码率），控制面核心同时提供 RTCP RR 编解码。
- **MediaController**：合并反馈与无线电链路指标（`--radio-loss/--radio-snr-db/--radio-rtt-ms/--radio-bandwidth-kbps` 等）输出媒体预算：
  - 动态码率：运行时设置 `x264enc bitrate`，并受带宽估计 × 0.8 约束；
  - 动态帧率：发送端源按目标 fps 重新调度；
  - 动态分辨率：`videoscale + capsfilter` 按预算切换 I420 分辨率；
  - GDR/FEC 预算：输出 `budget_gdr_period_frames`、`budget_fec_percentage` 及 `request_idr` 回退标记。
- **发送端 pacing/有界队列**：`TokenBucketPacer` 挂在 RTP 输出 pad 上对包做限速；核心库提供 `BoundedFrameQueue`（有界帧队列/丢旧帧策略）。
- **接收端自适应 jitter buffer**：`AdaptiveJitterBuffer` 按 RTT/抖动/丢包调整 `rtpjitterbuffer latency`。
- **控制/遥测独立 QoS 平面**：`ControlData` ping/echo 与 `TelemetryData` 走加密控制通道，独立于视频 RTP；控制 DSCP 46、视频/遥测 DSCP 34，核心库提供严格优先级 `PriorityQosScheduler`（Control > Telemetry > Video，队列满时优先丢低优先级）。
- **状态说明**：`--adaptive` 默认关闭，保持既有 GDR/IDR 回归参数可复现；原生路径的 NACK/RTX/FEC 与 ICE 仍待接入（标准 WebRTC 骨架仍由 `lvp_webrtc_peer` 提供）。

### DTLS-SRTP 安全传输与身份认证（`--dtls-srtp`）

原生 RTP peer 支持通过 GStreamer `dtlssrtpenc/dtlssrtpdec` 对 RTP 媒体进行 DTLS-SRTP 加密：

- 发送端：主 RTP → `dtlssrtpenc(is-client=true)` 加密后发送；`dtlssrtpdec` 接收对端握手/回传路径。
- 接收端：`dtlssrtpdec` 接收并解密 RTP/RTCP；配对 `dtlssrtpenc(is-client=false)` 将 DTLS 握手响应回传。
- 双方通过 `--dtls-cert` 加载各自 X509 证书+私钥 PEM，输出 `own_fingerprint` / `remote_fingerprint`（SHA-256）。
- `--expected-peer-fingerprint` 校验对端证书指纹；不匹配时置 `identity_failed=true` 并以退出码 3 拒绝会话。
- `tests/dtls_srtp_e2e.sh` 同时覆盖正向“GDR over DTLS-SRTP + 双向身份校验”和负向“错误指纹拒绝”。

示例：

```bash
# 证书（openssl）
openssl req -x509 -newkey rsa:2048 -nodes -keyout s.key -out s.crt -days 2 -subj "/CN=lvp-sender"
cat s.crt s.key > s.pem
SFP=$(openssl x509 -in s.crt -noout -fingerprint -sha256 | cut -d= -f2)

# 接收端（示例端口）
./build/lvp_rtp_peer --role receiver --rtp-port 41610 --control-port 41612 \
  --peer-control-port 41611 --dtls-srtp --dtls-peer-port 41613 \
  --dtls-cert r.pem --expected-peer-fingerprint "$SFP" --duration-s 7

# 发送端
./build/lvp_rtp_peer --role sender --rtp-port 41610 --control-port 41611 \
  --peer-control-port 41612 --dtls-srtp --dtls-local-port 41613 \
  --dtls-cert s.pem --expected-peer-fingerprint "$RFP" --refresh-mode gdr --duration-s 4
```

说明：当前 DTLS-SRTP 走直连 UDP 端口，ICE/NAT 穿透及 NACK/RTX/FEC 是下一阶段接入项。

## Gate B 结论说明

`tests/gateb_pli_fir_e2e.sh` 通过真实 RTP/RTCP 路径（`rtpbin` 的 `send_rtcp_src_*` / `recv_rtcp_sink_*` pad probe）统计 PLI/FIR/NACK，并验证手动 keyframe 请求是否触发远端 PLI 以及发送端是否产生额外 IDR。脚本会输出 `GATE_B_*` 结论；当前 GStreamer 1.20.3 的 `webrtcbin` 没有公开 PLI/FIR 控制接口，标准 WebRTC 互操作路径上的 PLI 会被发送端转为 IDR，GDR 方案需据此选择原生 RTP/SDK 路径。

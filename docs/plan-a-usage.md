# LVP 方案 A：发送端双路/多路独立编码与双链路扇出

**对应设计：** `design-v2.md` V3.0 §10.7  
**适用场景：** 接收站异址、各自独立无线链路、多站同时操控；每路视频按自身链路带宽/稳定性独立编码（图传与数控分离）  
**对应 ADR：** `docs/adr/ADR-0015-multi-destination-fanout.md`

---

## 1. 拓扑

```text
UAV:
 ├─ Lane A: 编码器 A → SRT 连接 A（绑定射频/网卡 A）+ 视频控制会话 A → GS A Receiver
 └─ Lane B: 编码器 B → SRT 连接 B（绑定射频/网卡 B）+ 视频控制会话 B → GS B Receiver
```

- 每个目的地一条**独立编码 lane**：独立码率/帧率/GOP、独立 `StreamSender`/SRT 连接、独立 `stream_id`/`frame_id`、独立视频控制会话；
- 两路码流可完全不同码率/清晰度；一路断连/拥塞/IDR 请求不影响另一路的编码与发送；
- 默认每 lane 自适应；也可每 lane 手动固定，或在运行期单独切换某一路；
- 无 Relay 依赖；`lvp_relay` 仍保留用于同址/边缘分发（方案 B）；
- 视频控制通道只承载 `FrameReport`/`IdrRequest`/`Keepalive`/`BitrateCommand`，**不承载飞控/数传命令**；双控仲裁由飞控/数传独立处理。

## 2. 发送端配置

### 2.1 双路自适应（生产形态，需绑定网卡）

```bash
lvp_sender \
  --destination "name=gsA,host=10.10.1.2,media_port=19101,control_port=19201,session=gsA,latency_ms=40,maxbw_bps=6000000,payload_size=1316,bind_device=wlan0,adaptive=1,min_bitrate_bps=1500000,max_bitrate_bps=6000000,bitrate_bps=4000000,fps=30,gop_frames=30,stream_id=1" \
  --destination "name=gsB,host=10.20.1.2,media_port=19101,control_port=19201,session=gsB,latency_ms=40,maxbw_bps=6000000,payload_size=1316,bind_device=wlan1,adaptive=1,min_bitrate_bps=800000,max_bitrate_bps=4000000,bitrate_bps=2500000,fps=30,gop_frames=30,stream_id=2"
```

- `bind_device`：媒体 SRT socket 用 `SRTO_BINDTODEVICE`、控制 UDP socket 用 `SO_BINDTODEVICE` 绑定对应网卡；失败显式退出，不回落默认路由；
- 每 lane 独立 `BudgetController`：只使用该 lane 的 SRT RTT/丢包/重传/发送缓冲统计，按 20% 降 / 10% 升、最小间隔 500ms、2s 稳定窗口调整自己的编码码率。

### 2.2 双路手动固定不同码率

```bash
lvp_sender \
  --destination "name=gsA,host=127.0.0.1,media_port=29901,control_port=29911,session=gsA,latency_ms=40,maxbw_bps=6000000,payload_size=1316,adaptive=0,bitrate_bps=3000000,fps=30,gop_frames=30" \
  --destination "name=gsB,host=127.0.0.1,media_port=29902,control_port=29912,session=gsB,latency_ms=40,maxbw_bps=6000000,payload_size=1316,adaptive=0,bitrate_bps=1000000,fps=30,gop_frames=30"
```

`adaptive=0` 时该 lane 忽略预算器，固定使用 `bitrate_bps`（需落在 `min/max` 边界内）；两路载荷大小/分片数独立（实测 3Mbps lane 接收字节约为 1Mbps lane 的 3 倍）。

### 2.3 GStreamer 双路编码

每 lane 独立编码管线；用 `gst_pipeline_file` 提供管线（避免逗号转义）：

```bash
# 准备两个管线文件（不含 appsink，程序自动追加 lvpsink）
# 例如 /tmp/gsA.gst: videotestsrc is-live=true ! ... ! vp8enc deadline=1 target-bitrate=3000000 name=lvpenc
#      /tmp/gsB.gst: 另一路采集/编码管线（Jetson 上可为独立硬件编码管线）
lvp_sender --source gst \
  --destination "name=gsA,host=...,media_port=...,control_port=...,session=gsA,gst_pipeline_file=/tmp/gsA.gst,gst_encoder_element=lvpenc,gst_bitrate_property=target-bitrate,gst_bitrate_scale=1.0,adaptive=1,min_bitrate_bps=1500000,max_bitrate_bps=6000000" \
  --destination "name=gsB,host=...,media_port=...,control_port=...,session=gsB,gst_pipeline_file=/tmp/gsB.gst,gst_encoder_element=lvpenc,gst_bitrate_property=target-bitrate,gst_bitrate_scale=1.0,adaptive=1,min_bitrate_bps=800000,max_bitrate_bps=4000000"
```

- 每 lane 独立 `setBitrate`（按 `gst_bitrate_property`/`gst_bitrate_scale`）与 force-key-unit（失败计 `idr_request_failures`）；
- 当前每 lane 是一条独立 GStreamer 管线；同一相机经 `tee` 分两路编码的硬件双编多输出适配需后续 MediaAdapter 扩展，Jetson 上需按实际硬件管线验证。

## 3. 运行期手动调整（接收端 stdin 控制）

接收端开启 `--stdin-control` 后可从标准输入发送视频码率命令（视频层，不影响数控）：

```bash
lvp_receiver --session-name gsA --media-port 19101 --control-port 19201 --stdin-control
# 在终端输入：
bitrate 2000000   # 本路 lane 切到手动固定 2Mbps，adaptive=false（受 min/max 约束）
auto              # 本路 lane 恢复自适应
```

- 接收端通过其视频控制会话发送 `BITRATE_COMMAND`（mode 0=手动/1=自适应，8B 负载，AES-GCM TestKey 认证）；
- 发送端仅作用于对应目的地的编码 lane；另一 lane 的自适应/manual 状态与码率不变；
- Synthetic 源即时按新码率生成载荷；GStreamer 源调用该 lane 编码元素 `setBitrate`。

## 4. 双链路端到端测试

```bash
cd /tmp/lvp-build && ctest --output-on-failure -R plan_a_e2e
# 或：/home/cheese/project/lvp/tests/plan_a_e2e.sh /tmp/lvp-build
```

`tests/plan_a_e2e.sh` 覆盖 4 个场景（最近一次实测）：

1. **无损双目的地：** `sender=61, gsA=61, gsB=61`，两路 0 丢弃、0 不完整帧；
2. **B 路断连与恢复隔离：** gsA 151/151 完整、0 不完整、0 丢弃；gsB 首会话 46 帧 → 断连 → 自动重连（`reconnects=2`）→ 新会话继续 32 帧，且 `gsB_forced_keyframes=2`；A 路不受影响；
3. **双路手动不同码率：** `targetA=3000000, targetB=1000000`，两路各 61 帧；接收字节 `gsA=777140`、`gsB=259982`（≈3:1，证明两路独立编码载荷）；
4. **运行期单路调整：** 运行中向 gsA 接收端 stdin 发送 `bitrate 2000000` → 发送端 `gsA adaptive=false, target=2000000`，`gsB adaptive=true, target=4400000`；`gsA_bytes=773231`、`gsB_bytes=1314338`，确认只调整了 gsA，gsB 仍自适应运行。

弱网补充验证（`netem delay 10ms loss 10%`，latency=40ms）：两 lane 合计 `idr_requests_received=19`、`forced_keyframes=20`、`budget_changes=10`；gsA 完成 132/151、不完整 19，gsB 完成 129/151、不完整 22；各自 IDR 请求独立处理。

## 5. 当前边界

- 双路自适应仅依据各自 SRT 统计/接收端帧级回报；同一采集源的硬件双编（tee 多输出）需扩展 MediaAdapter；当前 GStreamer 每 lane 使用独立管线。
- 运行期手动命令入口目前为接收端 stdin（用于验证与桥接）；后续可接地面站 UI/飞控管理面，但必须保持仅视频层语义。
- `bind_device` 已接入 libsrt/UDP，本机无多射频权限，需目标机实测。
- 控制通道仍为实验室 TestKey；生产安全按 ADR-0004。

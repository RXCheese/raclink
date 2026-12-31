# ADR-0015：方案 A 双路/多路独立编码与多目的地扇出（异址独立链路）

**状态：** Accepted（Phase 1 双路编码实现，2026-12-31；取代先前“单编码共享/共同码率取最小”的初版）  
**关联：** `design-v2.md` V3.0 §10.7；`tools/lvp_sender.cpp`；`tools/lvp_receiver.cpp`；`tests/plan_a_e2e.sh`；`docs/plan-a-usage.md`

## 背景

一机双控场景为两个地面站异址、各自独立无线链路、同时操控；图传与数控分离。不同链路带宽/稳定性可能差异很大，要求每路视频按各自链路独立编码、自适应或可手动调整，不能共享同一编码码率或互相拖累。

## 决策

1. **每目的地独立编码 lane：** 每个目的地拥有独立编码源/管线、目标码率、`min/max`、`fps`、`gop`、`stream_id/frame_id`、`StreamSender`、SRT 连接与视频控制 `ControlEndpoint`；慢/断链路仅影响自身，不阻塞其他 lane。
2. **每 lane 独立自适应：** 每个 lane 持有独立 `BudgetController`，输入仅该 lane 的 SRT 统计（RTT/丢包/重传/发送缓冲），按 20% 降 / 10% 升、500ms 最小间隔、2s 稳定窗口调整该 lane 码率；不存在跨 lane 共同码率或取最小值约束。
3. **手动固定与运行期调整：** 配置 `adaptive=0, bitrate_bps=<值>` 固定该 lane；控制协议新增 `BITRATE_COMMAND`（mode 0 手动切指定码率并关闭自适应，mode 1 恢复自适应）；接收端 `--stdin-control` 提供 `bitrate <bps>` / `auto` 操作入口。命令只作用对应 lane，受 lane `min/max` 约束。
4. **独立 IDR：** 某 lane 的 `IdrRequest`、依赖断裂或重连只触发该 lane 编码器关键帧（合成源 ≥200ms 限速；GStreamer force-key-unit ≥100ms 尝试）；无跨 lane 共享 IDR 聚合，不会形成共享 IDR 风暴。
5. **接口绑定：** 每 lane 的媒体 SRT socket 用 `SRTO_BINDTODEVICE`、控制 UDP socket 用 `SO_BINDTODEVICE` 绑定对应网卡；失败显式报错，不静默回落默认路由。
6. **GStreamer 双路：** 每 lane 独立管线，通过 `gst_pipeline_file` 配置，每 lane 独立编码元素与码率属性；共享采集源 tee 多输出适配归 MediaAdapter 后续扩展。
7. **数控隔离：** 视频控制通道仅承载 `Keepalive`/`FrameReport`/`IdrRequest`/`BitrateCommand`，不承载飞控/数传命令，不做双控仲裁。

## 后果与限制

- `lvp_sender` 支持 `--destination` 多次（方案 A）；旧 Relay 单目的地参数（方案 B）保持兼容；`lvp_relay` 保留给同址/边缘场景。
- 适配器实测（`tests/plan_a_e2e.sh`）：无损双路 61/61/61；B 路断连/重连期间 A 路 151/151 不受影响且 B 路生成强制关键帧；双路手动 3Mbps/1Mbps 独立载荷；运行期单路切 2Mbps 后另一路保持自适应。
- 双路自适应目前在无损环回与同链路 netem 下验证；两条真实无线链路差异化丢包/带宽需目标机双网卡实测。
- `bind_device` 权限/多网卡行为需目标机实测；GStreamer 双路独立管线已验证单机 vp8，Jetson H.264/H.265 双硬件编码待现场验证。

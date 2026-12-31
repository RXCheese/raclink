# ADR-0010：最小控制/遥测通道（Phase 1 TestKey 实现）

**状态：** Accepted（TestKey 实验室模式；生产密钥方案见 ADR-0004）  
**日期：** 2026-12-31  
**实现：** `include/lvp/control_channel.hpp`、`src/control_channel.cpp`

## 决策

- 独立 UDP 通道，不承载包级 NACK（由 SRT 内部负责）。
- 固定 48B 头（大端）：magic `LV`、version=1、type、flags=0、key_epoch=1、session_id(16B)、message_id(8B)=tx_counter、tx_counter(8B)、payload_len(4B)、reserved=0；负载后附 16B GCM tag。
- 加密：AES-256-GCM；TestKey 经 SHA-256 派生主密钥；按 `session_name` 派生 SessionId（SHA-256 前 16B）及两个方向密钥（A2B / B2A）；A 侧=媒体发送方、B 侧=媒体接收方；nonce = session_id 前 4B + tx_counter 大端 8B；AAD=48B 头。
- 重放：每会话 1024 位滑窗按 tx_counter 严格单调去重；认证失败不更新窗口；同一 counter 的 `message_id` 必须一致。
- 消息类型：`Keepalive(1)`（8B now_ms）、`FrameReport(2)`（48B）、`IdrRequest(3)`（12B）、`SessionClose(4)`（保留）、`BitrateCommand(5)`（8B：stream_id 2B、mode 1B（0 手动/1 自适应）、reserved 1B、bitrate_bps 4B）；固定二进制负载，Protobuf 接口预留。
- `BitrateCommand` 仅作用于对应视频 lane 的编码器码率，不承载飞控/数传指令；接收端 `--stdin-control` 可发送 `bitrate <bps>` / `auto`。
- 通道语义：接收端周期上报完整/不完整帧与 IDR 请求；发送端只接受对端控制包，不将其作为媒体调度输入；Relay 聚合/限速转发下游 IDR。

## 后果

- 不替代 SRT 握手与 SRT 传输加密；生产必须按 ADR-0004 替换 TestKey（真实密钥分发、身份、轮换、失败关闭），并评估叠加 WireGuard。
- 当前实现仅支持 IPv4 与无分片控制消息（上限 <1400B）；不满足时返回明确错误。
- `tests/phase1_tests.cpp::testControlChannel` 覆盖双向消息、错误密钥拒绝、畸形包拒绝；重放窗口由 `checkAndMark` 单测逻辑守护，后续补充 datagram 级重放测试。

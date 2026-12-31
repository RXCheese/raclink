# ADR-0001：SRT 消息内的 LVP 帧头布局（Phase 0 冻结）

**状态：** Accepted（Phase 0 冻结，变更需新 ADR + 更新 golden）  
**日期：** 2026-12-30  
**关联：** `design-v2.md` V3.0 §6.2；实现 `include/lvp/frame_header.hpp`、`src/frame_header.cpp`

## 决策

一条 LVP 分片对应一条 SRT 消息（Live 模式消息边界保持）。帧头位于 SRT 消息负载最前，随 SRT 传输加密一起受保护。帧头固定 24 字节，网络字节序（大端）。

| 偏移 | 长度 | 字段 | 规则 |
|---|---|---|---|
| 0 | 1B | `version(4) + flags(4)` | `version=1`；flags：bit0 keyframe、bit1 disposable、bit2 reference；bit3 保留必须为 0 |
| 1 | 2B | `stream_id` | 大端 |
| 3 | 1B | `frame_type` | `0=Unknown, 1=Idr, 2=I, 3=P, 4=B`；其他值拒绝 |
| 4 | 2B | `fragment_index` | 从 0 开始，必须 `< fragment_count` |
| 6 | 2B | `fragment_count` | 必须 ≥1 且 ≤2048 |
| 8 | 8B | `frame_id` | 大端，Stream 内单调递增 |
| 16 | 8B | `reserved` | 必须为 0；为后续依赖标识等扩展保留，不得承载发送端绝对时间 |

约束：

- 不携带发送端绝对时间、Deadline、密钥材料或 RTP 相关字段。
- 单条 SRT 消息负载 = 24B 帧头 + 负载分片；总长度 ≤ 连接的 `payload_size`。
- 语法/保留位非法一律拒绝，计入解析错误，不得进入重组或解码。

## Golden 向量

输入：`version=1, flags=0x05(keyframe|reference), stream_id=0x0102, type=Idr(0x01), fragment_index=0x0001, fragment_count=0x0004, frame_id=0x0102030405060708, reserved=0`

编码结果（24B）：

```text
15 01 02 01 00 01 00 04 01 02 03 04 05 06 07 08 00 00 00 00 00 00 00 00
```

该向量由 `tests/phase0_tests.cpp::testFrameHeaderGolden` 守护；另覆盖 version 错误、未知 flag、reserved 非零、index==count、count=0、未知 frame_type、截断、超出最大分片数。

## 后果

- 接收端按 `(frame_id, fragment_index, fragment_count)` 组装；任何分片缺失导致整帧门控丢弃并触发 IDR 策略。
- `frame_id` 跨 SRT 重连保持单调；重连后接收端重置重组表并强制 IDR。
- 若 Phase 7 受控研究需要 RTP 互操作，不修改本帧头，另立兼容模式 ADR。

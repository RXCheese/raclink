# Phase 0 SRT 能力矩阵与验证记录（初版）

**对应设计：** `design-v2.md` V3.0  
**日期：** 2026-12-30  
**执行环境：** Ubuntu 22.04 x86_64，g++ 11.4，CMake 4.5.2，Ninja；Jetson 未验证  
**libsrt 版本：** 1.5.7（源码构建，`ENABLE_BONDING=ON`、`ENABLE_ENCRYPTION=ON`、`ENABLE_AEAD_API_PREVIEW=OFF`、`ENABLE_APPS=OFF`）  
**许可证：** MPL-2.0（源码 LICENSE 核实）

> 结论状态：**G0 条件性 Go（推进控制器与协议封装实现），以下未验证项必须在 Phase 1 前关闭。**

---

## 1. 已核实的 libsrt 1.5.7 API 与行为

以下均以锁定版本 `srt/srt.h` 与实测输出为准，不使用猜测。

### 1.1 传输与选项

| 项目 | 核实结果 | 证据 / 备注 |
|---|---|---|
| 实时消息模式 | 可用；Live 模式默认消息边界保留，`SRT_LIVE_DEF_PLSIZE=1316`，`SRT_LIVE_MAX_PLSIZE=1456` | 头文件常量；环回逐消息解码验证 |
| TSBPD 延迟 | `SRTO_LATENCY`（同时设置 RCV/PEER）生效；接收端固定 `latency` 后按序交付 | 实测环回延迟 ≈ 配置 latency |
| 迟到丢弃 | `SRTO_TLPKTDROP` 可取 bool，`SRTO_SNDDROPDELAY = -1` 可取；统计含 `pktRcvDropTotal`、`pktRcvBelated` | probe 输出；网损测试 `pkt_rcv_drop` 与不完整帧对应 |
| 最大发送速率 | `SRTO_MAXBW` 单位为 **bytes/s**；设置后发送速率受控 | 配置 6 Mbps（750000 B/s）实测 `mbpsSendRate≈4.2Mbps` |
| 负载大小 | `SRTO_PAYLOADSIZE` 可设；IP/SRT 开销后 live 上限 1456B | probe |
| 非阻塞集成 | `SRTO_SNDSYN=0` + `srt_sendmsg2` 返回 `SRT_EASYNCSND`；`SRT_EPOLL_OUT/IN` 与 `srt_epoll_uwait` 可用 | `src/srt_transport.cpp`；测试覆盖 `WouldBlock` 分支 |
| 加密 | `SRTO_PASSPHRASE`（10–79 字符）、`SRTO_PBKEYLEN=16/24/32` 可设；环回加密收发成功 | 加密 3s 测试：4Mbps/91 帧完成率 100%，P50 延迟 40.18ms |
| 加密模式/完整性 | 默认 1.5.7 仅 AES-CTR；`SRTO_CRYPTOMODE` 仅在 `ENABLE_AEAD_API_PREVIEW` 下编译，当前构建不可用 | `srt.h` 条件编译核实；**完整性缺口进入 ADR-0004** |
| 密钥刷新 API | `SRTO_KMREFRESHRATE`、`SRTO_KMPREANNOUNCE` 存在 | 头文件核实；运行期行为未测 |
| 消息 TTL | `SRT_MSGCTRL.msgttl`（毫秒，默认 -1 无限制）存在 | 头文件核实；网损下行为未测，Phase 1/2 验证 |
| FEC 包过滤器 | `SRTO_PACKETFILTER="fec,cols:10,rows:2"` 可设置并被读出回显；连接可建立 | probe；但默认配置有严重副作用，见 2.4 |
| bonding 组 | `SRT_GTYPE_BROADCAST` 与 `SRT_GTYPE_BACKUP`；`srt_create_group` 两类均可创建成功；**无聚合/加权组枚举** | probe 运行输出 |
| bonding 连接 API | `srt_connect_group`、`srt_prepare_endpoint`、`srt_group_data` 存在 | 头文件核实；failover 行为未测 |
| 统计接口 | `srt_bstats` 返回 `CBytePerfMon`（`SRT_TRACEBSTATS`）；字段含 RTT、带宽、重传、drop、belated、发送/接收缓冲、TSBPD 延迟、filter 统计 | `include/lvp/srt_transport.hpp` 映射；probe 输出字段名 |
| 连接状态 | `srt_getsockstate`、`SRTS_CONNECTED` 可用 | 测试断言 `connected()` |

### 1.2 关键统计字段映射（ADR-0013 初版）

- RTT: `msRTT`；带宽估计: `mbpsBandwidth`；发送/接收速率: `mbpsSendRate` / `mbpsRecvRate`
- 重传: `pktRetransTotal`；接收重传: `pktRcvRetrans`
- 发送侧 drop: `pktSndDropTotal`；接收侧迟到 drop: `pktRcvDropTotal`；belated: `pktRcvBelated`
- 发送/接收缓冲: `byteSndBuf` / `byteRcvBuf`、`msSndBuf` / `msRcvBuf`
- TSBPD: `msSndTsbPdDelay` / `msRcvTsbPdDelay`
- 过滤器: `pktSndFilterExtraTotal`、`pktRcvFilterSupplyTotal`、`pktRcvFilterLossTotal`
- MSS: `byteMSS`；唯一包/字节: `pktSentUniqueTotal` / `pktRecvUniqueTotal` 等

### 1.3 帧封装与实现验证

- LVP 24B 帧头实现并冻结 golden 向量：`version=1, flags=keyframe|reference, stream_id=0x0102, type=Idr, fragment_index=1, fragment_count=4, frame_id=0x0102030405060708` → `15 01 02 01 00 01 00 04 01 02 03 04 05 06 07 08 00×8`；详见 [ADR-0001](adr/ADR-0001-lvp-frame-header.md)。
- 单测：`phase0_tests` 381 项检查全部通过（帧头、Deadline、有界队列、缓冲池、FrameAssembler、SRT 环回明文/加密）。
- 环回明文 3s（1080p 等效码率 4Mbps、30fps、13 分片/帧）：91 帧全部完成、0 解析错误/重复/过期，`p50=40.18ms`（latency=40）、`p95=40.21ms`。

---

## 2. 实测实验

命令均可在构建目录复现；`lvp_srt_spike` 输出单行 JSON。

### 2.1 环回 latency 扫参（4Mbps / 30fps / maxbw 6Mbps / 3s）

| latency_ms | 完成率 | P50 (ms) | P95 (ms) | P99 (ms) | 发送缓冲 ms | 备注 |
|---|---|---|---|---|---|---|
| 20 | 100% | 20.16 | 32.69 | 33.38 | 1 | 低 latency 下 SRT 突发整形额外贡献约 +13ms |
| 40 | 100% | 40.19 | 40.21 | 40.22 | 0 | 帧突发被 TSBPD 吸收 |
| 60 | 100% | 60.18 | 60.20 | 60.21 | 0 | — |
| 80 | 100% | 80.19 | 80.20 | 80.21 | 1 | — |

**结论：** 无丢包环回下运输时延 ≈ `latency + 少量处理开销`；当 `latency` 小于单帧突发在 `maxbw` 下的发送跨度时，必须把突发整形时延计入 `send_by` 或增大 latency / 平滑分片发送。真实链路需在此基础上加单向网络时延。

### 2.2 加密（AES-CTR，latency=40，3s）

- 完成率 100%，P50 40.18ms / P95 40.19ms，无丢包、无解析错误。
- 说明 AES-CTR 加密在环回下无明显时延代价；但默认构建无 GCM，完整性/身份认证仍需 ADR-0004 决策（见 §3）。

### 2.3 netem 延迟+丢包（`unshare -rn` + `tc netem` on lo，5s）

| 场景 | netem | latency | 完成率 | P50 | P95 | P99 | 接收 drop | 重传 |
|---|---|---|---|---|---|---|---|---|
| 3% 丢包 | delay 20ms loss 3% | 60 | 97.35% | 80.25 | 80.31 | 113.57 | 4 | 58 |
| 1% 丢包 | delay 20ms loss 1% | 40 | 88.08% | 60.18 | 60.20 | 60.21 | 20 | 20 |
| 10% 丢包 | delay 20ms loss 10% | 60 | 78.81% | 80.19 | 83.54 | 113.51 | 38 | 174 |

**关键结论（已验证评审判断）：**

1. 有效 transport latency ≈ 单向延迟（20ms）+ 配置 latency；P95 基本等于该和，重传完成的帧落入 P99 尾部。
2. **`latency` 必须覆盖 ARQ 恢复往返窗口。** RTT≈40ms 时，latency=40 在 1% 丢包下完成率仅 88%，大量包因无法在窗口内重传而 `pkt_rcv_drop`；latency=60 在 3% 丢包下完成率 97.35%。latency 策略必须结合 RTT/丢包画像在连接建立时选择，并接受“提高 latency 直接增加运输时延”的权衡。
3. SRT 统计可观测：`pktRcvDropTotal`、`pktRcvBelated`、`pktRcvRetrans` 与帧不完整计数一致，可作为 Phase 2/3 控制与报告输入。
4. 跨机/真实弱网尚未测试；受控 netem 结果仅代表单机环回初步验证。

### 2.4 SRT FEC 包过滤器初步实验（latency=40，环回 3s，无丢包）

- 配置 `fec,cols:10,rows:2` 可建立连接并产生过滤包（`pkt_snd_filter_extra=637`）。
- 但出现严重副作用：P50 延迟跃升至 **194.62ms**，P95 295.65ms；发送缓冲积压 **184ms**；完成率反而降到 96.70%；日志出现大量 `FEC/V: rebuilding/hanging FAILED` 警告；实际发送速率升至 6.17Mbps。
- **判断：** 默认 `cols:10,rows:2` 配置在低延迟模式不可用；FEC 必须保持默认关闭，作为 Phase 3 的严格 Go/No-Go 实验（需在 netem 丢包下重测参数、确认与 latency/加密组合）。当前记录为 **G1 预警 / 暂定 No-Go**，不得写入默认配置。

### 2.5 bonding 组（probe）

- `SRT_GTYPE_BACKUP`、`SRT_GTYPE_BROADCAST` 均可成功创建；无 `aggregation`/`balancing` 类型。
- `SRTO_GROUPCONNECT` 在普通 socket 设置返回失败（需按组监听/连接 API 使用，Phase 4 专项验证）。
- 结论：符合设计声明——V1 只做连接级主备/冗余验证，不做加权/聚合多路径。

---

## 3. 安全与未决风险

1. **完整性：** 默认 libsrt 1.5.7 构建为 AES-CTR，无 AEAD 完整性标签；实际威胁模型下必须通过 ADR-0004 选择：启用 `ENABLE_AEAD_API_PREVIEW` 验证 GCM（需评估 preview 风险）、叠加 WireGuard 外层、或明确接受风险。
2. **身份/前向保密：** 当前仅共享口令；不满足 Noise 级设备身份与双向认证。生产前需确定 WireGuard 或控制面 mTLS/Noise 方案。
3. **密钥轮换：** `SRTO_KMREFRESHRATE/KMPREANNOUNCE` API 存在，运行期行为与重连语义未测。
4. **消息 TTL：** `SRT_MSGCTRL.msgttl` 存在，但 TLPKTDROP/重传/消息 TTL 的交互尚未在丢包下验证；Phase 1/2 必须补测。
5. **GStreamer：** 当前环境缺少 `gstreamer-1.0-dev` / `libsrt` 之外的开发依赖，Phase 1 MediaAdapter 尚未开工；Phase 1 前需补齐或用包管理解压式本地依赖。
6. **Jetson/真实硬件/30min soak：** 未验证。

---

## 4. Go/No-Go 记录

| 门槛 | 状态 | 说明 |
|---|---|---|
| G0 底座能力 | **条件性 Go** | 消息模式、非阻塞集成、统计、加密、帧头封装、latency/ARQ 行为已实测；待补：netem 突发/T2–T5 完整矩阵、msgttl 行为、GCM preview 评估、Jetson 构建、30min soak |
| G1 FEC | **暂定 No-Go（预警）** | 默认 FEC 配置在低 latency 下严重恶化时延与缓冲；Phase 3 重新评估，V1 默认禁用 |
| G2 主备/连接组 | 未开始 | 仅确认组枚举与创建；failover 行为待 Phase 4 |
| G3 多路径聚合需求 | 已确认技术边界 | libsrt 1.5.7 无聚合能力；V1 不包含 |

---

## 5. Phase 0 已交付代码

- `CMakeLists.txt`：C++20、Ninja；缺失 libsrt 时显式构建失败。
- `include/lvp/`：`result.hpp`、`types.hpp`、`clock.hpp`、`bounded_queue.hpp`、`buffer_pool.hpp`、`deadline.hpp`、`frame_header.hpp`、`frame_assembler.hpp`、`srt_transport.hpp`。
- `src/`：`clock.cpp`、`buffer_pool.cpp`、`frame_header.cpp`、`frame_assembler.cpp`、`srt_transport.cpp`。
- `tools/`：`srt_probe`（能力探测）、`srt_spike`（环回/netem 帧级测量）。
- `tests/phase0_tests.cpp`：381 项断言通过。

**复现构建：**

```bash
cmake -S /home/cheese/project/lvp -B /tmp/lvp-build -G Ninja \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo -DSRT_PREFIX=/tmp/lvp-deps/prefix
cmake --build /tmp/lvp-build -j
/tmp/lvp-build/lvp_phase0_tests
/tmp/lvp-build/lvp_srt_probe
/tmp/lvp-build/lvp_srt_spike --label loopback_l40 --duration-s 3 --latency-ms 40
```

**下一步（Phase 1 入口）：** 补 GStreamer 开发依赖与 MediaAdapter 契约实现；补齐 msgttl/丢包/突发测试；冻结 ADR-0001/0002/0003/0010/0012；实现最小控制通道与单连接闭环（帧门控 + 重组门控 + 遥测），并在 Phase 1 结束时执行 1080p30 30min 验收。

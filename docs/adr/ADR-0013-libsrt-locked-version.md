# ADR-0013：锁定 libsrt 1.5.7 与能力矩阵（Phase 0 初版）

**状态：** Accepted（锁定版本；能力矩阵随 Phase 0 验证更新）  
**日期：** 2026-12-30  
**关联：** `design-v2.md` V3.0 §0.4/§3；验证记录 `docs/phase0-srt-capability-matrix.md`

## 决策

V1 锁定 **libsrt 1.5.7**，通过公开 C API 集成；禁止修改库源码、禁止依赖未公开内部结构。

构建配置（Phase 0 基线）：

```text
ENABLE_ENCRYPTION=ON
ENABLE_BONDING=ON
ENABLE_AEAD_API_PREVIEW=OFF
ENABLE_APPS=OFF
ENABLE_SHARED=ON
ENABLE_STATIC=OFF
USE_OPENSSL_PC=OFF
```

许可证：**MPL-2.0**（已核对源码 `LICENSE`）；集成方需履行文件级 copyleft 义务并保留版权声明。

## 已核实 API 事实（以 `srt.h` 与 probe 输出为准）

- 常量：`SRT_LIVE_DEF_PLSIZE=1316`、`SRT_LIVE_MAX_PLSIZE=1456`
- 选项：`SRTO_LATENCY`、`SRTO_RCVLATENCY`、`SRTO_PEERLATENCY`、`SRTO_TLPKTDROP`、`SRTO_SNDDROPDELAY`、`SRTO_PAYLOADSIZE`、`SRTO_MAXBW`（bytes/s）、`SRTO_MESSAGEAPI`、`SRTO_PASSPHRASE`、`SRTO_PBKEYLEN`、`SRTO_KMREFRESHRATE`、`SRTO_KMPREANNOUNCE`、`SRTO_ENFORCEDENCRYPTION`、`SRTO_PACKETFILTER`、`SRTO_GROUPCONNECT`、`SRTO_GROUPMINSTABLETIMEO`、`SRTO_GROUPTYPE`、`SRTO_BINDTODEVICE`
- `SRTO_CRYPTOMODE` 仅在 `ENABLE_AEAD_API_PREVIEW` 下存在；默认构建为 AES-CTR
- `SRT_MSGCTRL` 字段：`msgttl`（毫秒，默认 -1）、`boundary`、`srctime`、`pktseq`、`msgno`、`grpdata`
- 组类型：`SRT_GTYPE_BROADCAST`、`SRT_GTYPE_BACKUP`；无聚合/加权组类型
- 函数：`srt_sendmsg2`、`srt_recvmsg2`、`srt_epoll_uwait`、`srt_bstats`、`srt_create_group`、`srt_connect_group`、`srt_group_data`（详见设计文档与头文件）

## 未决/待验证项

1. `SRT_MSGCTRL.msgttl` 在丢包/重传/TLPKTDROP 下的实际语义。
2. bonding backup/broadcast 的 failover 检测、切换中断、异构 RTT 行为（Phase 4）。
3. `ENABLE_AEAD_API_PREVIEW=ON` 下 GCM 的可用性与风险（ADR-0004 输入）。
4. 密钥刷新运行期行为与重连 epoch 语义。
5. Jetson 交叉/本机构建与性能（Phase 1/6）。

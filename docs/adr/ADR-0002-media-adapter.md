# ADR-0002：GStreamer MediaAdapter 与发送/接收控制器契约（Phase 1 初版）

**状态：** Accepted（初版；Jetson 硬件编码器差异在 Phase 1 收尾前复核）  
**日期：** 2026-12-31  
**实现：** `include/lvp/gst_media.hpp`、`src/gst_media.cpp`、`include/lvp/stream_sender.hpp`、`src/stream_sender.cpp`、`include/lvp/stream_receiver.hpp`、`src/stream_receiver.cpp`

## 决策

1. **发送端源（GStreamer）：** 配置提供不含 `appsink` 的管线；程序追加 `appsink name=lvpsink emit-signals=false sync=false max-buffers=4 drop=true`，由媒体线程阻塞/超时拉取 `GstSample`。缓冲在拉取线程内 map/拷贝为 `BufferRef`，不修改 GStreamer 回调上下文。
2. **关键帧：** 使用 `GST_BUFFER_FLAG_DELTA_UNIT` 缺失判定关键帧（codec 通用）；不使用 RTP/NAL 解析推断。
3. **编码器控制：** 通过元素名 `lvpenc`（可配置）定位编码元素；码率使用配置的 `bitrate-property` 与 `bitrate-scale` 执行 `g_object_set`，属性不存在/类型不支持时返回明确错误并计数，不静默成功；IDR 使用 `gst_video_event_new_downstream_force_key_unit`，元素拒绝时计为 `idr_request_failures`。所有编码器命令统一经 `EncoderCommandQueue`（有界队列 + 独立单工作线程）串行执行，`submitSync`/`waitReceipt` 返回生效回执（seq/ok/error/applied_ns/apply_latency_ns）；`GstEncodedSource`、`GstMultiEncodedSource`（每 lane 独立队列）与 SDK `IEncoderControl` 均已接入；隔离进程桥 `lvp_gst_bridge` 通过命令 seq + ack 记录返回实际生效回执，父进程停止带超时+SIGKILL 兜底。
4. **接收端汇（GStreamer）：** `appsrc name=lvpsrc`（`format=time`、`is-live=true`、`do-timestamp=false`、配置 caps）链接配置的解码管线；只推送完整且依赖链完整的帧；非关键帧置 `DELTA_UNIT`。`appsrc` 管线启动不等待 preroll，避免阻塞媒体端口监听。
5. **发送归属（ADR-0003 初版）：** `StreamSender` 是唯一帧门控/分片/非阻塞 SRT 发送者：`send_by` 过期预丢弃、依赖断裂后仅允许关键帧、`WouldBlock` 有界重试（`waitWritable`），不建立独立发送队列；SRT `maxbw` 为上限保护。
6. **接收归属：** `StreamReceiver` 维护有界 `FrameAssembler`（帧/字节/时间窗上限），完整帧才进入回调；超时/被新帧淘汰的不完整帧计数并触发上层 IDR 限速；不实现包级重传。
7. **GStreamer 为可选构建项：** CMake 未找到 GStreamer 开发依赖时关闭 `LVP_WITH_GSTREAMER` 并显式告警；业务仍可用合成/文件模式与 SRT 路径，不静默降级 GStreamer 承诺。

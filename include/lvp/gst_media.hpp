#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "lvp/media_adapter.hpp"
#include "lvp/result.hpp"
#include "lvp/types.hpp"

namespace lvp {

struct GstSourceConfig {
    std::string pipeline;                 // must NOT include appsink; lvp appends one
    std::string encoder_element = "lvpenc";
    std::string bitrate_property;          // empty = dynamic bitrate unsupported
    double bitrate_scale = 1.0;            // e.g. 0.001 when element property is kbps
    int appsink_max_buffers = 4;
};

struct GstPulledFrame {
    std::vector<uint8_t> payload;
    bool keyframe = false;
    bool eos = false;
    TimestampNs pts_ns = 0;
};

// Pull-based GStreamer encoded-frame source (MediaAdapter Phase 1 contract).
class GstEncodedSource {
public:
    GstEncodedSource();
    ~GstEncodedSource();
    GstEncodedSource(const GstEncodedSource&) = delete;
    GstEncodedSource& operator=(const GstEncodedSource&) = delete;

    Result<void> start(const GstSourceConfig& config);
    Result<GstPulledFrame> pull(int timeout_ms);
    Result<void> setBitrate(uint32_t bps);
    Result<void> requestKeyframe();
    void stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

struct GstSinkConfig {
    std::string caps;       // e.g. video/x-vp8 or video/x-h264,stream-format=byte-stream,alignment=au
    std::string pipeline;   // decoder pipeline after appsrc, e.g. vp8dec ! fakesink sync=false
    // Optional second audio appsrc input. When non-empty, the pipeline must
    // contain a mux element named "lvpmux" (e.g. "mpegtsmux name=lvpmux alignment=7 ! udpsink ...").
    std::string audio_caps;
};

// GStreamer appsrc-based complete-frame sink.
class GstFrameSink {
public:
    GstFrameSink();
    ~GstFrameSink();
    GstFrameSink(const GstFrameSink&) = delete;
    GstFrameSink& operator=(const GstFrameSink&) = delete;

    Result<void> start(const GstSinkConfig& config);
    Result<void> push(const uint8_t* data, size_t size, bool keyframe, TimestampNs pts_ns);
    // Push one audio access unit into the optional second muxer input.
    Result<void> pushAudio(const uint8_t* data, size_t size, TimestampNs pts_ns);
    void stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Decode once -> tee -> per-lane encoder -> per-lane appsink (ADR-0016).
// Pipeline must contain appsinks named lvp0sink, lvp1sink, ... and encoders
// named lvp0enc, lvp1enc, ... as built by buildDecodeEncodePipeline().
struct GstMultiLaneConfig {
    std::string pipeline;
    std::vector<std::string> encoder_elements;
    std::vector<std::string> bitrate_properties;
    std::vector<double> bitrate_scales;
    // Run the pipeline in a separate lvp_gst_bridge process so GStreamer
    // plugins that link another libsrt (libgstlibav) cannot collide with LVP's
    // locked libsrt in-process.
    bool isolated_process = false;
};

class GstMultiEncodedSource {
public:
    GstMultiEncodedSource();
    ~GstMultiEncodedSource();
    GstMultiEncodedSource(const GstMultiEncodedSource&) = delete;
    GstMultiEncodedSource& operator=(const GstMultiEncodedSource&) = delete;

    Result<void> start(const GstMultiLaneConfig& config);
    Result<GstPulledFrame> pull(int lane_index, int timeout_ms);
    Result<void> setBitrate(int lane_index, uint32_t bps);
    Result<void> requestKeyframe(int lane_index);
    void stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

struct GstEncodeLaneSpec {
    std::string encoder_spec;  // e.g. "vp8enc deadline=1" (without name=)
};

// Builds "<decode_prefix> ! videoconvert ! tee name=lvptee lvptee. ! queue ! <enc> name=lvpNenc ! appsink name=lvpNsink ..."
std::string buildDecodeEncodePipeline(const std::string& decode_prefix,
                                      const std::vector<GstEncodeLaneSpec>& lanes,
                                      int appsink_max_buffers = 4);

// Formal IFrameSource adapter around GstEncodedSource.
class GstFrameSource : public IFrameSource {
public:
    Result<void> start(const GstSourceConfig& config, CodecType codec = CodecType::Unknown);
    Result<SourceFrame> next(int timeout_ms) override;
    void stop() override;
    void setCodec(CodecType codec) override { codec_ = codec; }
    Result<void> setBitrate(uint32_t bps);
    Result<void> requestKeyframe();

private:
    GstEncodedSource source_;
    CodecType codec_ = CodecType::Unknown;
};

// GStreamer MPEG-TS muxer (appsrc -> mpegtsmux -> appsink). Used with the
// locked libsrt listener sender for egress MPEG-TS over SRT so GStreamer's
// srtsink plugin (potentially linked to a different libsrt) is not loaded
// in-process (avoids libsrt ABI/symbol conflicts).
struct GstTsMuxerConfig {
    std::string caps;  // e.g. video/x-h264,stream-format=byte-stream,alignment=au
    std::string mux_pipeline = "mpegtsmux alignment=7";
    // Optional audio track caps (e.g. audio/mpeg,mpegversion=4,stream-format=raw,...).
    // Empty = video-only muxer.
    std::string audio_caps;
    int max_buffers = 8;
};

class GstMpegTsMuxer {
public:
    GstMpegTsMuxer();
    ~GstMpegTsMuxer();
    GstMpegTsMuxer(const GstMpegTsMuxer&) = delete;
    GstMpegTsMuxer& operator=(const GstMpegTsMuxer&) = delete;

    Result<void> start(const GstTsMuxerConfig& config);
    Result<void> push(const uint8_t* data, size_t size, bool keyframe, TimestampNs pts_ns);
    // Push one audio access unit into the optional second muxer input.
    Result<void> pushAudio(const uint8_t* data, size_t size, TimestampNs pts_ns);
    // Non-blocking/timeout pull of one muxed TS chunk; Timeout when none ready.
    Result<std::vector<uint8_t>> pull(int timeout_ms);
    void stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Formal IFrameSink adapter around GstFrameSink (egress/business sink).
class GstFrameSinkAdapter : public IFrameSink {
public:
    Result<void> start(const GstSinkConfig& config);
    Result<void> onCompleteFrame(const CompleteFrame& frame) override;
    void stop() override;

private:
    GstFrameSink sink_;
};

}  // namespace lvp

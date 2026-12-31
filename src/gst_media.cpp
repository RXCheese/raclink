#include "lvp/gst_media.hpp"

#include "lvp/encoder_command_queue.hpp"

#include <gst/app/gstappsrc.h>
#include <gst/app/gstappsink.h>
#include <gst/gst.h>
#include <gst/video/video-event.h>

#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

namespace lvp {

namespace {

std::once_flag gst_init_once;

void ensureGstInit() {
    std::call_once(gst_init_once, []() { gst_init(nullptr, nullptr); });
}

TimestampNs steadyNowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

}  // namespace

struct GstEncodedSource::Impl {
    GstElement* pipeline = nullptr;
    GstElement* appsink = nullptr;
    GstElement* encoder = nullptr;
    std::string bitrate_property;
    double bitrate_scale = 1.0;
    EncoderCommandQueue cmd_queue;

    Result<void> applyBitrate(uint32_t bps) {
        if (!encoder) return makeError(ErrorCode::InvalidState, "GStreamer encoder element missing");
        if (bitrate_property.empty()) {
            return makeError(ErrorCode::InvalidArgument, "GStreamer bitrate property not configured");
        }
        GObjectClass* klass = G_OBJECT_GET_CLASS(encoder);
        GParamSpec* pspec = g_object_class_find_property(klass, bitrate_property.c_str());
        if (!pspec) return makeError(ErrorCode::InvalidArgument, "GStreamer encoder property not found");
        const double scaled = static_cast<double>(bps) * bitrate_scale;
        switch (G_PARAM_SPEC_VALUE_TYPE(pspec)) {
            case G_TYPE_INT:
                g_object_set(encoder, bitrate_property.c_str(), static_cast<gint>(std::lround(scaled)), nullptr);
                break;
            case G_TYPE_UINT:
                g_object_set(encoder, bitrate_property.c_str(), static_cast<guint>(std::lround(scaled)), nullptr);
                break;
            case G_TYPE_INT64:
                g_object_set(encoder, bitrate_property.c_str(), static_cast<gint64>(std::lround(scaled)), nullptr);
                break;
            case G_TYPE_UINT64:
                g_object_set(encoder, bitrate_property.c_str(), static_cast<guint64>(std::lround(scaled)), nullptr);
                break;
            case G_TYPE_DOUBLE:
                g_object_set(encoder, bitrate_property.c_str(), scaled, nullptr);
                break;
            default:
                return makeError(ErrorCode::InvalidArgument, "unsupported GStreamer property type");
        }
        return {};
    }

    Result<void> applyKeyframe() {
        if (!pipeline) return makeError(ErrorCode::Closed, "GStreamer source not started");
        GstElement* target = encoder ? encoder : pipeline;
        GstEvent* event = gst_video_event_new_downstream_force_key_unit(
            GST_CLOCK_TIME_NONE, GST_CLOCK_TIME_NONE, GST_CLOCK_TIME_NONE, FALSE, 1);
        if (!event) return makeError(ErrorCode::Internal, "failed to create force-key-unit event");
        if (!gst_element_send_event(target, event)) {
            return makeError(ErrorCode::InvalidState, "GStreamer encoder rejected force-key-unit event");
        }
        return {};
    }
};

GstEncodedSource::GstEncodedSource() = default;
GstEncodedSource::~GstEncodedSource() { stop(); }

Result<void> GstEncodedSource::start(const GstSourceConfig& config) {
    ensureGstInit();
    stop();
    if (config.pipeline.empty()) {
        return makeError(ErrorCode::InvalidArgument, "GStreamer source pipeline is empty");
    }
    std::string full = config.pipeline;
    full += " ! appsink name=lvpsink emit-signals=false sync=false max-buffers=";
    full += std::to_string(config.appsink_max_buffers);
    full += " drop=true";
    GError* error = nullptr;
    GstElement* pipeline = gst_parse_launch(full.c_str(), &error);
    if (error != nullptr) {
        std::string msg = error->message;
        g_error_free(error);
        if (pipeline) gst_object_unref(pipeline);
        return makeError(ErrorCode::InvalidArgument, "GStreamer pipeline parse failed: " + msg);
    }
    if (!pipeline) return makeError(ErrorCode::InvalidArgument, "GStreamer pipeline null");
    GstElement* appsink = gst_bin_get_by_name(GST_BIN(pipeline), "lvpsink");
    if (!appsink) {
        gst_object_unref(pipeline);
        return makeError(ErrorCode::InvalidArgument, "appsink lvpsink not found");
    }
    GstElement* encoder = nullptr;
    if (!config.encoder_element.empty()) {
        encoder = gst_bin_get_by_name(GST_BIN(pipeline), config.encoder_element.c_str());
    }
    const GstStateChangeReturn sr = gst_element_set_state(pipeline, GST_STATE_PLAYING);
    if (sr == GST_STATE_CHANGE_FAILURE) {
        if (encoder) gst_object_unref(encoder);
        gst_object_unref(appsink);
        gst_object_unref(pipeline);
        return makeError(ErrorCode::Internal, "GStreamer source failed to enter PLAYING");
    }
    // Live sources return NO_PREROLL immediately; only wait on ASYNC transitions.
    if (sr == GST_STATE_CHANGE_ASYNC) {
        gst_element_get_state(pipeline, nullptr, nullptr, GST_SECOND);
    }

    auto impl = std::make_unique<Impl>();
    impl->pipeline = pipeline;
    impl->appsink = appsink;  // owns ref from gst_bin_get_by_name
    impl->encoder = encoder;
    impl->bitrate_property = config.bitrate_property;
    impl->bitrate_scale = config.bitrate_scale;
    Impl* raw = impl.get();
    auto qr = raw->cmd_queue.start([raw](const EncoderCommand& cmd) -> Result<void> {
        if (cmd.type == EncoderCommandType::SetBitrate) return raw->applyBitrate(cmd.bitrate_bps);
        return raw->applyKeyframe();
    });
    if (!qr) {
        if (encoder) gst_object_unref(encoder);
        gst_object_unref(appsink);
        gst_object_unref(pipeline);
        return qr.error();
    }
    impl_ = std::move(impl);
    return {};
}

Result<GstPulledFrame> GstEncodedSource::pull(int timeout_ms) {
    if (!impl_ || !impl_->appsink) return makeError(ErrorCode::Closed, "GStreamer source not started");
    GstSample* sample = gst_app_sink_try_pull_sample(
        GST_APP_SINK(impl_->appsink), static_cast<GstClockTime>(timeout_ms) * GST_MSECOND);
    GstPulledFrame out{};
    if (!sample) {
        if (gst_app_sink_is_eos(GST_APP_SINK(impl_->appsink))) {
            out.eos = true;
            return out;
        }
        return makeError(ErrorCode::Timeout, "GStreamer sample timeout");
    }
    GstBuffer* buffer = gst_sample_get_buffer(sample);
    if (!buffer) {
        gst_sample_unref(sample);
        return makeError(ErrorCode::Internal, "GStreamer sample without buffer");
    }
    GstMapInfo map{};
    if (!gst_buffer_map(buffer, &map, GST_MAP_READ)) {
        gst_sample_unref(sample);
        return makeError(ErrorCode::Internal, "GStreamer buffer map failed");
    }
    out.payload.assign(map.data, map.data + map.size);
    out.keyframe = !GST_BUFFER_FLAG_IS_SET(buffer, GST_BUFFER_FLAG_DELTA_UNIT);
    const GstClockTime pts = GST_BUFFER_PTS(buffer);
    out.pts_ns = GST_CLOCK_TIME_IS_VALID(pts) ? static_cast<TimestampNs>(pts) : steadyNowNs();
    gst_buffer_unmap(buffer, &map);
    gst_sample_unref(sample);
    return out;
}

Result<void> GstEncodedSource::setBitrate(uint32_t bps) {
    if (!impl_) return makeError(ErrorCode::Closed, "GStreamer source not started");
    EncoderCommand cmd{};
    cmd.lane = 0;
    cmd.type = EncoderCommandType::SetBitrate;
    cmd.bitrate_bps = bps;
    auto rr = impl_->cmd_queue.submitSync(cmd, 500);
    if (!rr) return rr.error();
    if (!rr.value().ok) return makeError(rr.value().error, rr.value().message);
    return {};
}

Result<void> GstEncodedSource::requestKeyframe() {
    if (!impl_) return makeError(ErrorCode::Closed, "GStreamer source not started");
    EncoderCommand cmd{};
    cmd.lane = 0;
    cmd.type = EncoderCommandType::RequestKeyframe;
    auto rr = impl_->cmd_queue.submitSync(cmd, 500);
    if (!rr) return rr.error();
    if (!rr.value().ok) return makeError(rr.value().error, rr.value().message);
    return {};
}

void GstEncodedSource::stop() {
    if (impl_) {
        impl_->cmd_queue.stop();
        if (impl_->pipeline) {
            gst_element_set_state(impl_->pipeline, GST_STATE_NULL);
            gst_element_get_state(impl_->pipeline, nullptr, nullptr, GST_SECOND);
        }
        if (impl_->encoder) gst_object_unref(impl_->encoder);
        if (impl_->appsink) gst_object_unref(impl_->appsink);
        if (impl_->pipeline) gst_object_unref(impl_->pipeline);
        impl_.reset();
    }
}

struct GstFrameSink::Impl {
    GstElement* pipeline = nullptr;
    GstElement* appsrc = nullptr;  // full ref obtained via gst_bin_get_by_name
    GstElement* audio_appsrc = nullptr;
};

GstFrameSink::GstFrameSink() = default;
GstFrameSink::~GstFrameSink() { stop(); }

Result<void> GstFrameSink::start(const GstSinkConfig& config) {
    ensureGstInit();
    stop();
    if (config.caps.empty() || config.pipeline.empty()) {
        return makeError(ErrorCode::InvalidArgument, "GStreamer sink caps/pipeline required");
    }
    std::string pipeline_spec = config.pipeline;
    if (!config.audio_caps.empty() && pipeline_spec.find("name=") == std::string::npos) {
        const size_t pos = pipeline_spec.find("mpegtsmux");
        if (pos != std::string::npos) {
            pipeline_spec.insert(pos + std::string("mpegtsmux").size(), " name=lvpmux");
        }
    }
    // Build one pipeline string so GStreamer resolves static/request pads
    // (e.g. mpegtsmux sink_%d) exactly like gst-launch does.
    std::string full = "appsrc name=lvpsrc caps=\"" + config.caps + "\" format=time is-live=true do-timestamp=false ! ";
    full += pipeline_spec;
    if (!config.audio_caps.empty()) {
        full += " appsrc name=lvpaudsrc caps=\"" + config.audio_caps +
                "\" format=time is-live=true do-timestamp=false ! lvpmux.";
    }
    GError* error = nullptr;
    GstElement* pipeline = gst_parse_launch(full.c_str(), &error);
    if (error != nullptr) {
        std::string msg = error->message;
        g_error_free(error);
        if (pipeline) gst_object_unref(pipeline);
        return makeError(ErrorCode::InvalidArgument, "GStreamer sink pipeline parse failed: " + msg);
    }
    if (!pipeline) return makeError(ErrorCode::InvalidArgument, "GStreamer sink pipeline null");
    GstElement* appsrc = gst_bin_get_by_name(GST_BIN(pipeline), "lvpsrc");
    GstElement* audio_appsrc =
        config.audio_caps.empty() ? nullptr : gst_bin_get_by_name(GST_BIN(pipeline), "lvpaudsrc");
    if (!appsrc || (!config.audio_caps.empty() && !audio_appsrc)) {
        if (appsrc) gst_object_unref(appsrc);
        if (audio_appsrc) gst_object_unref(audio_appsrc);
        gst_object_unref(pipeline);
        return makeError(ErrorCode::Internal, "appsrc lvpsrc/lvpaudsrc not found in sink pipeline");
    }
    if (gst_element_set_state(pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
        gst_object_unref(appsrc);
        if (audio_appsrc) gst_object_unref(audio_appsrc);
        gst_object_unref(pipeline);
        return makeError(ErrorCode::Internal, "GStreamer sink failed to enter PLAYING");
    }
    // appsrc pipelines do not preroll until the first buffer arrives; do not block startup on state.
    auto impl = std::make_unique<Impl>();
    impl->pipeline = pipeline;
    impl->appsrc = appsrc;
    impl->audio_appsrc = audio_appsrc;
    impl_ = std::move(impl);
    return {};
}

Result<void> GstFrameSink::push(const uint8_t* data, size_t size, bool keyframe, TimestampNs pts_ns) {
    if (!impl_ || !impl_->appsrc) return makeError(ErrorCode::Closed, "GStreamer sink not started");
    GstBuffer* buffer = gst_buffer_new_allocate(nullptr, size, nullptr);
    if (!buffer) return makeError(ErrorCode::OutOfMemory, "gst_buffer_new_allocate failed");
    GstMapInfo map{};
    if (!gst_buffer_map(buffer, &map, GST_MAP_WRITE)) {
        gst_buffer_unref(buffer);
        return makeError(ErrorCode::Internal, "GStreamer buffer write map failed");
    }
    if (size > 0) std::memcpy(map.data, data, size);
    gst_buffer_unmap(buffer, &map);
    GST_BUFFER_PTS(buffer) = pts_ns > 0 ? static_cast<GstClockTime>(pts_ns) : static_cast<GstClockTime>(steadyNowNs());
    if (!keyframe) GST_BUFFER_FLAG_SET(buffer, GST_BUFFER_FLAG_DELTA_UNIT);
    const GstFlowReturn ret = gst_app_src_push_buffer(GST_APP_SRC(impl_->appsrc), buffer);
    if (ret != GST_FLOW_OK) {
        return makeError(ErrorCode::Internal, "gst_app_src_push_buffer failed");
    }
    return {};
}

Result<void> GstFrameSink::pushAudio(const uint8_t* data, size_t size, TimestampNs pts_ns) {
    if (!impl_ || !impl_->audio_appsrc) return makeError(ErrorCode::Closed, "GStreamer sink audio input not started");
    GstBuffer* buffer = gst_buffer_new_allocate(nullptr, size, nullptr);
    if (!buffer) return makeError(ErrorCode::OutOfMemory, "gst_buffer_new_allocate failed");
    GstMapInfo map{};
    if (!gst_buffer_map(buffer, &map, GST_MAP_WRITE)) {
        gst_buffer_unref(buffer);
        return makeError(ErrorCode::Internal, "GStreamer audio buffer write map failed");
    }
    if (size > 0) std::memcpy(map.data, data, size);
    gst_buffer_unmap(buffer, &map);
    GST_BUFFER_PTS(buffer) = pts_ns > 0 ? static_cast<GstClockTime>(pts_ns) : static_cast<GstClockTime>(steadyNowNs());
    const GstFlowReturn ret = gst_app_src_push_buffer(GST_APP_SRC(impl_->audio_appsrc), buffer);
    if (ret != GST_FLOW_OK) return makeError(ErrorCode::Internal, "gst_app_src_push_buffer (audio) failed");
    return {};
}

void GstFrameSink::stop() {
    if (impl_) {
        if (impl_->pipeline) {
            gst_element_set_state(impl_->pipeline, GST_STATE_NULL);
            gst_element_get_state(impl_->pipeline, nullptr, nullptr, GST_SECOND);
        }
        if (impl_->appsrc) gst_object_unref(impl_->appsrc);
        if (impl_->audio_appsrc) gst_object_unref(impl_->audio_appsrc);
        if (impl_->pipeline) gst_object_unref(impl_->pipeline);
        impl_.reset();
    }
}

namespace {
bool bridgeWriteExact(int fd, const uint8_t* data, size_t size) {
    size_t off = 0;
    while (off < size) {
        const ssize_t n = ::write(fd, data + off, size - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
}
bool bridgeReadExact(int fd, uint8_t* data, size_t size) {
    size_t off = 0;
    while (off < size) {
        const ssize_t n = ::read(fd, data + off, size - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
}
}  // namespace

struct BridgeLaneQueue {
    std::mutex mu;
    std::condition_variable cv;
    std::deque<GstPulledFrame> frames;
};

struct GstMultiEncodedSource::Impl {
    GstElement* pipeline = nullptr;
    std::vector<GstElement*> appsinks;
    std::vector<GstElement*> encoders;
    std::vector<std::string> bitrate_properties;
    std::vector<double> bitrate_scales;

    // Isolated-process bridge state.
    bool isolated = false;
    pid_t child_pid = -1;
    int child_stdin = -1;
    int child_stdout = -1;
    std::thread reader;
    std::atomic<bool> reader_done{false};
    std::mutex cmd_mutex;
    std::vector<std::unique_ptr<BridgeLaneQueue>> bridge_queues;

    // One serialized encoder-command queue per lane (in-process or bridge).
    std::vector<std::unique_ptr<EncoderCommandQueue>> cmd_queues;
    std::mutex ack_mutex;
    std::condition_variable ack_cv;
    std::map<uint64_t, EncoderCommandReceipt> acks;

    void readerLoop();

    Result<void> applyLaneBitrate(size_t idx, uint32_t bps) {
        if (isolated) return makeError(ErrorCode::InvalidState, "isolated bridge uses bridgeCommand");
        if (idx >= encoders.size()) return makeError(ErrorCode::InvalidArgument, "multi-lane encoder index invalid");
        GstElement* enc = encoders[idx];
        if (!enc) return makeError(ErrorCode::InvalidState, "multi-lane encoder missing");
        if (idx >= bitrate_properties.size() || bitrate_properties[idx].empty()) {
            return makeError(ErrorCode::InvalidArgument, "multi-lane bitrate property not configured");
        }
        const std::string& prop = bitrate_properties[idx];
        const double scale = idx < bitrate_scales.size() ? bitrate_scales[idx] : 1.0;
        GObjectClass* klass = G_OBJECT_GET_CLASS(enc);
        GParamSpec* pspec = g_object_class_find_property(klass, prop.c_str());
        if (!pspec) return makeError(ErrorCode::InvalidArgument, "multi-lane encoder property not found");
        const double scaled = static_cast<double>(bps) * scale;
        switch (G_PARAM_SPEC_VALUE_TYPE(pspec)) {
            case G_TYPE_INT:
                g_object_set(enc, prop.c_str(), static_cast<gint>(std::lround(scaled)), nullptr);
                break;
            case G_TYPE_UINT:
                g_object_set(enc, prop.c_str(), static_cast<guint>(std::lround(scaled)), nullptr);
                break;
            case G_TYPE_INT64:
                g_object_set(enc, prop.c_str(), static_cast<gint64>(std::lround(scaled)), nullptr);
                break;
            case G_TYPE_UINT64:
                g_object_set(enc, prop.c_str(), static_cast<guint64>(std::lround(scaled)), nullptr);
                break;
            case G_TYPE_DOUBLE:
                g_object_set(enc, prop.c_str(), scaled, nullptr);
                break;
            default:
                return makeError(ErrorCode::InvalidArgument, "unsupported encoder property type");
        }
        return {};
    }

    Result<void> applyLaneKeyframe(size_t idx) {
        if (isolated) return makeError(ErrorCode::InvalidState, "isolated bridge uses bridgeCommand");
        if (idx >= encoders.size()) return makeError(ErrorCode::InvalidArgument, "multi-lane encoder index invalid");
        GstElement* target = encoders[idx];
        if (!target) return makeError(ErrorCode::InvalidState, "multi-lane encoder missing");
        GstEvent* event = gst_video_event_new_downstream_force_key_unit(
            GST_CLOCK_TIME_NONE, GST_CLOCK_TIME_NONE, GST_CLOCK_TIME_NONE, FALSE, 1);
        if (!event) return makeError(ErrorCode::Internal, "failed to create force-key-unit event");
        if (!gst_element_send_event(target, event)) {
            return makeError(ErrorCode::InvalidState, "GStreamer multi-lane encoder rejected force-key-unit");
        }
        return {};
    }

    Result<void> bridgeCommand(uint32_t lane, const EncoderCommand& cmd) {
        if (lane >= bridge_queues.size()) {
            return makeError(ErrorCode::InvalidArgument, "multi-lane encoder index invalid");
        }
        std::string line = (cmd.type == EncoderCommandType::SetBitrate ? "B " : "K ");
        line += std::to_string(cmd.seq) + " " + std::to_string(lane);
        if (cmd.type == EncoderCommandType::SetBitrate) {
            line += " " + std::to_string(cmd.bitrate_bps);
        }
        line += "\n";
        {
            std::lock_guard<std::mutex> lock(cmd_mutex);
            if (child_stdin < 0 ||
                !bridgeWriteExact(child_stdin, reinterpret_cast<const uint8_t*>(line.data()), line.size())) {
                return makeError(ErrorCode::Closed, "isolated GStreamer bridge write failed");
            }
        }
        std::unique_lock<std::mutex> lock(ack_mutex);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        const bool ready = ack_cv.wait_until(lock, deadline, [&]() {
            return acks.find(cmd.seq) != acks.end() || reader_done.load();
        });
        auto it = acks.find(cmd.seq);
        if (it == acks.end()) {
            return makeError(ready ? ErrorCode::Closed : ErrorCode::Timeout,
                             "isolated GStreamer bridge command ack missing");
        }
        EncoderCommandReceipt rec = it->second;
        acks.erase(it);
        if (!rec.ok) return makeError(rec.error, rec.message);
        return {};
    }

    Result<void> executeLaneCommand(size_t lane, const EncoderCommand& cmd) {
        if (isolated) return bridgeCommand(static_cast<uint32_t>(lane), cmd);
        if (cmd.type == EncoderCommandType::SetBitrate) return applyLaneBitrate(lane, cmd.bitrate_bps);
        return applyLaneKeyframe(lane);
    }
};

void GstMultiEncodedSource::Impl::readerLoop() {
    while (true) {
        uint8_t hdr[20];
        if (!bridgeReadExact(child_stdout, hdr, sizeof(hdr))) break;
        uint32_t lane = 0;
        uint32_t flags = 0;
        int64_t pts_ns = 0;
        uint32_t size = 0;
        std::memcpy(&lane, hdr + 0, 4);
        std::memcpy(&flags, hdr + 4, 4);
        std::memcpy(&pts_ns, hdr + 8, 8);
        std::memcpy(&size, hdr + 16, 4);
        if (lane == 0xFFFFFFFFu) {
            // Command apply ack from bridge: seq in pts_ns, ok in flags bit0.
            EncoderCommandReceipt rec{};
            rec.seq = static_cast<uint64_t>(pts_ns);
            rec.ok = (flags & 1u) != 0;
            if (!rec.ok) {
                rec.error = ErrorCode::Internal;
                rec.message = "isolated GStreamer bridge command failed";
            }
            {
                std::lock_guard<std::mutex> lock(ack_mutex);
                acks[rec.seq] = rec;
            }
            ack_cv.notify_all();
            if (size > 0) {
                std::vector<uint8_t> discard(size);
                if (!bridgeReadExact(child_stdout, discard.data(), size)) break;
            }
            continue;
        }
        GstPulledFrame frame{};
        frame.keyframe = (flags & 1u) != 0;
        frame.eos = (flags & 2u) != 0;
        frame.pts_ns = pts_ns;
        frame.payload.resize(size);
        if (size > 0 && !bridgeReadExact(child_stdout, frame.payload.data(), size)) break;
        if (lane >= bridge_queues.size()) continue;
        auto& q = *bridge_queues[lane];
        {
            std::lock_guard<std::mutex> lock(q.mu);
            q.frames.push_back(std::move(frame));
        }
        q.cv.notify_all();
    }
    reader_done.store(true, std::memory_order_release);
    for (auto& q : bridge_queues) {
        q->cv.notify_all();
    }
}

GstMultiEncodedSource::GstMultiEncodedSource() = default;
GstMultiEncodedSource::~GstMultiEncodedSource() { stop(); }

Result<void> GstMultiEncodedSource::start(const GstMultiLaneConfig& config) {
    ensureGstInit();
    stop();
    if (config.pipeline.empty() || config.encoder_elements.empty()) {
        return makeError(ErrorCode::InvalidArgument, "multi-lane GStreamer pipeline/config required");
    }
    if (config.isolated_process) {
        char exe_path[PATH_MAX];
        const ssize_t exe_len = ::readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
        if (exe_len <= 0) {
            return makeError(ErrorCode::Internal, "cannot resolve /proc/self/exe for GStreamer bridge");
        }
        exe_path[exe_len] = '\0';
        std::string exe_str(exe_path);
        const size_t slash = exe_str.find_last_of('/');
        const std::string helper =
            (slash == std::string::npos ? std::string(".") : exe_str.substr(0, slash)) + "/lvp_gst_bridge";
        if (::access(helper.c_str(), X_OK) != 0) {
            return makeError(ErrorCode::InvalidState, "isolated GStreamer helper not found: " + helper);
        }
        std::vector<std::string> argv_storage;
        argv_storage.push_back(helper);
        argv_storage.push_back(config.pipeline);
        argv_storage.push_back(std::to_string(config.encoder_elements.size()));
        for (size_t i = 0; i < config.encoder_elements.size(); ++i) {
            argv_storage.push_back(config.encoder_elements[i]);
            argv_storage.push_back(i < config.bitrate_properties.size() ? config.bitrate_properties[i] : "");
            const double scale = i < config.bitrate_scales.size() ? config.bitrate_scales[i] : 1.0;
            argv_storage.push_back(std::to_string(scale));
        }
        std::vector<char*> argv;
        argv.reserve(argv_storage.size() + 1);
        for (auto& s : argv_storage) argv.push_back(s.data());
        argv.push_back(nullptr);

        int in_pipe[2] = {-1, -1};
        int out_pipe[2] = {-1, -1};
        if (::pipe(in_pipe) != 0 || ::pipe(out_pipe) != 0) {
            if (in_pipe[0] >= 0) ::close(in_pipe[0]);
            if (in_pipe[1] >= 0) ::close(in_pipe[1]);
            if (out_pipe[0] >= 0) ::close(out_pipe[0]);
            if (out_pipe[1] >= 0) ::close(out_pipe[1]);
            return makeError(ErrorCode::Internal, "failed to create GStreamer bridge pipes");
        }
        const pid_t pid = ::fork();
        if (pid < 0) {
            ::close(in_pipe[0]);
            ::close(in_pipe[1]);
            ::close(out_pipe[0]);
            ::close(out_pipe[1]);
            return makeError(ErrorCode::Internal, "failed to fork GStreamer bridge");
        }
        if (pid == 0) {
            ::dup2(in_pipe[0], STDIN_FILENO);
            ::dup2(out_pipe[1], STDOUT_FILENO);
            ::close(in_pipe[0]);
            ::close(in_pipe[1]);
            ::close(out_pipe[0]);
            ::close(out_pipe[1]);
            ::execv(argv[0], argv.data());
            std::_Exit(127);
        }
        ::close(in_pipe[0]);
        ::close(out_pipe[1]);
        auto impl = std::make_unique<Impl>();
        impl->isolated = true;
        impl->child_pid = pid;
        impl->child_stdin = in_pipe[1];
        impl->child_stdout = out_pipe[0];
        impl->bitrate_properties = config.bitrate_properties;
        impl->bitrate_scales = config.bitrate_scales;
        for (size_t i = 0; i < config.encoder_elements.size(); ++i) {
            impl->bridge_queues.push_back(std::make_unique<BridgeLaneQueue>());
        }
        impl->reader = std::thread(&Impl::readerLoop, impl.get());
        Impl* raw = impl.get();
        for (size_t i = 0; i < config.encoder_elements.size(); ++i) {
            auto q = std::make_unique<EncoderCommandQueue>();
            auto qr = q->start([raw, i](const EncoderCommand& cmd) -> Result<void> {
                return raw->executeLaneCommand(i, cmd);
            });
            if (!qr) {
                for (auto& started : impl->cmd_queues) started->stop();
                {
                    std::lock_guard<std::mutex> lock(impl->cmd_mutex);
                    if (impl->child_stdin >= 0) {
                        ::close(impl->child_stdin);
                        impl->child_stdin = -1;
                    }
                }
                if (impl->child_pid > 0) {
                    ::kill(impl->child_pid, SIGKILL);
                    int status = 0;
                    ::waitpid(impl->child_pid, &status, 0);
                    impl->child_pid = -1;
                }
                if (impl->reader.joinable()) impl->reader.join();
                if (impl->child_stdout >= 0) {
                    ::close(impl->child_stdout);
                    impl->child_stdout = -1;
                }
                return qr.error();
            }
            impl->cmd_queues.push_back(std::move(q));
        }
        impl_ = std::move(impl);
        return {};
    }
    GError* error = nullptr;
    GstElement* pipeline = gst_parse_launch(config.pipeline.c_str(), &error);
    if (error != nullptr) {
        std::string msg = error->message;
        g_error_free(error);
        if (pipeline) gst_object_unref(pipeline);
        return makeError(ErrorCode::InvalidArgument, "GStreamer multi-lane parse failed: " + msg);
    }
    if (!pipeline) return makeError(ErrorCode::InvalidArgument, "GStreamer multi-lane pipeline null");
    auto impl = std::make_unique<Impl>();
    impl->pipeline = pipeline;
    impl->bitrate_properties = config.bitrate_properties;
    impl->bitrate_scales = config.bitrate_scales;
    for (size_t i = 0; i < config.encoder_elements.size(); ++i) {
        const std::string sink_name = "lvp" + std::to_string(i) + "sink";
        const std::string enc_name = config.encoder_elements[i];
        GstElement* sink = gst_bin_get_by_name(GST_BIN(pipeline), sink_name.c_str());
        GstElement* enc = enc_name.empty() ? nullptr : gst_bin_get_by_name(GST_BIN(pipeline), enc_name.c_str());
        if (!sink || (config.bitrate_properties.size() > i && !config.bitrate_properties[i].empty() && !enc)) {
            if (sink) gst_object_unref(sink);
            if (enc) gst_object_unref(enc);
            for (GstElement* s : impl->appsinks) gst_object_unref(s);
            for (GstElement* e : impl->encoders) if (e) gst_object_unref(e);
            gst_object_unref(pipeline);
            return makeError(ErrorCode::InvalidArgument, "multi-lane appsink/encoder element missing");
        }
        impl->appsinks.push_back(sink);
        impl->encoders.push_back(enc);
    }
    const GstStateChangeReturn sr = gst_element_set_state(pipeline, GST_STATE_PLAYING);
    if (sr == GST_STATE_CHANGE_FAILURE) {
        for (GstElement* s : impl->appsinks) gst_object_unref(s);
        for (GstElement* e : impl->encoders) if (e) gst_object_unref(e);
        gst_object_unref(pipeline);
        return makeError(ErrorCode::Internal, "GStreamer multi-lane failed to enter PLAYING");
    }
    if (sr == GST_STATE_CHANGE_ASYNC) {
        gst_element_get_state(pipeline, nullptr, nullptr, GST_SECOND);
    }
    Impl* raw = impl.get();
    for (size_t i = 0; i < config.encoder_elements.size(); ++i) {
        auto q = std::make_unique<EncoderCommandQueue>();
        auto qr = q->start([raw, i](const EncoderCommand& cmd) -> Result<void> {
            return raw->executeLaneCommand(i, cmd);
        });
        if (!qr) {
            for (auto& started : impl->cmd_queues) started->stop();
            gst_element_set_state(pipeline, GST_STATE_NULL);
            for (GstElement* s : impl->appsinks) gst_object_unref(s);
            for (GstElement* e : impl->encoders) if (e) gst_object_unref(e);
            gst_object_unref(pipeline);
            return qr.error();
        }
        impl->cmd_queues.push_back(std::move(q));
    }
    impl_ = std::move(impl);
    return {};
}

Result<GstPulledFrame> GstMultiEncodedSource::pull(int lane_index, int timeout_ms) {
    if (!impl_ || lane_index < 0) {
        return makeError(ErrorCode::InvalidArgument, "multi-lane pull index invalid");
    }
    if (impl_->isolated) {
        if (static_cast<size_t>(lane_index) >= impl_->bridge_queues.size()) {
            return makeError(ErrorCode::InvalidArgument, "multi-lane pull index invalid");
        }
        auto& q = *impl_->bridge_queues[static_cast<size_t>(lane_index)];
        std::unique_lock<std::mutex> lock(q.mu);
        if (q.frames.empty()) {
            q.cv.wait_for(lock, std::chrono::milliseconds(timeout_ms > 0 ? timeout_ms : 0),
                          [&]() { return !q.frames.empty() || impl_->reader_done.load(); });
        }
        if (!q.frames.empty()) {
            GstPulledFrame out = std::move(q.frames.front());
            q.frames.pop_front();
            return out;
        }
        if (impl_->reader_done.load()) {
            return makeError(ErrorCode::Closed, "isolated GStreamer bridge exited");
        }
        return makeError(ErrorCode::Timeout, "GStreamer multi-lane sample timeout");
    }
    if (static_cast<size_t>(lane_index) >= impl_->appsinks.size()) {
        return makeError(ErrorCode::InvalidArgument, "multi-lane pull index invalid");
    }
    GstElement* appsink = impl_->appsinks[static_cast<size_t>(lane_index)];
    GstSample* sample = gst_app_sink_try_pull_sample(
        GST_APP_SINK(appsink), static_cast<GstClockTime>(timeout_ms) * GST_MSECOND);
    GstPulledFrame out{};
    if (!sample) {
        if (gst_app_sink_is_eos(GST_APP_SINK(appsink))) {
            out.eos = true;
            return out;
        }
        return makeError(ErrorCode::Timeout, "GStreamer multi-lane sample timeout");
    }
    GstBuffer* buffer = gst_sample_get_buffer(sample);
    if (!buffer) {
        gst_sample_unref(sample);
        return makeError(ErrorCode::Internal, "GStreamer sample without buffer");
    }
    GstMapInfo map{};
    if (!gst_buffer_map(buffer, &map, GST_MAP_READ)) {
        gst_sample_unref(sample);
        return makeError(ErrorCode::Internal, "GStreamer buffer map failed");
    }
    out.payload.assign(map.data, map.data + map.size);
    out.keyframe = !GST_BUFFER_FLAG_IS_SET(buffer, GST_BUFFER_FLAG_DELTA_UNIT);
    const GstClockTime pts = GST_BUFFER_PTS(buffer);
    out.pts_ns = GST_CLOCK_TIME_IS_VALID(pts) ? static_cast<TimestampNs>(pts) : steadyNowNs();
    gst_buffer_unmap(buffer, &map);
    gst_sample_unref(sample);
    return out;
}

Result<void> GstMultiEncodedSource::setBitrate(int lane_index, uint32_t bps) {
    if (!impl_ || lane_index < 0 || static_cast<size_t>(lane_index) >= impl_->cmd_queues.size()) {
        return makeError(ErrorCode::InvalidArgument, "multi-lane encoder index invalid");
    }
    EncoderCommand cmd{};
    cmd.lane = static_cast<uint32_t>(lane_index);
    cmd.type = EncoderCommandType::SetBitrate;
    cmd.bitrate_bps = bps;
    auto rr = impl_->cmd_queues[static_cast<size_t>(lane_index)]->submitSync(cmd, 500);
    if (!rr) return rr.error();
    if (!rr.value().ok) return makeError(rr.value().error, rr.value().message);
    return {};
}

Result<void> GstMultiEncodedSource::requestKeyframe(int lane_index) {
    if (!impl_ || lane_index < 0 || static_cast<size_t>(lane_index) >= impl_->cmd_queues.size()) {
        return makeError(ErrorCode::InvalidArgument, "multi-lane encoder index invalid");
    }
    EncoderCommand cmd{};
    cmd.lane = static_cast<uint32_t>(lane_index);
    cmd.type = EncoderCommandType::RequestKeyframe;
    auto rr = impl_->cmd_queues[static_cast<size_t>(lane_index)]->submitSync(cmd, 500);
    if (!rr) return rr.error();
    if (!rr.value().ok) return makeError(rr.value().error, rr.value().message);
    return {};
}

void GstMultiEncodedSource::stop() {
    if (impl_) {
        for (auto& q : impl_->cmd_queues) {
            if (q) q->stop();
        }
        impl_->cmd_queues.clear();
        if (impl_->isolated) {
            {
                std::lock_guard<std::mutex> lock(impl_->cmd_mutex);
                if (impl_->child_stdin >= 0) {
                    const char quit[] = "Q\n";
                    bridgeWriteExact(impl_->child_stdin, reinterpret_cast<const uint8_t*>(quit), sizeof(quit) - 1);
                    ::close(impl_->child_stdin);
                    impl_->child_stdin = -1;
                }
            }
            if (impl_->child_pid > 0) {
                int status = 0;
                bool exited = false;
                for (int i = 0; i < 20; ++i) {
                    const pid_t w = ::waitpid(impl_->child_pid, &status, WNOHANG);
                    if (w == impl_->child_pid || (w < 0 && errno == ECHILD)) {
                        exited = true;
                        break;
                    }
                    ::usleep(50'000);
                }
                if (!exited) {
                    ::kill(impl_->child_pid, SIGKILL);
                    ::waitpid(impl_->child_pid, &status, 0);
                }
                impl_->child_pid = -1;
            }
            if (impl_->reader.joinable()) impl_->reader.join();
            if (impl_->child_stdout >= 0) {
                ::close(impl_->child_stdout);
                impl_->child_stdout = -1;
            }
            impl_.reset();
            return;
        }
        if (impl_->pipeline) {
            gst_element_set_state(impl_->pipeline, GST_STATE_NULL);
            gst_element_get_state(impl_->pipeline, nullptr, nullptr, GST_SECOND);
        }
        for (GstElement* s : impl_->appsinks) if (s) gst_object_unref(s);
        for (GstElement* e : impl_->encoders) if (e) gst_object_unref(e);
        if (impl_->pipeline) gst_object_unref(impl_->pipeline);
        impl_.reset();
    }
}

std::string buildDecodeEncodePipeline(const std::string& decode_prefix,
                                      const std::vector<GstEncodeLaneSpec>& lanes,
                                      int appsink_max_buffers) {
    std::string full = decode_prefix;
    full += " ! videoconvert ! tee name=lvptee";
    for (size_t i = 0; i < lanes.size(); ++i) {
        full += " lvptee. ! queue ! ";
        full += lanes[i].encoder_spec;
        full += " name=lvp" + std::to_string(i) + "enc";
        full += " ! appsink name=lvp" + std::to_string(i) + "sink emit-signals=false sync=false max-buffers=";
        full += std::to_string(appsink_max_buffers);
        full += " drop=true";
    }
    return full;
}

struct GstMpegTsMuxer::Impl {
    GstElement* pipeline = nullptr;
    GstElement* appsrc = nullptr;
    GstElement* appsink = nullptr;
    GstElement* audio_appsrc = nullptr;
    GstBus* bus = nullptr;
};

GstMpegTsMuxer::GstMpegTsMuxer() = default;
GstMpegTsMuxer::~GstMpegTsMuxer() { stop(); }

Result<void> GstMpegTsMuxer::start(const GstTsMuxerConfig& config) {
    ensureGstInit();
    stop();
    if (config.caps.empty() || config.mux_pipeline.empty()) {
        return makeError(ErrorCode::InvalidArgument, "GStreamer TS muxer caps/pipeline required");
    }
    std::string mux_pipeline = config.mux_pipeline;
    if (!config.audio_caps.empty() && mux_pipeline.find("name=") == std::string::npos) {
        const size_t pos = mux_pipeline.find("mpegtsmux");
        if (pos != std::string::npos) {
            mux_pipeline.insert(pos + std::string("mpegtsmux").size(), " name=lvptsmux");
        }
    }
    std::string full = "appsrc name=lvpmuxsrc caps=\"" + config.caps +
                       "\" format=time is-live=true do-timestamp=false ! " + mux_pipeline +
                       " ! appsink name=lvptsout emit-signals=false sync=false max-buffers=" +
                       std::to_string(config.max_buffers) + " drop=true";
    if (!config.audio_caps.empty()) {
        full += " appsrc name=lvpaudsrc caps=\"" + config.audio_caps +
                "\" format=time is-live=true do-timestamp=false ! lvptsmux.";
    }
    GError* error = nullptr;
    GstElement* pipeline = gst_parse_launch(full.c_str(), &error);
    if (error != nullptr) {
        std::string msg = error->message;
        g_error_free(error);
        if (pipeline) gst_object_unref(pipeline);
        return makeError(ErrorCode::InvalidArgument, "GStreamer TS muxer parse failed: " + msg);
    }
    if (!pipeline) return makeError(ErrorCode::InvalidArgument, "GStreamer TS muxer pipeline null");
    GstElement* appsrc = gst_bin_get_by_name(GST_BIN(pipeline), "lvpmuxsrc");
    GstElement* appsink = gst_bin_get_by_name(GST_BIN(pipeline), "lvptsout");
    GstElement* audio_appsrc =
        config.audio_caps.empty() ? nullptr : gst_bin_get_by_name(GST_BIN(pipeline), "lvpaudsrc");
    if (!appsrc || !appsink || (!config.audio_caps.empty() && !audio_appsrc)) {
        if (appsrc) gst_object_unref(appsrc);
        if (appsink) gst_object_unref(appsink);
        if (audio_appsrc) gst_object_unref(audio_appsrc);
        gst_object_unref(pipeline);
        return makeError(ErrorCode::Internal, "TS muxer appsrc/appsink missing");
    }
    if (gst_element_set_state(pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
        gst_object_unref(appsrc);
        gst_object_unref(appsink);
        if (audio_appsrc) gst_object_unref(audio_appsrc);
        gst_object_unref(pipeline);
        return makeError(ErrorCode::Internal, "GStreamer TS muxer failed to enter PLAYING");
    }
    auto impl = std::make_unique<Impl>();
    impl->pipeline = pipeline;
    impl->appsrc = appsrc;
    impl->appsink = appsink;
    impl->audio_appsrc = audio_appsrc;
    impl->bus = gst_element_get_bus(GST_ELEMENT(pipeline));
    impl_ = std::move(impl);
    return {};
}

Result<void> GstMpegTsMuxer::push(const uint8_t* data, size_t size, bool keyframe, TimestampNs pts_ns) {
    if (!impl_ || !impl_->appsrc) return makeError(ErrorCode::Closed, "GStreamer TS muxer not started");
    GstBuffer* buffer = gst_buffer_new_allocate(nullptr, size, nullptr);
    if (!buffer) return makeError(ErrorCode::OutOfMemory, "gst_buffer_new_allocate failed");
    GstMapInfo map{};
    if (!gst_buffer_map(buffer, &map, GST_MAP_WRITE)) {
        gst_buffer_unref(buffer);
        return makeError(ErrorCode::Internal, "GStreamer TS muxer buffer map failed");
    }
    if (size > 0) std::memcpy(map.data, data, size);
    gst_buffer_unmap(buffer, &map);
    GST_BUFFER_PTS(buffer) = pts_ns > 0 ? static_cast<GstClockTime>(pts_ns) : static_cast<GstClockTime>(steadyNowNs());
    if (!keyframe) GST_BUFFER_FLAG_SET(buffer, GST_BUFFER_FLAG_DELTA_UNIT);
    const GstFlowReturn ret = gst_app_src_push_buffer(GST_APP_SRC(impl_->appsrc), buffer);
    if (ret != GST_FLOW_OK) return makeError(ErrorCode::Internal, "gst_app_src_push_buffer failed");
    return {};
}

Result<void> GstMpegTsMuxer::pushAudio(const uint8_t* data, size_t size, TimestampNs pts_ns) {
    if (!impl_ || !impl_->audio_appsrc) return makeError(ErrorCode::Closed, "GStreamer TS muxer audio input not started");
    GstBuffer* buffer = gst_buffer_new_allocate(nullptr, size, nullptr);
    if (!buffer) return makeError(ErrorCode::OutOfMemory, "gst_buffer_new_allocate failed");
    GstMapInfo map{};
    if (!gst_buffer_map(buffer, &map, GST_MAP_WRITE)) {
        gst_buffer_unref(buffer);
        return makeError(ErrorCode::Internal, "GStreamer TS muxer audio buffer map failed");
    }
    if (size > 0) std::memcpy(map.data, data, size);
    gst_buffer_unmap(buffer, &map);
    GST_BUFFER_PTS(buffer) = pts_ns > 0 ? static_cast<GstClockTime>(pts_ns) : static_cast<GstClockTime>(steadyNowNs());
    const GstFlowReturn ret = gst_app_src_push_buffer(GST_APP_SRC(impl_->audio_appsrc), buffer);
    if (ret != GST_FLOW_OK) return makeError(ErrorCode::Internal, "gst_app_src_push_buffer (audio) failed");
    return {};
}

Result<std::vector<uint8_t>> GstMpegTsMuxer::pull(int timeout_ms) {
    if (!impl_ || !impl_->appsink) return makeError(ErrorCode::Closed, "GStreamer TS muxer not started");
    GstSample* sample = gst_app_sink_try_pull_sample(
        GST_APP_SINK(impl_->appsink), static_cast<GstClockTime>(timeout_ms) * GST_MSECOND);
    if (!sample) {
        if (gst_app_sink_is_eos(GST_APP_SINK(impl_->appsink))) {
            return makeError(ErrorCode::Closed, "TS muxer EOS");
        }
        if (impl_->bus != nullptr) {
            GstMessage* msg = gst_bus_pop_filtered(impl_->bus, GST_MESSAGE_ERROR);
            if (msg != nullptr) {
                GError* err = nullptr;
                gchar* dbg = nullptr;
                gst_message_parse_error(msg, &err, &dbg);
                std::fprintf(stderr, "[gst-ts-muxer] pipeline error: %s (%s)\n",
                             err != nullptr ? err->message : "unknown", dbg != nullptr ? dbg : "");
                if (err != nullptr) g_error_free(err);
                if (dbg != nullptr) g_free(dbg);
                gst_message_unref(msg);
            }
        }
        return makeError(ErrorCode::Timeout, "TS muxer sample timeout");
    }
    GstBuffer* buffer = gst_sample_get_buffer(sample);
    if (!buffer) {
        gst_sample_unref(sample);
        return makeError(ErrorCode::Internal, "TS sample without buffer");
    }
    GstMapInfo map{};
    if (!gst_buffer_map(buffer, &map, GST_MAP_READ)) {
        gst_sample_unref(sample);
        return makeError(ErrorCode::Internal, "TS buffer map failed");
    }
    std::vector<uint8_t> out(map.data, map.data + map.size);
    gst_buffer_unmap(buffer, &map);
    gst_sample_unref(sample);
    return out;
}

void GstMpegTsMuxer::stop() {
    if (impl_) {
        if (impl_->pipeline) {
            gst_element_set_state(impl_->pipeline, GST_STATE_NULL);
            gst_element_get_state(impl_->pipeline, nullptr, nullptr, GST_SECOND);
        }
        if (impl_->appsrc) gst_object_unref(impl_->appsrc);
        if (impl_->appsink) gst_object_unref(impl_->appsink);
        if (impl_->audio_appsrc) gst_object_unref(impl_->audio_appsrc);
        if (impl_->bus) gst_object_unref(impl_->bus);
        if (impl_->pipeline) gst_object_unref(impl_->pipeline);
        impl_.reset();
    }
}

Result<void> GstFrameSource::start(const GstSourceConfig& config, CodecType codec) {
    codec_ = codec;
    return source_.start(config);
}

Result<SourceFrame> GstFrameSource::next(int timeout_ms) {
    auto r = source_.pull(timeout_ms);
    if (!r) return r.error();
    SourceFrame sf{};
    if (r.value().eos) {
        sf.eos = true;
        return sf;
    }
    sf.frame.kind = isAudioCodec(codec_) ? MediaKind::Audio : MediaKind::Video;
    sf.frame.codec = codec_;
    sf.frame.keyframe = r.value().keyframe;
    sf.frame.pts_ns = r.value().pts_ns;
    sf.frame.arrival_ns = steadyNowNs();
    sf.frame.payload = std::move(r.value().payload);
    return sf;
}

void GstFrameSource::stop() { source_.stop(); }
Result<void> GstFrameSource::setBitrate(uint32_t bps) { return source_.setBitrate(bps); }
Result<void> GstFrameSource::requestKeyframe() { return source_.requestKeyframe(); }

Result<void> GstFrameSinkAdapter::start(const GstSinkConfig& config) { return sink_.start(config); }

Result<void> GstFrameSinkAdapter::onCompleteFrame(const CompleteFrame& frame) {
    if (frame.kind == MediaKind::Audio) {
        return sink_.pushAudio(frame.payload.data(), frame.payload.size(), frame.complete_ns);
    }
    return sink_.push(frame.payload.data(), frame.payload.size(), frame.keyframe, frame.complete_ns);
}

void GstFrameSinkAdapter::stop() { sink_.stop(); }

}  // namespace lvp

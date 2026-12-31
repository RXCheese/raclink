#include "lvp/adaptive_media.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace lvp {
namespace {

constexpr size_t kFeedbackSize = 98;

void writeBe16(std::vector<uint8_t>& out, size_t off, uint16_t v) {
    out[off] = static_cast<uint8_t>((v >> 8) & 0xff);
    out[off + 1] = static_cast<uint8_t>(v & 0xff);
}

void writeBe32(std::vector<uint8_t>& out, size_t off, uint32_t v) {
    out[off] = static_cast<uint8_t>((v >> 24) & 0xff);
    out[off + 1] = static_cast<uint8_t>((v >> 16) & 0xff);
    out[off + 2] = static_cast<uint8_t>((v >> 8) & 0xff);
    out[off + 3] = static_cast<uint8_t>(v & 0xff);
}

void writeBe64(std::vector<uint8_t>& out, size_t off, uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        out[off + static_cast<size_t>(i)] = static_cast<uint8_t>((v >> (56 - i * 8)) & 0xff);
    }
}

void writeDouble(std::vector<uint8_t>& out, size_t off, double v) {
    uint64_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    writeBe64(out, off, bits);
}

uint16_t readBe16(const uint8_t* data, size_t off) {
    return static_cast<uint16_t>((static_cast<uint16_t>(data[off]) << 8) | data[off + 1]);
}

uint32_t readBe32(const uint8_t* data, size_t off) {
    return (static_cast<uint32_t>(data[off]) << 24) |
           (static_cast<uint32_t>(data[off + 1]) << 16) |
           (static_cast<uint32_t>(data[off + 2]) << 8) |
           static_cast<uint32_t>(data[off + 3]);
}

uint64_t readBe64(const uint8_t* data, size_t off) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v = (v << 8) | data[off + static_cast<size_t>(i)];
    }
    return v;
}

double readDouble(const uint8_t* data, size_t off) {
    const uint64_t bits = readBe64(data, off);
    double v = 0.0;
    std::memcpy(&v, &bits, sizeof(v));
    return v;
}

uint32_t clampU32(uint32_t value, uint32_t lo, uint32_t hi) {
    return std::max(lo, std::min(hi, value));
}

int clampInt(int value, int lo, int hi) {
    return std::max(lo, std::min(hi, value));
}

int evenRound(int value) {
    value = (value / 2) * 2;
    return value > 0 ? value : 2;
}

double clamp01(double v) { return std::max(0.0, std::min(1.0, v)); }

}  // namespace

std::vector<uint8_t> encodeTransportFeedback(const TransportFeedback& fb) {
    std::vector<uint8_t> out(kFeedbackSize, 0);
    writeBe64(out, 0, fb.sequence);
    writeBe64(out, 8, static_cast<uint64_t>(fb.timestamp_ns));
    writeDouble(out, 16, clamp01(fb.packet_loss_rate));
    writeDouble(out, 24, std::max(0.0, fb.rtt_ms));
    writeDouble(out, 32, std::max(0.0, fb.jitter_ms));
    writeDouble(out, 40, std::max(0.0, fb.queue_delay_ms));
    writeBe64(out, 48, fb.recv_bitrate_bps);
    writeBe64(out, 56, fb.bandwidth_estimate_bps);
    writeBe64(out, 64, fb.packets_received);
    writeBe64(out, 72, fb.packets_lost);
    writeDouble(out, 80, fb.snr_db);
    writeDouble(out, 88, fb.rssi_dbm);
    out[96] = fb.radio_available ? 1 : 0;
    out[97] = fb.link_available ? 1 : 0;
    return out;
}

Result<TransportFeedback> decodeTransportFeedback(std::span<const uint8_t> bytes) {
    if (bytes.size() != kFeedbackSize) {
        return makeError(ErrorCode::InvalidArgument, "transport feedback size invalid");
    }
    const uint8_t* data = bytes.data();
    TransportFeedback fb{};
    fb.sequence = readBe64(data, 0);
    fb.timestamp_ns = static_cast<TimestampNs>(readBe64(data, 8));
    fb.packet_loss_rate = clamp01(readDouble(data, 16));
    fb.rtt_ms = std::max(0.0, readDouble(data, 24));
    fb.jitter_ms = std::max(0.0, readDouble(data, 32));
    fb.queue_delay_ms = std::max(0.0, readDouble(data, 40));
    fb.recv_bitrate_bps = readBe64(data, 48);
    fb.bandwidth_estimate_bps = readBe64(data, 56);
    fb.packets_received = readBe64(data, 64);
    fb.packets_lost = readBe64(data, 72);
    fb.snr_db = readDouble(data, 80);
    fb.rssi_dbm = readDouble(data, 88);
    fb.radio_available = data[96] != 0;
    fb.link_available = data[97] != 0;
    return fb;
}

std::vector<uint8_t> encodeRtcpReceiverReport(const RtcpReceiverReport& rr) {
    std::vector<uint8_t> out(32, 0);
    out[0] = 0x81;  // V=2, P=0, RC=1
    out[1] = 201;   // PT=RR
    writeBe16(out, 2, 7);  // length in 32-bit words minus one
    writeBe32(out, 4, rr.sender_ssrc);
    writeBe32(out, 8, rr.source_ssrc);
    out[12] = rr.fraction_lost;
    out[13] = static_cast<uint8_t>((rr.cumulative_lost >> 16) & 0xff);
    out[14] = static_cast<uint8_t>((rr.cumulative_lost >> 8) & 0xff);
    out[15] = static_cast<uint8_t>(rr.cumulative_lost & 0xff);
    writeBe32(out, 16, rr.extended_highest_seq);
    writeBe32(out, 20, rr.jitter);
    writeBe32(out, 24, rr.lsr);
    writeBe32(out, 28, rr.dlsr);
    return out;
}

Result<RtcpReceiverReport> decodeRtcpReceiverReport(std::span<const uint8_t> bytes) {
    if (bytes.size() != 32) {
        return makeError(ErrorCode::InvalidArgument, "RTCP RR size invalid");
    }
    const uint8_t* data = bytes.data();
    if ((data[0] >> 6) != 2 || data[1] != 201) {
        return makeError(ErrorCode::InvalidArgument, "RTCP RR header invalid");
    }
    const uint16_t words = readBe16(data, 2);
    if (words != 7 || (data[0] & 0x1f) != 1) {
        return makeError(ErrorCode::InvalidArgument, "RTCP RR length/count invalid");
    }
    RtcpReceiverReport rr{};
    rr.sender_ssrc = readBe32(data, 4);
    rr.source_ssrc = readBe32(data, 8);
    rr.fraction_lost = data[12];
    rr.cumulative_lost = (static_cast<uint32_t>(data[13]) << 16) |
                         (static_cast<uint32_t>(data[14]) << 8) | data[15];
    rr.extended_highest_seq = readBe32(data, 16);
    rr.jitter = readBe32(data, 20);
    rr.lsr = readBe32(data, 24);
    rr.dlsr = readBe32(data, 28);
    return rr;
}

MediaController::MediaController(MediaControllerConfig config, TimestampNs start_ns)
    : config_(config), last_change_ns_(start_ns) {
    current_ = MediaBudget{};
    current_.bitrate_bps = config_.initial_bitrate_bps;
    current_.width = config_.initial_width;
    current_.height = config_.initial_height;
    current_.fps = config_.initial_fps;
    current_.refresh_mode = config_.enable_gdr ? RefreshMode::Gdr : RefreshMode::Idr;
    current_.gdr_period_frames =
        config_.enable_gdr ? config_.initial_gdr_period_frames : 0;
    current_.fec_percentage = config_.min_fec_percentage;
    current_.request_idr = false;
    current_.reason = "init";
}

MediaBudget MediaController::update(TimestampNs now_ns, const TransportFeedback& fb,
                                    const LinkMetrics& link) {
    MediaBudget next = current_;
    next.request_idr = false;
    next.reason = "hold";

    const double loss = clamp01(std::max(fb.packet_loss_rate, link.loss_rate));
    const double rtt = std::max(fb.rtt_ms, link.rtt_ms);
    const double queue_delay = std::max(fb.queue_delay_ms, link.queue_delay_ms);
    const bool radio_has_snr = link.available && link.snr_db > 0.0;
    const bool feedback_has_snr = fb.radio_available && fb.snr_db > 0.0;
    const double snr = radio_has_snr ? link.snr_db : (feedback_has_snr ? fb.snr_db : 25.0);
    const bool link_down = (!fb.link_available) ||
                           (link.state == LinkState::Down && !link.available && link.per > 0.0);

    const bool severe = loss >= config_.loss_high || rtt >= config_.rtt_high_ms ||
                        queue_delay >= config_.queue_high_ms || snr < config_.snr_low_db ||
                        link_down;
    const bool moderate = loss >= config_.loss_mid || snr < config_.snr_good_db ||
                          queue_delay >= config_.queue_high_ms * 0.5;
    const bool good = loss <= config_.loss_low && snr >= config_.snr_good_db &&
                      rtt < config_.rtt_high_ms * 0.5 &&
                      queue_delay < config_.queue_high_ms * 0.25 && !link_down;

    uint64_t bandwidth_cap = 0;
    auto considerCap = [&](uint64_t bps) {
        if (bps == 0) return;
        if (bandwidth_cap == 0 || bps < bandwidth_cap) bandwidth_cap = bps;
    };
    considerCap(fb.bandwidth_estimate_bps);
    considerCap(link.bandwidth_estimate_bps);
    if (link.available && link.phy_rate_bps > 0) considerCap(link.phy_rate_bps);

    const bool can_change =
        (now_ns - last_change_ns_ >= config_.min_change_interval_ns);
    if (severe || moderate) {
        if (can_change || changes_ == 0) {
            if (severe) {
                next.bitrate_bps = std::max(config_.min_bitrate_bps,
                                            current_.bitrate_bps * 3 / 4);
                next.fps = std::max(config_.min_fps, current_.fps - 5);
                next.width = evenRound(std::max(config_.min_width, current_.width * 3 / 4));
                next.height = evenRound(std::max(config_.min_height, current_.height * 3 / 4));
                next.fec_percentage = std::min(config_.max_fec_percentage,
                                               current_.fec_percentage + 30);
                if (config_.enable_gdr) {
                    next.gdr_period_frames = std::max(
                        config_.gdr_min_period_frames,
                        std::min(config_.initial_gdr_period_frames,
                                 current_.gdr_period_frames / 2));
                }
                if (next.refresh_mode == RefreshMode::Gdr) next.request_idr = true;
                next.reason = link_down ? "link_down" : "severe_degrade";
            } else {
                next.bitrate_bps = std::max(config_.min_bitrate_bps,
                                            current_.bitrate_bps * 7 / 8);
                next.fec_percentage =
                    std::min(config_.max_fec_percentage, current_.fec_percentage + 10);
                if (config_.enable_gdr) {
                    next.gdr_period_frames = std::max(
                        config_.gdr_min_period_frames,
                        std::min(config_.initial_gdr_period_frames,
                                 current_.gdr_period_frames - 5));
                }
                next.reason = "degrade";
            }
        }
    } else if (good && can_change) {
        const uint32_t cap_bw = static_cast<uint32_t>(
            static_cast<double>(config_.max_bitrate_bps) * 1.0);
        next.bitrate_bps = std::min(cap_bw,
                                    static_cast<uint32_t>(
                                        std::min<double>(config_.max_bitrate_bps,
                                                         current_.bitrate_bps * 1.08)));
        next.fps = std::min(config_.max_fps, current_.fps + 5);
        next.width = evenRound(std::min(config_.max_width, current_.width * 9 / 8));
        next.height = evenRound(std::min(config_.max_height, current_.height * 9 / 8));
        next.fec_percentage =
            std::max(config_.min_fec_percentage, current_.fec_percentage - 10);
        if (config_.enable_gdr) {
            next.gdr_period_frames =
                std::min(config_.initial_gdr_period_frames,
                         config_.gdr_min_period_frames >= config_.initial_gdr_period_frames
                             ? config_.initial_gdr_period_frames
                             : current_.gdr_period_frames + 5);
        }
        next.reason = "increase";
    }

    next.bandwidth_estimate_bps = bandwidth_cap;
    if (bandwidth_cap > 0) {
        const uint32_t cap = clampU32(
            static_cast<uint32_t>(bandwidth_cap * config_.bandwidth_utilization),
            config_.min_bitrate_bps, config_.max_bitrate_bps);
        if (next.bitrate_bps > cap) {
            next.bitrate_bps = cap;
            next.reason = "bandwidth_cap";
        }
    }
    next.bitrate_bps = clampU32(next.bitrate_bps, config_.min_bitrate_bps,
                                config_.max_bitrate_bps);
    next.fps = clampInt(next.fps, config_.min_fps, config_.max_fps);
    next.width = evenRound(clampInt(next.width, config_.min_width, config_.max_width));
    next.height = evenRound(clampInt(next.height, config_.min_height, config_.max_height));
    next.fec_percentage =
        clampInt(next.fec_percentage, config_.min_fec_percentage, config_.max_fec_percentage);
    if (!config_.enable_gdr) {
        next.refresh_mode = RefreshMode::Idr;
        next.gdr_period_frames = 0;
    } else {
        next.refresh_mode = RefreshMode::Gdr;
        next.gdr_period_frames = clampInt(next.gdr_period_frames,
                                          config_.gdr_min_period_frames,
                                          config_.gdr_max_period_frames);
    }

    const bool changed = next.bitrate_bps != current_.bitrate_bps || next.fps != current_.fps ||
                         next.width != current_.width || next.height != current_.height ||
                         next.gdr_period_frames != current_.gdr_period_frames ||
                         next.fec_percentage != current_.fec_percentage ||
                         next.refresh_mode != current_.refresh_mode;
    if (changed) {
        ++changes_;
        last_change_ns_ = now_ns;
    } else if (next.reason == "hold") {
        // keep explicit hold
    }
    current_ = next;
    return current_;
}

AdaptiveJitterBuffer::AdaptiveJitterBuffer(JitterBufferConfig config, TimestampNs start_ns)
    : config_(config), current_ms_(config.initial_ms), last_change_ns_(start_ns) {}

int AdaptiveJitterBuffer::update(const TransportFeedback& feedback, TimestampNs now_ns) {
    double desired = static_cast<double>(config_.initial_ms);
    desired += feedback.rtt_ms * config_.rtt_factor;
    desired += feedback.jitter_ms * config_.jitter_multiplier;
    desired += feedback.queue_delay_ms * 0.5;
    desired += clamp01(feedback.packet_loss_rate) * config_.loss_penalty_ms;
    int target = clampInt(static_cast<int>(std::lround(desired)), config_.min_ms,
                          config_.max_ms);
    if (updates_ == 0 || now_ns - last_change_ns_ >= config_.min_change_interval_ns) {
        if (target != current_ms_) {
            current_ms_ = target;
            last_change_ns_ = now_ns;
            ++updates_;
        }
    }
    return current_ms_;
}

BoundedFrameQueue::BoundedFrameQueue(size_t max_frames, size_t max_bytes)
    : max_frames_(std::max<size_t>(1, max_frames)), max_bytes_(std::max<size_t>(1, max_bytes)) {}

bool BoundedFrameQueue::push(const Frame& frame) {
    ++pushed_;
    while (!queue_.empty() &&
           (queue_.size() >= max_frames_ || bytes_ + frame.bytes > max_bytes_)) {
        const Frame& old = queue_.front();
        bytes_ -= old.bytes;
        ++dropped_;
        dropped_bytes_ += old.bytes;
        queue_.pop_front();
    }
    if (frame.bytes > max_bytes_ || max_frames_ == 0) {
        ++dropped_;
        dropped_bytes_ += frame.bytes;
        return false;
    }
    queue_.push_back(frame);
    bytes_ += frame.bytes;
    return true;
}

bool BoundedFrameQueue::pop(Frame* out) {
    if (!out || queue_.empty()) return false;
    *out = queue_.front();
    bytes_ -= out->bytes;
    queue_.pop_front();
    return true;
}

TokenBucketPacer::TokenBucketPacer(uint32_t bitrate_bps, size_t burst_bytes, TimestampNs start_ns)
    : bitrate_bps_(bitrate_bps), last_refill_ns_(start_ns) {
    if (burst_bytes == 0) {
        burst_bytes = std::max<size_t>(1500, static_cast<size_t>(bitrate_bps / 8 / 10));
    }
    burst_bytes_ = std::max<size_t>(1, burst_bytes);
    tokens_ = static_cast<double>(burst_bytes_);
}

void TokenBucketPacer::setBitrate(uint32_t bitrate_bps) {
    bitrate_bps_ = bitrate_bps;
}

void TokenBucketPacer::refill(TimestampNs now_ns) {
    if (now_ns <= last_refill_ns_) return;
    const double dt_s = static_cast<double>(now_ns - last_refill_ns_) / 1e9;
    const double rate_bytes_s = static_cast<double>(bitrate_bps_) / 8.0;
    tokens_ = std::min(static_cast<double>(burst_bytes_), tokens_ + dt_s * rate_bytes_s);
    last_refill_ns_ = now_ns;
}

uint64_t TokenBucketPacer::waitTimeNs(size_t bytes, TimestampNs now_ns) {
    refill(now_ns);
    if (tokens_ >= static_cast<double>(bytes)) return 0;
    if (bitrate_bps_ == 0) return 1'000'000'000ULL;
    const double need = static_cast<double>(bytes) - tokens_;
    const double rate_bytes_s = static_cast<double>(bitrate_bps_) / 8.0;
    const double wait_s = need / rate_bytes_s;
    return static_cast<uint64_t>(std::ceil(wait_s * 1e9));
}

bool TokenBucketPacer::consume(size_t bytes, TimestampNs now_ns) {
    refill(now_ns);
    if (tokens_ < static_cast<double>(bytes)) {
        ++paced_packets_;
        return false;
    }
    tokens_ -= static_cast<double>(bytes);
    ++paced_packets_;
    return true;
}

PriorityQosScheduler::PriorityQosScheduler(size_t max_bytes)
    : max_bytes_(std::max<size_t>(1, max_bytes)) {}

uint64_t PriorityQosScheduler::enqueued(TrafficClass tc) const {
    return enqueued_[static_cast<size_t>(tc)];
}

uint64_t PriorityQosScheduler::dropped(TrafficClass tc) const {
    return dropped_[static_cast<size_t>(tc)];
}

bool PriorityQosScheduler::enqueue(TrafficClass tc, std::vector<uint8_t> payload) {
    const size_t idx = static_cast<size_t>(tc);
    while (bytes_ + payload.size() > max_bytes_) {
        bool dropped_one = false;
        // Drop lowest priority first: Video, then Telemetry; never drop incoming Control.
        for (int q = 2; q >= 1; --q) {
            if (static_cast<int>(idx) <= q && !queues_[static_cast<size_t>(q)].empty()) {
                const size_t victim = static_cast<size_t>(q);
                bytes_ -= queues_[victim].front().size();
                queues_[victim].pop_front();
                ++dropped_[victim];
                dropped_one = true;
                break;
            }
        }
        if (!dropped_one) {
            ++dropped_[idx];
            return false;
        }
    }
    queues_[idx].push_back(std::move(payload));
    bytes_ += queues_[idx].back().size();
    ++enqueued_[idx];
    return true;
}

bool PriorityQosScheduler::dequeue(Packet* out) {
    if (!out) return false;
    for (size_t idx = 0; idx < 3; ++idx) {
        if (!queues_[idx].empty()) {
            out->tc = static_cast<TrafficClass>(idx);
            out->payload = std::move(queues_[idx].front());
            bytes_ -= out->payload.size();
            queues_[idx].pop_front();
            return true;
        }
    }
    return false;
}

}  // namespace lvp

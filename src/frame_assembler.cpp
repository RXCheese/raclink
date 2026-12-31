#include "lvp/frame_assembler.hpp"

#include <algorithm>

namespace lvp {

FrameAssembler::FrameAssembler(IClock& clock, size_t max_frames, size_t max_bytes,
                               TimestampNs assembly_window_ns)
    : clock_(clock), max_frames_(max_frames), max_bytes_(max_bytes), window_ns_(assembly_window_ns) {}

size_t FrameAssembler::evictOlderIncomplete(uint16_t stream_id, uint64_t before_frame_id,
                                             bool count_as_expired) {
    size_t evicted = 0;
    for (auto it = frames_.begin(); it != frames_.end();) {
        if (it->first.first < stream_id) {
            ++it;
            continue;
        }
        if (it->first.first > stream_id) break;
        if (it->first.second < before_frame_id) {
            total_bytes_ -= it->second.bytes;
            it = frames_.erase(it);
            ++evicted;
            if (count_as_expired) {
                ++expired_;
            }
        } else {
            ++it;
        }
    }
    return evicted;
}

FrameAssembler::InsertResult FrameAssembler::insert(const LvpFrameHeader& header,
                                                     std::span<const uint8_t> payload,
                                                     TimestampNs arrival_ns, AssembledFrame* completed,
                                                     std::vector<uint8_t>* assembled_payload,
                                                     size_t* evicted_incomplete) {
    const auto last_it = last_completed_by_stream_.find(header.stream_id);
    if (last_it != last_completed_by_stream_.end() && header.frame_id < last_it->second) {
        ++stale_;
        return InsertResult::Stale;
    }
    const size_t payload_bytes = payload.size();
    if (payload_bytes > max_bytes_) {
        ++rejected_;
        return InsertResult::Rejected;
    }

    const FrameKey key{header.stream_id, header.frame_id};
    auto it = frames_.find(key);
    if (it != frames_.end()) {
        Pending& pending = it->second;
        if (pending.fragment_count != header.fragment_count) {
            ++rejected_;
            return InsertResult::Rejected;
        }
        const uint16_t idx = header.fragment_index;
        if (pending.seen[idx] != 0) {
            return InsertResult::Duplicate;
        }
        if (pending.bytes + payload_bytes > max_bytes_) {
            ++rejected_;
            return InsertResult::Rejected;
        }
        pending.seen[idx] = 1;
        ++pending.received;
        pending.bytes += payload_bytes;
        pending.parts[idx].assign(payload.begin(), payload.end());
        total_bytes_ += payload_bytes;
    } else {
        if (frames_.size() >= max_frames_) {
            // Bounded memory: drop the oldest pending frame before accepting a new one.
            auto oldest = frames_.begin();
            total_bytes_ -= oldest->second.bytes;
            frames_.erase(oldest);
            ++expired_;
        }
        while (total_bytes_ + payload_bytes > max_bytes_ && !frames_.empty()) {
            auto oldest = frames_.begin();
            total_bytes_ -= oldest->second.bytes;
            frames_.erase(oldest);
            ++expired_;
        }
        Pending pending{};
        pending.frame_id = FrameId(header.frame_id);
        pending.stream_id = StreamId(header.stream_id);
        pending.kind = header.audio() ? MediaKind::Audio : MediaKind::Video;
        pending.frame_type = header.frame_type;
        pending.fragment_count = header.fragment_count;
        pending.received = 1;
        pending.keyframe = header.keyframe();
        pending.disposable = header.disposable();
        pending.first_ns = arrival_ns;
        pending.bytes = payload_bytes;
        pending.seen.assign(header.fragment_count, 0);
        pending.seen[header.fragment_index] = 1;
        pending.parts.resize(header.fragment_count);
        pending.parts[header.fragment_index].assign(payload.begin(), payload.end());
        total_bytes_ += payload_bytes;
        it = frames_.emplace(key, std::move(pending)).first;
    }

    Pending& pending = it->second;
    if (pending.received < pending.fragment_count) {
        return InsertResult::Incomplete;
    }

    AssembledFrame result{};
    result.frame_id = FrameId(header.frame_id);
    result.stream_id = StreamId(header.stream_id);
    result.kind = pending.kind;
    result.frame_type = header.frame_type;
    result.fragment_count = pending.fragment_count;
    result.keyframe = pending.keyframe;
    result.disposable = pending.disposable;
    result.first_fragment_ns = pending.first_ns;
    result.complete_ns = arrival_ns;
    if (completed != nullptr) {
        *completed = result;
    }
    if (assembled_payload != nullptr) {
        size_t total = 0;
        for (const auto& part : pending.parts) {
            total += part.size();
        }
        assembled_payload->clear();
        assembled_payload->reserve(total);
        for (const auto& part : pending.parts) {
            assembled_payload->insert(assembled_payload->end(), part.begin(), part.end());
        }
    }
    last_completed_by_stream_[header.stream_id] = header.frame_id;
    total_bytes_ -= pending.bytes;
    frames_.erase(it);

    if (evicted_incomplete != nullptr) {
        *evicted_incomplete = evictOlderIncomplete(header.stream_id, header.frame_id, true);
    }
    return InsertResult::Completed;
}

size_t FrameAssembler::expire(TimestampNs now_ns) {
    size_t expired = 0;
    for (auto it = frames_.begin(); it != frames_.end();) {
        if (now_ns - it->second.first_ns >= window_ns_) {
            total_bytes_ -= it->second.bytes;
            it = frames_.erase(it);
            ++expired;
            ++expired_;
        } else {
            ++it;
        }
    }
    return expired;
}

}  // namespace lvp

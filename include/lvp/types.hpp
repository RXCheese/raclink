#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <type_traits>

namespace lvp {

template <typename Tag, typename T>
class StrongId {
public:
    using ValueType = T;
    constexpr StrongId() = default;
    explicit constexpr StrongId(T value) : value_(value) {}

    constexpr T value() const noexcept { return value_; }
    constexpr bool valid() const noexcept { return value_ != T{}; }

    constexpr bool operator==(const StrongId&) const = default;
    constexpr auto operator<=>(const StrongId&) const = default;

private:
    T value_{};
};

struct SessionTag {};
struct StreamTag {};
struct ConnectionTag {};
struct GroupTag {};
struct FrameTag {};

using SessionId = StrongId<SessionTag, std::array<uint8_t, 16>>;
using StreamId = StrongId<StreamTag, uint16_t>;
using ConnectionId = StrongId<ConnectionTag, uint16_t>;
using GroupId = StrongId<GroupTag, uint16_t>;
using FrameId = StrongId<FrameTag, uint64_t>;

using TimestampNs = int64_t;
using DurationUs = uint32_t;

template <typename T>
struct Metric {
    bool valid = false;
    T value{};

    static Metric<T> unavailable() { return Metric<T>{}; }
    static Metric<T> of(T v) { return Metric<T>{true, v}; }
};

enum class FrameType : uint8_t {
    Unknown = 0,
    Idr = 1,
    I = 2,
    P = 3,
    B = 4,
};

enum class StreamPriority : uint8_t {
    P1 = 1,
    P2 = 2,
    P3 = 3,
    P4 = 4,
};

enum class MediaKind : uint8_t {
    Video = 0,
    Audio = 1,
};

enum class CodecType : uint8_t {
    H264 = 0,
    H265 = 1,
    VP8 = 2,
    VP9 = 3,
    AV1 = 4,
    AAC = 5,
    OPUS = 6,
    Unknown = 255,
};

}  // namespace lvp

namespace std {
template <typename Tag, typename T>
struct hash<lvp::StrongId<Tag, T>> {
    size_t operator()(const lvp::StrongId<Tag, T>& id) const noexcept {
        if constexpr (std::is_integral_v<T>) {
            return std::hash<T>{}(id.value());
        } else {
            size_t h = 0;
            for (auto b : id.value()) {
                h = (h * 1315423911u) ^ b;
            }
            return h;
        }
    }
};
}  // namespace std

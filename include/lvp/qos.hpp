#pragma once

#include <cstdint>

#include "lvp/result.hpp"

namespace lvp {

enum class TrafficClass : uint8_t {
    Control = 0,
    Telemetry = 1,
    Video = 2,
};

inline const char* trafficClassName(TrafficClass tc) {
    switch (tc) {
        case TrafficClass::Control:
            return "control";
        case TrafficClass::Telemetry:
            return "telemetry";
        case TrafficClass::Video:
            return "video";
        default:
            return "unknown";
    }
}

// Platform hint; -1 means "leave unchanged". Applied only by an OS-aware mapper.
struct QosPolicy {
    int dscp = -1;
    int wmm_access_category = -1;
    int five_qi = -1;
    uint32_t reserved_bandwidth_kbps = 0;
};

// QoS mapping boundary (ADR-0017). NoopQosMapper keeps the default OS behavior.
class IQosMapper {
public:
    virtual ~IQosMapper() = default;
    virtual QosPolicy policy(TrafficClass tc) const = 0;
    virtual Result<void> apply(TrafficClass tc, int socket_fd) = 0;
};

class NoopQosMapper final : public IQosMapper {
public:
    QosPolicy policy(TrafficClass) const override { return QosPolicy{}; }
    Result<void> apply(TrafficClass, int) override { return {}; }
};

// Linux DSCP mapper: Control uses EF-like DSCP 46, Telemetry AF41 DSCP 34,
// Video AF41 DSCP 34 by default. Applies IP_TOS (and SO_PRIORITY) best effort.
class DscpQosMapper final : public IQosMapper {
public:
    DscpQosMapper(int control_dscp = 46, int telemetry_dscp = 34, int video_dscp = 34);
    QosPolicy policy(TrafficClass tc) const override;
    Result<void> apply(TrafficClass tc, int socket_fd) override;

private:
    int dscp_[3] = {46, 34, 34};
};

}  // namespace lvp

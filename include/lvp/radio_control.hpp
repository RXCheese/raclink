#pragma once

#include <cstdint>

#include "lvp/result.hpp"

namespace lvp {

// Optional radio configuration request. Fields are hints; adapters must
// validate them against RadioCapabilities and return explicit errors.
struct LinkConfig {
    uint32_t link_id = 0;
    int channel = -1;
    int bandwidth_mhz = 0;
    int max_mcs = -1;
    int tx_power_dbm = 0;
    bool prefer_short_range = false;
};

struct RadioCapabilities {
    bool supported = false;
    bool supports_channel = false;
    bool supports_bandwidth = false;
    bool supports_mcs_limit = false;
    bool supports_tx_power = false;
    int min_frequency_mhz = 0;
    int max_frequency_mhz = 0;
};

// Radio control adapter boundary (ADR-0017). Read-only/absent radios use
// NullRadioControl and report NotSupported instead of silently succeeding.
class IRadioControl {
public:
    virtual ~IRadioControl() = default;
    virtual Result<void> applyLinkConfig(const LinkConfig& config) = 0;
    virtual Result<RadioCapabilities> capabilities() const = 0;
};

class NullRadioControl final : public IRadioControl {
public:
    Result<void> applyLinkConfig(const LinkConfig&) override {
        return makeError(ErrorCode::NotSupported, "radio control unavailable");
    }
    Result<RadioCapabilities> capabilities() const override { return RadioCapabilities{}; }
};

}  // namespace lvp

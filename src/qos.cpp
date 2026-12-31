#include "lvp/qos.hpp"

#include <netinet/in.h>
#include <sys/socket.h>

namespace lvp {

DscpQosMapper::DscpQosMapper(int control_dscp, int telemetry_dscp, int video_dscp) {
    dscp_[0] = control_dscp;
    dscp_[1] = telemetry_dscp;
    dscp_[2] = video_dscp;
}

QosPolicy DscpQosMapper::policy(TrafficClass tc) const {
    QosPolicy p{};
    const int idx = static_cast<int>(tc);
    if (idx < 0 || idx > 2) return p;
    p.dscp = dscp_[idx];
    return p;
}

Result<void> DscpQosMapper::apply(TrafficClass tc, int socket_fd) {
    if (socket_fd < 0) return makeError(ErrorCode::InvalidArgument, "invalid qos socket fd");
    const QosPolicy p = policy(tc);
    if (p.dscp < 0) return {};
    // IPv4 TOS field: DSCP occupies the upper 6 bits (DSCP << 2).
    const int tos = (p.dscp & 0x3f) << 2;
    if (::setsockopt(socket_fd, IPPROTO_IP, IP_TOS, &tos, sizeof(tos)) != 0) {
        return makeError(ErrorCode::Internal, "setsockopt IP_TOS failed");
    }
    // SO_PRIORITY is best effort (may require privileges); ignore failure.
    int prio = (p.dscp & 0x3f);
    (void)::setsockopt(socket_fd, SOL_SOCKET, SO_PRIORITY, &prio, sizeof(prio));
    return {};
}

}  // namespace lvp

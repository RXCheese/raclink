#include <gst/gst.h>

#include <cstdio>
#include <string>
#include <vector>

namespace {

struct Probe {
    const char* name;
    bool required_for_webrtc = false;
};

bool hasElement(const char* name) {
    GstElementFactory* factory = gst_element_factory_find(name);
    if (factory == nullptr) return false;
    gst_object_unref(factory);
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    gst_init(&argc, &argv);

    guint major = 0, minor = 0, micro = 0, nano = 0;
    gst_version(&major, &minor, &micro, &nano);

    const std::vector<Probe> probes = {
        {"webrtcbin", true},
        {"nicesrc", true},
        {"nicesink", true},
        {"dtlssrtpenc", true},
        {"dtlssrtpdec", true},
        {"sctpenc", true},
        {"sctpdec", true},
        {"rtph265pay", true},
        {"rtph265depay", true},
        {"rtph264pay", true},
        {"rtph264depay", true},
        {"rtprtxsend", false},
        {"rtprtxreceive", false},
        {"rtpulpfecenc", false},
        {"rtpulpfecdec", false},
        {"rtpjitterbuffer", false},
        {"rtpgccbwe", false},
        {"vp8enc", false},
        {"vp8dec", false},
        {"av1enc", false},
        {"av1dec", false},
    };

    bool webrtc_ready = true;
    bool h265_rtp_ready = true;
    bool data_channel_ready = true;
    bool rtx_ready = true;
    bool fec_ready = true;
    bool gcc_ready = false;

    std::printf("{\"probe\":\"webrtc_phase0\",\"gstreamer_version\":\"%u.%u.%u\",\"elements\":{",
                major, minor, micro);
    for (size_t i = 0; i < probes.size(); ++i) {
        const bool present = hasElement(probes[i].name);
        std::printf("%s\"%s\":%s", i == 0 ? "" : ",", probes[i].name,
                    present ? "true" : "false");
        if (probes[i].required_for_webrtc && !present) webrtc_ready = false;
        if ((std::string(probes[i].name) == "rtph265pay" ||
             std::string(probes[i].name) == "rtph265depay") &&
            !present) {
            h265_rtp_ready = false;
        }
        if ((std::string(probes[i].name) == "sctpenc" ||
             std::string(probes[i].name) == "sctpdec") &&
            !present) {
            data_channel_ready = false;
        }
        if ((std::string(probes[i].name) == "rtprtxsend" ||
             std::string(probes[i].name) == "rtprtxreceive") &&
            !present) {
            rtx_ready = false;
        }
        if ((std::string(probes[i].name) == "rtpulpfecenc" ||
             std::string(probes[i].name) == "rtpulpfecdec") &&
            !present) {
            fec_ready = false;
        }
        if (std::string(probes[i].name) == "rtpgccbwe" && present) gcc_ready = true;
    }
    std::printf("},\"webrtc_ready\":%s,\"h265_rtp_ready\":%s,\"data_channel_ready\":%s,"
                "\"rtx_ready\":%s,\"fec_ready\":%s,\"gcc_ready\":%s}\n",
                webrtc_ready ? "true" : "false", h265_rtp_ready ? "true" : "false",
                data_channel_ready ? "true" : "false", rtx_ready ? "true" : "false",
                fec_ready ? "true" : "false", gcc_ready ? "true" : "false");

    gst_deinit();
    return 0;
}

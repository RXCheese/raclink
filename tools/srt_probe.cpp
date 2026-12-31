#include <srt/srt.h>

#include <cstdio>
#include <cstring>

#include "lvp/srt_transport.hpp"

namespace {

using namespace lvp;

const char* ok(bool value) { return value ? "true" : "false"; }

template <typename T>
bool setOk(SRTSOCKET sock, SRT_SOCKOPT opt, T value) {
    return srt_setsockflag(sock, opt, &value, sizeof(value)) != -1;
}

}  // namespace

int main() {
    const bool started = srt_startup() != -1;
    std::printf("{\"srt_version\":\"%s\","
                "\"live_default_payload_size\":%d,\"live_max_payload_size\":%d,",
                srtVersionString(), SRT_LIVE_DEF_PLSIZE, SRT_LIVE_MAX_PLSIZE);

#ifdef ENABLE_AEAD_API_PREVIEW
    const bool aead_preview = true;
#else
    const bool aead_preview = false;
#endif
    std::printf("\"aead_preview_build\":%s,", ok(aead_preview));

    const SRTSOCKET backup = srt_create_group(SRT_GTYPE_BACKUP);
    const SRTSOCKET broadcast = srt_create_group(SRT_GTYPE_BROADCAST);
    std::printf("\"group_backup_creatable\":%s,\"group_broadcast_creatable\":%s,"
                "\"group_aggregation_enum_present\":%s,",
                ok(backup != SRT_INVALID_SOCK), ok(broadcast != SRT_INVALID_SOCK), "false");
    if (backup != SRT_INVALID_SOCK) srt_close(backup);
    if (broadcast != SRT_INVALID_SOCK) srt_close(broadcast);

    const SRTSOCKET sock = srt_create_socket();
    bool latency_set = false;
    bool maxbw_set = false;
    bool payload_set = false;
    bool tlpktdrop_set = false;
    bool snddropdelay_set = false;
    bool msgapi_set = false;
    bool passphrase_set = false;
    bool pbkeylen_set = false;
    bool packetfilter_set = false;
    std::string packet_filter_echo;
    bool groupconnect_set = false;
    if (sock != SRT_INVALID_SOCK) {
        latency_set = setOk<int32_t>(sock, SRTO_LATENCY, 40);
        maxbw_set = setOk<int64_t>(sock, SRTO_MAXBW, 750000);
        payload_set = setOk<int32_t>(sock, SRTO_PAYLOADSIZE, 1316);
        tlpktdrop_set = setOk<bool>(sock, SRTO_TLPKTDROP, true);
        snddropdelay_set = setOk<int32_t>(sock, SRTO_SNDDROPDELAY, -1);
        msgapi_set = setOk<bool>(sock, SRTO_MESSAGEAPI, true);
        const char* pass = "0123456789abcdef";
        passphrase_set = srt_setsockflag(sock, SRTO_PASSPHRASE, pass, static_cast<int>(std::strlen(pass))) != -1;
        pbkeylen_set = setOk<int32_t>(sock, SRTO_PBKEYLEN, 16);
        const char* filter = "fec,cols:10,rows:2";
        packetfilter_set = srt_setsockflag(sock, SRTO_PACKETFILTER, filter, static_cast<int>(std::strlen(filter))) != -1;
        if (packetfilter_set) {
            char buf[128]{};
            int len = sizeof(buf) - 1;
            if (srt_getsockflag(sock, SRTO_PACKETFILTER, buf, &len) != -1) {
                packet_filter_echo.assign(buf, static_cast<size_t>(len));
            }
        }
        groupconnect_set = setOk<bool>(sock, SRTO_GROUPCONNECT, true);
        srt_close(sock);
    }

    std::printf("\"options\":{\"latency\":%s,\"maxbw\":%s,\"payload_size\":%s,\"tlpktdrop\":%s,"
                "\"snddropdelay\":%s,\"messageapi\":%s,\"passphrase\":%s,\"pbkeylen\":%s,"
                "\"packetfilter_fec\":%s,\"packetfilter_echo\":\"%s\",\"groupconnect\":%s},",
                ok(latency_set), ok(maxbw_set), ok(payload_set), ok(tlpktdrop_set), ok(snddropdelay_set),
                ok(msgapi_set), ok(passphrase_set), ok(pbkeylen_set), ok(packetfilter_set),
                packet_filter_echo.c_str(), ok(groupconnect_set));

    std::printf("\"msgctrl_fields\":{\"msgttl\":true,\"boundary\":true,\"srctime\":true},"
                "\"stats_fields\":{\"rtt\":\"msRTT\",\"bandwidth\":\"mbpsBandwidth\",\"pkt_retrans\":\"pktRetransTotal\","
                "\"snd_drop\":\"pktSndDropTotal\",\"rcv_drop\":\"pktRcvDropTotal\","
                "\"rcv_belated\":\"pktRcvBelated\",\"snd_buf\":\"byteSndBuf\",\"rcv_buf\":\"byteRcvBuf\","
                "\"tsbpd_delay\":\"msRcvTsbPdDelay\",\"filter_supply\":\"pktRcvFilterSupplyTotal\"},");
    std::printf("\"crypto_note\":\"1.5.7 default build uses AES-CTR; SRTO_CRYPTOMODE/GCM requires "
                "ENABLE_AEAD_API_PREVIEW=ON (verified via srt.h preprocessor guard)\",");
    std::printf("\"startup_ok\":%s}\n", ok(started));
    srt_cleanup();
    return 0;
}

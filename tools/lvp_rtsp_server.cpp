// Optional RTSP egress service built on GStreamer RTSP Server.
// Pulls MPEG-TS from an LVP receiver egress (mpegts_udp) and exposes standard
// RTSP/RTP to multiple clients; GstRtspServer handles per-client RTP/RTCP
// fan-out and slow-client isolation (shared media).
#include <gst/gst.h>
#include <gst/rtsp-server/rtsp-server.h>

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

GMainLoop* g_loop = nullptr;

void handleSignal(int) {
    if (g_loop != nullptr) g_main_loop_quit(g_loop);
}

std::string argValue(int argc, char** argv, const std::string& key, const std::string& def) {
    for (int i = 1; i + 1 < argc; ++i) {
        if (key == argv[i]) return argv[i + 1];
    }
    return def;
}

bool hasFlag(int argc, char** argv, const std::string& key) {
    for (int i = 1; i < argc; ++i) {
        if (key == argv[i]) return true;
    }
    return false;
}

}  // namespace

int main(int argc, char** argv) {
    const int rtsp_port = std::atoi(argValue(argc, argv, "--rtsp-port", "8554").c_str());
    const int ts_port = std::atoi(argValue(argc, argv, "--ts-port", "35000").c_str());
    const std::string mount = argValue(argc, argv, "--mount", "/lvp");
    const bool with_audio = hasFlag(argc, argv, "--audio");
    if (rtsp_port <= 0 || rtsp_port > 65535 || ts_port <= 0 || ts_port > 65535 || mount.empty() || mount[0] != '/') {
        std::fprintf(stderr, "lvp_rtsp_server: invalid args\n");
        return 2;
    }

    gst_init(&argc, &argv);
    GstRTSPServer* server = gst_rtsp_server_new();
    const std::string service = std::to_string(rtsp_port);
    g_object_set(server, "service", service.c_str(), nullptr);
    GstRTSPMountPoints* mounts = gst_rtsp_server_get_mount_points(server);
    GstRTSPMediaFactory* factory = gst_rtsp_media_factory_new();
    std::string launch =
        "udpsrc port=" + std::to_string(ts_port) +
        " caps=\"video/mpegts,systemstream=(boolean)true,packetsize=(int)188\" ! "
        "tsdemux name=demux ! queue ! h264parse ! rtph264pay name=pay0 pt=96";
    if (with_audio) {
        launch += " demux. ! queue ! aacparse ! rtpmp4gpay name=pay1 pt=97";
    }
    gst_rtsp_media_factory_set_launch(factory, launch.c_str());
    gst_rtsp_media_factory_set_shared(factory, TRUE);
    g_object_set(factory, "latency", 100, nullptr);
    gst_rtsp_mount_points_add_factory(mounts, mount.c_str(), factory);
    g_object_unref(mounts);
    if (gst_rtsp_server_attach(server, nullptr) == 0) {
        std::fprintf(stderr, "lvp_rtsp_server: failed to attach RTSP server on port %d\n", rtsp_port);
        g_object_unref(server);
        return 1;
    }

    g_loop = g_main_loop_new(nullptr, FALSE);
    std::signal(SIGINT, handleSignal);
    std::signal(SIGTERM, handleSignal);
    std::fprintf(stderr, "[rtsp] ready rtsp://0.0.0.0:%d%s ts_udp_port=%d audio=%d\n", rtsp_port,
                 mount.c_str(), ts_port, with_audio ? 1 : 0);
    std::fflush(stderr);
    g_main_loop_run(g_loop);
    g_main_loop_unref(g_loop);
    g_object_unref(server);
    return 0;
}

cmake_minimum_required(VERSION 3.25)
project(LVP VERSION 0.2.0 LANGUAGES CXX C)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(SRT_PREFIX "" CACHE PATH "libsrt install prefix")
if(NOT SRT_PREFIX AND DEFINED ENV{SRT_PREFIX})
    set(SRT_PREFIX "$ENV{SRT_PREFIX}")
endif()
set(OPENSSL_PREFIX "" CACHE PATH "OpenSSL dev prefix (headers + libcrypto)")
if(NOT OPENSSL_PREFIX AND DEFINED ENV{OPENSSL_PREFIX})
    set(OPENSSL_PREFIX "$ENV{OPENSSL_PREFIX}")
endif()
set(GSTREAMER_ROOT "" CACHE PATH "GStreamer dev root (includes gstreamer-1.0, glib-2.0, lib)")
if(NOT GSTREAMER_ROOT AND DEFINED ENV{GSTREAMER_ROOT})
    set(GSTREAMER_ROOT "$ENV{GSTREAMER_ROOT}")
endif()

find_path(SRT_INCLUDE_DIR
    NAMES srt/srt.h
    HINTS "${SRT_PREFIX}/include" /usr/local/include /usr/include
)
find_library(SRT_LIBRARY
    NAMES srt
    HINTS "${SRT_PREFIX}/lib" /usr/local/lib /usr/lib /usr/lib/x86_64-linux-gnu
)
if(NOT SRT_INCLUDE_DIR OR NOT SRT_LIBRARY)
    message(FATAL_ERROR "libsrt not found. Set -DSRT_PREFIX=<prefix> (include/srt/srt.h + lib/libsrt.so).")
endif()
message(STATUS "LVP: libsrt include=${SRT_INCLUDE_DIR}, library=${SRT_LIBRARY}")

find_path(OPENSSL_INCLUDE_DIR
    NAMES openssl/evp.h
    HINTS "${OPENSSL_PREFIX}/include" /usr/local/include /usr/include
)
find_library(CRYPTO_LIBRARY
    NAMES crypto
    HINTS "${OPENSSL_PREFIX}/lib" /usr/local/lib /usr/lib /usr/lib/x86_64-linux-gnu
)
if(NOT OPENSSL_INCLUDE_DIR OR NOT CRYPTO_LIBRARY)
    message(FATAL_ERROR "OpenSSL dev not found. Set -DOPENSSL_PREFIX=<prefix> (include/openssl/evp.h + lib/libcrypto).")
endif()
message(STATUS "LVP: openssl include=${OPENSSL_INCLUDE_DIR}, crypto=${CRYPTO_LIBRARY}")

add_library(SRT::srt SHARED IMPORTED)
set_target_properties(SRT::srt PROPERTIES
    IMPORTED_LOCATION "${SRT_LIBRARY}"
    INTERFACE_INCLUDE_DIRECTORIES "${SRT_INCLUDE_DIR}"
)
add_library(OpenSSL::Crypto UNKNOWN IMPORTED)
set_target_properties(OpenSSL::Crypto PROPERTIES
    IMPORTED_LOCATION "${CRYPTO_LIBRARY}"
    INTERFACE_INCLUDE_DIRECTORIES "${OPENSSL_INCLUDE_DIR}"
)
get_filename_component(SRT_LIB_DIR "${SRT_LIBRARY}" DIRECTORY)
get_filename_component(CRYPTO_LIB_DIR "${CRYPTO_LIBRARY}" DIRECTORY)
list(APPEND CMAKE_BUILD_RPATH "${SRT_LIB_DIR}" "${CRYPTO_LIB_DIR}")

find_package(Threads REQUIRED)

add_library(lvp_core STATIC
    src/clock.cpp
    src/buffer_pool.cpp
    src/frame_header.cpp
    src/frame_assembler.cpp
    src/budget_controller.cpp
    src/encoder_command_queue.cpp
    src/link_monitor.cpp
    src/link_aware_controller.cpp
    src/adaptive_media.cpp
    src/qos.cpp
    src/security_identity.cpp
)
target_include_directories(lvp_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_options(lvp_core PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(lvp_core PUBLIC Threads::Threads OpenSSL::Crypto)

add_library(lvp_srt STATIC
    src/srt_transport.cpp
)
target_include_directories(lvp_srt PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_options(lvp_srt PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(lvp_srt PUBLIC lvp_core SRT::srt Threads::Threads)

add_library(lvp_sdk STATIC
    src/control_channel.cpp
    src/stream_sender.cpp
    src/stream_receiver.cpp
    src/sdk_sender.cpp
    src/sdk_receiver.cpp
)
target_include_directories(lvp_sdk PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_options(lvp_sdk PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(lvp_sdk PUBLIC lvp_core lvp_srt OpenSSL::Crypto Threads::Threads)

add_executable(lvp_srt_spike tools/srt_spike.cpp)
target_link_libraries(lvp_srt_spike PRIVATE lvp_srt lvp_core)
target_compile_options(lvp_srt_spike PRIVATE -Wall -Wextra -Wpedantic)

add_executable(lvp_srt_probe tools/srt_probe.cpp)
target_link_libraries(lvp_srt_probe PRIVATE lvp_srt lvp_core)
target_compile_options(lvp_srt_probe PRIVATE -Wall -Wextra -Wpedantic)

# Optional GStreamer media adapter (found from local dev root or system pkg).
find_path(GST_INCLUDE_DIR gst/gst.h HINTS "${GSTREAMER_ROOT}/include/gstreamer-1.0" /usr/include/gstreamer-1.0)
find_path(GLIB_INCLUDE_DIR glib.h HINTS "${GSTREAMER_ROOT}/include/glib-2.0" /usr/include/glib-2.0)
find_path(GLIBCONFIG_INCLUDE_DIR glibconfig.h
    HINTS "${GSTREAMER_ROOT}/lib/glib-2.0/include" "${GSTREAMER_ROOT}/lib/x86_64-linux-gnu/glib-2.0/include"
          /usr/lib/x86_64-linux-gnu/glib-2.0/include /usr/lib/glib-2.0/include)
find_library(GSTREAMER_LIB gstreamer-1.0
    HINTS "${GSTREAMER_ROOT}/lib" "${GSTREAMER_ROOT}/lib/x86_64-linux-gnu" /usr/lib/x86_64-linux-gnu)
find_library(GSTAPP_LIB gstapp-1.0
    HINTS "${GSTREAMER_ROOT}/lib" "${GSTREAMER_ROOT}/lib/x86_64-linux-gnu" /usr/lib/x86_64-linux-gnu)
find_library(GSTVIDEO_LIB gstvideo-1.0
    HINTS "${GSTREAMER_ROOT}/lib" "${GSTREAMER_ROOT}/lib/x86_64-linux-gnu" /usr/lib/x86_64-linux-gnu)
find_library(GOBJECT_LIB gobject-2.0
    HINTS "${GSTREAMER_ROOT}/lib" "${GSTREAMER_ROOT}/lib/x86_64-linux-gnu" /usr/lib/x86_64-linux-gnu)
find_library(GLIB_LIB glib-2.0
    HINTS "${GSTREAMER_ROOT}/lib" "${GSTREAMER_ROOT}/lib/x86_64-linux-gnu" /usr/lib/x86_64-linux-gnu)
set(LVP_GSTREAMER_FOUND FALSE)
if(GST_INCLUDE_DIR AND GLIB_INCLUDE_DIR AND GLIBCONFIG_INCLUDE_DIR AND GSTREAMER_LIB AND GSTAPP_LIB
   AND GSTVIDEO_LIB AND GOBJECT_LIB AND GLIB_LIB)
    set(LVP_GSTREAMER_FOUND TRUE)
endif()
if(LVP_GSTREAMER_FOUND)
    message(STATUS "LVP: GStreamer adapter ENABLED")
    add_library(lvp_gst STATIC src/gst_media.cpp)
    target_include_directories(lvp_gst PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_include_directories(lvp_gst PRIVATE
        "${GST_INCLUDE_DIR}" "${GLIB_INCLUDE_DIR}" "${GLIBCONFIG_INCLUDE_DIR}")
    target_compile_definitions(lvp_gst PUBLIC LVP_WITH_GSTREAMER=1)
    target_compile_options(lvp_gst PRIVATE -Wall -Wextra -Wpedantic)
    target_link_libraries(lvp_gst PUBLIC lvp_core
        "${GSTREAMER_LIB}" "${GSTAPP_LIB}" "${GSTVIDEO_LIB}" "${GOBJECT_LIB}" "${GLIB_LIB}" Threads::Threads)

    # Isolated GStreamer pipeline bridge for decode-encode (no libsrt linked).
    add_executable(lvp_gst_bridge tools/lvp_gst_bridge.cpp)
    target_link_libraries(lvp_gst_bridge PRIVATE lvp_gst lvp_core)
    target_compile_options(lvp_gst_bridge PRIVATE -Wall -Wextra -Wpedantic)

    # Phase 0 WebRTC capability probe (reports available GStreamer WebRTC elements).
    add_executable(lvp_webrtc_probe tools/lvp_webrtc_probe.cpp)
    target_include_directories(lvp_webrtc_probe PRIVATE
        "${GST_INCLUDE_DIR}" "${GLIB_INCLUDE_DIR}" "${GLIBCONFIG_INCLUDE_DIR}")
    target_compile_options(lvp_webrtc_probe PRIVATE -Wall -Wextra -Wpedantic)
    target_link_libraries(lvp_webrtc_probe PRIVATE
        "${GSTREAMER_LIB}" "${GOBJECT_LIB}" "${GLIB_LIB}" Threads::Threads)

    # Optional native WebRTC peer (GStreamer webrtcbin + H.265/H.264 + DataChannel).
    set(WEBRTC_DEV_PREFIX "" CACHE PATH "Optional GStreamer plugins-bad dev prefix (webrtc headers)")
    find_path(WEBRTC_INCLUDE_DIR gst/webrtc/webrtc.h
        HINTS "${WEBRTC_DEV_PREFIX}/include/gstreamer-1.0" "${GSTREAMER_ROOT}/include/gstreamer-1.0"
              /usr/include/gstreamer-1.0)
    find_library(GSTWEBRTC_LIB gstwebrtc-1.0
        HINTS "${WEBRTC_DEV_PREFIX}/lib" "${WEBRTC_DEV_PREFIX}/lib/x86_64-linux-gnu"
              "${GSTREAMER_ROOT}/lib" "${GSTREAMER_ROOT}/lib/x86_64-linux-gnu" /usr/lib/x86_64-linux-gnu)
    find_library(GSTSDP_LIB gstsdp-1.0
        HINTS "${WEBRTC_DEV_PREFIX}/lib" "${WEBRTC_DEV_PREFIX}/lib/x86_64-linux-gnu"
              "${GSTREAMER_ROOT}/lib" "${GSTREAMER_ROOT}/lib/x86_64-linux-gnu" /usr/lib/x86_64-linux-gnu)
    if(WEBRTC_INCLUDE_DIR AND GSTWEBRTC_LIB AND GSTSDP_LIB)
        set(LVP_WEBRTC_PEER_FOUND TRUE)
        message(STATUS "LVP: native WebRTC peer ENABLED")
        add_executable(lvp_webrtc_peer tools/lvp_webrtc_peer.cpp)
        target_include_directories(lvp_webrtc_peer PRIVATE
            "${GST_INCLUDE_DIR}" "${GLIB_INCLUDE_DIR}" "${GLIBCONFIG_INCLUDE_DIR}" "${WEBRTC_INCLUDE_DIR}")
        target_compile_definitions(lvp_webrtc_peer PRIVATE GST_USE_UNSTABLE_API)
        target_compile_options(lvp_webrtc_peer PRIVATE -Wall -Wextra -Wpedantic)
        target_link_libraries(lvp_webrtc_peer PRIVATE
            "${GSTREAMER_LIB}" "${GSTAPP_LIB}" "${GSTVIDEO_LIB}" "${GSTWEBRTC_LIB}" "${GSTSDP_LIB}"
            "${GOBJECT_LIB}" "${GLIB_LIB}" Threads::Threads)
    else()
        message(STATUS "LVP: native WebRTC peer disabled (missing gst/webrtc dev headers or libgstwebrtc)")
    endif()

    # Minimal controllable native RTP path (H.264 + UDP + LVP control channel).
    add_executable(lvp_rtp_peer tools/lvp_rtp_peer.cpp)
    target_include_directories(lvp_rtp_peer PRIVATE
        "${GST_INCLUDE_DIR}" "${GLIB_INCLUDE_DIR}" "${GLIBCONFIG_INCLUDE_DIR}")
    target_compile_options(lvp_rtp_peer PRIVATE -Wall -Wextra -Wpedantic)
    target_link_libraries(lvp_rtp_peer PRIVATE
        lvp_sdk lvp_core "${GSTREAMER_LIB}" "${GSTAPP_LIB}" "${GSTVIDEO_LIB}" "${GOBJECT_LIB}"
        "${GLIB_LIB}" Threads::Threads)

    # Optional RTSP server egress helper (GStreamer RTSP Server library).
    set(RTSP_SERVER_PREFIX "" CACHE PATH "Optional GStreamer RTSP Server prefix")
    find_path(RTSP_SERVER_INCLUDE_DIR gst/rtsp-server/rtsp-server.h
        HINTS "${RTSP_SERVER_PREFIX}/include/gstreamer-1.0" "${GSTREAMER_ROOT}/include/gstreamer-1.0"
              /usr/include/gstreamer-1.0)
    find_library(RTSP_SERVER_LIB gstrtspserver-1.0
        HINTS "${RTSP_SERVER_PREFIX}/lib" "${RTSP_SERVER_PREFIX}/lib/x86_64-linux-gnu"
              "${GSTREAMER_ROOT}/lib" "${GSTREAMER_ROOT}/lib/x86_64-linux-gnu" /usr/lib/x86_64-linux-gnu)
    if(RTSP_SERVER_INCLUDE_DIR AND RTSP_SERVER_LIB)
        message(STATUS "LVP: RTSP server egress tool ENABLED")
        add_executable(lvp_rtsp_server tools/lvp_rtsp_server.cpp)
        target_include_directories(lvp_rtsp_server PRIVATE
            "${GST_INCLUDE_DIR}" "${GLIB_INCLUDE_DIR}" "${GLIBCONFIG_INCLUDE_DIR}" "${RTSP_SERVER_INCLUDE_DIR}")
        target_compile_options(lvp_rtsp_server PRIVATE -Wall -Wextra -Wpedantic)
        target_link_libraries(lvp_rtsp_server PRIVATE
            "${RTSP_SERVER_LIB}" "${GSTREAMER_LIB}" "${GOBJECT_LIB}" "${GLIB_LIB}" Threads::Threads)
        get_filename_component(RTSP_SERVER_LIB_DIR "${RTSP_SERVER_LIB}" DIRECTORY)
        set_target_properties(lvp_rtsp_server PROPERTIES BUILD_RPATH "${RTSP_SERVER_LIB_DIR}")
    else()
        message(STATUS "LVP: RTSP server library not found; lvp_rtsp_server disabled")
    endif()
else()
    message(WARNING "LVP: GStreamer dev not found; building without GStreamer adapter")
endif()

function(lvp_add_app name source)
    add_executable(${name} ${source})
    target_link_libraries(${name} PRIVATE lvp_sdk lvp_core)
    target_compile_options(${name} PRIVATE -Wall -Wextra -Wpedantic)
    if(LVP_GSTREAMER_FOUND)
        target_link_libraries(${name} PRIVATE lvp_gst)
    endif()
endfunction()

lvp_add_app(lvp_sender tools/lvp_sender.cpp)
lvp_add_app(lvp_receiver tools/lvp_receiver.cpp)
lvp_add_app(lvp_relay tools/lvp_relay.cpp)

option(LVP_BUILD_TESTS "Build tests" ON)
if(LVP_BUILD_TESTS)
    enable_testing()
    add_executable(lvp_phase0_tests tests/phase0_tests.cpp)
    target_link_libraries(lvp_phase0_tests PRIVATE lvp_sdk lvp_core)
    target_compile_options(lvp_phase0_tests PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME phase0_tests COMMAND lvp_phase0_tests)

    add_executable(lvp_phase1_tests tests/phase1_tests.cpp)
    target_link_libraries(lvp_phase1_tests PRIVATE lvp_sdk lvp_core)
    target_compile_options(lvp_phase1_tests PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME phase1_tests COMMAND lvp_phase1_tests)
    set_tests_properties(phase1_tests PROPERTIES TIMEOUT 60)

    add_test(NAME plan_b_e2e
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/plan_b_e2e.sh" "$<TARGET_FILE_DIR:lvp_sender>")
    set_tests_properties(plan_b_e2e PROPERTIES TIMEOUT 30)

    add_test(NAME plan_a_e2e
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/plan_a_e2e.sh" "$<TARGET_FILE_DIR:lvp_sender>")
    set_tests_properties(plan_a_e2e PROPERTIES TIMEOUT 60)

    add_executable(lvp_sdk_tests tests/sdk_tests.cpp)
    target_link_libraries(lvp_sdk_tests PRIVATE lvp_sdk lvp_core)
    target_compile_options(lvp_sdk_tests PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME sdk_tests COMMAND lvp_sdk_tests)
    set_tests_properties(sdk_tests PROPERTIES TIMEOUT 60)

    add_executable(lvp_webrtc_foundation_tests tests/webrtc_foundation_tests.cpp)
    target_link_libraries(lvp_webrtc_foundation_tests PRIVATE lvp_core)
    target_compile_options(lvp_webrtc_foundation_tests PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME webrtc_foundation_tests COMMAND lvp_webrtc_foundation_tests)
    set_tests_properties(webrtc_foundation_tests PROPERTIES TIMEOUT 30)

    if(LVP_WEBRTC_PEER_FOUND)
        add_library(lvp_udp_impair SHARED tests/udp_impair.cpp)
        target_compile_options(lvp_udp_impair PRIVATE -Wall -Wextra -Wpedantic)
        target_link_libraries(lvp_udp_impair PRIVATE dl pthread)
        add_test(NAME webrtc_e2e
            COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/webrtc_e2e.sh"
                    "$<TARGET_FILE_DIR:lvp_webrtc_peer>" "$<TARGET_FILE_DIR:lvp_udp_impair>")
        set_tests_properties(webrtc_e2e PROPERTIES TIMEOUT 120)
        add_test(NAME gateb_pli_fir_e2e
            COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/gateb_pli_fir_e2e.sh"
                    "$<TARGET_FILE_DIR:lvp_webrtc_peer>" "$<TARGET_FILE_DIR:lvp_udp_impair>")
        set_tests_properties(gateb_pli_fir_e2e PROPERTIES TIMEOUT 180)
    endif()

    if(TARGET lvp_rtp_peer AND TARGET lvp_udp_impair)
        add_test(NAME native_rtp_e2e
            COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/native_rtp_e2e.sh"
                    "$<TARGET_FILE_DIR:lvp_rtp_peer>" "$<TARGET_FILE_DIR:lvp_udp_impair>")
        set_tests_properties(native_rtp_e2e PROPERTIES TIMEOUT 120)
        add_test(NAME gdr_benefit_e2e
            COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/gdr_benefit_e2e.sh"
                    "$<TARGET_FILE_DIR:lvp_rtp_peer>" "$<TARGET_FILE_DIR:lvp_udp_impair>")
        set_tests_properties(gdr_benefit_e2e PROPERTIES TIMEOUT 180)
        add_test(NAME gdr_period_scan_e2e
            COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/gdr_period_scan_e2e.sh"
                    "$<TARGET_FILE_DIR:lvp_rtp_peer>" "$<TARGET_FILE_DIR:lvp_udp_impair>")
        set_tests_properties(gdr_period_scan_e2e PROPERTIES TIMEOUT 240)
        add_test(NAME adaptive_transport_e2e
            COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/adaptive_transport_e2e.sh"
                    "$<TARGET_FILE_DIR:lvp_rtp_peer>" "$<TARGET_FILE_DIR:lvp_udp_impair>")
        set_tests_properties(adaptive_transport_e2e PROPERTIES TIMEOUT 120)
        add_test(NAME dtls_srtp_e2e
            COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/dtls_srtp_e2e.sh"
                    "$<TARGET_FILE_DIR:lvp_rtp_peer>")
        set_tests_properties(dtls_srtp_e2e PROPERTIES TIMEOUT 60)
    endif()

    add_executable(lvp_adaptive_tests tests/adaptive_media_tests.cpp)
    target_compile_options(lvp_adaptive_tests PRIVATE -Wall -Wextra -Wpedantic)
    target_link_libraries(lvp_adaptive_tests PRIVATE lvp_core Threads::Threads)
    add_test(NAME adaptive_media_tests COMMAND lvp_adaptive_tests)

    if(LVP_GSTREAMER_FOUND)
        add_test(NAME webrtc_phase0_probe
            COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/webrtc_phase0_probe.sh"
                    "$<TARGET_FILE_DIR:lvp_webrtc_probe>")
        set_tests_properties(webrtc_phase0_probe PROPERTIES TIMEOUT 30)
    endif()

    add_test(NAME gateway_e2e
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/gateway_e2e.sh" "$<TARGET_FILE_DIR:lvp_sender>")
    set_tests_properties(gateway_e2e PROPERTIES TIMEOUT 90)

    add_test(NAME gateway_codecs_e2e
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/gateway_codecs_e2e.sh" "$<TARGET_FILE_DIR:lvp_sender>")
    set_tests_properties(gateway_codecs_e2e PROPERTIES TIMEOUT 180)

    add_test(NAME audio_e2e
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/audio_e2e.sh" "$<TARGET_FILE_DIR:lvp_sender>")
    set_tests_properties(audio_e2e PROPERTIES TIMEOUT 90)

    add_test(NAME rtsp_multiclient_e2e
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/rtsp_multiclient_e2e.sh" "$<TARGET_FILE_DIR:lvp_sender>")
    set_tests_properties(rtsp_multiclient_e2e PROPERTIES TIMEOUT 120)

    add_test(NAME hardware_codec_matrix
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/hardware_codec_matrix.sh" "$<TARGET_FILE_DIR:lvp_sender>")
    set_tests_properties(hardware_codec_matrix PROPERTIES TIMEOUT 90)
endif()

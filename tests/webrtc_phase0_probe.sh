#!/usr/bin/env bash
# Phase 0 WebRTC capability probe: reports GStreamer WebRTC/RTP/H.265 elements
# and whether libdatachannel is discoverable. Informational gate, never fails
# just because optional hardware/plugins are missing.
set -u
BIN_DIR="${1:-/tmp/lvp-build}"
if [ -d /tmp/lvp-deps/gst-extra/usr/lib/x86_64-linux-gnu/gstreamer-1.0 ]; then
  export GST_PLUGIN_PATH="/tmp/lvp-deps/gst-extra/usr/lib/x86_64-linux-gnu/gstreamer-1.0${GST_PLUGIN_PATH:+:$GST_PLUGIN_PATH}"
  export LD_LIBRARY_PATH="/tmp/lvp-deps/gst-extra/usr/lib/x86_64-linux-gnu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
fi
if [ ! -x "$BIN_DIR/lvp_webrtc_probe" ]; then
  echo "SKIP: lvp_webrtc_probe not built (GStreamer not found)"
  exit 0
fi
out="$("$BIN_DIR/lvp_webrtc_probe" 2>&1)"
rc=$?
echo "$out"
if [ $rc -ne 0 ]; then
  echo "FAIL: lvp_webrtc_probe exited $rc" >&2
  exit 1
fi
python3 - "$out" <<'PY'
import json, sys
raw = sys.argv[1].strip().splitlines()
obj = None
for line in reversed(raw):
    line = line.strip()
    if line.startswith('{') and line.endswith('}'):
        try:
            obj = json.loads(line)
            break
        except Exception:
            pass
if obj is None:
    print("FAIL: probe output is not JSON", file=sys.stderr)
    sys.exit(1)
if not obj.get("webrtc_ready"):
    print("WARN: webrtcbin/ICE/DTLS-SCTP dependency missing on this host")
if not obj.get("h265_rtp_ready"):
    print("WARN: rtph265pay/depay missing on this host")
if not obj.get("gcc_ready"):
    print("WARN: rtpgccbwe element missing; GCC mode requires newer GStreamer or custom controller")
print("webrtc_phase0_probe: reported (webrtc_ready=%s h265_rtp=%s data_channel=%s rtx=%s fec=%s gcc=%s)" % (
    obj.get("webrtc_ready"), obj.get("h265_rtp_ready"), obj.get("data_channel_ready"),
    obj.get("rtx_ready"), obj.get("fec_ready"), obj.get("gcc_ready")))
PY
# Also report libdatachannel discoverability without failing the probe.
if pkg-config --exists libdatachannel 2>/dev/null; then
  echo "libdatachannel: pkg-config version=$(pkg-config --modversion libdatachannel)"
else
  echo "libdatachannel: not discoverable via pkg-config"
fi
exit 0

#!/usr/bin/env bash
# Hardware/software codec matrix probe for the target machine.
# Detects platform devices, probes GStreamer encoder/decoder elements, and runs
# a short encode/decode smoke test for every available element. Missing
# hardware elements/devices are reported as NOT_AVAILABLE (skipped), not failed.
set -u
BIN_DIR="${1:-/tmp/lvp-build}"

if ! gst-inspect-1.0 h264parse >/dev/null 2>&1 && [ -d /tmp/lvp-deps/gst-extra/usr/lib/x86_64-linux-gnu/gstreamer-1.0 ]; then
  export GST_PLUGIN_PATH="/tmp/lvp-deps/gst-extra/usr/lib/x86_64-linux-gnu/gstreamer-1.0${GST_PLUGIN_PATH:+:$GST_PLUGIN_PATH}"
  export LD_LIBRARY_PATH="/tmp/lvp-deps/gst-extra/usr/lib/x86_64-linux-gnu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
fi

echo "== platform =="
echo "host=$(hostname) arch=$(uname -m) kernel=$(uname -r)"
if command -v nvidia-smi >/dev/null 2>&1 && nvidia-smi -L >/dev/null 2>&1; then
  echo "nvidia=$(nvidia-smi -L | head -1)"
else
  echo "nvidia=none"
fi
echo "devices=$(ls -d /dev/nvidia* /dev/video* /dev/dri /dev/dri/* 2>/dev/null | tr '\n' ' ' || true)"
echo "lvp_sender=$([ -x "$BIN_DIR/lvp_sender" ] && echo yes || echo no)"

failures=0
passes=0
skipped=0

run_probe() {
  local kind="$1" elem="$2" codec="$3" spec="$4"
  if ! gst-inspect-1.0 "$elem" >/dev/null 2>&1; then
    echo "[$kind] $elem ($codec): NOT_AVAILABLE (element missing)"
    skipped=$((skipped + 1))
    return 0
  fi
  local pipeline
  if [ "$kind" = "encode" ]; then
    pipeline="videotestsrc num-buffers=15 ! video/x-raw,width=160,height=120,framerate=30/1 ! ${spec} ! fakesink sync=false"
  else
    pipeline="videotestsrc num-buffers=15 ! video/x-raw,width=160,height=120,framerate=30/1 ! ${spec} ! fakesink sync=false"
  fi
  if timeout 10 gst-launch-1.0 -q $pipeline >/dev/null 2>&1; then
    echo "[$kind] $elem ($codec): PASS"
    passes=$((passes + 1))
  else
    echo "[$kind] $elem ($codec): FAIL"
    failures=$((failures + 1))
  fi
}

echo "== encoders =="
# Software baselines
run_probe encode x264enc h264 "x264enc tune=zerolatency speed-preset=ultrafast ! h264parse"
run_probe encode x265enc h265 "x265enc tune=zerolatency speed-preset=ultrafast ! h265parse"
run_probe encode vp8enc vp8 "vp8enc deadline=1"
run_probe encode openh264enc h264 "openh264enc ! h264parse"
# Hardware candidates (Jetson / NVIDIA / V4L2 / VAAPI / OMX)
run_probe encode nvv4l2h264enc h264 "nvv4l2h264enc ! video/x-h264,stream-format=byte-stream ! h264parse"
run_probe encode nvv4l2h265enc h265 "nvv4l2h265enc ! video/x-h265,stream-format=byte-stream ! h265parse"
run_probe encode nvh264enc h264 "nvh264enc ! h264parse"
run_probe encode nvh265enc h265 "nvh265enc ! h265parse"
run_probe encode v4l2h264enc h264 "v4l2h264enc ! h264parse"
run_probe encode v4l2h265enc h265 "v4l2h265enc ! h265parse"
run_probe encode vaapih264enc h264 "vaapih264enc ! h264parse"
run_probe encode vaapih265enc h265 "vaapih265enc ! h265parse"
run_probe encode omxh264enc h264 "omxh264enc ! h264parse"
run_probe encode omxh265enc h265 "omxh265enc ! h265parse"

echo "== decoders =="
# Software baselines
run_probe decode avdec_h264 h264 "x264enc tune=zerolatency speed-preset=ultrafast ! h264parse ! avdec_h264 ! videoconvert"
run_probe decode avdec_h265 h265 "x265enc tune=zerolatency speed-preset=ultrafast ! h265parse ! avdec_h265 ! videoconvert"
run_probe decode openh264dec h264 "x264enc tune=zerolatency speed-preset=ultrafast ! h264parse ! video/x-h264,stream-format=byte-stream ! openh264dec ! videoconvert"
run_probe decode vp8dec vp8 "vp8enc deadline=1 ! vp8dec ! videoconvert"
# Hardware candidates
run_probe decode nvv4l2decoder h264/h265 "x264enc tune=zerolatency speed-preset=ultrafast ! h264parse ! nvv4l2decoder ! videoconvert"
run_probe decode nvh264dec h264 "x264enc tune=zerolatency speed-preset=ultrafast ! h264parse ! nvh264dec ! videoconvert"
run_probe decode nvh265dec h265 "x265enc tune=zerolatency speed-preset=ultrafast ! h265parse ! nvh265dec ! videoconvert"
run_probe decode v4l2h264dec h264 "x264enc tune=zerolatency speed-preset=ultrafast ! h264parse ! v4l2h264dec ! videoconvert"
run_probe decode v4l2h265dec h265 "x265enc tune=zerolatency speed-preset=ultrafast ! h265parse ! v4l2h265dec ! videoconvert"
run_probe decode vaapih264dec h264 "x264enc tune=zerolatency speed-preset=ultrafast ! h264parse ! vaapih264dec ! videoconvert"
run_probe decode vaapih265dec h265 "x265enc tune=zerolatency speed-preset=ultrafast ! h265parse ! vaapih265dec ! videoconvert"

echo "== summary =="
echo "passes=$passes failures=$failures not_available=$skipped"
if [ "$failures" -ne 0 ]; then
  echo "FAIL: available codec element(s) failed smoke test"
  exit 1
fi
if [ "$passes" -eq 0 ]; then
  echo "FAIL: no encoder/decoder element passed"
  exit 1
fi
echo "PASS: codec matrix completed (available elements passed; unavailable hardware reported above)"

#!/usr/bin/env bash
# RTSP egress service + multi-client / slow-client isolation verification.
# Flow: external H.264 RTP + AAC audio -> LVP sender/receiver -> MPEG-TS UDP
# (video+audio) -> lvp_rtsp_server (GStreamer RTSP Server) -> N RTSP clients.
set -u
BIN_DIR="${1:-/tmp/lvp-build}"
OUT_DIR="$(mktemp -d /tmp/lvp-rtsp-e2e.XXXXXX)"
PIDS=()
cleanup() {
  for p in "${PIDS[@]:-}"; do kill -CONT "$p" 2>/dev/null || true; kill "$p" 2>/dev/null || true; done
  wait 2>/dev/null || true
  rm -rf -- "$OUT_DIR"
}
trap cleanup EXIT

if [ ! -x "$BIN_DIR/lvp_rtsp_server" ]; then
  echo "SKIP: lvp_rtsp_server not built (install GStreamer RTSP Server dev/runtime or set -DRTSP_SERVER_PREFIX=...)"
  exit 0
fi
if ! gst-inspect-1.0 h264parse >/dev/null 2>&1 && [ -d /tmp/lvp-deps/gst-extra/usr/lib/x86_64-linux-gnu/gstreamer-1.0 ]; then
  export GST_PLUGIN_PATH="/tmp/lvp-deps/gst-extra/usr/lib/x86_64-linux-gnu/gstreamer-1.0${GST_PLUGIN_PATH:+:$GST_PLUGIN_PATH}"
  export LD_LIBRARY_PATH="/tmp/lvp-deps/gst-extra/usr/lib/x86_64-linux-gnu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
fi
missing=""
for e in x264enc h264parse rtph264pay rtph264depay rtspsrc mpegtsmux tsdemux voaacenc aacparse rtpmp4gdepay; do
  gst-inspect-1.0 "$e" >/dev/null 2>&1 || missing="$missing $e"
done
if [ -n "$missing" ]; then
  echo "SKIP: missing GStreamer elements:$missing"
  exit 0
fi

d="$OUT_DIR/rtsp"; mkdir -p "$d"
printf 'udpsrc port=35201 caps="application/x-rtp,media=video,encoding-name=H264,payload=96,clock-rate=90000" ! rtph264depay ! h264parse config-interval=-1 ! video/x-h264,stream-format=byte-stream,alignment=au' >"$d/video.gst"
printf 'audiotestsrc is-live=true wave=sine ! audio/x-raw,rate=48000,channels=1 ! voaacenc bitrate=64000 ! aacparse' >"$d/audio.gst"

gst-launch-1.0 -q videotestsrc is-live=true pattern=ball ! video/x-raw,width=160,height=120,framerate=30/1 ! \
  x264enc tune=zerolatency speed-preset=ultrafast key-int-max=10 bitrate=400 ! h264parse config-interval=-1 ! \
  rtph264pay pt=96 ! udpsink host=127.0.0.1 port=35201 >"$d/src.log" 2>"$d/src.err" &
pSrc=$!; PIDS+=("$pSrc")

"$BIN_DIR/lvp_receiver" --session-name rtA --media-port 35211 --control-port 35212 --latency-ms 60 \
  --assembly-window-ms 120 --duration-s 8 --codec h264 --audio-codec aac --stats-interval-ms 0 \
  --egress "name=tsav;protocol=mpegts_udp;codec=h264;host=127.0.0.1;port=35231;audio_codec=aac" \
  >"$d/recv.log" 2>"$d/recv.err" &
pRecv=$!; PIDS+=("$pRecv")

"$BIN_DIR/lvp_rtsp_server" --rtsp-port 35354 --ts-port 35231 --mount /lvp --audio \
  >"$d/rtsp.log" 2>"$d/rtsp.err" &
pRtsp=$!; PIDS+=("$pRtsp")
for _ in $(seq 1 30); do
  grep -q "\[rtsp\] ready" "$d/rtsp.err" 2>/dev/null && break
  sleep 0.1
done
grep -q "\[rtsp\] ready" "$d/rtsp.err" || { echo "rtsp server did not start"; tail -5 "$d/rtsp.err"; exit 1; }

"$BIN_DIR/lvp_sender" --source gst --ingest-mode passthrough --duration-s 5 --stats-interval-ms 0 \
  --audio-pipeline-file "$d/audio.gst" --audio-codec aac --audio-stream-id 2 \
  --destination "name=rtA,host=127.0.0.1,media_port=35211,control_port=35212,session=rtA,gst_pipeline_file=$d/video.gst,adaptive=0,bitrate_bps=400000,audio_codec=aac,audio_stream_id=2,audio_sample_rate=48000,audio_channels=1" \
  >"$d/sender.log" 2>"$d/sender.err" &
pSend=$!; PIDS+=("$pSend")
sleep 0.8

CLIENTS=()
for i in 1 2 3 4; do
  timeout -s INT 6 gst-launch-1.0 -q rtspsrc location="rtsp://127.0.0.1:35354/lvp" latency=100 protocols=tcp ! \
    rtph264depay ! h264parse ! video/x-h264,stream-format=byte-stream ! \
    filesink location="$d/client_$i.h264" buffer-mode=unbuffered >"$d/client_$i.log" 2>"$d/client_$i.err" &
  CLIENTS+=("$!")
  PIDS+=("$!")
done
timeout -s INT 6 gst-launch-1.0 -q rtspsrc location="rtsp://127.0.0.1:35354/lvp" latency=100 protocols=tcp \
  name=r r. ! rtpmp4gdepay ! aacparse ! filesink location="$d/client_audio.aac" \
  >"$d/client_audio.log" 2>"$d/client_audio.err" &
pAudio=$!; PIDS+=("$pAudio")

# Slow/stalled client: connect, then freeze it (SIGSTOP) to simulate a stuck TCP consumer.
timeout -s INT 6 gst-launch-1.0 -q rtspsrc location="rtsp://127.0.0.1:35354/lvp" latency=100 protocols=tcp ! \
  fakesink sync=false >"$d/client_slow.log" 2>"$d/client_slow.err" &
pSlow=$!; PIDS+=("$pSlow")
sleep 1.4
kill -STOP "$pSlow" 2>/dev/null || true
sleep 0.6
sizes_before=()
for i in 1 2 3 4; do
  sizes_before+=("$(stat -c%s "$d/client_$i.h264" 2>/dev/null || echo 0)")
done
sleep 1.0
sizes_after=()
for i in 1 2 3 4; do
  sizes_after+=("$(stat -c%s "$d/client_$i.h264" 2>/dev/null || echo 0)")
done
kill -CONT "$pSlow" 2>/dev/null || true
kill "$pSlow" 2>/dev/null || true

wait "$pSend" || { echo "sender failed"; tail -5 "$d/sender.err"; exit 1; }
wait "$pRecv" || { echo "receiver failed"; tail -5 "$d/recv.err"; exit 1; }
for p in "${CLIENTS[@]}"; do wait "$p" 2>/dev/null || true; done
wait "$pAudio" 2>/dev/null || true
kill "$pRtsp" 2>/dev/null || true
wait "$pRtsp" 2>/dev/null || true
kill "$pSrc" 2>/dev/null || true
wait "$pSrc" 2>/dev/null || true

python3 - "$d" "${sizes_before[*]}" "${sizes_after[*]}" <<'PY'
import json, sys, pathlib
d = pathlib.Path(sys.argv[1])
before = [int(x) for x in sys.argv[2].split()]
after = [int(x) for x in sys.argv[3].split()]
def last(name):
    lines = [l for l in (d / (name + '.log')).read_text().splitlines() if l.strip()]
    return json.loads(lines[-1])
s = last('sender'); r = last('recv')
errs = []
if s.get('frames_sent', 0) <= 100: errs.append(f"video frames_sent={s.get('frames_sent')}")
if r.get('video_frames_completed', 0) <= 100: errs.append(f"recv video={r.get('video_frames_completed')}")
if r.get('audio_frames_completed', 0) <= 150: errs.append(f"recv audio={r.get('audio_frames_completed')}")
eg = r['egress'][0]
if eg.get('failures', 0) != 0: errs.append(f"egress failures={eg.get('failures')}")
if eg.get('audio_failures', 0) != 0: errs.append(f"egress audio_failures={eg.get('audio_failures')}")
for i in range(1, 5):
    p = d / f'client_{i}.h264'
    b = p.read_bytes() if p.exists() else b''
    sc = b.count(b'\x00\x00\x00\x01') + b.count(b'\x00\x00\x01')
    if len(b) < 8000 or sc < 30:
        errs.append(f"client_{i} bytes={len(b)} start_codes={sc}")
    if i - 1 >= len(before) or i - 1 >= len(after):
        errs.append("missing stall-growth samples")
    elif after[i - 1] <= before[i - 1]:
        errs.append(f"client_{i} stalled during slow-client freeze: {before[i-1]} -> {after[i-1]}")
a = d / 'client_audio.aac'
ab = a.read_bytes() if a.exists() else b''
if len(ab) < 2000: errs.append(f"audio client bytes={len(ab)}")
print(f"rtsp: sender={s.get('frames_sent')} recv_video={r.get('video_frames_completed')} "
      f"recv_audio={r.get('audio_frames_completed')} audio_client_bytes={len(ab)}")
for i in range(1, 5):
    p = d / f'client_{i}.h264'
    print(f"client_{i}: bytes={p.stat().st_size if p.exists() else 0} stall_growth={before[i-1]}->{after[i-1]}")
if errs:
    print('FAIL:', '; '.join(errs), file=sys.stderr)
    sys.exit(1)
PY
[ $? -eq 0 ] || { echo "--- rtsp.err ---"; tail -10 "$d/rtsp.err"; exit 1; }
echo "PASS: RTSP egress service with 4 concurrent clients + audio + slow-client isolation"

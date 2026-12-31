#!/usr/bin/env bash
# Verify audio (AAC) ingestion + multiplexing with video over LVP and standard
# MPEG-TS egress pull (SRT listener and UDP), decoded to H.264 and AAC tracks.
# Requires GStreamer elements: x264enc h264parse rtph264pay/depay mpegtsmux
# tsdemux voaacenc aacparse srtsrc.
set -u
BIN_DIR="${1:-/tmp/lvp-build}"
OUT_DIR="$(mktemp -d /tmp/lvp-audio-e2e.XXXXXX)"
PIDS=()
cleanup() {
  for p in "${PIDS[@]:-}"; do kill "$p" 2>/dev/null || true; done
  wait 2>/dev/null || true
  rm -rf -- "$OUT_DIR"
}
trap cleanup EXIT

if ! gst-inspect-1.0 h264parse >/dev/null 2>&1 && [ -d /tmp/lvp-deps/gst-extra/usr/lib/x86_64-linux-gnu/gstreamer-1.0 ]; then
  export GST_PLUGIN_PATH="/tmp/lvp-deps/gst-extra/usr/lib/x86_64-linux-gnu/gstreamer-1.0${GST_PLUGIN_PATH:+:$GST_PLUGIN_PATH}"
  export LD_LIBRARY_PATH="/tmp/lvp-deps/gst-extra/usr/lib/x86_64-linux-gnu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
fi

missing=""
for e in x264enc h264parse rtph264pay rtph264depay mpegtsmux tsdemux voaacenc aacparse srtsrc; do
  gst-inspect-1.0 "$e" >/dev/null 2>&1 || missing="$missing $e"
done
if [ -n "$missing" ]; then
  echo "SKIP: missing GStreamer elements:$missing"
  exit 0
fi

run_phase() {
  local mode="$1" src_port="$2" media_port="$3" ctrl_port="$4" egress_port="$5" session="$6"
  local d="$OUT_DIR/$mode"; mkdir -p "$d"
  printf 'udpsrc port=%s caps="application/x-rtp,media=video,encoding-name=H264,payload=96,clock-rate=90000" ! rtph264depay ! h264parse config-interval=-1 ! video/x-h264,stream-format=byte-stream,alignment=au' "$src_port" >"$d/video.gst"
  printf 'audiotestsrc is-live=true wave=sine ! audio/x-raw,rate=48000,channels=1 ! voaacenc bitrate=64000 ! aacparse' >"$d/audio.gst"

  gst-launch-1.0 -q videotestsrc is-live=true pattern=ball ! video/x-raw,width=160,height=120,framerate=30/1 ! \
    x264enc tune=zerolatency speed-preset=ultrafast key-int-max=10 bitrate=400 ! h264parse config-interval=-1 ! \
    rtph264pay pt=96 ! udpsink host=127.0.0.1 port="$src_port" >"$d/src.log" 2>"$d/src.err" &
  local pSrc=$!; PIDS+=("$pSrc")

  local egress
  if [ "$mode" = "srt" ]; then
    egress="name=tsav;protocol=mpegts_srt;codec=h264;host=127.0.0.1;port=$egress_port;latency_ms=60;audio_codec=aac"
  else
    egress="name=tsav;protocol=mpegts_udp;codec=h264;host=127.0.0.1;port=$egress_port;audio_codec=aac"
  fi
  "$BIN_DIR/lvp_receiver" --session-name "$session" --media-port "$media_port" --control-port "$ctrl_port" \
    --latency-ms 60 --assembly-window-ms 120 --duration-s 4 --codec h264 --audio-codec aac --stats-interval-ms 0 \
    --egress "$egress" >"$d/recv.log" 2>"$d/recv.err" &
  local pRecv=$!; PIDS+=("$pRecv")
  sleep 0.5

  if [ "$mode" = "srt" ]; then
    timeout -s INT 6 gst-launch-1.0 -q srtsrc uri="srt://127.0.0.1:$egress_port" mode=caller ! \
      filesink location="$d/pull.ts" >"$d/client.log" 2>"$d/client.err" &
  else
    timeout -s INT 6 gst-launch-1.0 -q udpsrc port="$egress_port" \
      caps="video/mpegts,systemstream=(boolean)true,packetsize=(int)188" ! \
      filesink location="$d/pull.ts" >"$d/client.log" 2>"$d/client.err" &
  fi
  local pClient=$!; PIDS+=("$pClient")
  sleep 0.5

  "$BIN_DIR/lvp_sender" --source gst --ingest-mode passthrough --duration-s 2 --stats-interval-ms 0 \
    --audio-pipeline-file "$d/audio.gst" --audio-codec aac --audio-stream-id 2 \
    --destination "name=avA,host=127.0.0.1,media_port=$media_port,control_port=$ctrl_port,session=$session,gst_pipeline_file=$d/video.gst,adaptive=0,bitrate_bps=400000,audio_codec=aac,audio_stream_id=2,audio_sample_rate=48000,audio_channels=1" \
    >"$d/sender.log" 2>"$d/sender.err" &
  local pSend=$!; PIDS+=("$pSend")
  wait "$pSend" || { echo "[$mode] sender failed"; tail -5 "$d/sender.err"; return 1; }
  sleep 0.8
  kill -INT "$pClient" 2>/dev/null || true
  wait "$pClient" 2>/dev/null || true
  wait "$pRecv" || { echo "[$mode] receiver failed"; tail -5 "$d/recv.err"; return 1; }
  kill "$pSrc" 2>/dev/null || true
  wait "$pSrc" 2>/dev/null || true

  python3 - "$d" "$mode" <<'PY'
import json, sys, pathlib
d = pathlib.Path(sys.argv[1]); mode = sys.argv[2]
def last(name):
    lines = [l for l in (d / (name + '.log')).read_text().splitlines() if l.strip()]
    return json.loads(lines[-1])
s = last('sender'); r = last('recv')
errs = []
if s.get('ingest_mode') != 'passthrough':
    errs.append(f"ingest_mode={s.get('ingest_mode')}")
dest = s['destinations'][0]
if s.get('frames_sent', 0) <= 20: errs.append(f"video frames_sent={s.get('frames_sent')}")
if dest.get('audio_sent', 0) <= 20: errs.append(f"audio_sent={dest.get('audio_sent')}")
if dest.get('audio_send_drops', 0) != 0: errs.append(f"audio_send_drops={dest.get('audio_send_drops')}")
if r.get('video_frames_completed', 0) <= 20: errs.append(f"recv video={r.get('video_frames_completed')}")
if r.get('audio_frames_completed', 0) <= 20: errs.append(f"recv audio={r.get('audio_frames_completed')}")
if r.get('parse_errors', 0) != 0: errs.append(f"parse_errors={r.get('parse_errors')}")
eg = r['egress'][0]
if eg.get('failures', 0) != 0: errs.append(f"egress failures={eg.get('failures')}")
if eg.get('audio_failures', 0) != 0: errs.append(f"egress audio_failures={eg.get('audio_failures')}")
if eg.get('audio_pushes', 0) <= 20: errs.append(f"egress audio_pushes={eg.get('audio_pushes')}")
print(f"[{mode}] sender video={s.get('frames_sent')} audio={dest.get('audio_sent')}; "
      f"recv video={r.get('video_frames_completed')} audio={r.get('audio_frames_completed')}; "
      f"ts_bytes={eg.get('bytes_sent')} audio_pushes={eg.get('audio_pushes')}")
if errs:
    print('FAIL:', '; '.join(errs), file=sys.stderr)
    sys.exit(1)
PY
  [ $? -eq 0 ] || { tail -5 "$d/sender.err"; tail -5 "$d/recv.err"; return 1; }

  timeout 8 gst-launch-1.0 -q filesrc location="$d/pull.ts" ! tsdemux ! h264parse ! \
    video/x-h264,stream-format=byte-stream ! filesink location="$d/pull.h264" \
    >"$d/demux_v.log" 2>"$d/demux_v.err" || { echo "[$mode] video demux failed"; tail -3 "$d/demux_v.err"; return 1; }
  timeout 8 gst-launch-1.0 -q filesrc location="$d/pull.ts" ! tsdemux ! aacparse ! \
    audio/mpeg,mpegversion=4,stream-format=raw ! filesink location="$d/pull.aac" \
    >"$d/demux_a.log" 2>"$d/demux_a.err" || { echo "[$mode] audio demux failed"; tail -3 "$d/demux_a.err"; return 1; }

  python3 - "$d" "$mode" <<'PY'
import sys, pathlib
d = pathlib.Path(sys.argv[1]); mode = sys.argv[2]
ts = (d / 'pull.ts').read_bytes(); v = (d / 'pull.h264').read_bytes(); a = (d / 'pull.aac').read_bytes()
errs = []
if len(ts) < 10000: errs.append(f"ts bytes={len(ts)}")
start_codes = v.count(b'\x00\x00\x00\x01') + v.count(b'\x00\x00\x01')
if len(v) < 5000 or start_codes < 10: errs.append(f"h264 bytes={len(v)} start_codes={start_codes}")
if len(a) < 2000: errs.append(f"aac bytes={len(a)}")
print(f"[{mode}] demux: ts={len(ts)} h264={len(v)} (start_codes={start_codes}) aac={len(a)}")
if errs:
    print('FAIL demux:', '; '.join(errs), file=sys.stderr)
    sys.exit(1)
PY
  [ $? -eq 0 ] || return 1
}

run_phase srt 34601 34611 34612 34631 avA || exit 1
run_phase udp 34651 34661 34662 34671 avU || exit 1
echo "PASS: audio+video LVP transport with MPEG-TS/SRT and UDP egress (H.264 + AAC)"

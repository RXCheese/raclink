#!/usr/bin/env bash
# Verify real H.264/H.265 external streams (RTP) through standalone LVP and
# standard MPEG-TS pull over UDP and SRT egress (ADR-0016).
# Requires GStreamer plugins: h264parse/h265parse/mpegtsmux/tsdemux, x264enc/x265enc,
# rtph264/265 pay/depay, srtsrc. Locally extracted plugins at
# /tmp/lvp-deps/gst-extra are picked up automatically when system plugins are missing.
set -u
BIN_DIR="${1:-/tmp/lvp-build}"
OUT_DIR="$(mktemp -d /tmp/lvp-codecs-e2e.XXXXXX)"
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
for e in h264parse h265parse mpegtsmux tsdemux x264enc x265enc rtph264pay rtph264depay rtph265pay rtph265depay srtsrc; do
  gst-inspect-1.0 "$e" >/dev/null 2>&1 || missing="$missing $e"
done
if [ -n "$missing" ]; then
  echo "SKIP: missing GStreamer elements:$missing (install gstreamer1.0-plugins-bad/ugly on target or extract local debs)"
  exit 0
fi

validate_pull() {
  python3 - "$1" "$2" "$3" <<'PY'
import json, sys, pathlib
log_dir = pathlib.Path(sys.argv[1])
sender_log, recv_log = sys.argv[2], sys.argv[3]
def last(name):
    return json.loads([l for l in (log_dir / (name + '.log')).read_text().splitlines() if l.strip()][-1])
s = last(sender_log)
r = last(recv_log)
errs = []
if s.get('ingest_mode') != 'passthrough' or s.get('transcode_active') is not False:
    errs.append(f"ingest mode/transcode wrong: {s.get('ingest_mode')}/{s.get('transcode_active')}")
if s.get('frames_sent', 0) <= 20:
    errs.append(f"frames_sent low: {s.get('frames_sent')}")
if r.get('frames_completed', 0) < int(s.get('frames_sent', 0) * 0.95):
    errs.append(f"receiver frames {r.get('frames_completed')} < 95% of {s.get('frames_sent')}")
if r.get('egress_failures') != 0:
    errs.append(f"egress_failures={r.get('egress_failures')}")
if r.get('egress_pushes') != r.get('frames_completed'):
    errs.append(f"egress_pushes {r.get('egress_pushes')} != frames_completed {r.get('frames_completed')}")
print(f"sender={s.get('frames_sent')} receiver={r.get('frames_completed')} "
      f"egress_pushes={r.get('egress_pushes')} egress_bytes={[e.get('bytes_sent') for e in r.get('egress', [])]}")
if errs:
    print('FAIL:', '; '.join(errs), file=sys.stderr)
    sys.exit(1)
PY
}

validate_stream_file() {
  python3 - "$1" "$2" <<'PY'
import sys, pathlib
path = pathlib.Path(sys.argv[1])
label = sys.argv[2]
data = path.read_bytes()
start_codes = data.count(b'\x00\x00\x00\x01') + data.count(b'\x00\x00\x01')
errs = []
if len(data) < 3000: errs.append(f"bytes {len(data)} too low")
if start_codes < 10: errs.append(f"NAL start codes {start_codes} too low")
if not (data.startswith(b'\x00\x00\x00\x01') or data.startswith(b'\x00\x00\x01')):
    errs.append(f"not Annex-B start: {data[:8].hex()}")
print(f"{label} bytes={len(data)} start_codes={start_codes} prefix={data[:12].hex()}")
if errs:
    print(f'FAIL {label}:', '; '.join(errs), file=sys.stderr)
    sys.exit(1)
PY
}

run_phase_a_h264_ts_udp() {
  local d="$OUT_DIR/h264_udp"; mkdir -p "$d"
  printf 'udpsrc port=34101 caps="application/x-rtp,media=video,encoding-name=H264,payload=96,clock-rate=90000" ! rtph264depay ! h264parse config-interval=-1 ! video/x-h264,stream-format=byte-stream,alignment=au' >"$d/pass.gst"
  gst-launch-1.0 -q videotestsrc is-live=true pattern=ball ! video/x-raw,width=160,height=120,framerate=30/1 ! \
    x264enc tune=zerolatency speed-preset=ultrafast key-int-max=10 bitrate=500 ! h264parse config-interval=-1 ! \
    rtph264pay pt=96 ! udpsink host=127.0.0.1 port=34101 >"$d/src.log" 2>"$d/src.err" &
  local pSrc=$!; PIDS+=("$pSrc")
  "$BIN_DIR/lvp_receiver" --session-name gsA --media-port 34111 --control-port 34112 --latency-ms 60 \
    --assembly-window-ms 120 --duration-s 4 --codec h264 --stats-interval-ms 0 \
    --egress "name=tsudp;protocol=mpegts_udp;codec=h264;host=127.0.0.1;port=34121" \
    >"$d/recv.log" 2>"$d/recv.err" &
  local pRecv=$!; PIDS+=("$pRecv")
  timeout -s INT 5 gst-launch-1.0 -q udpsrc port=34121 caps="video/mpegts,systemstream=(boolean)true,packetsize=(int)188" ! \
    tsdemux ! h264parse ! video/x-h264,stream-format=byte-stream ! filesink location="$d/pull.h264" \
    >"$d/client.log" 2>"$d/client.err" &
  local pClient=$!; PIDS+=("$pClient")
  sleep 0.6
  "$BIN_DIR/lvp_sender" --source gst --ingest-mode passthrough --duration-s 2 --stats-interval-ms 0 \
    --destination "name=gsA,host=127.0.0.1,media_port=34111,control_port=34112,session=gsA,gst_pipeline_file=$d/pass.gst,adaptive=0,bitrate_bps=500000" \
    >"$d/sender.log" 2>"$d/sender.err" &
  local pSend=$!; PIDS+=("$pSend")
  wait "$pSend" || return 1
  sleep 0.8
  kill -INT "$pClient" 2>/dev/null || true
  wait "$pClient" 2>/dev/null || true
  wait "$pRecv" || return 1
  kill "$pSrc" 2>/dev/null || true
  validate_pull "$d" sender recv || return 1
  validate_stream_file "$d/pull.h264" "H264 TS-over-UDP pull" || return 1
}

run_phase_b_h265_ts_udp() {
  local d="$OUT_DIR/h265_udp"; mkdir -p "$d"
  printf 'udpsrc port=34201 caps="application/x-rtp,media=video,encoding-name=H265,payload=96,clock-rate=90000" ! rtph265depay ! h265parse config-interval=-1 ! video/x-h265,stream-format=byte-stream,alignment=au' >"$d/pass.gst"
  gst-launch-1.0 -q videotestsrc is-live=true pattern=ball ! video/x-raw,width=160,height=120,framerate=30/1 ! \
    x265enc tune=zerolatency speed-preset=ultrafast key-int-max=10 bitrate=500 ! h265parse config-interval=-1 ! \
    rtph265pay pt=96 ! udpsink host=127.0.0.1 port=34201 >"$d/src.log" 2>"$d/src.err" &
  local pSrc=$!; PIDS+=("$pSrc")
  "$BIN_DIR/lvp_receiver" --session-name gsB --media-port 34211 --control-port 34212 --latency-ms 60 \
    --assembly-window-ms 120 --duration-s 4 --codec h265 --stats-interval-ms 0 \
    --egress "name=tsudp;protocol=mpegts_udp;codec=h265;host=127.0.0.1;port=34221" \
    >"$d/recv.log" 2>"$d/recv.err" &
  local pRecv=$!; PIDS+=("$pRecv")
  timeout -s INT 5 gst-launch-1.0 -q udpsrc port=34221 caps="video/mpegts,systemstream=(boolean)true,packetsize=(int)188" ! \
    tsdemux ! h265parse ! video/x-h265,stream-format=byte-stream ! filesink location="$d/pull.h265" \
    >"$d/client.log" 2>"$d/client.err" &
  local pClient=$!; PIDS+=("$pClient")
  sleep 0.6
  "$BIN_DIR/lvp_sender" --source gst --ingest-mode passthrough --duration-s 2 --stats-interval-ms 0 \
    --destination "name=gsB,host=127.0.0.1,media_port=34211,control_port=34212,session=gsB,gst_pipeline_file=$d/pass.gst,adaptive=0,bitrate_bps=500000" \
    >"$d/sender.log" 2>"$d/sender.err" &
  local pSend=$!; PIDS+=("$pSend")
  wait "$pSend" || return 1
  sleep 0.8
  kill -INT "$pClient" 2>/dev/null || true
  wait "$pClient" 2>/dev/null || true
  wait "$pRecv" || return 1
  kill "$pSrc" 2>/dev/null || true
  validate_pull "$d" sender recv || return 1
  validate_stream_file "$d/pull.h265" "H265 TS-over-UDP pull" || return 1
}

run_phase_c_h264_ts_srt() {
  local d="$OUT_DIR/h264_srt"; mkdir -p "$d"
  printf 'udpsrc port=34301 caps="application/x-rtp,media=video,encoding-name=H264,payload=96,clock-rate=90000" ! rtph264depay ! h264parse config-interval=-1 ! video/x-h264,stream-format=byte-stream,alignment=au' >"$d/pass.gst"
  gst-launch-1.0 -q videotestsrc is-live=true pattern=ball ! video/x-raw,width=160,height=120,framerate=30/1 ! \
    x264enc tune=zerolatency speed-preset=ultrafast key-int-max=10 bitrate=500 ! h264parse config-interval=-1 ! \
    rtph264pay pt=96 ! udpsink host=127.0.0.1 port=34301 >"$d/src.log" 2>"$d/src.err" &
  local pSrc=$!; PIDS+=("$pSrc")
  "$BIN_DIR/lvp_receiver" --session-name gsC --media-port 34311 --control-port 34312 --latency-ms 60 \
    --assembly-window-ms 120 --duration-s 4 --codec h264 --stats-interval-ms 0 \
    --egress "name=tssrt;protocol=mpegts_srt;codec=h264;host=127.0.0.1;port=34331;latency_ms=60" \
    >"$d/recv.log" 2>"$d/recv.err" &
  local pRecv=$!; PIDS+=("$pRecv")
  sleep 0.5
  timeout -s INT 5 gst-launch-1.0 -q srtsrc uri="srt://127.0.0.1:34331" mode=caller ! \
    tsdemux ! h264parse ! video/x-h264,stream-format=byte-stream ! filesink location="$d/pull.h264" \
    >"$d/client.log" 2>"$d/client.err" &
  local pClient=$!; PIDS+=("$pClient")
  sleep 0.5
  "$BIN_DIR/lvp_sender" --source gst --ingest-mode passthrough --duration-s 2 --stats-interval-ms 0 \
    --destination "name=gsC,host=127.0.0.1,media_port=34311,control_port=34312,session=gsC,gst_pipeline_file=$d/pass.gst,adaptive=0,bitrate_bps=500000" \
    >"$d/sender.log" 2>"$d/sender.err" &
  local pSend=$!; PIDS+=("$pSend")
  wait "$pSend" || return 1
  sleep 0.8
  kill -INT "$pClient" 2>/dev/null || true
  wait "$pClient" 2>/dev/null || true
  wait "$pRecv" || return 1
  kill "$pSrc" 2>/dev/null || true
  validate_pull "$d" sender recv || return 1
  validate_stream_file "$d/pull.h264" "H264 TS-over-SRT pull" || return 1
}

validate_decode_encode() {
  python3 - "$1" "$2" "$3" <<'PY'
import json, sys, pathlib
log_dir = pathlib.Path(sys.argv[1])
sender_log = sys.argv[2]
recv_logs = sys.argv[3].split(',')
def last(name):
    return json.loads([l for l in (log_dir / (name + '.log')).read_text().splitlines() if l.strip()][-1])
s = last(sender_log)
errs = []
if s.get('ingest_mode') != 'decode-encode' or s.get('transcode_active') is not True:
    errs.append(f"ingest mode/transcode wrong: {s.get('ingest_mode')}/{s.get('transcode_active')}")
if s.get('frames_sent', 0) <= 20: errs.append(f"video frames_sent={s.get('frames_sent')}")
if s.get('bitrate_apply_failures', 0) != 0: errs.append(f"bitrate_apply_failures={s.get('bitrate_apply_failures')}")
if s.get('dependency_drops', 0) != 0: errs.append(f"dependency_drops={s.get('dependency_drops')}")
if s.get('pre_deadline_drops', 0) != 0: errs.append(f"pre_deadline_drops={s.get('pre_deadline_drops')}")
recv_counts = []
for name in recv_logs:
    r = last(name)
    recv_counts.append(r.get('frames_completed', 0))
    if r.get('frames_completed', 0) < int(s.get('frames_sent', 0) * 0.95):
        errs.append(f"{name} frames {r.get('frames_completed')} < 95% of {s.get('frames_sent')}")
    if r.get('incomplete_frames', 0) > 2:
        errs.append(f"{name} incomplete={r.get('incomplete_frames')}")
    if r.get('egress_failures', 0) != 0:
        errs.append(f"{name} egress_failures={r.get('egress_failures')}")
dest_targets = [(x['name'], x['target_bitrate_bps'], x['adaptive']) for x in s.get('destinations', [])]
print(f"sender frames={s.get('frames_sent')} dests={dest_targets}; receivers={recv_counts}")
if errs:
    print('FAIL:', '; '.join(errs), file=sys.stderr)
    sys.exit(1)
PY
}

run_phase_d_h264_decode_encode() {
  local d="$OUT_DIR/h264_decode_encode"; mkdir -p "$d"
  gst-launch-1.0 -q videotestsrc is-live=true pattern=ball ! video/x-raw,width=160,height=120,framerate=30/1 ! \
    x264enc tune=zerolatency speed-preset=ultrafast key-int-max=10 bitrate=500 ! h264parse config-interval=-1 ! \
    rtph264pay pt=96 ! udpsink host=127.0.0.1 port=34401 >"$d/src.log" 2>"$d/src.err" &
  local pSrc=$!; PIDS+=("$pSrc")
  "$BIN_DIR/lvp_receiver" --session-name gsA --media-port 34411 --control-port 34412 --latency-ms 60 \
    --assembly-window-ms 120 --duration-s 4 --codec h264 --stats-interval-ms 0 \
    --egress "name=tsudp;protocol=mpegts_udp;codec=h264;host=127.0.0.1;port=34431" \
    >"$d/recvA.log" 2>"$d/recvA.err" &
  local pRecvA=$!; PIDS+=("$pRecvA")
  "$BIN_DIR/lvp_receiver" --session-name gsB --media-port 34421 --control-port 34422 --latency-ms 60 \
    --assembly-window-ms 120 --duration-s 4 --codec h264 --stats-interval-ms 0 \
    >"$d/recvB.log" 2>"$d/recvB.err" &
  local pRecvB=$!; PIDS+=("$pRecvB")
  timeout -s INT 5 gst-launch-1.0 -q udpsrc port=34431 caps="video/mpegts,systemstream=(boolean)true,packetsize=(int)188" ! \
    tsdemux ! h264parse ! video/x-h264,stream-format=byte-stream ! filesink location="$d/pull.h264" \
    >"$d/client.log" 2>"$d/client.err" &
  local pClient=$!; PIDS+=("$pClient")
  sleep 0.5
  "$BIN_DIR/lvp_sender" --source gst --ingest-mode decode-encode --duration-s 2 --stats-interval-ms 0 \
    --ingest-pipeline "udpsrc port=34401 caps=\"application/x-rtp,media=video,encoding-name=H264,payload=96,clock-rate=90000\" ! rtph264depay ! h264parse ! avdec_h264" \
    --destination "name=gsA,host=127.0.0.1,media_port=34411,control_port=34412,session=gsA,gst_encoder=x264enc tune=zerolatency speed-preset=ultrafast key-int-max=10,gst_encoder_element=lvp0enc,gst_bitrate_property=bitrate,gst_bitrate_scale=0.001,adaptive=0,bitrate_bps=800000" \
    --destination "name=gsB,host=127.0.0.1,media_port=34421,control_port=34422,session=gsB,gst_encoder=x264enc tune=zerolatency speed-preset=ultrafast key-int-max=10,gst_encoder_element=lvp1enc,gst_bitrate_property=bitrate,gst_bitrate_scale=0.001,adaptive=0,bitrate_bps=400000" \
    >"$d/sender.log" 2>"$d/sender.err" &
  local pSend=$!; PIDS+=("$pSend")
  wait "$pSend" || return 1
  sleep 0.8
  kill -INT "$pClient" 2>/dev/null || true
  wait "$pClient" 2>/dev/null || true
  wait "$pRecvA" || return 1
  wait "$pRecvB" || return 1
  kill "$pSrc" 2>/dev/null || true
  validate_decode_encode "$d" sender recvA,recvB || return 1
  validate_stream_file "$d/pull.h264" "H264 decode-encode TS-over-UDP pull" || return 1
}

run_phase_e_h265_decode_encode() {
  local d="$OUT_DIR/h265_decode_encode"; mkdir -p "$d"
  gst-launch-1.0 -q videotestsrc is-live=true pattern=ball ! video/x-raw,width=160,height=120,framerate=30/1 ! \
    x265enc tune=zerolatency speed-preset=ultrafast key-int-max=10 bitrate=500 ! h265parse config-interval=-1 ! \
    rtph265pay pt=96 ! udpsink host=127.0.0.1 port=34501 >"$d/src.log" 2>"$d/src.err" &
  local pSrc=$!; PIDS+=("$pSrc")
  "$BIN_DIR/lvp_receiver" --session-name hsA --media-port 34511 --control-port 34512 --latency-ms 60 \
    --assembly-window-ms 120 --duration-s 4 --codec h265 --stats-interval-ms 0 \
    --egress "name=tsudp;protocol=mpegts_udp;codec=h265;host=127.0.0.1;port=34531" \
    >"$d/recv.log" 2>"$d/recv.err" &
  local pRecv=$!; PIDS+=("$pRecv")
  timeout -s INT 5 gst-launch-1.0 -q udpsrc port=34531 caps="video/mpegts,systemstream=(boolean)true,packetsize=(int)188" ! \
    tsdemux ! h265parse ! video/x-h265,stream-format=byte-stream ! filesink location="$d/pull.h265" \
    >"$d/client.log" 2>"$d/client.err" &
  local pClient=$!; PIDS+=("$pClient")
  sleep 0.5
  "$BIN_DIR/lvp_sender" --source gst --ingest-mode decode-encode --duration-s 2 --stats-interval-ms 0 \
    --ingest-pipeline "udpsrc port=34501 caps=\"application/x-rtp,media=video,encoding-name=H265,payload=96,clock-rate=90000\" ! rtph265depay ! h265parse ! avdec_h265" \
    --destination "name=hsA,host=127.0.0.1,media_port=34511,control_port=34512,session=hsA,gst_encoder=x265enc tune=zerolatency speed-preset=ultrafast key-int-max=10,gst_encoder_element=lvp0enc,gst_bitrate_property=bitrate,gst_bitrate_scale=0.001,adaptive=0,bitrate_bps=600000" \
    >"$d/sender.log" 2>"$d/sender.err" &
  local pSend=$!; PIDS+=("$pSend")
  wait "$pSend" || return 1
  sleep 0.8
  kill -INT "$pClient" 2>/dev/null || true
  wait "$pClient" 2>/dev/null || true
  wait "$pRecv" || return 1
  kill "$pSrc" 2>/dev/null || true
  validate_decode_encode "$d" sender recv || return 1
  validate_stream_file "$d/pull.h265" "H265 decode-encode TS-over-UDP pull" || return 1
}

run_phase_f_h265_ts_srt() {
  local d="$OUT_DIR/h265_srt"; mkdir -p "$d"
  printf 'udpsrc port=34551 caps="application/x-rtp,media=video,encoding-name=H265,payload=96,clock-rate=90000" ! rtph265depay ! h265parse config-interval=-1 ! video/x-h265,stream-format=byte-stream,alignment=au' >"$d/pass.gst"
  gst-launch-1.0 -q videotestsrc is-live=true pattern=ball ! video/x-raw,width=160,height=120,framerate=30/1 ! \
    x265enc tune=zerolatency speed-preset=ultrafast key-int-max=10 bitrate=500 ! h265parse config-interval=-1 ! \
    rtph265pay pt=96 ! udpsink host=127.0.0.1 port=34551 >"$d/src.log" 2>"$d/src.err" &
  local pSrc=$!; PIDS+=("$pSrc")
  "$BIN_DIR/lvp_receiver" --session-name hsC --media-port 34561 --control-port 34562 --latency-ms 60 \
    --assembly-window-ms 120 --duration-s 4 --codec h265 --stats-interval-ms 0 \
    --egress "name=tssrt;protocol=mpegts_srt;codec=h265;host=127.0.0.1;port=34581;latency_ms=60" \
    >"$d/recv.log" 2>"$d/recv.err" &
  local pRecv=$!; PIDS+=("$pRecv")
  sleep 0.5
  timeout -s INT 5 gst-launch-1.0 -q srtsrc uri="srt://127.0.0.1:34581" mode=caller ! \
    tsdemux ! h265parse ! video/x-h265,stream-format=byte-stream ! filesink location="$d/pull.h265" \
    >"$d/client.log" 2>"$d/client.err" &
  local pClient=$!; PIDS+=("$pClient")
  sleep 0.5
  "$BIN_DIR/lvp_sender" --source gst --ingest-mode passthrough --duration-s 2 --stats-interval-ms 0 \
    --destination "name=hsC,host=127.0.0.1,media_port=34561,control_port=34562,session=hsC,gst_pipeline_file=$d/pass.gst,adaptive=0,bitrate_bps=500000" \
    >"$d/sender.log" 2>"$d/sender.err" &
  local pSend=$!; PIDS+=("$pSend")
  wait "$pSend" || return 1
  sleep 0.8
  kill -INT "$pClient" 2>/dev/null || true
  wait "$pClient" 2>/dev/null || true
  wait "$pRecv" || return 1
  kill "$pSrc" 2>/dev/null || true
  validate_pull "$d" sender recv || return 1
  validate_stream_file "$d/pull.h265" "H265 TS-over-SRT pull" || return 1
}

run_phase_a_h264_ts_udp || exit 1
run_phase_b_h265_ts_udp || exit 1
run_phase_c_h264_ts_srt || exit 1
run_phase_d_h264_decode_encode || exit 1
run_phase_e_h265_decode_encode || exit 1
run_phase_f_h265_ts_srt || exit 1
echo "PASS: H.264/H.265 external streams, decode-encode, and MPEG-TS UDP/SRT pull e2e"

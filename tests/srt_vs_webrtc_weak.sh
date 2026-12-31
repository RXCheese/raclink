#!/usr/bin/env bash
# Compare LVP-over-SRT (ARQ/TSBPD) with native WebRTC (baseline vs NACK/RTX/ULPFEC)
# under deterministic outbound packet loss on loopback.
# Usage: tests/srt_vs_webrtc_weak.sh [build_dir]
set -u
BIN_DIR="${1:-/tmp/lvp-build-system}"
LIB_DIR="${2:-$BIN_DIR}"
PEER="$BIN_DIR/lvp_webrtc_peer"
SENDER="$BIN_DIR/lvp_sender"
RECEIVER="$BIN_DIR/lvp_receiver"
IMPAIR="$LIB_DIR/liblvp_udp_impair.so"
for f in "$PEER" "$SENDER" "$RECEIVER" "$IMPAIR"; do
  if [ ! -e "$f" ]; then echo "FAIL: missing $f" >&2; exit 1; fi
done
if ! gst-inspect-1.0 nicesrc >/dev/null 2>&1 && [ -d /tmp/lvp-deps/gst-extra/usr/lib/x86_64-linux-gnu/gstreamer-1.0 ]; then
  export GST_PLUGIN_PATH="/tmp/lvp-deps/gst-extra/usr/lib/x86_64-linux-gnu/gstreamer-1.0${GST_PLUGIN_PATH:+:$GST_PLUGIN_PATH}"
  export LD_LIBRARY_PATH="/tmp/lvp-deps/gst-extra/usr/lib/x86_64-linux-gnu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
fi
WORK="$(mktemp -d /tmp/lvp-srt-vs-webrtc.XXXXXX)"
cleanup() {
  for p in ${PIDS:-}; do kill "$p" 2>/dev/null || true; done
  wait 2>/dev/null || true
  rm -rf -- "$WORK"
}
trap cleanup EXIT
PIDS=""

free_port() {
  python3 - <<'PY'
import socket
s = socket.socket(); s.bind(('127.0.0.1', 0)); print(s.getsockname()[1]); s.close()
PY
}

run_srt() {
  local name="$1" drop="$2" lat="$3" dur="$4"
  local port cport trigger budget
  port="$(free_port)"; cport="$(free_port)"
  trigger="$WORK/$name.trig"; rm -f "$trigger"
  budget=$((lat + 250))
  "$RECEIVER" --session-name "$name" --media-port "$port" --control-port "$cport" \
      --latency-ms "$lat" --assembly-window-ms 120 --duration-s "$((dur + 3))" \
      --stats-interval-ms 500 --latency-probe \
      >"$WORK/$name.r.log" 2>"$WORK/$name.r.err" &
  local rpid=$!; PIDS="$PIDS $rpid"
  sleep 0.4
  ( sleep 1; touch "$trigger" ) &
  if [ "$drop" -gt 1 ]; then
    ( export LD_PRELOAD="$IMPAIR"
      export LVP_IMPAIR_TRIGGER="$trigger"
      export LVP_IMPAIR_DROP_EVERY_N="$drop"
      export LVP_IMPAIR_LOSS_PCT=0
      export LVP_IMPAIR_DELAY_MS=0
      export LVP_IMPAIR_JITTER_MS=0
      exec "$SENDER" --source synthetic --fps 30 --bitrate-bps 800000 \
          --min-bitrate-bps 800000 --max-bitrate-bps 800000 --gop-frames 30 \
          --budget-ms "$budget" --latency-ms "$lat" --maxbw-bps 2000000 \
          --payload-size 1316 --duration-s "$dur" --stats-interval-ms 0 --latency-probe \
          --destination "name=$name,host=127.0.0.1,media_port=$port,control_port=$cport,session=$name,latency_ms=$lat,maxbw_bps=2000000,payload_size=1316,adaptive=0,bitrate_bps=800000" \
          >"$WORK/$name.s.log" 2>"$WORK/$name.s.err" ) &
  else
    "$SENDER" --source synthetic --fps 30 --bitrate-bps 800000 \
        --min-bitrate-bps 800000 --max-bitrate-bps 800000 --gop-frames 30 \
        --budget-ms "$budget" --latency-ms "$lat" --maxbw-bps 2000000 \
        --payload-size 1316 --duration-s "$dur" --stats-interval-ms 0 --latency-probe \
        --destination "name=$name,host=127.0.0.1,media_port=$port,control_port=$cport,session=$name,latency_ms=$lat,maxbw_bps=2000000,payload_size=1316,adaptive=0,bitrate_bps=800000" \
        >"$WORK/$name.s.log" 2>"$WORK/$name.s.err" &
  fi
  local spid=$!; PIDS="$PIDS $spid"
  wait "$spid" || { echo "FAIL $name sender" >&2; return 1; }
  wait "$rpid" || { echo "FAIL $name receiver" >&2; return 1; }
}

run_webrtc() {
  local name="$1" drop="$2" flags="$3" dur="$4"
  local port marker
  port="$(free_port)"; marker="$WORK/$name.connected"; rm -f "$marker"
  "$PEER" --role receiver --signal-host 127.0.0.1 --signal-port "$port" \
      --codec h265 --width 320 --height 180 --fps 30 --duration-s "$((dur + 3))" \
      --connected-marker "$marker" $flags \
      >"$WORK/$name.r.log" 2>"$WORK/$name.r.err" &
  local rpid=$!; PIDS="$PIDS $rpid"
  sleep 0.4
  if [ "$drop" -gt 1 ]; then
    ( export LD_PRELOAD="$IMPAIR"
      export LVP_IMPAIR_TRIGGER="$marker"
      export LVP_IMPAIR_DROP_EVERY_N="$drop"
      export LVP_IMPAIR_LOSS_PCT=0
      export LVP_IMPAIR_DELAY_MS=0
      export LVP_IMPAIR_JITTER_MS=0
      exec "$PEER" --role sender --signal-port "$port" --codec h265 \
          --width 320 --height 180 --fps 30 --bitrate-kbps 800 --duration-s "$dur" \
          --connected-marker "$marker" $flags \
          >"$WORK/$name.s.log" 2>"$WORK/$name.s.err" ) &
  else
    "$PEER" --role sender --signal-port "$port" --codec h265 \
        --width 320 --height 180 --fps 30 --bitrate-kbps 800 --duration-s "$dur" \
        --connected-marker "$marker" $flags \
        >"$WORK/$name.s.log" 2>"$WORK/$name.s.err" &
  fi
  local spid=$!; PIDS="$PIDS $spid"
  wait "$rpid" || { echo "FAIL $name receiver" >&2; return 1; }
  wait "$spid" || { echo "FAIL $name sender" >&2; return 1; }
}

DUR=4
run_srt srt_clean 0 40 "$DUR" || exit 1
run_srt srt_l20_lat40 5 40 "$DUR" || exit 1
run_srt srt_l20_lat150 5 150 "$DUR" || exit 1
run_srt srt_l33_lat40 3 40 "$DUR" || exit 1
run_srt srt_l33_lat150 3 150 "$DUR" || exit 1
run_webrtc webrtc_clean_baseline 0 "--no-nack --no-fec --latency-ms 50" "$DUR" || exit 1
run_webrtc webrtc_clean_full 0 "--nack --fec --fec-percentage 100 --latency-ms 150" "$DUR" || exit 1
run_webrtc webrtc_l20_baseline 5 "--key-int-max 30 --no-nack --no-fec --latency-ms 100" "$DUR" || exit 1
run_webrtc webrtc_l20_full 5 "--key-int-max 30 --nack --fec --fec-percentage 100 --latency-ms 150" "$DUR" || exit 1
run_webrtc webrtc_l33_baseline 3 "--key-int-max 30 --no-nack --no-fec --latency-ms 100" "$DUR" || exit 1
run_webrtc webrtc_l33_full 3 "--key-int-max 30 --nack --fec --fec-percentage 100 --latency-ms 150" "$DUR" || exit 1

python3 - "$WORK" <<'PY'
import json, pathlib, sys
d = pathlib.Path(sys.argv[1])
def last(name):
    lines = [l for l in (d / name).read_text().splitlines() if l.strip()]
    return json.loads(lines[-1])

print(f"{'case':24} {'sent':>4} {'ok':>4} {'ok%':>6} {'avg_ms':>8} {'p50':>8} {'p95':>8} {'p99':>8} {'max':>8}  notes")
for name in ["srt_clean", "srt_l20_lat40", "srt_l20_lat150", "srt_l33_lat40", "srt_l33_lat150"]:
    s, r = last(f"{name}.s.log"), last(f"{name}.r.log")
    sent = s["frames_sent"]; ok = r["frames_completed"]; ratio = ok / sent if sent else 0
    ds = s["destinations"][0]
    notes = f"incomplete={r['incomplete_frames']} srt_retrans={ds['srt']['pkt_retrans']} rcv_retrans={r['srt']['pkt_rcv_retrans']} rcv_drop={r['srt']['pkt_rcv_drop']}"
    print(f"{name:24} {sent:4d} {ok:4d} {ratio*100:5.1f}% {r['latency_ms_avg']:8.2f} {r['latency_ms_p50']:8.2f} {r['latency_ms_p95']:8.2f} {r['latency_ms_p99']:8.2f} {r['latency_ms_max']:8.2f}  {notes}")
for name in ["webrtc_clean_baseline", "webrtc_clean_full", "webrtc_l20_baseline", "webrtc_l20_full", "webrtc_l33_baseline", "webrtc_l33_full"]:
    s, r = last(f"{name}.s.log"), last(f"{name}.r.log")
    sent = s["frames_pushed"]; ok = r["valid_frames"]; ratio = ok / sent if sent else 0
    notes = f"decoded={r['frames_decoded']} clean={r['clean_frames']} sdp(n/r/f)={int(s['sdp_nack'])}/{int(s['sdp_rtx'])}/{int(s['sdp_fec'])}"
    print(f"{name:24} {sent:4d} {ok:4d} {ratio*100:5.1f}% {r['latency_ms_avg']:8.2f} {r['latency_ms_p50']:8.2f} {r['latency_ms_p95']:8.2f} {r['latency_ms_p99']:8.2f} {r['latency_ms_max']:8.2f}  {notes}")
PY

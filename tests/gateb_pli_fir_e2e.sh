#!/usr/bin/env bash
# Gate B: verify GStreamer webrtcbin PLI/FIR behavior on a native peer.
#
# What this measures (all on real loopback RTP/RTCP, no --rtp-drop-pct shortcut):
#  - outbound RTCP captured on rtpbin send_rtcp_src_* pads (PLI/FIR/NACK)
#  - inbound RTCP captured on rtpbin recv_rtcp_sink_* pads (PLI/FIR/NACK)
#  - sender encoder access units / IDR count via a pad probe on x264enc
#  - a manual receiver keyframe request (GstForceKeyUnit upstream event)
#  - deterministic outbound packet loss injected at the network send layer
#
# Output includes a compact Gate B verdict. Exit code is non-zero if the
# capture path or the manual PLI -> sender forced-IDR path is broken.
set -u
BIN_DIR="${1:-$(pwd)/build}"
LIB_DIR="${2:-$BIN_DIR}"
PEER="$BIN_DIR/lvp_webrtc_peer"
IMPAIR="$LIB_DIR/liblvp_udp_impair.so"
if [ ! -x "$PEER" ]; then echo "FAIL: missing $PEER" >&2; exit 1; fi
if [ ! -f "$IMPAIR" ]; then echo "FAIL: missing $IMPAIR" >&2; exit 1; fi
if ! gst-inspect-1.0 nicesrc >/dev/null 2>&1 && [ -d /tmp/lvp-deps/gst-extra/usr/lib/x86_64-linux-gnu/gstreamer-1.0 ]; then
  export GST_PLUGIN_PATH="/tmp/lvp-deps/gst-extra/usr/lib/x86_64-linux-gnu/gstreamer-1.0${GST_PLUGIN_PATH:+:$GST_PLUGIN_PATH}"
  export LD_LIBRARY_PATH="/tmp/lvp-deps/gst-extra/usr/lib/x86_64-linux-gnu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
fi
WORK="$(mktemp -d /tmp/lvp-gateb.XXXXXX)"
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

run_case() {
  local name="$1" drop_n="$2" dur="$3" flags="$4" req="$5"
  local port marker
  port="$(free_port)"
  marker="$WORK/$name.connected"
  rm -f "$marker"
  # shellcheck disable=SC2086
  "$PEER" --role receiver --signal-host 127.0.0.1 --signal-port "$port" \
      --codec h264 --width 320 --height 180 --fps 30 \
      --duration-s "$((dur + 3))" --latency-ms 100 --key-int-max 30 \
      --connected-marker "$marker" $flags ${req:+--request-keyframes-ms "$req"} \
      >"$WORK/$name.r.out" 2>"$WORK/$name.r.err" &
  local rpid=$!; PIDS="$PIDS $rpid"
  sleep 0.4
  if [ "$drop_n" -gt 1 ]; then
    ( export LD_PRELOAD="$IMPAIR"
      export LVP_IMPAIR_TRIGGER="$marker"
      export LVP_IMPAIR_DROP_EVERY_N="$drop_n"
      export LVP_IMPAIR_LOSS_PCT=0
      export LVP_IMPAIR_DELAY_MS=0
      export LVP_IMPAIR_JITTER_MS=0
      # shellcheck disable=SC2086
      exec "$PEER" --role sender --signal-port "$port" \
          --codec h264 --width 320 --height 180 --fps 30 --bitrate-kbps 800 \
          --duration-s "$dur" --latency-ms 100 --key-int-max 30 \
          --connected-marker "$marker" $flags \
          >"$WORK/$name.s.out" 2>"$WORK/$name.s.err" ) &
  else
    # shellcheck disable=SC2086
    "$PEER" --role sender --signal-port "$port" \
        --codec h264 --width 320 --height 180 --fps 30 --bitrate-kbps 800 \
        --duration-s "$dur" --latency-ms 100 --key-int-max 30 \
        --connected-marker "$marker" $flags \
        >"$WORK/$name.s.out" 2>"$WORK/$name.s.err" &
  fi
  local spid=$!; PIDS="$PIDS $spid"
  wait "$rpid"; local rrc=$?
  wait "$spid"; local src=$?
  if [ $src -ne 0 ] || [ $rrc -ne 0 ]; then
    echo "FAIL: $name exit sender=$src receiver=$rrc" >&2
    tail -20 "$WORK/$name.r.err" >&2 || true
    tail -20 "$WORK/$name.s.err" >&2 || true
    return 1
  fi
}

DUR=4
run_case clean 0 "$DUR" "--no-nack --no-fec" "" || exit 1
# Request at 1600ms (mid-GOP: at 30fps / GOP=30, 2000ms lands on a periodic IDR).
run_case clean_manual_pli 0 "$DUR" "--no-nack --no-fec" "1600" || exit 1
run_case loss20_no_feedback 5 "$DUR" "--no-nack --no-fec" "" || exit 1
run_case loss33_no_feedback 3 "$DUR" "--no-nack --no-fec" "" || exit 1
run_case loss20_complete 5 "$DUR" "--nack --fec --fec-percentage 100" "" || exit 1
run_case loss50_no_feedback 2 "$DUR" "--no-nack --no-fec" "" || exit 1

python3 - "$WORK" <<'PY'
import json, pathlib, sys

work = pathlib.Path(sys.argv[1])
names = ["clean", "clean_manual_pli", "loss20_no_feedback", "loss33_no_feedback",
         "loss20_complete", "loss50_no_feedback"]
data = {}
for name in names:
    def last(role):
        lines = [l for l in (work / f"{name}.{role}.out").read_text().splitlines() if l.strip()]
        if not lines:
            raise SystemExit(f"FAIL: {name} {role} produced no output")
        return json.loads(lines[-1])
    data[name] = {"s": last("s"), "r": last("r")}

def check(cond, msg):
    if not cond:
        raise SystemExit(f"FAIL: {msg}")

for name in names:
    s, r = data[name]["s"], data[name]["r"]
    check(s["connected"] and r["connected"], f"{name}: not connected")
    check(s["encoded_frames"] > 0, f"{name}: sender encoder probe saw no frames")
    check(s["rtcp_probe_pads"] >= 2 and r["rtcp_probe_pads"] >= 2,
          f"{name}: RTCP probe pads missing (s={s['rtcp_probe_pads']}, r={r['rtcp_probe_pads']})")
    check(s["rtcp_parse_errors"] == 0 and r["rtcp_parse_errors"] == 0,
          f"{name}: RTCP parse errors s={s['rtcp_parse_errors']} r={r['rtcp_parse_errors']}")

clean = data["clean"]
check(clean["r"]["rtcp_tx_pli_streaming"] == 0,
      f"clean run unexpectedly sent streaming PLI: {clean['r']['rtcp_tx_pli_streaming']}")

man = data["clean_manual_pli"]
check(man["r"]["manual_keyframe_requests"] == 1,
      "manual keyframe request was not issued")
check(man["r"]["rtcp_tx_pli_streaming"] >= 1,
      "manual keyframe request did not emit an RTCP PLI")
check(man["s"]["rtcp_rx_pli_streaming"] >= 1,
      "sender did not capture the inbound RTCP PLI")
check(man["r"]["rtcp_tx_fir"] == 0 and man["s"]["rtcp_rx_fir"] == 0,
      "unexpected FIR on PLI path")
check(man["s"]["idr_frames"] > clean["s"]["idr_frames"],
      f"PLI did not force extra IDR (clean={clean['s']['idr_frames']} "
      f"manual={man['s']['idr_frames']})")

auto_pli = []
for name in names:
    if name in ("clean", "clean_manual_pli"):
        continue
    r = data[name]["r"]
    if r["rtcp_tx_pli_streaming"] > 0:
        auto_pli.append(name)

print(f"{'case':22} {'enc':>4} {'idr':>4} {'dec':>4} {'valid':>5} {'valid%':>7} {'txPLI':>5} "
      f"{'txPLIs':>7} {'rxPLI':>5} {'txFIR':>5} {'txNACK':>6} {'manual':>6}")
for name in names:
    s, r = data[name]["s"], data[name]["r"]
    vr = r["valid_frame_ratio"] * 100.0
    print(f"{name:22} {s['encoded_frames']:4d} {s['idr_frames']:4d} "
          f"{r['frames_decoded']:4d} {r['valid_frames']:5d} {vr:6.1f}% "
          f"{r['rtcp_tx_pli']:5d} {r['rtcp_tx_pli_streaming']:7d} {s['rtcp_rx_pli']:5d} "
          f"{r['rtcp_tx_fir']:5d} {r['rtcp_tx_nack']:6d} {r['manual_keyframe_requests']:6d}")

print(f"GATE_B_CAPTURE=ok")
print(f"GATE_B_MANUAL_PLI_TO_IDR=ok (clean idr={clean['s']['idr_frames']}, "
      f"manual idr={man['s']['idr_frames']}, tx_pli_streaming="
      f"{man['r']['rtcp_tx_pli_streaming']})")
print(f"GATE_B_FIR_TX_TOTAL={sum(data[n]['r']['rtcp_tx_fir'] for n in names)} "
      "(GStreamer 1.20.3 negotiates nack/pli; FIR not generated)")
print(f"GATE_B_AUTO_PLI_UNDER_LOSS={'observed' if auto_pli else 'not_observed'} "
      f"cases={auto_pli}")
print("GATE_B_CONTROL=none: GStreamer 1.20.3 webrtcbin exposes no PLI/FIR "
      "property/action/signal; PLI is converted by sender-side webrtcbin into an "
      "upstream keyframe request and produces an immediate extra IDR.")
print("GATE_B_VERDICT=NO-GO_FOR_WEBRTC_GDR (unless PLI->IDR is suppressed outside "
      "the public API or GDR moves to the native RTP/SDK path).")
PY

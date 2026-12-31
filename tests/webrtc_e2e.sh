#!/usr/bin/env bash
# Native WebRTC H.265/H.264 sender/receiver loopback + NACK/RTX/FEC comparison.
# Weak-network loss is injected on the sender's outbound send path after the
# connected marker appears: every Nth outbound packet is dropped deterministically
# (real RTP/RTCP/DataChannel traffic), so receiver NACK/RTX/FEC recovery is
# exercised end-to-end and results are reproducible.
set -u
BIN_DIR="${1:-/tmp/lvp-build}"
LIB_DIR="${2:-$BIN_DIR}"
if ! gst-inspect-1.0 nicesrc >/dev/null 2>&1 && [ -d /tmp/lvp-deps/gst-extra/usr/lib/x86_64-linux-gnu/gstreamer-1.0 ]; then
  export GST_PLUGIN_PATH="/tmp/lvp-deps/gst-extra/usr/lib/x86_64-linux-gnu/gstreamer-1.0${GST_PLUGIN_PATH:+:$GST_PLUGIN_PATH}"
  export LD_LIBRARY_PATH="/tmp/lvp-deps/gst-extra/usr/lib/x86_64-linux-gnu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
fi
PEER="$BIN_DIR/lvp_webrtc_peer"
IMPAIR="$LIB_DIR/liblvp_udp_impair.so"
if [ ! -x "$PEER" ]; then
  echo "FAIL: missing $PEER" >&2
  exit 1
fi
if [ ! -f "$IMPAIR" ]; then
  echo "FAIL: missing $IMPAIR" >&2
  exit 1
fi
WORK="$(mktemp -d /tmp/lvp-webrtc-e2e.XXXXXX)"
cleanup() {
  if [ -n "${RPID:-}" ]; then kill "$RPID" 2>/dev/null || true; fi
  if [ -n "${SPID:-}" ]; then kill "$SPID" 2>/dev/null || true; fi
  rm -rf "$WORK"
}
trap cleanup EXIT

free_port() {
  python3 - <<'PY'
import socket
s = socket.socket()
s.bind(('127.0.0.1', 0))
print(s.getsockname()[1])
s.close()
PY
}

run_case() {
  local name="$1" codec="$2" dur="$3" drop_n="$4" flags="$5"
  local port marker
  port="$(free_port)"
  marker="$WORK/$name.connected"
  rm -f "$marker"
  echo "[case] $name codec=$codec drop=1/${drop_n} flags='$flags'"
  # shellcheck disable=SC2086
  "$PEER" --role receiver --signal-host 127.0.0.1 --signal-port "$port" \
      --codec "$codec" --width 320 --height 180 --fps 30 \
      --duration-s "$((dur + 3))" --connected-marker "$marker" $flags \
      >"$WORK/$name.r.out" 2>"$WORK/$name.r.err" &
  RPID=$!
  sleep 0.4
  if [ "$drop_n" -gt 1 ]; then
    # Do not wrap with timeout: timeout resets LD_PRELOAD.
    # shellcheck disable=SC2086
    ( export LD_PRELOAD="$IMPAIR"
      export LVP_IMPAIR_TRIGGER="$marker"
      export LVP_IMPAIR_LOSS_PCT=0
      export LVP_IMPAIR_DROP_EVERY_N="$drop_n"
      export LVP_IMPAIR_DELAY_MS=0
      export LVP_IMPAIR_JITTER_MS=0
      exec "$PEER" --role sender --signal-port "$port" \
          --codec "$codec" --width 320 --height 180 --fps 30 \
          --bitrate-kbps 800 --duration-s "$dur" --connected-marker "$marker" $flags \
          >"$WORK/$name.s.out" 2>"$WORK/$name.s.err" ) &
  else
    # shellcheck disable=SC2086
    "$PEER" --role sender --signal-port "$port" \
        --codec "$codec" --width 320 --height 180 --fps 30 \
        --bitrate-kbps 800 --duration-s "$dur" --connected-marker "$marker" $flags \
        >"$WORK/$name.s.out" 2>"$WORK/$name.s.err" &
  fi
  SPID=$!
  wait "$RPID"; local rrc=$?
  RPID=""
  wait "$SPID"; local src=$?
  SPID=""
  if [ $src -ne 0 ] || [ $rrc -ne 0 ]; then
    echo "FAIL: $name exit sender=$src receiver=$rrc" >&2
    tail -20 "$WORK/$name.s.err" >&2 || true
    tail -20 "$WORK/$name.r.err" >&2 || true
    return 1
  fi
}

# Clean baseline and complete profile (NACK + RTX + ULPFEC).
run_case clean_baseline h265 3 0 "--no-nack --no-fec --latency-ms 50" || exit 1
run_case clean_full h265 3 0 "--nack --fec --fec-percentage 100 --latency-ms 150" || exit 1
run_case clean_h264 h264 2 0 "--nack --fec --fec-percentage 100 --latency-ms 150" || exit 1
# Weak network: deterministic 1-in-5 outbound packet drop, baseline vs complete.
run_case weak_baseline h265 4 5 "--key-int-max 30 --no-nack --no-fec --latency-ms 100" || exit 1
run_case weak_full h265 4 5 "--key-int-max 30 --nack --fec --fec-percentage 100 --latency-ms 150" || exit 1

python3 - "$WORK" <<'PY'
import json, pathlib, sys

work = pathlib.Path(sys.argv[1])
cases = ["clean_baseline", "clean_full", "clean_h264", "weak_baseline", "weak_full"]
data = {}
for name in cases:
    def last(role):
        lines = [l for l in (work / f"{name}.{role}.out").read_text().splitlines() if l.strip()]
        if not lines:
            raise SystemExit(f"FAIL: {name} {role} produced no output")
        return json.loads(lines[-1])
    data[name] = {"s": last("s"), "r": last("r")}

def check(cond, msg):
    if not cond:
        raise SystemExit(f"FAIL: {msg}")

for name in cases:
    s, r = data[name]["s"], data[name]["r"]
    check(s["connected"] and r["connected"], f"{name} not connected")
    check(s["datachannel_open"] and r["datachannel_open"], f"{name} datachannel not open")
    check(s["pongs_received"] >= 1 and r["pings_received"] >= 1,
          f"{name} datachannel ping/pong missing")
    check(r["frames_decoded"] > 0, f"{name} no decoded frames")

cb, cf = data["clean_baseline"], data["clean_full"]
for tag, d in (("clean_baseline", cb), ("clean_full", cf)):
    check(d["r"]["valid_frame_ratio"] >= 0.95, f"{tag} valid ratio {d['r']['valid_frame_ratio']}")
    check(d["r"]["clean_frame_ratio"] >= 0.95, f"{tag} clean ratio {d['r']['clean_frame_ratio']}")
    check(d["r"]["frames_decoded"] >= d["s"]["frames_pushed"] * 0.8,
          f"{tag} decoded {d['r']['frames_decoded']} / pushed {d['s']['frames_pushed']}")
    check(d["r"]["latency_ms_p95"] < 500.0, f"{tag} p95 latency {d['r']['latency_ms_p95']}")
check(not cb["s"]["sdp_nack"] and not cb["s"]["sdp_rtx"] and not cb["s"]["sdp_fec"],
      "clean_baseline unexpectedly negotiated NACK/RTX/FEC")
check(cf["s"]["sdp_nack"] and cf["s"]["sdp_rtx"] and cf["s"]["sdp_fec"],
      "clean_full SDP missing NACK/RTX/FEC")
check(cf["r"]["sdp_nack"] and cf["r"]["sdp_rtx"] and cf["r"]["sdp_fec"],
      "clean_full receiver answer missing NACK/RTX/FEC")

ch = data["clean_h264"]
check(ch["r"]["valid_frame_ratio"] >= 0.95, f"clean_h264 valid ratio {ch['r']['valid_frame_ratio']}")
check(ch["r"]["frames_decoded"] >= ch["s"]["frames_pushed"] * 0.8,
      f"clean_h264 decoded {ch['r']['frames_decoded']} / pushed {ch['s']['frames_pushed']}")

wb, wf = data["weak_baseline"], data["weak_full"]
check(wf["r"]["valid_frame_ratio"] >= 0.90,
      f"weak_full valid ratio too low: {wf['r']['valid_frame_ratio']}")
check(wf["r"]["clean_frame_ratio"] >= 0.95,
      f"weak_full clean ratio too low: {wf['r']['clean_frame_ratio']}")
check(wf["r"]["valid_frame_ratio"] > wb["r"]["valid_frame_ratio"] + 0.30,
      f"weak_full ({wf['r']['valid_frame_ratio']}) did not beat baseline "
      f"({wb['r']['valid_frame_ratio']}) by >30%")

for name in cases:
    s, r = data[name]["s"], data[name]["r"]
    print(f"[{name}] pushed={s['frames_pushed']} decoded={r['frames_decoded']} "
          f"valid={r['valid_frames']} ({r['valid_frame_ratio']:.3f}) "
          f"clean={r['clean_frames']} ({r['clean_frame_ratio']:.3f}) "
          f"latency_ms avg={r['latency_ms_avg']:.2f} p50={r['latency_ms_p50']:.2f} "
          f"p95={r['latency_ms_p95']:.2f} p99={r['latency_ms_p99']:.2f} max={r['latency_ms_max']:.2f} "
          f"dc_pings={r['pings_received']} dc_pongs={s['pongs_received']} "
          f"sdp(nack/rtx/fec)={int(s['sdp_nack'])}/{int(s['sdp_rtx'])}/{int(s['sdp_fec'])}")

print("PASS: native WebRTC H.265/H.264 + NACK/RTX/FEC weak-network comparison")
PY

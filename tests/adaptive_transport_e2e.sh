#!/usr/bin/env bash
# Adaptive congestion / QoS / jitter-buffer / control-telemetry data-plane e2e.
# Exercises MediaController budget adaptation from receiver feedback + radio
# metrics, dynamic bitrate/fps/resolution, adaptive jitter buffer, and the
# independent encrypted control/telemetry data plane with DSCP QoS.
set -u
BIN_DIR="${1:-$(pwd)/build}"
LIB_DIR="${2:-$BIN_DIR}"
PEER="$BIN_DIR/lvp_rtp_peer"
IMPAIR="$LIB_DIR/liblvp_udp_impair.so"
if [ ! -x "$PEER" ]; then echo "FAIL: missing $PEER" >&2; exit 1; fi
if [ ! -f "$IMPAIR" ]; then echo "FAIL: missing $IMPAIR" >&2; exit 1; fi
WORK="$(mktemp -d /tmp/lvp-adaptive.XXXXXX)"
PIDS=""
cleanup() {
  for p in ${PIDS:-}; do kill "$p" 2>/dev/null || true; done
  wait 2>/dev/null || true
  rm -rf -- "$WORK"
}
trap cleanup EXIT

free_port() {
  python3 - <<'PY'
import socket
s = socket.socket(); s.bind(('127.0.0.1', 0)); print(s.getsockname()[1]); s.close()
PY
}
free_three_ports() {
  local a b c
  while true; do
    a="$(free_port)"; b="$(free_port)"; c="$(free_port)"
    if [ "$a" != "$b" ] && [ "$a" != "$c" ] && [ "$b" != "$c" ]; then
      echo "$a $b $c"; return
    fi
  done
}

run_case() {
  local name="$1" drop_n="$2" dur="$3" sender_extra="$4"
  local rtp_port ctrl_s ctrl_r marker
  read -r rtp_port ctrl_s ctrl_r <<<"$(free_three_ports)"
  marker="$WORK/$name.started"
  rm -f "$marker"
  "$PEER" --role receiver --rtp-port "$rtp_port" --control-port "$ctrl_r" \
      --peer-control-host 127.0.0.1 --peer-control-port "$ctrl_s" \
      --duration-s "$((dur + 3))" --latency-ms 100 --adaptive \
      >"$WORK/$name.r.out" 2>"$WORK/$name.r.err" &
  local rpid=$!; PIDS="$PIDS $rpid"
  sleep 0.4
  local base="--role sender --rtp-port $rtp_port --control-port $ctrl_s \
      --peer-control-host 127.0.0.1 --peer-control-port $ctrl_r \
      --width 320 --height 180 --fps 30 --bitrate-kbps 800 \
      --refresh-mode gdr --gdr-period-frames 30 --duration-s $dur --adaptive \
      --connected-marker $marker $sender_extra"
  if [ "$drop_n" -gt 1 ]; then
    ( export LD_PRELOAD="$IMPAIR"
      export LVP_IMPAIR_TRIGGER="$marker"
      export LVP_IMPAIR_DROP_EVERY_N="$drop_n"
      export LVP_IMPAIR_LOSS_PCT=0
      export LVP_IMPAIR_DELAY_MS=0
      export LVP_IMPAIR_JITTER_MS=0
      # shellcheck disable=SC2086
      exec "$PEER" $base >"$WORK/$name.s.out" 2>"$WORK/$name.s.err" ) &
  else
    # shellcheck disable=SC2086
    "$PEER" $base >"$WORK/$name.s.out" 2>"$WORK/$name.s.err" &
  fi
  local spid=$!; PIDS="$PIDS $spid"
  wait "$rpid"; local rrc=$?
  wait "$spid"; local src=$?
  if [ $src -ne 0 ] || [ $rrc -ne 0 ]; then
    echo "FAIL: $name exit sender=$src receiver=$rrc" >&2
    tail -20 "$WORK/$name.s.err" >&2 || true
    tail -20 "$WORK/$name.r.err" >&2 || true
    return 1
  fi
}

DUR=4
run_case adaptive_clean 0 "$DUR" "" || exit 1
run_case adaptive_loss 5 "$DUR" "" || exit 1
run_case adaptive_radio 0 "$DUR" \
    "--radio-loss 0.15 --radio-snr-db 8 --radio-rtt-ms 300 --radio-bandwidth-kbps 400" || exit 1

python3 - "$WORK" <<'PY'
import json, pathlib, sys
work = pathlib.Path(sys.argv[1])
names = ["adaptive_clean", "adaptive_loss", "adaptive_radio"]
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
    check(s["adaptive"] is True and r["adaptive"] is True, f"{name}: adaptive flags")
    check(s["feedback_rx"] > 0, f"{name}: sender received no feedback")
    check(r["feedback_sent"] > 0, f"{name}: receiver sent no feedback")
    check(s["telemetry_rx"] > 0 and r["telemetry_tx"] > 0, f"{name}: telemetry plane")
    check(s["control_data_tx"] > 0 and s["control_data_rx"] > 0 and
          r["control_data_rx"] > 0 and r["control_data_tx"] > 0,
          f"{name}: control data plane ping/echo")
    check(s["control_rtt_samples"] > 0, f"{name}: control data RTT samples")
    check(s["qos_dscp_control"] == 46 and s["qos_dscp_video"] == 34,
          f"{name}: DSCP policy")
    check(s["budget_changes"] > 0, f"{name}: budget never adapted")
    check(s["bitrate_applies"] > 0, f"{name}: bitrate never applied")
    check(r["jitter_updates"] > 0, f"{name}: adaptive jitter never updated")

clean = data["adaptive_clean"]
check(clean["r"]["valid_frame_ratio"] >= 0.95, "adaptive_clean valid ratio low")
check(clean["r"]["frames_decoded"] >= 80, "adaptive_clean decoded too few frames")
check(clean["r"]["jitter_latency_ms"] >= 40, "adaptive_clean jitter out of range")

loss = data["adaptive_loss"]
check(loss["s"]["budget_changes"] >= 2, "adaptive_loss budget did not degrade enough")
check(loss["s"]["budget_bitrate_bps"] <= 800000, "adaptive_loss bitrate did not drop")
check(loss["s"]["budget_fps"] <= 30, "adaptive_loss fps did not drop/hold")
check(loss["s"]["budget_width"] <= 320 and loss["s"]["budget_height"] <= 180,
      "adaptive_loss resolution did not drop")
check(loss["s"]["budget_gdr_period_frames"] <= 30, "adaptive_loss GDR period not reduced")
check(loss["s"]["idr_fallback_requests"] > 0, "adaptive_loss no IDR fallback request")
check(loss["s"]["budget_reason"] != "hold", "adaptive_loss reason still hold")
check(loss["r"]["jitter_latency_ms"] >= 100, "adaptive_loss jitter buffer did not expand")
check(loss["r"]["frames_decoded"] >= 20, "adaptive_loss decoded too few frames")
check(loss["r"]["valid_frame_ratio"] >= 0.30, "adaptive_loss valid ratio too low")

radio = data["adaptive_radio"]
check(radio["s"]["budget_changes"] >= 1, "adaptive_radio radio metrics not applied")
check(radio["s"]["budget_bitrate_bps"] < 800000, "adaptive_radio bitrate not capped")
check(radio["s"]["budget_fps"] < 30 or radio["s"]["budget_width"] < 320,
      "adaptive_radio no fps/resolution degradation")
check(radio["s"]["budget_reason"] != "hold", "adaptive_radio reason hold")
check(radio["r"]["frames_decoded"] >= 30, "adaptive_radio decoded too few frames")

print(f"{'case':16} {'dec':>4} {'valid%':>7} {'fbRx':>5} {'budget':>6} {'bitrate':>8} "
      f"{'fps':>3} {'res':>9} {'gdrP':>4} {'fec':>3} {'jitter':>6} {'jUpd':>4} "
      f"{'ctlTx':>5} {'ctlRx':>5} {'telRx':>5} {'rttMs':>6} {'reason'}")
for name in names:
    s, r = data[name]["s"], data[name]["r"]
    print(f"{name:16} {r['frames_decoded']:4d} {r['valid_frame_ratio']*100:6.1f}% "
          f"{s['feedback_rx']:5d} {s['budget_changes']:6d} {s['budget_bitrate_bps']:8d} "
          f"{s['budget_fps']:3d} {s['budget_width']:4d}x{s['budget_height']:<4d} "
          f"{s['budget_gdr_period_frames']:4d} {s['budget_fec_percentage']:3d} "
          f"{r['jitter_latency_ms']:6d} {r['jitter_updates']:4d} "
          f"{s['control_data_tx']:5d} {s['control_data_rx']:5d} {s['telemetry_rx']:5d} "
          f"{s['control_rtt_ms_avg']:6.2f} {s['budget_reason']}")

print("PASS: adaptive transport (feedback/radio -> MediaController -> bitrate/fps/res, "
      "adaptive jitter, pacing, QoS control/telemetry plane)")
PY

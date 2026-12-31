#!/usr/bin/env bash
# Minimal controllable native RTP validation path:
# H.264 + UDP RTP + LVP encrypted control channel (IdrRequest).
# Verifies:
#  - clean IDR baseline and latency/quality
#  - GDR encoder mode: one initial IDR, recovery point SEI, no periodic IDR
#  - manual IDR request: receiver -> control channel -> sender forced-key-unit
#  - QoE-triggered IDR during deterministic network loss vs no-QoE control
set -u
BIN_DIR="${1:-$(pwd)/build}"
LIB_DIR="${2:-$BIN_DIR}"
PEER="$BIN_DIR/lvp_rtp_peer"
IMPAIR="$LIB_DIR/liblvp_udp_impair.so"
if [ ! -x "$PEER" ]; then echo "FAIL: missing $PEER" >&2; exit 1; fi
if [ ! -f "$IMPAIR" ]; then echo "FAIL: missing $IMPAIR" >&2; exit 1; fi
WORK="$(mktemp -d /tmp/lvp-native-rtp.XXXXXX)"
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
  local name="$1" drop_n="$2" dur="$3" sender_flags="$4" receiver_flags="$5"
  local rtp_port ctrl_s ctrl_r marker
  read -r rtp_port ctrl_s ctrl_r <<<"$(free_three_ports)"
  marker="$WORK/$name.started"
  rm -f "$marker"
  # shellcheck disable=SC2086
  "$PEER" --role receiver --rtp-port "$rtp_port" --control-port "$ctrl_r" \
      --peer-control-host 127.0.0.1 --peer-control-port "$ctrl_s" \
      --duration-s "$((dur + 3))" --latency-ms 100 $receiver_flags \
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
      exec "$PEER" --role sender --rtp-port "$rtp_port" --control-port "$ctrl_s" \
          --width 320 --height 180 --fps 30 --bitrate-kbps 800 --key-int-max 30 \
          --duration-s "$dur" --connected-marker "$marker" $sender_flags \
          >"$WORK/$name.s.out" 2>"$WORK/$name.s.err" ) &
  else
    # shellcheck disable=SC2086
    "$PEER" --role sender --rtp-port "$rtp_port" --control-port "$ctrl_s" \
        --width 320 --height 180 --fps 30 --bitrate-kbps 800 --key-int-max 30 \
        --duration-s "$dur" --connected-marker "$marker" $sender_flags \
        >"$WORK/$name.s.out" 2>"$WORK/$name.s.err" &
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
run_case clean_idr 0 "$DUR" "--refresh-mode idr" "" || exit 1
run_case clean_gdr 0 "$DUR" "--refresh-mode gdr --gdr-period-frames 30" "" || exit 1
run_case gdr_manual_restart 0 "$DUR" "--refresh-mode gdr --gdr-period-frames 30" "--request-keyframes-ms 1600" || exit 1
run_case manual_idr 0 "$DUR" "--refresh-mode idr" "--request-keyframes-ms 1600" || exit 1
run_case loss_qoe_idr 5 "$DUR" "--refresh-mode idr" "" || exit 1
run_case loss_no_qoe 5 "$DUR" "--refresh-mode idr" "--no-qoe-idr" || exit 1

python3 - "$WORK" <<'PY'
import json, pathlib, sys
work = pathlib.Path(sys.argv[1])
names = ["clean_idr", "clean_gdr", "gdr_manual_restart", "manual_idr", "loss_qoe_idr", "loss_no_qoe"]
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
    check(s["frames_pushed"] > 60, f"{name}: sender pushed too few frames")
    check(s["encoded_frames"] > 60, f"{name}: encoder probe saw too few frames")
    check(r["frames_decoded"] > 60, f"{name}: receiver decoded too few frames")

clean = data["clean_idr"]
check(clean["r"]["valid_frame_ratio"] >= 0.98, "clean_idr valid ratio < 0.98")
check(clean["r"]["clean_frame_ratio"] >= 0.95, "clean_idr clean ratio < 0.95")
check(clean["r"]["latency_ms_p95"] < 500.0, "clean_idr p95 latency too high")
check(clean["s"]["idr_requests_received"] == 0, "clean_idr unexpected IDR request")
check(clean["s"]["idr_frames"] >= 3, "clean_idr GOP did not produce expected IDRs")

gdr = data["clean_gdr"]
check(gdr["r"]["valid_frame_ratio"] >= 0.98, "clean_gdr valid ratio < 0.98")
check(gdr["s"]["refresh_mode"] == "gdr", "clean_gdr refresh_mode mismatch")
check(gdr["s"]["idr_frames"] < clean["s"]["idr_frames"],
      f"clean_gdr idr_frames {gdr['s']['idr_frames']} not < clean {clean['s']['idr_frames']}")
check(gdr["s"]["recovery_point_frames"] >= 1,
      "clean_gdr did not observe recovery point SEI")
check(gdr["s"]["gdr_cycles"] > 0, "clean_gdr did not report GDR cycles")

gr = data["gdr_manual_restart"]
check(gr["r"]["manual_keyframe_requests"] == 1, "GDR restart request was not sent")
check(gr["r"]["idr_requests_sent"] == 1, "GDR restart control count mismatch")
check(gr["s"]["idr_requests_received"] == 1, "sender did not receive GDR restart request")
check(gr["s"]["gdr_restarts"] == 1, "sender did not count GDR_RESTART")
check(gr["s"]["forced_keyframes"] == 0, "GDR_RESTART must not be counted as IDR force")
check(gr["s"]["idr_frames"] == gdr["s"]["idr_frames"],
      "GDR_RESTART must not create an extra IDR")
check(gr["s"]["gdr_cycles"] > gdr["s"]["gdr_cycles"],
      "GDR_RESTART did not start a new GDR cycle/recovery point")
check(gr["r"]["valid_frame_ratio"] >= 0.98, "gdr_manual_restart valid ratio < 0.98")

man = data["manual_idr"]
check(man["r"]["manual_keyframe_requests"] == 1, "manual IDR request was not sent")
check(man["r"]["idr_requests_sent"] == 1, "manual IDR control packet count mismatch")
check(man["s"]["idr_requests_received"] == 1, "sender did not receive manual IDR request")
check(man["s"]["forced_keyframes"] == 1, "sender did not force a keyframe")
check(man["s"]["idr_frames"] > clean["s"]["idr_frames"],
      f"manual IDR did not add an IDR (clean={clean['s']['idr_frames']} manual={man['s']['idr_frames']})")
check(man["r"]["valid_frame_ratio"] >= 0.98, "manual_idr valid ratio < 0.98")

lq = data["loss_qoe_idr"]
check(lq["r"]["qoe_idr_requests"] >= 1, "loss_qoe_idr receiver did not send QoE IDR request")
check(lq["s"]["idr_requests_received"] >= 1, "loss_qoe_idr sender received no IDR request")
check(lq["s"]["forced_keyframes"] >= 1, "loss_qoe_idr sender did not force IDR")
check(lq["s"]["idr_frames"] > clean["s"]["idr_frames"],
      "loss_qoe_idr forced IDR did not increase idr_frames")

ln = data["loss_no_qoe"]
check(ln["r"]["qoe_idr_requests"] == 0, "loss_no_qoe unexpectedly sent QoE IDR")
check(ln["s"]["idr_requests_received"] == 0, "loss_no_qoe unexpectedly received IDR request")
check(ln["s"]["forced_keyframes"] == 0, "loss_no_qoe unexpectedly forced keyframe")
check(ln["s"]["idr_frames"] == clean["s"]["idr_frames"],
      "loss_no_qoe idr_frames should match GOP baseline")

print(f"{'case':19} {'push':>4} {'enc':>4} {'idr':>4} {'recSEI':>6} {'gdrCyc':>6} "
      f"{'gdrRst':>6} {'frcIDR':>6} {'idrRx':>5} {'dec':>4} {'valid%':>7} "
      f"{'clean%':>7} {'lat_p95':>8} {'idrSent':>7} {'manReq':>6} {'qoeReq':>6}")
for name in names:
    s, r = data[name]["s"], data[name]["r"]
    print(f"{name:19} {s['frames_pushed']:4d} {s['encoded_frames']:4d} {s['idr_frames']:4d} "
          f"{s['recovery_point_frames']:6d} {s['gdr_cycles']:6d} {s['gdr_restarts']:6d} "
          f"{s['forced_keyframes']:6d} {s['idr_requests_received']:5d} "
          f"{r['frames_decoded']:4d} {r['valid_frame_ratio']*100:6.1f}% "
          f"{r['clean_frame_ratio']*100:6.1f}% {r['latency_ms_p95']:8.2f} "
          f"{r['idr_requests_sent']:7d} {r['manual_keyframe_requests']:6d} "
          f"{r['qoe_idr_requests']:6d}")

print("PASS: minimal controllable native RTP path (H.264 + UDP + LVP control IDR)")
PY

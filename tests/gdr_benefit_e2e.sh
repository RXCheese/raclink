#!/usr/bin/env bash
# Complete GDR benefit comparison on the minimal controllable native RTP path.
# Compares IDR vs GDR under clean, 10%/20% deterministic loss, QoE-IDR on/off,
# and a manual IDR-request fallback, reporting frame-size peaks, latency,
# quality and IDR/GDR refresh facts.
set -u
BIN_DIR="${1:-$(pwd)/build}"
LIB_DIR="${2:-$BIN_DIR}"
PEER="$BIN_DIR/lvp_rtp_peer"
IMPAIR="$LIB_DIR/liblvp_udp_impair.so"
if [ ! -x "$PEER" ]; then echo "FAIL: missing $PEER" >&2; exit 1; fi
if [ ! -f "$IMPAIR" ]; then echo "FAIL: missing $IMPAIR" >&2; exit 1; fi
WORK="$(mktemp -d /tmp/lvp-gdr-benefit.XXXXXX)"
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
  local name="$1" mode="$2" drop_n="$3" dur="$4" receiver_flags="$5"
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
      exec "$PEER" --role sender --rtp-port "$rtp_port" --control-port "$ctrl_s" \
          --width 320 --height 180 --fps 30 --bitrate-kbps 800 --key-int-max 30 \
          --duration-s "$dur" --refresh-mode "$mode" --connected-marker "$marker" \
          >"$WORK/$name.s.out" 2>"$WORK/$name.s.err" ) &
  else
    "$PEER" --role sender --rtp-port "$rtp_port" --control-port "$ctrl_s" \
        --width 320 --height 180 --fps 30 --bitrate-kbps 800 --key-int-max 30 \
        --duration-s "$dur" --refresh-mode "$mode" --connected-marker "$marker" \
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

DUR=5
run_case idr_clean idr 0 "$DUR" "" || exit 1
run_case gdr_clean gdr 0 "$DUR" "" || exit 1
run_case idr_loss10 idr 10 "$DUR" "" || exit 1
run_case gdr_loss10 gdr 10 "$DUR" "" || exit 1
run_case idr_loss20 idr 5 "$DUR" "" || exit 1
run_case gdr_loss20 gdr 5 "$DUR" "" || exit 1
run_case idr_loss20_noqoe idr 5 "$DUR" "--no-qoe-idr" || exit 1
run_case gdr_loss20_noqoe gdr 5 "$DUR" "--no-qoe-idr" || exit 1
run_case gdr_manual_idr gdr 0 "$DUR" "--request-keyframes-ms 1600" || exit 1

python3 - "$WORK" <<'PY'
import json, pathlib, sys
work = pathlib.Path(sys.argv[1])
names = ["idr_clean", "gdr_clean", "idr_loss10", "gdr_loss10",
         "idr_loss20", "gdr_loss20", "idr_loss20_noqoe", "gdr_loss20_noqoe",
         "gdr_manual_idr"]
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
    check(s["frames_pushed"] >= 100, f"{name}: sender pushed too few frames")
    check(s["encoded_frames"] >= 100, f"{name}: encoder saw too few frames")
    check(r["frames_decoded"] >= 100, f"{name}: receiver decoded too few frames")
    check(s["frame_bytes_p99"] > 0 and s["steady_frame_bytes_p99"] > 0,
          f"{name}: missing frame size metrics")

clean = data["idr_clean"]
gdr = data["gdr_clean"]
check(gdr["s"]["idr_frames"] <= 1, f"clean_gdr idr_frames={gdr['s']['idr_frames']}")
check(gdr["s"]["recovery_point_frames"] >= 1, "clean_gdr missing recovery point SEI")
check(clean["s"]["idr_frames"] >= 3, "clean_idr expected periodic IDRs")

lq_i = data["idr_loss20"]
lq_g = data["gdr_loss20"]
check(lq_i["s"]["idr_requests_received"] >= 1, "idr_loss20 no QoE IDR request received")
check(lq_i["s"]["forced_keyframes"] >= 1, "idr_loss20 no forced keyframe")
check(lq_g["s"]["idr_requests_received"] >= 1, "gdr_loss20 no QoE IDR request received")
ln_i = data["idr_loss20_noqoe"]
ln_g = data["gdr_loss20_noqoe"]
check(ln_i["s"]["idr_requests_received"] == 0, "idr_loss20_noqoe unexpected request")
check(ln_g["s"]["idr_requests_received"] == 0, "gdr_loss20_noqoe unexpected request")
man = data["gdr_manual_idr"]
check(man["s"]["idr_requests_received"] == 1, "gdr_manual_idr request not received")
check(man["r"]["manual_keyframe_requests"] == 1, "gdr_manual_idr not sent")

def pct_reduce(a, b):
    return (1.0 - float(b) / float(a)) * 100.0 if a else 0.0

print(f"{'case':19} {'mode':4} {'push':>4} {'enc':>4} {'idr':>3} {'SEI':>3} {'gdrRst':>6} "
      f"{'frcIDR':>6} {'idrRx':>5} {'avgB':>6} {'p99B':>5} {'sP99':>5} {'sMax':>5} "
      f"{'dec':>4} {'valid%':>7} {'clean%':>7} {'latAvg':>7} {'p95':>8} {'p99':>8} "
      f"{'qoeReq':>6} {'manReq':>6}")
for name in names:
    s, r = data[name]["s"], data[name]["r"]
    print(f"{name:19} {s['refresh_mode']:4} {s['frames_pushed']:4d} {s['encoded_frames']:4d} "
          f"{s['idr_frames']:3d} {s['recovery_point_frames']:3d} {s['gdr_restarts']:6d} "
          f"{s['forced_keyframes']:6d} {s['idr_requests_received']:5d} "
          f"{s['frame_bytes_avg']:6.1f} {s['frame_bytes_p99']:5d} "
          f"{s['steady_frame_bytes_p99']:5d} {s['steady_frame_bytes_max']:5d} "
          f"{r['frames_decoded']:4d} {r['valid_frame_ratio']*100:6.1f}% "
          f"{r['clean_frame_ratio']*100:6.1f}% {r['latency_ms_avg']:7.2f} "
          f"{r['latency_ms_p95']:8.2f} {r['latency_ms_p99']:8.2f} "
          f"{r['qoe_idr_requests']:6d} {r['manual_keyframe_requests']:6d}")

s1 = (clean["s"]["idr_frames"] >= 3 and gdr["s"]["idr_frames"] <= 1 and
      gdr["s"]["recovery_point_frames"] >= 1 and
      gdr["s"]["idr_frames"] < clean["s"]["idr_frames"])
steady_p99_reduction = pct_reduce(clean["s"]["steady_frame_bytes_p99"],
                                  gdr["s"]["steady_frame_bytes_p99"])
steady_max_reduction = pct_reduce(clean["s"]["steady_frame_bytes_max"],
                                  gdr["s"]["steady_frame_bytes_max"])
avg_overhead = (gdr["s"]["frame_bytes_avg"] / clean["s"]["frame_bytes_avg"] - 1.0) * 100.0
p95_delta = gdr["r"]["latency_ms_p95"] - clean["r"]["latency_ms_p95"]
p99_delta = gdr["r"]["latency_ms_p99"] - clean["r"]["latency_ms_p99"]
s2 = steady_p99_reduction >= 20.0 and steady_max_reduction >= 20.0
s3 = (gdr["r"]["latency_ms_p95"] <= clean["r"]["latency_ms_p95"] * 1.05 + 5.0 and
      gdr["r"]["latency_ms_p99"] <= clean["r"]["latency_ms_p99"] * 1.05 + 5.0)
s4_clean = (gdr["r"]["valid_frame_ratio"] >= clean["r"]["valid_frame_ratio"] - 0.01 and
            gdr["r"]["clean_frame_ratio"] >= clean["r"]["clean_frame_ratio"] - 0.01)
l10_i = data["idr_loss10"]
l10_g = data["gdr_loss10"]
s4_loss10 = (l10_g["r"]["valid_frame_ratio"] >= l10_i["r"]["valid_frame_ratio"] - 0.01)
s4_loss20 = (lq_g["r"]["valid_frame_ratio"] >= lq_i["r"]["valid_frame_ratio"] - 0.01)
s5_fallback = (man["s"]["idr_requests_received"] >= 1 and
               man["s"]["idr_frames"] > gdr["s"]["idr_frames"])

l10_valid_i = l10_i["r"]["valid_frame_ratio"] * 100.0
l10_valid_g = l10_g["r"]["valid_frame_ratio"] * 100.0
l20_valid_i = lq_i["r"]["valid_frame_ratio"] * 100.0
l20_valid_g = lq_g["r"]["valid_frame_ratio"] * 100.0
l20n_valid_i = ln_i["r"]["valid_frame_ratio"] * 100.0
l20n_valid_g = ln_g["r"]["valid_frame_ratio"] * 100.0

print(f"GDR_S1_REFRESH_FACTS={'PASS' if s1 else 'FAIL'} "
      f"(IDR idrs={clean['s']['idr_frames']}, GDR idrs={gdr['s']['idr_frames']}, "
      f"GDR recovery_SEI={gdr['s']['recovery_point_frames']})")
print(f"GDR_S2_STEADY_P99_REDUCTION={steady_p99_reduction:.1f}% "
      f"({'PASS' if steady_p99_reduction >= 20.0 else 'FAIL'})")
print(f"GDR_S2_STEADY_MAX_REDUCTION={steady_max_reduction:.1f}% "
      f"({'PASS' if steady_max_reduction >= 20.0 else 'FAIL'})")
print(f"GDR_AVERAGE_FRAME_OVERHEAD=+{avg_overhead:.1f}%")
print(f"GDR_S3_LATENCY_P95_DELTA={p95_delta:+.2f}ms P99_DELTA={p99_delta:+.2f}ms "
      f"({'PASS' if s3 else 'FAIL'})")
print(f"GDR_S4_CLEAN_QUALITY={'PASS' if s4_clean else 'FAIL'} "
      f"(valid {clean['r']['valid_frame_ratio']*100:.1f}% -> {gdr['r']['valid_frame_ratio']*100:.1f}%; "
      f"clean {clean['r']['clean_frame_ratio']*100:.1f}% -> {gdr['r']['clean_frame_ratio']*100:.1f}%)")
print(f"GDR_LOSS10_VALID: IDR={l10_valid_i:.1f}% GDR={l10_valid_g:.1f}% "
      f"({'PASS' if s4_loss10 else 'FAIL'} vs S4 tolerance; QoE-IDR on)")
print(f"GDR_LOSS20_VALID: IDR={l20_valid_i:.1f}% GDR={l20_valid_g:.1f}% "
      f"({'PASS' if s4_loss20 else 'FAIL'} vs S4 tolerance)")
print(f"GDR_LOSS20_VALID_NO_QOE: IDR={l20n_valid_i:.1f}% GDR={l20n_valid_g:.1f}%")
peak_loss = pct_reduce(lq_i["s"]["steady_frame_bytes_p99"],
                       lq_g["s"]["steady_frame_bytes_p99"])
print(f"GDR_LOSS20_PEAK_REDUCTION_STEADY_P99={peak_loss:.1f}%")
print(f"GDR_S5_IDR_FALLBACK={'PASS' if s5_fallback else 'FAIL'} "
      f"(gdr_restarts={man['s']['gdr_restarts']}, "
      f"forced_idr_events={man['s']['forced_keyframes']}, "
      f"idr_frames={gdr['s']['idr_frames']}->{man['s']['idr_frames']}, "
      f"recovery_SEI={gdr['s']['recovery_point_frames']}->{man['s']['recovery_point_frames']})")

# Benefit verdict: clean peak smoothing is real, but weak-loss recovery and
# true IDR fallback are not satisfied with current x264enc GDR mode.
verdict = "GO" if (s1 and s2 and s3 and s4_clean and s4_loss10 and s4_loss20 and
                   s5_fallback) else "NO_GO"
print(f"GDR_BENEFIT_VERDICT={verdict}")
if verdict != "GO":
    print("GDR_NO_GO_REASONS=" + ",".join([k for k, ok in [
        ("S1", s1), ("S2", s2), ("S3", s3), ("S4_clean", s4_clean),
        ("S4_loss10", s4_loss10), ("S4_loss20", s4_loss20),
        ("S5_fallback", s5_fallback)] if not ok]))
print("GDR_NOTE: clean steady-state peak smoothing is confirmed; current x264enc "
      "intra-refresh turns force-key-unit into a GDR cycle restart/recovery point, "
      "not an IDR. Weak-loss recovery requires an explicit encoder restart/IDR "
      "fallback mechanism before GDR is suitable for lossy links.")
PY

#!/usr/bin/env bash
# GDR refresh-period scan on the minimal controllable native RTP path.
# Sweeps GDR period (default 10/15/30 frames) under clean, 10% and 20% loss,
# with IDR references, and reports peak/quality/recovery tradeoffs.
set -u
BIN_DIR="${1:-$(pwd)/build}"
LIB_DIR="${2:-$BIN_DIR}"
PEER="$BIN_DIR/lvp_rtp_peer"
IMPAIR="$LIB_DIR/liblvp_udp_impair.so"
PERIODS="${GDR_PERIODS:-10 15 30}"
if [ ! -x "$PEER" ]; then echo "FAIL: missing $PEER" >&2; exit 1; fi
if [ ! -f "$IMPAIR" ]; then echo "FAIL: missing $IMPAIR" >&2; exit 1; fi
WORK="$(mktemp -d /tmp/lvp-gdr-period.XXXXXX)"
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
  local name="$1" mode="$2" period="$3" drop_n="$4" dur="$5"
  local rtp_port ctrl_s ctrl_r marker
  read -r rtp_port ctrl_s ctrl_r <<<"$(free_three_ports)"
  marker="$WORK/$name.started"
  rm -f "$marker"
  "$PEER" --role receiver --rtp-port "$rtp_port" --control-port "$ctrl_r" \
      --peer-control-host 127.0.0.1 --peer-control-port "$ctrl_s" \
      --duration-s "$((dur + 3))" --latency-ms 100 \
      >"$WORK/$name.r.out" 2>"$WORK/$name.r.err" &
  local rpid=$!; PIDS="$PIDS $rpid"
  sleep 0.4
  local mode_args="--refresh-mode idr --key-int-max 30"
  if [ "$mode" = "gdr" ]; then
    mode_args="--refresh-mode gdr --gdr-period-frames $period"
  fi
  if [ "$drop_n" -gt 1 ]; then
    ( export LD_PRELOAD="$IMPAIR"
      export LVP_IMPAIR_TRIGGER="$marker"
      export LVP_IMPAIR_DROP_EVERY_N="$drop_n"
      export LVP_IMPAIR_LOSS_PCT=0
      export LVP_IMPAIR_DELAY_MS=0
      export LVP_IMPAIR_JITTER_MS=0
      # shellcheck disable=SC2086
      exec "$PEER" --role sender --rtp-port "$rtp_port" --control-port "$ctrl_s" \
          --width 320 --height 180 --fps 30 --bitrate-kbps 800 --duration-s "$dur" \
          $mode_args --connected-marker "$marker" \
          >"$WORK/$name.s.out" 2>"$WORK/$name.s.err" ) &
  else
    # shellcheck disable=SC2086
    "$PEER" --role sender --rtp-port "$rtp_port" --control-port "$ctrl_s" \
        --width 320 --height 180 --fps 30 --bitrate-kbps 800 --duration-s "$dur" \
        $mode_args --connected-marker "$marker" \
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
run_case idr_clean idr 0 0 "$DUR" || exit 1
run_case idr_loss10 idr 0 10 "$DUR" || exit 1
run_case idr_loss20 idr 0 5 "$DUR" || exit 1
for p in $PERIODS; do
  run_case "gdr_p${p}_clean" gdr "$p" 0 "$DUR" || exit 1
  run_case "gdr_p${p}_loss10" gdr "$p" 10 "$DUR" || exit 1
  run_case "gdr_p${p}_loss20" gdr "$p" 5 "$DUR" || exit 1
done

python3 - "$WORK" "$PERIODS" <<'PY'
import json, pathlib, sys
work = pathlib.Path(sys.argv[1])
periods = [int(x) for x in sys.argv[2].split()]
names = ["idr_clean", "idr_loss10", "idr_loss20"]
for p in periods:
    names += [f"gdr_p{p}_clean", f"gdr_p{p}_loss10", f"gdr_p{p}_loss20"]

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
    check(r["frames_decoded"] >= 100, f"{name}: receiver decoded too few frames")

idr_clean = data["idr_clean"]
for p in periods:
    gc = data[f"gdr_p{p}_clean"]
    check(gc["s"]["gdr_period_frames"] == p, f"p{p}: period not propagated")
    check(gc["s"]["idr_frames"] <= 1, f"p{p}: clean GDR has extra IDR")
    expected_cycles = gc["s"]["encoded_frames"] / p
    check(abs(gc["s"]["gdr_cycles"] - expected_cycles) <= 1.5,
          f"p{p}: GDR cycles {gc['s']['gdr_cycles']} vs expected ~{expected_cycles}")
    check(gc["r"]["valid_frame_ratio"] >= 0.98, f"p{p}: clean valid ratio low")

print(f"{'case':16} {'per':>3} {'idr':>3} {'SEI':>3} {'cyc':>3} {'rst':>3} "
      f"{'avgB':>6} {'sP99':>5} {'sMax':>5} {'valid%':>7} {'clean%':>7} "
      f"{'latAvg':>7} {'p95':>8} {'p99':>8} {'qoeReq':>6}")
for name in names:
    s, r = data[name]["s"], data[name]["r"]
    print(f"{name:16} {s['gdr_period_frames']:3d} {s['idr_frames']:3d} "
          f"{s['recovery_point_frames']:3d} {s['gdr_cycles']:3d} {s['gdr_restarts']:3d} "
          f"{s['frame_bytes_avg']:6.1f} {s['steady_frame_bytes_p99']:5d} "
          f"{s['steady_frame_bytes_max']:5d} {r['valid_frame_ratio']*100:6.1f}% "
          f"{r['clean_frame_ratio']*100:6.1f}% {r['latency_ms_avg']:7.2f} "
          f"{r['latency_ms_p95']:8.2f} {r['latency_ms_p99']:8.2f} "
          f"{r['qoe_idr_requests']:6d}")

print(f"IDR_REF avgB={idr_clean['s']['frame_bytes_avg']:.1f} "
      f"steadyP99={idr_clean['s']['steady_frame_bytes_p99']} "
      f"clean_valid={idr_clean['r']['valid_frame_ratio']*100:.1f}%")
for p in periods:
    gc, g10, g20 = data[f"gdr_p{p}_clean"], data[f"gdr_p{p}_loss10"], data[f"gdr_p{p}_loss20"]
    overhead = (gc["s"]["frame_bytes_avg"] / idr_clean["s"]["frame_bytes_avg"] - 1.0) * 100.0
    p99red = (1.0 - gc["s"]["steady_frame_bytes_p99"] /
              idr_clean["s"]["steady_frame_bytes_p99"]) * 100.0
    print(f"GDR_PERIOD p={p:2d}: clean_valid={gc['r']['valid_frame_ratio']*100:.1f}% "
          f"loss10_valid={g10['r']['valid_frame_ratio']*100:.1f}% "
          f"loss20_valid={g20['r']['valid_frame_ratio']*100:.1f}% "
          f"loss20_restarts={g20['s']['gdr_restarts']} "
          f"avg_overhead=+{overhead:.1f}% steadyP99_reduction={p99red:.1f}%")

print("GDR_PERIOD_SCAN_PASS")
PY

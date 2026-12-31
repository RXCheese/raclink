#!/usr/bin/env bash
# Plan B end-to-end smoke test: lvp_sender -> lvp_relay -> two lvp_receivers.
# Usage: tests/plan_b_e2e.sh <build_dir>
set -u
BIN_DIR="${1:-/tmp/lvp-build}"
OUT_DIR="$(mktemp -d /tmp/lvp-planb-e2e.XXXXXX)"
trap 'rm -rf "$OUT_DIR"' EXIT

"$BIN_DIR/lvp_receiver" --session-name r1 --media-port 29101 --control-port 29201 \
  --latency-ms 40 --assembly-window-ms 80 --duration-s 4 --stats-interval-ms 1000 \
  >"$OUT_DIR/r1.log" 2>"$OUT_DIR/r1.err" &
P1=$!
"$BIN_DIR/lvp_receiver" --session-name r2 --media-port 29102 --control-port 29202 \
  --latency-ms 40 --assembly-window-ms 80 --duration-s 4 --stats-interval-ms 1000 \
  >"$OUT_DIR/r2.log" 2>"$OUT_DIR/r2.err" &
P2=$!
sleep 0.4
"$BIN_DIR/lvp_relay" --upstream-media-port 29000 --upstream-control-port 29100 \
  --upstream-session e2e-uav --upstream-latency-ms 40 --duration-s 3 --stats-interval-ms 1000 \
  --downstream "name=r1,host=127.0.0.1,media_port=29101,control_port=29201,session=r1,latency_ms=40,maxbw_bps=6000000,payload_size=1316" \
  --downstream "name=r2,host=127.0.0.1,media_port=29102,control_port=29202,session=r2,latency_ms=40,maxbw_bps=6000000,payload_size=1316" \
  >"$OUT_DIR/relay.log" 2>"$OUT_DIR/relay.err" &
P3=$!
sleep 0.4
"$BIN_DIR/lvp_sender" --relay-host 127.0.0.1 --relay-media-port 29000 --relay-control-port 29100 \
  --session-name e2e-uav --fps 30 --bitrate-bps 4000000 --min-bitrate-bps 1500000 \
  --max-bitrate-bps 6000000 --gop-frames 30 --budget-ms 120 --latency-ms 40 \
  --maxbw-bps 6000000 --payload-size 1316 --duration-s 2 --stats-interval-ms 1000 \
  >"$OUT_DIR/sender.log" 2>"$OUT_DIR/sender.err" &
P4=$!
wait $P4; S4=$?
wait $P3; S3=$?
wait $P1; S1=$?
wait $P2; S2=$?
if [ "$S4" -ne 0 ] || [ "$S3" -ne 0 ] || [ "$S1" -ne 0 ] || [ "$S2" -ne 0 ]; then
  echo "process failure: sender=$S4 relay=$S3 r1=$S1 r2=$S2" >&2
  for f in "$OUT_DIR"/*.err; do echo "--- $f"; tail -20 "$f"; done >&2
  exit 1
fi

python3 - "$OUT_DIR" <<'PY'
import json, sys, pathlib
d = pathlib.Path(sys.argv[1])
def last(name):
    lines = [l for l in (d / (name + '.log')).read_text().splitlines() if l.strip()]
    return json.loads(lines[-1])
s, r, r1, r2 = last('sender'), last('relay'), last('r1'), last('r2')
print('sender frames_sent=', s['frames_sent'], 'relay fanned=', r['frames_fanned_out'],
      'r1=', r1['frames_completed'], 'r2=', r2['frames_completed'])
errors = []
if s.get('event') != 'summary': errors.append('missing sender summary')
if s['frames_sent'] <= 20: errors.append('sender sent too few frames')
if r['frames_fanned_out'] <= 20: errors.append('relay fanned too few frames')
if r1['frames_completed'] < int(s['frames_sent'] * 0.95):
    errors.append(f"r1 completed {r1['frames_completed']} < 95% of sent {s['frames_sent']}")
if r2['frames_completed'] < int(s['frames_sent'] * 0.95):
    errors.append(f"r2 completed {r2['frames_completed']} < 95% of sent {s['frames_sent']}")
if r1['incomplete_frames'] != 0 or r2['incomplete_frames'] != 0:
    errors.append('unexpected incomplete frames on lossless loopback')
for ln in r['downstreams']:
    if ln['send_drops'] != 0 or ln['queue_drops'] != 0:
        errors.append(f"downstream {ln['name']} drops: {ln}")
if s['send_errors'] != 0 or s['pre_deadline_drops'] != 0:
    errors.append('sender drops/errors on lossless loopback')
if errors:
    print('FAIL:', '; '.join(errors), file=sys.stderr)
    sys.exit(1)
print('PASS: Plan B fan-out e2e')
PY

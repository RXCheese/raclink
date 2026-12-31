#!/usr/bin/env bash
# Plan A end-to-end test: one sender fanning out to two independent destinations.
# Phase 1: lossless dual-destination delivery.
# Phase 2: destination B outage + reconnect while destination A is unaffected.
# Usage: tests/plan_a_e2e.sh <build_dir>
set -u
BIN_DIR="${1:-/tmp/lvp-build}"
OUT_DIR="$(mktemp -d /tmp/lvp-plana-e2e.XXXXXX)"
PIDS=()
cleanup() {
  for p in "${PIDS[@]:-}"; do kill "$p" 2>/dev/null || true; done
  rm -rf "$OUT_DIR"
}
trap cleanup EXIT

run_phase1() {
  local d="$OUT_DIR/p1"; mkdir -p "$d"
  "$BIN_DIR/lvp_receiver" --session-name gsA --media-port 29301 --control-port 29401 \
    --latency-ms 40 --assembly-window-ms 80 --duration-s 4 --stats-interval-ms 1000 \
    >"$d/rA.log" 2>"$d/rA.err" &
  local p1=$!; PIDS+=("$p1")
  "$BIN_DIR/lvp_receiver" --session-name gsB --media-port 29302 --control-port 29402 \
    --latency-ms 40 --assembly-window-ms 80 --duration-s 4 --stats-interval-ms 1000 \
    >"$d/rB.log" 2>"$d/rB.err" &
  local p2=$!; PIDS+=("$p2")
  sleep 0.4
  "$BIN_DIR/lvp_sender" --fps 30 --bitrate-bps 4000000 --min-bitrate-bps 1500000 \
    --max-bitrate-bps 6000000 --gop-frames 30 --budget-ms 120 --latency-ms 40 \
    --maxbw-bps 6000000 --payload-size 1316 --duration-s 2 --stats-interval-ms 1000 \
    --destination "name=gsA,host=127.0.0.1,media_port=29301,control_port=29401,session=gsA,latency_ms=40,maxbw_bps=6000000,payload_size=1316" \
    --destination "name=gsB,host=127.0.0.1,media_port=29302,control_port=29402,session=gsB,latency_ms=40,maxbw_bps=6000000,payload_size=1316" \
    >"$d/sender.log" 2>"$d/sender.err" &
  local p3=$!; PIDS+=("$p3")
  wait "$p3" || return 1
  wait "$p1" || return 1
  wait "$p2" || return 1
  python3 - "$d" <<'PY'
import json, sys, pathlib
d = pathlib.Path(sys.argv[1])
def last(name):
    return json.loads([l for l in (d / (name + '.log')).read_text().splitlines() if l.strip()][-1])
s, a, b = last('sender'), last('rA'), last('rB')
errs = []
if not str(s.get('mode', '')).startswith('plan-a'): errs.append('sender mode is not plan-a')
if len(s.get('destinations', [])) != 2: errs.append('expected 2 destinations')
if s['frames_sent'] <= 20: errs.append(f"frames_sent {s['frames_sent']} too low")
if s['send_errors'] != 0 or s['pre_deadline_drops'] != 0: errs.append('sender errors/drops')
for dst in s['destinations']:
    if dst['queue_drops'] != 0 or dst['send_drops'] != 0:
        errs.append(f"destination {dst['name']} drops queue={dst['queue_drops']} send={dst['send_drops']}")
    if not dst['connected']: errs.append(f"destination {dst['name']} not connected at end")
need = int(s['frames_sent'] * 0.95)
for name, r in (('gsA', a), ('gsB', b)):
    if r['frames_completed'] < need:
        errs.append(f"{name} completed {r['frames_completed']} < {need}")
    if r['incomplete_frames'] != 0 or r['parse_errors'] != 0:
        errs.append(f"{name} incomplete/parse errors: {r['incomplete_frames']}/{r['parse_errors']}")
print(f"phase1 sender={s['frames_sent']} gsA={a['frames_completed']} gsB={b['frames_completed']}")
if errs:
    print('FAIL phase1:', '; '.join(errs), file=sys.stderr)
    sys.exit(1)
PY
}

run_phase2() {
  local d="$OUT_DIR/p2"; mkdir -p "$d"
  "$BIN_DIR/lvp_receiver" --session-name gsA --media-port 29501 --control-port 29601 \
    --latency-ms 40 --assembly-window-ms 80 --duration-s 8 --stats-interval-ms 1000 \
    >"$d/rA.log" 2>"$d/rA.err" &
  local pA=$!; PIDS+=("$pA")
  "$BIN_DIR/lvp_receiver" --session-name gsB --media-port 29502 --control-port 29602 \
    --latency-ms 40 --assembly-window-ms 120 --duration-s 2 --stats-interval-ms 1000 \
    >"$d/rB1.log" 2>"$d/rB1.err" &
  local pB1=$!; PIDS+=("$pB1")
  sleep 0.4
  "$BIN_DIR/lvp_sender" --fps 30 --bitrate-bps 4000000 --min-bitrate-bps 1500000 \
    --max-bitrate-bps 6000000 --gop-frames 300 --budget-ms 150 --latency-ms 40 \
    --maxbw-bps 6000000 --payload-size 1316 --duration-s 5 --stats-interval-ms 1000 \
    --destination "name=gsA,host=127.0.0.1,media_port=29501,control_port=29601,session=gsA,latency_ms=40,maxbw_bps=6000000,payload_size=1316" \
    --destination "name=gsB,host=127.0.0.1,media_port=29502,control_port=29602,session=gsB,latency_ms=40,maxbw_bps=6000000,payload_size=1316" \
    >"$d/sender.log" 2>"$d/sender.err" &
  local pS=$!; PIDS+=("$pS")
  # Wait for gsB first session process to fully exit (releases listener port), then restart it.
  wait "$pB1" || return 1
  sleep 0.4
  "$BIN_DIR/lvp_receiver" --session-name gsB --media-port 29502 --control-port 29602 \
    --latency-ms 40 --assembly-window-ms 120 --duration-s 3.5 --stats-interval-ms 1000 \
    >"$d/rB2.log" 2>"$d/rB2.err" &
  local pB2=$!; PIDS+=("$pB2")
  wait "$pS" || return 1
  wait "$pA" || return 1
  wait "$pB2" || return 1
  python3 - "$d" <<'PY'
import json, sys, pathlib
d = pathlib.Path(sys.argv[1])
def last(name):
    return json.loads([l for l in (d / (name + '.log')).read_text().splitlines() if l.strip()][-1])
s, a, b1, b2 = last('sender'), last('rA'), last('rB1'), last('rB2')
errs = []
dests = {dst['name']: dst for dst in s.get('destinations', [])}
if not str(s.get('mode', '')).startswith('plan-a'): errs.append('sender mode is not plan-a')
if s.get('frames_started', 0) <= 50: errs.append(f"frames started low: {s.get('frames_started')}")
if a['incomplete_frames'] != 0 or a['parse_errors'] != 0:
    errs.append(f"gsA disturbed by gsB outage: incomplete={a['incomplete_frames']} parse={a['parse_errors']}")
if b1['frames_completed'] <= 5: errs.append('gsB first session received too few frames')
if b2['frames_completed'] <= 5: errs.append('gsB recovered session received too few frames')
if 'gsA' not in dests or 'gsB' not in dests: errs.append('missing destination summary')
else:
    need_a = int(dests['gsA']['sent'] * 0.95)
    if a['frames_completed'] < need_a:
        errs.append(f"gsA completed {a['frames_completed']} < 95% of {dests['gsA']['sent']}")
    if dests['gsA']['queue_drops'] != 0 or dests['gsA']['send_drops'] != 0:
        errs.append(f"gsA destination affected: {dests['gsA']}")
    if dests['gsB']['reconnects'] < 2:
        errs.append(f"gsB did not reconnect: reconnects={dests['gsB']['reconnects']}")
    if dests['gsB'].get('forced_keyframes', 0) < 1:
        errs.append('gsB lane did not generate forced keyframe after reconnect')
print(f"phase2 sender_started={s.get('frames_started')} gsA={a['frames_completed']} gsB1={b1['frames_completed']} gsB2={b2['frames_completed']} "
      f"gsB_reconnects={dests.get('gsB',{}).get('reconnects')} gsB_forced_keyframes={dests.get('gsB',{}).get('forced_keyframes')}")
if errs:
    print('FAIL phase2:', '; '.join(errs), file=sys.stderr)
    for f in sorted(d.glob('*.err')):
        print('---', f.name, file=sys.stderr)
        print(f.read_text()[-800:], file=sys.stderr)
    sys.exit(1)
PY
}

run_phase3() {
  local d="$OUT_DIR/p3"; mkdir -p "$d"
  "$BIN_DIR/lvp_receiver" --session-name gsA --media-port 29901 --control-port 29911 \
    --latency-ms 40 --assembly-window-ms 80 --duration-s 4 --stats-interval-ms 1000 \
    >"$d/rA.log" 2>"$d/rA.err" &
  local p1=$!; PIDS+=("$p1")
  "$BIN_DIR/lvp_receiver" --session-name gsB --media-port 29902 --control-port 29912 \
    --latency-ms 40 --assembly-window-ms 80 --duration-s 4 --stats-interval-ms 1000 \
    >"$d/rB.log" 2>"$d/rB.err" &
  local p2=$!; PIDS+=("$p2")
  sleep 0.4
  "$BIN_DIR/lvp_sender" --fps 30 --gop-frames 30 --budget-ms 120 --latency-ms 40 \
    --maxbw-bps 6000000 --payload-size 1316 --duration-s 2 --stats-interval-ms 1000 \
    --destination "name=gsA,host=127.0.0.1,media_port=29901,control_port=29911,session=gsA,latency_ms=40,maxbw_bps=6000000,payload_size=1316,adaptive=0,bitrate_bps=3000000,fps=30,gop_frames=30" \
    --destination "name=gsB,host=127.0.0.1,media_port=29902,control_port=29912,session=gsB,latency_ms=40,maxbw_bps=6000000,payload_size=1316,adaptive=0,bitrate_bps=1000000,fps=30,gop_frames=30" \
    >"$d/sender.log" 2>"$d/sender.err" &
  local p3=$!; PIDS+=("$p3")
  wait "$p3" || return 1
  wait "$p1" || return 1
  wait "$p2" || return 1
  python3 - "$d" <<'PY'
import json, sys, pathlib
d = pathlib.Path(sys.argv[1])
def last(name):
    return json.loads([l for l in (d / (name + '.log')).read_text().splitlines() if l.strip()][-1])
s, a, b = last('sender'), last('rA'), last('rB')
errs = []
dests = {dst['name']: dst for dst in s.get('destinations', [])}
if 'gsA' not in dests or 'gsB' not in dests:
    errs.append('missing destination summary')
else:
    if dests['gsA'].get('adaptive') is not False or dests['gsB'].get('adaptive') is not False:
        errs.append('manual lanes should have adaptive=false')
    if dests['gsA'].get('target_bitrate_bps') != 3000000:
        errs.append(f"gsA target {dests['gsA'].get('target_bitrate_bps')} != 3000000")
    if dests['gsB'].get('target_bitrate_bps') != 1000000:
        errs.append(f"gsB target {dests['gsB'].get('target_bitrate_bps')} != 1000000")
if a['frames_completed'] < int(s['frames_sent'] * 0.95) or b['frames_completed'] < int(s['frames_sent'] * 0.95):
    errs.append(f"frame delivery: sender={s['frames_sent']} gsA={a['frames_completed']} gsB={b['frames_completed']}")
if a['bytes_received'] < 2.0 * max(1, b['bytes_received']):
    errs.append(f"independent encoded sizes not observed: gsA bytes={a['bytes_received']} gsB bytes={b['bytes_received']}")
print(f"phase3 manual dual-encode targetA={dests.get('gsA',{}).get('target_bitrate_bps')} "
      f"targetB={dests.get('gsB',{}).get('target_bitrate_bps')} "
      f"gsA_frames={a['frames_completed']} gsB_frames={b['frames_completed']} "
      f"gsA_bytes={a['bytes_received']} gsB_bytes={b['bytes_received']}")
if errs:
    print('FAIL phase3:', '; '.join(errs), file=sys.stderr)
    sys.exit(1)
PY
}

run_phase4() {
  local d="$OUT_DIR/p4"; mkdir -p "$d"
  # Runtime manual adjustment via receiver stdin control: gsA switches to 2 Mbps at ~0.9s.
  ( sleep 0.9; echo "bitrate 2000000"; sleep 2.5 ) | \
    "$BIN_DIR/lvp_receiver" --session-name gsA --media-port 29701 --control-port 29711 \
      --latency-ms 40 --assembly-window-ms 80 --duration-s 4 --stats-interval-ms 1000 --stdin-control \
      >"$d/rA.log" 2>"$d/rA.err" &
  local p1=$!; PIDS+=("$p1")
  "$BIN_DIR/lvp_receiver" --session-name gsB --media-port 29702 --control-port 29712 \
    --latency-ms 40 --assembly-window-ms 80 --duration-s 4 --stats-interval-ms 1000 \
    >"$d/rB.log" 2>"$d/rB.err" &
  local p2=$!; PIDS+=("$p2")
  sleep 0.4
  "$BIN_DIR/lvp_sender" --fps 30 --bitrate-bps 4000000 --min-bitrate-bps 1500000 \
    --max-bitrate-bps 6000000 --gop-frames 30 --budget-ms 120 --latency-ms 40 \
    --maxbw-bps 6000000 --payload-size 1316 --duration-s 2.5 --stats-interval-ms 1000 \
    --destination "name=gsA,host=127.0.0.1,media_port=29701,control_port=29711,session=gsA,latency_ms=40,maxbw_bps=6000000,payload_size=1316" \
    --destination "name=gsB,host=127.0.0.1,media_port=29702,control_port=29712,session=gsB,latency_ms=40,maxbw_bps=6000000,payload_size=1316" \
    >"$d/sender.log" 2>"$d/sender.err" &
  local p3=$!; PIDS+=("$p3")
  wait "$p3" || return 1
  wait "$p1" || return 1
  wait "$p2" || return 1
  python3 - "$d" <<'PY'
import json, sys, pathlib
d = pathlib.Path(sys.argv[1])
def last(name):
    return json.loads([l for l in (d / (name + '.log')).read_text().splitlines() if l.strip()][-1])
s, a, b = last('sender'), last('rA'), last('rB')
errs = []
dests = {dst['name']: dst for dst in s.get('destinations', [])}
if 'gsA' not in dests or 'gsB' not in dests:
    errs.append('missing destination summary')
else:
    if dests['gsA'].get('adaptive') is not False:
        errs.append(f"gsA adaptive should be false after manual command: {dests['gsA'].get('adaptive')}")
    if dests['gsA'].get('target_bitrate_bps') != 2000000:
        errs.append(f"gsA target after manual command: {dests['gsA'].get('target_bitrate_bps')}")
    if dests['gsB'].get('adaptive') is not True:
        errs.append(f"gsB should remain adaptive: {dests['gsB'].get('adaptive')}")
    if dests['gsB'].get('target_bitrate_bps', 0) < 4000000:
        errs.append(f"gsB adaptive target too low: {dests['gsB'].get('target_bitrate_bps')}")
if a['frames_completed'] < int(s['frames_sent'] * 0.95) or b['frames_completed'] < int(s['frames_sent'] * 0.95):
    errs.append(f"frame delivery: sender={s['frames_sent']} gsA={a['frames_completed']} gsB={b['frames_completed']}")
if a['bytes_received'] >= 0.85 * max(1, b['bytes_received']):
    errs.append(f"gsA manual 2Mbps not reflected in stream size: gsA={a['bytes_received']} gsB={b['bytes_received']}")
print(f"phase4 runtime adjust gsA adaptive={dests.get('gsA',{}).get('adaptive')} "
      f"targetA={dests.get('gsA',{}).get('target_bitrate_bps')} "
      f"gsB adaptive={dests.get('gsB',{}).get('adaptive')} targetB={dests.get('gsB',{}).get('target_bitrate_bps')} "
      f"gsA_bytes={a['bytes_received']} gsB_bytes={b['bytes_received']}")
if errs:
    print('FAIL phase4:', '; '.join(errs), file=sys.stderr)
    for f in sorted(d.glob('*.err')):
        print('---', f.name, file=sys.stderr)
        print(f.read_text()[-800:], file=sys.stderr)
    sys.exit(1)
PY
}

run_phase1 || exit 1
run_phase2 || exit 1
run_phase3 || exit 1
run_phase4 || exit 1
echo "PASS: Plan A dual-encode dual-link e2e"

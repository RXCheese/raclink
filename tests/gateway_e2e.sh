#!/usr/bin/env bash
# ADR-0016 gateway e2e: external stream ingest (passthrough + decode-encode dual lane)
# and standalone receiver egress UDP pull output.
# Usage: tests/gateway_e2e.sh <build_dir>
set -u
BIN_DIR="${1:-/tmp/lvp-build}"
OUT_DIR="$(mktemp -d /tmp/lvp-gateway-e2e.XXXXXX)"
PIDS=()
cleanup() {
  for p in "${PIDS[@]:-}"; do kill "$p" 2>/dev/null || true; done
  wait 2>/dev/null || true
  rm -rf -- "$OUT_DIR"
}
trap cleanup EXIT

if ! command -v gst-launch-1.0 >/dev/null 2>&1; then
  echo "gst-launch-1.0 not found; gateway e2e requires GStreamer tools" >&2
  exit 1
fi

run_phase_a() {
  local d="$OUT_DIR/pa"; mkdir -p "$d"
  printf 'udpsrc port=32101 caps="application/x-rtp,media=video,encoding-name=VP8,payload=96,clock-rate=90000" ! rtpvp8depay' \
    >"$d/pass.gst"
  gst-launch-1.0 -q videotestsrc is-live=true pattern=ball ! \
    video/x-raw,width=160,height=120,framerate=30/1 ! \
    vp8enc deadline=1 keyframe-max-dist=10 target-bitrate=500000 ! \
    rtpvp8pay pt=96 ! udpsink host=127.0.0.1 port=32101 >"$d/src.log" 2>"$d/src.err" &
  local pS=$!; PIDS+=("$pS")
  "$BIN_DIR/lvp_receiver" --session-name gsA --media-port 32111 --control-port 32112 \
    --latency-ms 60 --assembly-window-ms 120 --duration-s 4 --stats-interval-ms 0 \
    >"$d/r.log" 2>"$d/r.err" &
  local pR=$!; PIDS+=("$pR")
  sleep 0.4
  "$BIN_DIR/lvp_sender" --source gst --ingest-mode passthrough --duration-s 2 --stats-interval-ms 0 \
    --destination "name=gsA,host=127.0.0.1,media_port=32111,control_port=32112,session=gsA,gst_pipeline_file=$d/pass.gst,adaptive=0,bitrate_bps=500000" \
    >"$d/s.log" 2>"$d/s.err" &
  local pSend=$!; PIDS+=("$pSend")
  wait "$pSend" || return 1
  kill "$pS" 2>/dev/null || true
  wait "$pR" || return 1
  python3 - "$d" <<'PY'
import json, sys, pathlib
d = pathlib.Path(sys.argv[1])
def last(n): return json.loads([l for l in (d / (n + '.log')).read_text().splitlines() if l.strip()][-1])
s, r = last('s'), last('r')
errs = []
if s.get('ingest_mode') != 'passthrough': errs.append(f"ingest_mode={s.get('ingest_mode')}")
if s.get('transcode_active') is not False: errs.append('passthrough must not transcode')
if s.get('frames_sent', 0) <= 20: errs.append(f"frames_sent low: {s.get('frames_sent')}")
if s.get('bitrate_apply_failures', 0) != 0: errs.append('passthrough must not require encoder bitrate control')
if r['frames_completed'] < int(s['frames_sent'] * 0.95):
    errs.append(f"receiver frames {r['frames_completed']} < 95% of {s['frames_sent']}")
if r['incomplete_frames'] != 0 or r['parse_errors'] != 0:
    errs.append(f"receiver incomplete/parse: {r['incomplete_frames']}/{r['parse_errors']}")
print(f"phaseA passthrough sender={s['frames_sent']} receiver={r['frames_completed']} transcode={s.get('transcode_active')}")
if errs:
    print('FAIL phaseA:', '; '.join(errs), file=sys.stderr)
    sys.exit(1)
PY
}

run_phase_b() {
  local d="$OUT_DIR/pb"; mkdir -p "$d"
  gst-launch-1.0 -q videotestsrc is-live=true pattern=ball ! \
    video/x-raw,width=160,height=120,framerate=30/1 ! \
    vp8enc deadline=1 keyframe-max-dist=10 target-bitrate=900000 ! \
    rtpvp8pay pt=96 ! udpsink host=127.0.0.1 port=32201 >"$d/src.log" 2>"$d/src.err" &
  local pS=$!; PIDS+=("$pS")
  "$BIN_DIR/lvp_receiver" --session-name gsA --media-port 32211 --control-port 32221 \
    --latency-ms 60 --assembly-window-ms 120 --duration-s 4 --stats-interval-ms 0 \
    >"$d/ra.log" 2>"$d/ra.err" &
  local pRA=$!; PIDS+=("$pRA")
  "$BIN_DIR/lvp_receiver" --session-name gsB --media-port 32212 --control-port 32222 \
    --latency-ms 60 --assembly-window-ms 120 --duration-s 4 --stats-interval-ms 0 \
    >"$d/rb.log" 2>"$d/rb.err" &
  local pRB=$!; PIDS+=("$pRB")
  sleep 0.4
  "$BIN_DIR/lvp_sender" --source gst --ingest-mode decode-encode --duration-s 2 --stats-interval-ms 0 \
    --ingest-pipeline 'udpsrc port=32201 caps="application/x-rtp,media=video,encoding-name=VP8,payload=96,clock-rate=90000" ! rtpvp8depay ! vp8dec' \
    --destination "name=gsA,host=127.0.0.1,media_port=32211,control_port=32221,session=gsA,gst_encoder=vp8enc deadline=1 keyframe-max-dist=10,gst_encoder_element=lvp0enc,gst_bitrate_property=target-bitrate,adaptive=0,bitrate_bps=800000" \
    --destination "name=gsB,host=127.0.0.1,media_port=32212,control_port=32222,session=gsB,gst_encoder=vp8enc deadline=1 keyframe-max-dist=10,gst_encoder_element=lvp1enc,gst_bitrate_property=target-bitrate,adaptive=0,bitrate_bps=400000" \
    >"$d/s.log" 2>"$d/s.err" &
  local pSend=$!; PIDS+=("$pSend")
  wait "$pSend" || return 1
  kill "$pS" 2>/dev/null || true
  wait "$pRA" || return 1
  wait "$pRB" || return 1
  python3 - "$d" <<'PY'
import json, sys, pathlib
d = pathlib.Path(sys.argv[1])
def last(n): return json.loads([l for l in (d / (n + '.log')).read_text().splitlines() if l.strip()][-1])
s, a, b = last('s'), last('ra'), last('rb')
errs = []
if s.get('ingest_mode') != 'decode-encode': errs.append(f"ingest_mode={s.get('ingest_mode')}")
if s.get('transcode_active') is not True: errs.append('decode-encode must mark transcode_active')
if s.get('bitrate_apply_failures', 0) != 0: errs.append('encoder bitrate apply failures')
if s.get('frames_sent', 0) <= 20: errs.append(f"frames_sent low: {s.get('frames_sent')}")
dests = {x['name']: x for x in s.get('destinations', [])}
if dests.get('gsA', {}).get('target_bitrate_bps') != 800000 or dests.get('gsB', {}).get('target_bitrate_bps') != 400000:
    errs.append(f"dual encode targets wrong: {[(k, v.get('target_bitrate_bps')) for k, v in dests.items()]}")
if dests.get('gsA', {}).get('adaptive') is not False or dests.get('gsB', {}).get('adaptive') is not False:
    errs.append('manual lanes should be adaptive=false')
need = int(s['frames_sent'] * 0.95)
for n, r in (('gsA', a), ('gsB', b)):
    if r['frames_completed'] < need: errs.append(f"{n} frames {r['frames_completed']} < {need}")
    if r['incomplete_frames'] != 0 or r['parse_errors'] != 0:
        errs.append(f"{n} incomplete/parse: {r['incomplete_frames']}/{r['parse_errors']}")
print(f"phaseB decode-encode sender_frames_sent={s['frames_sent']} gsA={a['frames_completed']} gsB={b['frames_completed']} "
      f"targetsA={dests.get('gsA',{}).get('target_bitrate_bps')} targetsB={dests.get('gsB',{}).get('target_bitrate_bps')}")
if errs:
    print('FAIL phaseB:', '; '.join(errs), file=sys.stderr)
    for f in sorted(d.glob('*.err')):
        print('---', f.name, file=sys.stderr); print(f.read_text()[-700:], file=sys.stderr)
    sys.exit(1)
PY
}

run_phase_c() {
  local d="$OUT_DIR/pc"; mkdir -p "$d"
  python3 - "$d" <<'PY' &
import socket, sys, time, pathlib, json
out = pathlib.Path(sys.argv[1])
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.bind(("127.0.0.1", 32321))
s.settimeout(1.0)
n = b = 0
first = b""
t0 = time.time()
while time.time() - t0 < 4.5:
    try:
        data, _ = s.recvfrom(65536)
        n += 1; b += len(data)
        if n == 1: first = data[:8]
    except socket.timeout:
        break
(out / "udp.json").write_text(json.dumps({"datagrams": n, "bytes": b, "first_hex": first.hex()}))
PY
  local pL=$!; PIDS+=("$pL")
  "$BIN_DIR/lvp_receiver" --session-name gsE --media-port 32301 --control-port 32302 \
    --latency-ms 40 --assembly-window-ms 80 --duration-s 4 --codec vp8 --stats-interval-ms 0 \
    --egress "name=udp1;protocol=udp;codec=vp8;host=127.0.0.1;port=32321" \
    >"$d/r.log" 2>"$d/r.err" &
  local pR=$!; PIDS+=("$pR")
  sleep 0.4
  "$BIN_DIR/lvp_sender" --fps 30 --bitrate-bps 240000 --min-bitrate-bps 120000 --max-bitrate-bps 240000 \
    --gop-frames 30 --duration-s 2 --stats-interval-ms 0 \
    --destination "name=gsE,host=127.0.0.1,media_port=32301,control_port=32302,session=gsE,latency_ms=40,maxbw_bps=1000000,payload_size=1316,adaptive=0,bitrate_bps=240000" \
    >"$d/s.log" 2>"$d/s.err" &
  local pSend=$!; PIDS+=("$pSend")
  wait "$pSend" || return 1
  wait "$pR" || return 1
  wait "$pL" || true
  python3 - "$d" <<'PY'
import json, sys, pathlib
d = pathlib.Path(sys.argv[1])
def last(n): return json.loads([l for l in (d / (n + '.log')).read_text().splitlines() if l.strip()][-1])
r = last('r')
u = json.loads((d / 'udp.json').read_text())
errs = []
if r.get('egress_configs') != 1: errs.append(f"egress_configs={r.get('egress_configs')}")
if r.get('egress_failures') != 0: errs.append(f"egress_failures={r.get('egress_failures')}")
if r.get('egress_pushes', 0) != r.get('frames_completed', -1):
    errs.append(f"egress_pushes {r.get('egress_pushes')} != frames_completed {r.get('frames_completed')}")
if u['datagrams'] < int(r.get('frames_completed', 0) * 0.9):
    errs.append(f"UDP pull datagrams {u['datagrams']} < 90% of {r.get('frames_completed')}")
if u['datagrams'] > 0 and not u['first_hex'].startswith('434a51585f'):
    errs.append(f"first UDP payload prefix unexpected: {u['first_hex']}")
print(f"phaseC egress receiver_frames={r.get('frames_completed')} pushes={r.get('egress_pushes')} "
      f"udp_datagrams={u['datagrams']} udp_bytes={u['bytes']} first_hex={u['first_hex']}")
if errs:
    print('FAIL phaseC:', '; '.join(errs), file=sys.stderr)
    for f in sorted(d.glob('*.err')):
        print('---', f.name, file=sys.stderr); print(f.read_text()[-700:], file=sys.stderr)
    sys.exit(1)
PY
}

run_phase_a || exit 1
run_phase_b || exit 1
run_phase_c || exit 1
echo "PASS: ADR-0016 gateway external ingest/egress e2e"

#!/usr/bin/env bash
# DTLS-SRTP secure transport + certificate fingerprint identity verification.
# Positive: GDR-over-DTLS-SRTP with mutual fingerprint verification.
# Negative: wrong expected peer fingerprint must fail identity and exit non-zero.
set -u
BIN_DIR="${1:-$(pwd)/build}"
PEER="$BIN_DIR/lvp_rtp_peer"
if [ ! -x "$PEER" ]; then echo "FAIL: missing $PEER" >&2; exit 1; fi
for e in dtlssrtpenc dtlssrtpdec; do
  if ! gst-inspect-1.0 "$e" >/dev/null 2>&1; then
    echo "SKIP: GStreamer $e not available"; exit 0
  fi
done
if ! command -v openssl >/dev/null 2>&1; then echo "FAIL: openssl CLI required" >&2; exit 1; fi
WORK="$(mktemp -d /tmp/lvp-dtls-srtp.XXXXXX)"
PIDS=""
cleanup() {
  for p in ${PIDS:-}; do kill "$p" 2>/dev/null || true; done
  wait 2>/dev/null || true
  rm -rf -- "$WORK"
}
trap cleanup EXIT

openssl req -x509 -newkey rsa:2048 -nodes -keyout "$WORK/s.key" -out "$WORK/s.crt" \
  -days 2 -subj "/CN=lvp-sender" >/dev/null 2>&1 || { echo "FAIL: openssl sender cert" >&2; exit 1; }
openssl req -x509 -newkey rsa:2048 -nodes -keyout "$WORK/r.key" -out "$WORK/r.crt" \
  -days 2 -subj "/CN=lvp-receiver" >/dev/null 2>&1 || { echo "FAIL: openssl receiver cert" >&2; exit 1; }
cat "$WORK/s.crt" "$WORK/s.key" > "$WORK/s.pem"
cat "$WORK/r.crt" "$WORK/r.key" > "$WORK/r.pem"
SFP="$(openssl x509 -in "$WORK/s.crt" -noout -fingerprint -sha256 | cut -d= -f2)"
RFP="$(openssl x509 -in "$WORK/r.crt" -noout -fingerprint -sha256 | cut -d= -f2)"
WRONG="$(printf '00%.0s' {1..32} | sed 's/../&:/g; s/:$//' | tr 'a-f' 'A-F')"

free_port() {
  python3 - <<'PY'
import socket
s = socket.socket(); s.bind(('127.0.0.1', 0)); print(s.getsockname()[1]); s.close()
PY
}
free_four_ports() {
  local a b c d
  while true; do
    a="$(free_port)"; b="$(free_port)"; c="$(free_port)"; d="$(free_port)"
    if [ "$a" != "$b" ] && [ "$a" != "$c" ] && [ "$a" != "$d" ] && \
       [ "$b" != "$c" ] && [ "$b" != "$d" ] && [ "$c" != "$d" ]; then
      echo "$a $b $c $d"; return
    fi
  done
}

run_case() {
  local name="$1" sender_expected="$2" receiver_expected="$3" dur="$4" recv_dur="$5" mode_flags="$6"
  local rtp_port ctrl_s ctrl_r dtls_ret
  read -r rtp_port ctrl_s ctrl_r dtls_ret <<<"$(free_four_ports)"
  "$PEER" --role receiver --rtp-port "$rtp_port" --control-port "$ctrl_r" \
      --peer-control-host 127.0.0.1 --peer-control-port "$ctrl_s" \
      --dtls-srtp --dtls-peer-host 127.0.0.1 --dtls-peer-port "$dtls_ret" \
      --dtls-cert "$WORK/r.pem" --expected-peer-fingerprint "$receiver_expected" \
      --duration-s "$recv_dur" --latency-ms 100 $mode_flags \
      >"$WORK/$name.r.out" 2>"$WORK/$name.r.err" &
  local rpid=$!; PIDS="$PIDS $rpid"
  sleep 0.5
  "$PEER" --role sender --rtp-port "$rtp_port" --control-port "$ctrl_s" \
      --peer-control-host 127.0.0.1 --peer-control-port "$ctrl_r" \
      --dtls-srtp --dtls-local-port "$dtls_ret" \
      --dtls-cert "$WORK/s.pem" --expected-peer-fingerprint "$sender_expected" \
      --width 320 --height 180 --fps 30 --bitrate-kbps 800 \
      --duration-s "$dur" $mode_flags \
      >"$WORK/$name.s.out" 2>"$WORK/$name.s.err"
  local src=$?
  wait "$rpid"; local rrc=$?
  echo "$src $rrc" > "$WORK/$name.rc"
  return 0
}

run_case secure_gdr "$RFP" "$SFP" 4 7 "--refresh-mode gdr --gdr-period-frames 30"
run_case wrong_fingerprint "$WRONG" "$SFP" 2 3 "--refresh-mode idr --key-int-max 30"

python3 - "$WORK" "$SFP" "$RFP" <<'PY'
import json, pathlib, sys
work = pathlib.Path(sys.argv[1]); sfp = sys.argv[2]; rfp = sys.argv[3]

def load(name, role):
    lines = [l for l in (work / f"{name}.{role}.out").read_text().splitlines() if l.strip()]
    if not lines:
        raise SystemExit(f"FAIL: {name} {role} produced no output")
    return json.loads(lines[-1])

def check(cond, msg):
    if not cond:
        raise SystemExit(f"FAIL: {msg}")

# Positive GDR-over-DTLS-SRTP case.
s = load("secure_gdr", "s"); r = load("secure_gdr", "r")
src, rrc = map(int, (work / "secure_gdr.rc").read_text().split())
check(src == 0 and rrc == 0, f"secure_gdr exit sender={src} receiver={rrc}")
check(s["secure"] and r["secure"], "secure flags missing")
check(s["dtls_connected"] and r["dtls_connected"], "DTLS not connected")
check(s["identity_verified"] and r["identity_verified"], "identity not verified")
check(not s["identity_failed"] and not r["identity_failed"], "unexpected identity failure")
check(s["dtls_state"] == 4 and r["dtls_state"] == 4, "DTLS state not connected")
check(s["remote_fingerprint"] == rfp, "sender remote fingerprint mismatch")
check(r["remote_fingerprint"] == sfp, "receiver remote fingerprint mismatch")
check(s["own_fingerprint"] == sfp and r["own_fingerprint"] == rfp, "own fingerprint mismatch")
check(r["frames_decoded"] >= 100, f"secure_gdr decoded too few: {r['frames_decoded']}")
check(r["valid_frame_ratio"] >= 0.98, f"secure_gdr valid ratio {r['valid_frame_ratio']}")
check(s["refresh_mode"] == "gdr" and s["idr_frames"] <= 1,
      f"secure GDR expected <=1 IDR, got {s['idr_frames']}")
check(s["recovery_point_frames"] >= 1, "secure GDR missing recovery point SEI")

# Negative identity case.
ns = load("wrong_fingerprint", "s")
nrc, _ = map(int, (work / "wrong_fingerprint.rc").read_text().split())
check(nrc != 0, "wrong fingerprint sender must exit non-zero")
check(ns["dtls_connected"] is True, "negative case should connect before rejecting identity")
check(ns["identity_failed"] is True, "negative case must flag identity_failed")
check(ns["identity_verified"] is False, "negative case must not verify identity")
check(ns["remote_fingerprint"] == rfp, "negative case should still report actual peer fingerprint")

print(f"{'case':18} {'connected':>9} {'idVerified':>10} {'idFailed':>8} {'dec':>4} "
      f"{'valid%':>7} {'idr':>3} {'recSEI':>6} {'own':>8} {'remote':>8}")
for name, role in [("secure_gdr", "s"), ("secure_gdr", "r"), ("wrong_fingerprint", "s")]:
    x = load(name, role)
    dec = x.get("frames_decoded", x.get("frames_pushed", 0))
    vr = x.get("valid_frame_ratio", 0.0) * 100.0
    print(f"{(name + '/' + role):18} {str(x['dtls_connected']):>9} "
          f"{str(x['identity_verified']):>10} {str(x['identity_failed']):>8} "
          f"{dec:4d} {vr:6.1f}% {x.get('idr_frames', 0):3d} "
          f"{x.get('recovery_point_frames', 0):6d} "
          f"{x['own_fingerprint'][:8]:>8} {x['remote_fingerprint'][:8]:>8}")
print("PASS: DTLS-SRTP secure GDR transport + certificate fingerprint identity verification")
PY

#!/usr/bin/env bash
# CPU integration (SPECIFICATION §14.2): a restored route to a missing flow, IS-05 activation,
# a real MXL pattern writer, the output flow and its pixels, a live settings change, the update
# rate, metrics, snapshot, export and import, no signal, SIGTERM with deregistration and domain
# removal.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BIN="${1:-$ROOT/build/mxl-scopes}"
WRITER="${2:-$ROOT/build/mxl-scopes-writer}"
SAMPLE="${3:-$ROOT/build/mxl-scopes-sample}"
LIB_DIR="${MXL_LIB_DIR:-/opt/mxl/lib}"

for tool in "$BIN" "$WRITER" "$SAMPLE"; do
  [[ -x "$tool" ]] || { echo "missing $tool (pass mxl-scopes mxl-scopes-writer mxl-scopes-sample)" >&2; exit 1; }
done

WORK="$(mktemp -d /dev/shm/scopes-int-XXXXXX)"
cleanup() {
  [[ -n "${SC_PID:-}" ]] && { kill "$SC_PID" 2>/dev/null || true; wait "$SC_PID" 2>/dev/null || true; }
  [[ -n "${W1:-}" ]] && { kill "$W1" 2>/dev/null || true; }
  [[ -n "${W2:-}" ]] && { kill "$W2" 2>/dev/null || true; }
  [[ -n "${REG_PID:-}" ]] && { kill "$REG_PID" 2>/dev/null || true; }
  rm -rf "$WORK"
}
trap cleanup EXIT

fail() {
  echo "FAIL: $*" >&2
  echo "--- scopes log (tail)" >&2
  tail -40 "$WORK/scopes.log" >&2 || true
  exit 1
}

DOMAIN_ID="aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa"
FLOW_ID="bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb"
REG_PORT=13210
WEB_PORT=18170
NMOS_PORT=13322
API="http://127.0.0.1:${WEB_PORT}"

mkdir -p "$WORK/src" "$WORK/config"
# A persisted route to a flow that does not exist yet: restored at start, then `waiting`.
cat > "$WORK/config/routes.json" <<EOF
{"routes":[{"input":1,"video":true,"enable":true,"domain_id":"$DOMAIN_ID","flow_id":"$FLOW_ID","sender_id":""}]}
EOF
echo "{\"id\":\"$DOMAIN_ID\",\"label\":\"src\",\"description\":\"test source\",\"tags\":{}}" > "$WORK/src/domain_def.json"
echo '{"urn:x-mxl:option:history_duration/v1.0":200000000}' > "$WORK/src/options.json"
# The output raster from the config file, not the environment, so PUT /api/v1/config can change it.
echo '{"SCOPES_OUTPUT_FORMAT":"640x360"}' > "$WORK/config/config.json"

python3 "$ROOT/tests/integration/registry_stub.py" "$REG_PORT" >"$WORK/registry.log" 2>&1 &
REG_PID=$!

export LD_LIBRARY_PATH="${LIB_DIR}${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
MXL_DOMAIN_SCAN_PATH="$WORK" \
MXL_OUTPUT_DOMAIN_DIR="$WORK/scopes" \
MXL_CLEANUP_ON_EXIT=true \
SCOPES_STATE_DIR="$WORK/config" \
SCOPES_UPDATE_RATE=25 \
SCOPES_HOLD_MS=600 \
SCOPES_PREVIEW_MODE=off \
NMOS_ENABLE=true \
NMOS_REGISTRY_ADDRESS=127.0.0.1 \
NMOS_REGISTRY_PORT="$REG_PORT" \
NMOS_PORT="$NMOS_PORT" \
NMOS_SEED=scopes-test \
WEB_PORT="$WEB_PORT" \
LOG_LEVEL=info \
"$BIN" >"$WORK/scopes.log" 2>&1 &
SC_PID=$!

json() { python3 -c "import json,sys; d=json.load(sys.stdin); print(eval(sys.argv[1], {'d': d}))" "$1"; }
input_state() { curl -sf "$API/api/v1/input" | json 'd["state"]'; }
wait_state() {
  local want="$1" got=""
  for _ in $(seq 1 60); do
    got="$(input_state || true)"
    [[ "$got" == "$want" ]] && return 0
    sleep 0.2
  done
  fail "expected input state $want, got ${got:-none}"
}

for _ in $(seq 1 50); do
  curl -sf "$API/livez" >/dev/null && break
  kill -0 "$SC_PID" 2>/dev/null || fail "mxl-scopes exited early"
  sleep 0.2
done
curl -sf "$API/livez" >/dev/null || fail "livez"

wait_state waiting
echo "restored route: waiting"

ready=0
for _ in $(seq 1 50); do
  [[ "$(curl -s -o /dev/null -w '%{http_code}' "$API/readyz")" == "200" ]] && { ready=1; break; }
  sleep 0.2
done
[[ "$ready" == 1 ]] || fail "readyz did not become 200: $(curl -s "$API/readyz")"
echo "ready"

INFO="$(curl -sf "$API/api/v1/info")"
RX="$(echo "$INFO" | json 'd["receiver_id"]')"
NODE="$(echo "$INFO" | json 'd["node_id"]')"

# The restored route is the receiver's IS-05 active state.
ACTIVE="$(curl -sf "http://127.0.0.1:${NMOS_PORT}/x-nmos/connection/v1.2/single/receivers/${RX}/active")"
echo "$ACTIVE" | python3 -c 'import json,sys; a=json.load(sys.stdin); p=a["transport_params"][0]; sys.exit(0 if a["master_enable"] and p["mxl_flow_id"]==sys.argv[1] else 1)' "$FLOW_ID" \
  || fail "restored route is not the IS-05 active state: $ACTIVE"

# IS-05 activation (the same flow, still missing).
BODY="{\"sender_id\":null,\"master_enable\":true,\"activation\":{\"mode\":\"activate_immediate\"},\"transport_params\":[{\"mxl_domain_id\":\"$DOMAIN_ID\",\"mxl_flow_id\":\"$FLOW_ID\"}]}"
CODE="$(curl -s -o "$WORK/patch.txt" -w '%{http_code}' -X PATCH -H 'Content-Type: application/json' -d "$BODY" \
  "http://127.0.0.1:${NMOS_PORT}/x-nmos/connection/v1.2/single/receivers/${RX}/staged")"
[[ "$CODE" == "200" || "$CODE" == "202" ]] || fail "IS-05 PATCH: $CODE $(cat "$WORK/patch.txt")"
wait_state waiting

# The writer starts: a flat grey at code 512, 320x180 50p.
"$WRITER" --domain "$WORK/src" --flow "$FLOW_ID" --pattern flat --level 512 --width 320 --height 180 --rate 50 --label "Test grey" \
  >"$WORK/writer.log" 2>&1 &
W1=$!
wait_state running
echo "running"

python3 -c 'import json,sys; d=json.load(open(sys.argv[1])); sys.exit(0 if all(k in d for k in ("id","label","description")) and isinstance(d.get("tags"), dict) else 1)' \
  "$WORK/scopes/domain_def.json" || fail "output domain_def.json is not BCP-007-03"

OUT="$(curl -sf "$API/api/v1/output")"
FLOW_OUT="$(echo "$OUT" | json 'd["flow_id"]')"
python3 - "$WORK/scopes/$FLOW_OUT.mxl-flow/flow_def.json" <<'PY' || fail "output flow_def.json"
import json, sys
doc = json.load(open(sys.argv[1]))
assert doc["frame_width"] == 640, doc
assert doc["frame_height"] == 360, doc
assert doc["media_type"] == "video/v210", doc
assert doc["grain_rate"] == {"numerator": 50, "denominator": 1}, doc
assert doc["description"] == "Luma waveform", doc
PY

# The trace: code 512 is one row of the plot; the rows around it are background.
read -r PX PY PH <<<"$(echo "$OUT" | json '"%d %d %d" % (d["plot"]["x"], d["plot"]["y"], d["plot"]["height"])')"
ROW=$(( PY + PH - 1 - (512 * PH >> 10) ))
COL=$(( PX + 101 ))
sleep 0.3
mapfile -t PIX < <("$SAMPLE" --domain "$WORK/scopes" --flow "$FLOW_OUT" --width 640 --at "$COL,$ROW" --at "$COL,$((ROW - 12))" --at "$COL,$((ROW + 12))")
echo "trace=${PIX[0]} above=${PIX[1]} below=${PIX[2]}"
(( PIX[0] > 400 )) || fail "no trace at row $ROW"
(( PIX[1] == 64 && PIX[2] == 64 )) || fail "background around the trace is not black"

# Live settings change: no new flow id.
curl -sf -X PATCH -H 'Content-Type: application/json' -d '{"graticule_units":"percent","update_rate":10}' "$API/api/v1/scope" >/dev/null || fail "PATCH scope"
[[ "$(curl -sf "$API/api/v1/scope" | json 'd["update_rate"]')" == "10" ]] || fail "update_rate not applied"
sleep 0.5
[[ "$(curl -sf "$API/api/v1/output" | json 'd["flow_id"]')" == "$FLOW_OUT" ]] || fail "a live change minted a new flow id"
curl -s -X PATCH -H 'Content-Type: application/json' -d '{"intensity":0}' -o /dev/null -w '%{http_code}' "$API/api/v1/scope" | grep -q 400 \
  || fail "an invalid PATCH was accepted"

# The update counter follows the update rate (10 Hz from 50p) over 4 s.
U0="$(curl -sf "$API/api/v1/status" | json 'd["renderer"]["updates"]')"
sleep 4
U1="$(curl -sf "$API/api/v1/status" | json 'd["renderer"]["updates"]')"
echo "updates in 4 s at 10 Hz: $((U1 - U0))"
(( U1 - U0 >= 34 && U1 - U0 <= 46 )) || fail "update count $((U1 - U0)) does not match 10 Hz"

# SCOPES_ACCUMULATE=all: every input frame goes into the update; the update rate stays.
curl -sf -X PATCH -H 'Content-Type: application/json' -d '{"accumulate":"all"}' "$API/api/v1/scope" >/dev/null || fail "PATCH accumulate"
sleep 0.5
U0="$(curl -sf "$API/api/v1/status" | json 'd["renderer"]["updates"]')"
sleep 4
U1="$(curl -sf "$API/api/v1/status" | json 'd["renderer"]["updates"]')"
echo "accumulate all: $((U1 - U0)) updates in 4 s at 10 Hz"
(( U1 - U0 >= 34 && U1 - U0 <= 46 )) || fail "accumulate all made $((U1 - U0)) updates in 4 s"
TRACE="$("$SAMPLE" --domain "$WORK/scopes" --flow "$FLOW_OUT" --width 640 --at "$COL,$ROW")"
(( TRACE > 400 )) || fail "no trace with accumulate all ($TRACE)"
curl -sf -X PATCH -H 'Content-Type: application/json' -d '{"accumulate":"latest"}' "$API/api/v1/scope" >/dev/null

# At 1 Hz a mode change must show at once, not at the next tick (the picture is redrawn when
# the settings change, also while the input holds).
curl -sf -X PATCH -H 'Content-Type: application/json' -d '{"update_rate":1}' "$API/api/v1/scope" >/dev/null || fail "PATCH 1 Hz"
# Live mode changes keep the flow id; NMOS describes the new mode. A flat grey is R′ = G′ =
# B′ = Cb = Cr = 512: one trace row in every panel of the parades.
for mode in rgb-parade ycbcr-parade rgb-overlay ycbcr-overlay; do
  curl -sf -X PATCH -H 'Content-Type: application/json' -d "{\"mode\":\"$mode\"}" "$API/api/v1/scope" >/dev/null || fail "PATCH mode $mode"
  sleep 0.6
  OUTM="$(curl -sf "$API/api/v1/output")"
  [[ "$(echo "$OUTM" | json 'd["flow_id"]')" == "$FLOW_OUT" ]] || fail "mode $mode minted a new flow id"
  [[ "$(echo "$OUTM" | json 'd["mode"]')" == "$mode" ]] || fail "/api/v1/output does not show $mode"
  read -r PY PH <<<"$(echo "$OUTM" | json '"%d %d" % (d["plot"]["y"], d["plot"]["height"])')"
  ROWM=$(( PY + PH - 1 - (512 * PH >> 10) ))
  AT=()
  for x in $(echo "$OUTM" | json '" ".join(str(p["x"] + p["width"] // 3) for p in d["plot"]["panels"])'); do
    AT+=(--at "$x,$ROWM" --at "$x,$((ROWM - 12))")
  done
  mapfile -t PIXM < <("$SAMPLE" --domain "$WORK/scopes" --flow "$FLOW_OUT" --width 640 "${AT[@]}")
  echo "$mode: ${PIXM[*]}"
  for ((i = 0; i < ${#PIXM[@]}; i += 2)); do
    (( PIXM[i] > 200 )) || fail "$mode: no trace in panel $((i / 2)) (${PIXM[*]})"
    (( PIXM[i + 1] == 64 )) || fail "$mode: panel $((i / 2)) not black off the trace (${PIXM[*]})"
  done
  DESC="$(curl -sf "http://127.0.0.1:${NMOS_PORT}/x-nmos/node/v1.3/flows/${FLOW_OUT}" | json 'd["description"]')"
  echo "$mode: NMOS flow description $DESC"
  [[ "$DESC" == "$(curl -sf "$API/api/v1/scope" | json 'd["title"]')" ]] || fail "NMOS flow description $DESC does not follow $mode"
done
# The vectorscope (§5.3): the flat grey is one dot (2×2 pixels) in the middle of the square plot,
# black off it; the NMOS flow description follows.
curl -sf -X PATCH -H 'Content-Type: application/json' -d '{"mode":"vectorscope"}' "$API/api/v1/scope" >/dev/null || fail "PATCH mode vectorscope"
sleep 0.6
OUTV="$(curl -sf "$API/api/v1/output")"
[[ "$(echo "$OUTV" | json 'd["mode"]')" == "vectorscope" ]] || fail "/api/v1/output does not show vectorscope"
[[ "$(echo "$OUTV" | json 'd["flow_id"]')" == "$FLOW_OUT" ]] || fail "vectorscope minted a new flow id"
read -r VX VY <<<"$(echo "$OUTV" | json '"%d %d" % (d["plot"]["x"] + d["plot"]["width"] // 2, d["plot"]["y"] + d["plot"]["height"] // 2 - 1)')"
mapfile -t PIXV < <("$SAMPLE" --domain "$WORK/scopes" --flow "$FLOW_OUT" --width 640 --at "$VX,$VY" --at "$((VX - 12)),$((VY - 12))")
echo "vectorscope: ${PIXV[*]}"
(( PIXV[0] > 200 )) || fail "vectorscope: no dot in the middle (${PIXV[*]})"
(( PIXV[1] == 64 )) || fail "vectorscope: not black off the dot (${PIXV[*]})"
DESC="$(curl -sf "http://127.0.0.1:${NMOS_PORT}/x-nmos/node/v1.3/flows/${FLOW_OUT}" | json 'd["description"]')"
[[ "$DESC" == "Vectorscope" ]] || fail "NMOS flow description $DESC does not follow vectorscope"
# rgb-overlay updates at most every second frame from 50p (§4.6): `frame` runs at 25 Hz.
curl -sf -X PATCH -H 'Content-Type: application/json' -d '{"mode":"rgb-overlay","update_rate":"frame"}' "$API/api/v1/scope" >/dev/null || fail "PATCH overlay frame"
sleep 1
HZ="$(curl -sf "$API/api/v1/status" | json 'd["renderer"]["update_rate_hz"]')"
echo "rgb-overlay at frame from 50p: $HZ Hz"
[[ "$HZ" == "25" ]] || fail "rgb-overlay at frame from 50p runs at $HZ Hz, not 25"
curl -sf -X PATCH -H 'Content-Type: application/json' -d '{"update_rate":10}' "$API/api/v1/scope" >/dev/null || fail "PATCH 10 Hz"
grep -q 'mxl_scopes_updates_total{mode="rgb-parade"}' <<<"$(curl -sf "$API/metrics")" || fail "no updates_total for rgb-parade"
curl -sf -X PATCH -H 'Content-Type: application/json' -d '{"mode":"luma"}' "$API/api/v1/scope" >/dev/null || fail "PATCH mode luma"
curl -s -X PATCH -H 'Content-Type: application/json' -d '{"mode":"luma-chroma"}' -o /dev/null -w '%{http_code}' "$API/api/v1/scope" | grep -q 400 \
  || fail "a mode that is not built was accepted"
echo "modes ok"

# Measurements (§4.7) of the flat grey (Y 512, Cb Cr 512): luma at 512, nothing outside; the
# chroma share only in a YCbCr mode, the gamut share only in an RGB mode.
sleep 0.5
M="$(curl -sf "$API/api/v1/measurements")" || fail "GET /api/v1/measurements"
echo "measurements (luma): $M"
echo "$M" | python3 -c 'import json,sys; d=json.load(sys.stdin); l=d["luma"]; assert d["mode"]=="luma" and d["update"]>0 and abs(l["min_code"]-512)<=4 and l["max_code"]==l["min_code"] and l["below_64_ratio"]==0 and l["above_940_ratio"]==0 and d["chroma"] is None and d["rgb"] is None, d' \
  || fail "luma measurements"
grep -q '^mxl_scopes_luma_mean_code ' <<<"$(curl -sf "$API/metrics")" || fail "no luma_mean_code metric"
for mode in ycbcr-parade rgb-parade; do
  curl -sf -X PATCH -H 'Content-Type: application/json' -d "{\"mode\":\"$mode\"}" "$API/api/v1/scope" >/dev/null || fail "PATCH mode $mode"
  sleep 0.6
  M="$(curl -sf "$API/api/v1/measurements")"
  echo "measurements ($mode): $M"
  echo "$M" | MODE="$mode" python3 -c 'import json,os,sys; d=json.load(sys.stdin); m=os.environ["MODE"]; assert d["mode"]==m, d; assert (d["chroma"] is not None and d["chroma"]["out_of_range_ratio"]==0 and d["rgb"] is None) if m=="ycbcr-parade" else (d["rgb"]["out_of_gamut_ratio"]==0 and d["luma"] is None and d["chroma"] is None), d' \
    || fail "$mode measurements"
done
METRICS="$(curl -sf "$API/metrics")"
grep -q '^mxl_scopes_rgb_out_of_gamut_ratio 0' <<<"$METRICS" || fail "no rgb_out_of_gamut_ratio metric"
! grep -q '^mxl_scopes_luma_mean_code ' <<<"$METRICS" || fail "luma_mean_code still exported in rgb-parade"
curl -sf -X PATCH -H 'Content-Type: application/json' -d '{"mode":"luma"}' "$API/api/v1/scope" >/dev/null || fail "PATCH mode luma"
echo "measurements ok"

# Live output flow changes (§7): the key, the rate and the format each mint a new flow id, the MXL
# flow definition and the NMOS flow and sender follow; the first settings give the first flow id
# again (UUIDv5 of the flow token).
put_config() { curl -sf -X PUT -H 'Content-Type: application/json' -d "$1" "$API/api/v1/config"; }
wait_flow() { # prints the output flow id once it differs from $1 and its flow_def.json exists
  local f=""
  for _ in $(seq 1 60); do
    f="$(curl -sf "$API/api/v1/output" | json 'd["flow_id"]')"
    [[ "$f" != "$1" && -f "$WORK/scopes/$f.mxl-flow/flow_def.json" ]] && { echo "$f"; return 0; }
    sleep 0.1
  done
  return 1
}
flow_def() { python3 -c 'import json,sys; d=json.load(open(sys.argv[1])); print(d["media_type"], d["frame_width"], d["frame_height"], d["grain_rate"]["numerator"], d["grain_rate"]["denominator"])' "$WORK/scopes/$1.mxl-flow/flow_def.json"; }
SENDER="$(echo "$INFO" | json 'd["sender_id"]')"
R="$(put_config '{"SCOPES_OUTPUT_KEY":"true"}')" || fail "PUT SCOPES_OUTPUT_KEY"
echo "$R" | python3 -c 'import json,sys; d=json.load(sys.stdin); assert d["restart_required"] is False and d["flow_keys"] == ["SCOPES_OUTPUT_KEY"], d' || fail "the key is not live: $R"
FLOW_KEY="$(wait_flow "$FLOW_OUT")" || fail "no new flow for the key"
[[ "$(flow_def "$FLOW_KEY")" == "video/v210a 640 360 50 1" ]] || fail "key flow_def: $(flow_def "$FLOW_KEY")"
sleep 0.5
[[ "$(curl -sf "http://127.0.0.1:${NMOS_PORT}/x-nmos/node/v1.3/flows/${FLOW_KEY}" | json 'd["media_type"]')" == "video/v210a" ]] || fail "NMOS flow is not v210a"
[[ "$(curl -sf "http://127.0.0.1:${NMOS_PORT}/x-nmos/node/v1.3/senders/${SENDER}" | json 'd["flow_id"]')" == "$FLOW_KEY" ]] || fail "the sender does not follow the key flow"
mapfile -t KEY < <("$SAMPLE" --domain "$WORK/scopes" --flow "$FLOW_KEY" --width 640 --key-height 360 --at "$COL,$ROW" --at "$COL,$((ROW - 12))")
mapfile -t FILL < <("$SAMPLE" --domain "$WORK/scopes" --flow "$FLOW_KEY" --width 640 --at "$COL,$ROW" --at "$COL,$((ROW - 12))")
echo "key: trace=${KEY[0]} background=${KEY[1]}; fill: trace=${FILL[0]} background=${FILL[1]}"
(( KEY[0] > 400 && KEY[1] == 0 )) || fail "key plane: trace ${KEY[0]}, background ${KEY[1]}"
(( FILL[0] > 400 && FILL[1] == 64 )) || fail "fill with a key: trace ${FILL[0]}, background ${FILL[1]}"
curl -sf -X PATCH -H 'Content-Type: application/json' -d '{"bg_alpha":300}' "$API/api/v1/scope" >/dev/null || fail "PATCH bg_alpha"
sleep 0.5
[[ "$("$SAMPLE" --domain "$WORK/scopes" --flow "$FLOW_KEY" --width 640 --key-height 360 --at "$COL,$((ROW - 12))")" == "300" ]] || fail "SCOPES_BG_ALPHA not in the key"
[[ "$(curl -sf "$API/api/v1/output" | json 'd["flow_id"]')" == "$FLOW_KEY" ]] || fail "bg_alpha minted a new flow id"
curl -sf -X PATCH -H 'Content-Type: application/json' -d '{"bg_alpha":0}' "$API/api/v1/scope" >/dev/null
# The snapshot PNG carries the key as alpha (RGBA, colour type 6 in IHDR).
sleep 0.6
curl -sf -o "$WORK/key.png" "$API/api/v1/snapshot.png" || fail "snapshot with a key"
python3 -c 'import sys; d=open(sys.argv[1],"rb").read(); sys.exit(0 if d[:8]==b"\x89PNG\r\n\x1a\n" and d[25]==6 else 1)' "$WORK/key.png" || fail "the snapshot with a key is not RGBA"
put_config '{"SCOPES_OUTPUT_RATE":"25"}' >/dev/null || fail "PUT SCOPES_OUTPUT_RATE"
FLOW_RATE="$(wait_flow "$FLOW_KEY")" || fail "no new flow for the rate"
[[ "$(flow_def "$FLOW_RATE")" == "video/v210a 640 360 25 1" ]] || fail "rate flow_def: $(flow_def "$FLOW_RATE")"
put_config '{"SCOPES_OUTPUT_FORMAT":"1280x720"}' >/dev/null || fail "PUT SCOPES_OUTPUT_FORMAT"
FLOW_FMT="$(wait_flow "$FLOW_RATE")" || fail "no new flow for the format"
[[ "$(flow_def "$FLOW_FMT")" == "video/v210a 1280 720 25 1" ]] || fail "format flow_def: $(flow_def "$FLOW_FMT")"
sleep 0.5
OUT2="$(curl -sf "$API/api/v1/output")"
read -r PX2 PY2 PH2 <<<"$(echo "$OUT2" | json '"%d %d %d" % (d["plot"]["x"], d["plot"]["y"], d["plot"]["height"])')"
ROW2=$(( PY2 + PH2 - 1 - (512 * PH2 >> 10) ))
T2="$("$SAMPLE" --domain "$WORK/scopes" --flow "$FLOW_FMT" --width 1280 --at "$((PX2 + 101)),$ROW2")"
echo "1280x720: trace=$T2"
(( T2 > 400 )) || fail "no trace at 1280x720 ($T2)"
put_config '{"SCOPES_OUTPUT_KEY":null,"SCOPES_OUTPUT_RATE":null,"SCOPES_OUTPUT_FORMAT":"640x360"}' >/dev/null || fail "PUT back"
BACK="$(wait_flow "$FLOW_FMT")" || fail "no flow after the change back"
[[ "$BACK" == "$FLOW_OUT" ]] || fail "the first settings gave flow $BACK, not $FLOW_OUT"
[[ "$(flow_def "$BACK")" == "video/v210 640 360 50 1" ]] || fail "back flow_def: $(flow_def "$BACK")"
echo "output flow changes ok"

METRICS="$(curl -sf "$API/metrics")"
for name in mxl_scopes_accumulate_dropped_total mxl_scopes_updates_total mxl_scopes_analyse_seconds_bucket mxl_scopes_output_frames_total 'mxl_scopes_input_state{state="running"} 1' mxl_scopes_simd_level; do
  grep -q "$name" <<<"$METRICS" || fail "metric $name missing"
done

curl -sf -o "$WORK/snap.png" "$API/api/v1/snapshot.png" || fail "snapshot"
python3 -c 'import sys; sys.exit(0 if open(sys.argv[1],"rb").read(8)==b"\x89PNG\r\n\x1a\n" else 1)' "$WORK/snap.png" || fail "snapshot is not a PNG"

EXPORT="$(curl -sf "$API/api/v1/config/export")"
echo "$EXPORT" | python3 -c 'import json,sys; d=json.load(sys.stdin); assert d["secrets"] is False and d["routes"]["routes"][0]["flow_id"]=="'"$FLOW_ID"'"' || fail "export"
curl -sf -X POST -H 'Content-Type: application/json' -d "$EXPORT" "$API/api/v1/config/import" >/dev/null || fail "import"

# The writer stops: the picture holds, then NO SIGNAL without a trace.
kill "$W1"; wait "$W1" 2>/dev/null || true; W1=
wait_state no_signal
sleep 0.3
TRACE="$("$SAMPLE" --domain "$WORK/scopes" --flow "$FLOW_OUT" --width 640 --at "$COL,$ROW")"
(( TRACE < 400 )) || fail "the trace is still shown after no signal ($TRACE)"
echo "no signal"

# Route the receiver to another flow over IS-05.
route() {
  local body="{\"sender_id\":null,\"master_enable\":true,\"activation\":{\"mode\":\"activate_immediate\"},\"transport_params\":[{\"mxl_domain_id\":\"$DOMAIN_ID\",\"mxl_flow_id\":\"$1\"}]}"
  local code
  code="$(curl -s -o /dev/null -w '%{http_code}' -X PATCH -H 'Content-Type: application/json' -d "$body" \
    "http://127.0.0.1:${NMOS_PORT}/x-nmos/connection/v1.2/single/receivers/${RX}/staged")"
  [[ "$code" == "200" || "$code" == "202" ]] || fail "IS-05 PATCH to $1: $code"
}
# CPU of the scopes process over $1 seconds, in percent of one core.
cpu_over() {
  local hz a b
  hz="$(getconf CLK_TCK)"
  a="$(awk '{print $14 + $15}' "/proc/$SC_PID/stat")"
  sleep "$1"
  b="$(awk '{print $14 + $15}' "/proc/$SC_PID/stat")"
  echo $(( (b - a) * 100 / (hz * $1) ))
}

# Interlaced input (1080i50, tff and bff): MXL grains are fields of 540 lines at 50 Hz. The
# scope analyses both fields of a frame, follows the field rate and shows NO SIGNAL when it stops.
for order in tff bff; do
  case "$order" in tff) FI="cccccccc-cccc-4ccc-8ccc-cccccccccccc" ;; bff) FI="dddddddd-dddd-4ddd-8ddd-dddddddddddd" ;; esac
  "$WRITER" --domain "$WORK/src" --flow "$FI" --pattern flat --level 512 --width 1920 --height 1080 --rate 25 --interlace "$order" \
    --label "Test 1080i $order" >"$WORK/writer-$order.log" 2>&1 &
  W2=$!
  sleep 0.5
  route "$FI"
  wait_state running
  IN="$(curl -sf "$API/api/v1/input")"
  echo "$IN" | python3 -c 'import json,sys; d=json.load(sys.stdin); assert d["interlaced"] is True and d["rate"] == "50" and d["height"] == 1080, d' \
    || fail "interlaced input not seen as 1080i50 ($order): $IN"
  sleep 0.5
  PIXI="$("$SAMPLE" --domain "$WORK/scopes" --flow "$FLOW_OUT" --width 640 --at "$COL,$ROW")"
  echo "interlaced $order trace=$PIXI"
  (( PIXI > 400 )) || fail "no trace for the interlaced input ($order)"
  if [[ "$order" == "tff" ]]; then
    # `frame` on 1080i50: one update per frame (25/s), each field analysed once.
    curl -sf -X PATCH -H 'Content-Type: application/json' -d '{"update_rate":"frame"}' "$API/api/v1/scope" >/dev/null || fail "PATCH frame"
    sleep 0.5
    U0="$(curl -sf "$API/api/v1/status" | json 'd["renderer"]["updates"]')"
    sleep 4
    U1="$(curl -sf "$API/api/v1/status" | json 'd["renderer"]["updates"]')"
    echo "interlaced frame mode: $((U1 - U0)) updates in 4 s"
    (( U1 - U0 >= 85 && U1 - U0 <= 115 )) || fail "interlaced frame mode made $((U1 - U0)) updates in 4 s, expected about 100"
    curl -sf -X PATCH -H 'Content-Type: application/json' -d '{"update_rate":10}' "$API/api/v1/scope" >/dev/null
  fi
  [[ "$(curl -sf "$API/api/v1/output" | json 'd["flow_id"]')" == "$FLOW_OUT" ]] || fail "1080i50 (50 fields) changed the 50p output flow"
  kill "$W2"; wait "$W2" 2>/dev/null || true; W2=
  wait_state no_signal
done
echo "interlaced ok"

# A writer that commits only invalid grains, and one that commits each grain in two halves:
# the reader waits for the next grain instead of spinning on the head.
"$WRITER" --domain "$WORK/src" --flow "eeeeeeee-eeee-4eee-8eee-eeeeeeeeeeee" --pattern flat --width 320 --height 180 --rate 50 --invalid 1 \
  >"$WORK/writer-invalid.log" 2>&1 &
W2=$!
sleep 0.5
route "eeeeeeee-eeee-4eee-8eee-eeeeeeeeeeee"
sleep 1
CPU="$(cpu_over 3)"
echo "invalid grains: state $(input_state), cpu ${CPU} %"
(( CPU < 40 )) || fail "the renderer spins on invalid grains (${CPU} % of a core)"
kill "$W2"; wait "$W2" 2>/dev/null || true; W2=
"$WRITER" --domain "$WORK/src" --flow "ffffffff-ffff-4fff-8fff-ffffffffffff" --pattern flat --level 512 --width 320 --height 180 --rate 50 --partial 1 \
  >"$WORK/writer-partial.log" 2>&1 &
W2=$!
sleep 0.5
route "ffffffff-ffff-4fff-8fff-ffffffffffff"
wait_state running
CPU="$(cpu_over 3)"
echo "partial grains: cpu ${CPU} %"
(( CPU < 40 )) || fail "the renderer spins on partial grains (${CPU} % of a core)"
kill "$W2"; wait "$W2" 2>/dev/null || true; W2=

# 1080p50 into the RGB parade at 25 Hz (an update of about 10 ms): the reader reads every grain.
# Before, a wait that ran out was followed by a 10 ms pause, and about every third grain
# was jumped over without a count. Grains read plus grains skipped is what the writer wrote.
metric() { curl -sf "$API/metrics" | awk -v n="$1" 'BEGIN {v = 0} $1 == n {v = int($2)} END {print v}'; }
"$WRITER" --domain "$WORK/src" --flow "99999999-9999-4999-8999-999999999999" --pattern scene --width 1920 --height 1080 --rate 50 \
  >"$WORK/writer-1080.log" 2>&1 &
W2=$!
sleep 0.5
curl -sf -X PATCH -H 'Content-Type: application/json' -d '{"mode":"rgb-parade","update_rate":25}' "$API/api/v1/scope" >/dev/null || fail "PATCH rgb-parade 25 Hz"
route "99999999-9999-4999-8999-999999999999"
wait_state running
sleep 1
G0="$(metric mxl_scopes_input_grains_total)"; S0="$(metric mxl_scopes_input_grains_skipped_total)"
L0="$(grep -c 'input_state' "$WORK/scopes.log" || true)"
sleep 4
G1="$(metric mxl_scopes_input_grains_total)"; S1="$(metric mxl_scopes_input_grains_skipped_total)"
L1="$(grep -c 'input_state' "$WORK/scopes.log" || true)"
# 1.4: the state stays running while grains come (it flipped to holding with every grain when
# the flow's latency was near 3 frames).
(( L1 == L0 )) || fail "the input state changed $((L1 - L0)) times in 4 s while grains came"
echo "1080p50 rgb-parade 25 Hz: $((G1 - G0)) grains read, $((S1 - S0)) skipped in 4 s"
(( G1 - G0 + S1 - S0 >= 194 && G1 - G0 + S1 - S0 <= 206 )) || fail "read plus skipped is $((G1 - G0 + S1 - S0)) in 4 s, not about 200"
(( G1 - G0 >= 180 )) || fail "only $((G1 - G0)) of about 200 grains read in 4 s"
curl -sf -X PATCH -H 'Content-Type: application/json' -d '{"mode":"luma","update_rate":10}' "$API/api/v1/scope" >/dev/null
kill "$W2"; wait "$W2" 2>/dev/null || true; W2=

# 1.4: someone removes the output domain under the running scope: within a few seconds it is
# there again (same id), with the same output flow, logged and counted.
CUR="$(curl -sf "$API/api/v1/output" | json 'd["flow_id"]')"
DOMAIN_ID="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["id"])' "$WORK/scopes/domain_def.json")"
rm -rf "$WORK/scopes"
for _ in $(seq 1 50); do
  [[ -f "$WORK/scopes/$CUR.mxl-flow/flow_def.json" && -f "$WORK/scopes/domain_def.json" ]] && break
  sleep 0.1
done
[[ -f "$WORK/scopes/$CUR.mxl-flow/flow_def.json" ]] || fail "the output flow was not made again after the domain was removed"
[[ "$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["id"])' "$WORK/scopes/domain_def.json")" == "$DOMAIN_ID" ]] || fail "the restored domain has another id"
grep -q 'output_flow_restored' "$WORK/scopes.log" || fail "no output_flow_restored in the log"
(( $(metric mxl_scopes_output_flow_restored_total) >= 1 )) || fail "output_flow_restored_total not counted"
echo "output domain restored"

kill -TERM "$SC_PID"
set +e
wait "$SC_PID"
CODE=$?
set -e
SC_PID=
[[ "$CODE" == "143" ]] || fail "expected exit 143 on SIGTERM, got $CODE"
[[ ! -e "$WORK/scopes" ]] || fail "the output domain was not removed"
QUERY="$(curl -s -o /dev/null -w '%{http_code}' "http://127.0.0.1:$((REG_PORT + 1))/x-nmos/query/v1.3/nodes/${NODE}")"
[[ "$QUERY" == "404" ]] || fail "the node is still registered ($QUERY)"
echo "integration ok"

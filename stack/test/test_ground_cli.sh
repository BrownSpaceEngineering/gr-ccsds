#!/usr/bin/env bash
# pvdx_ground's modes and options against bin/sat_sim, the simulated satellite on the UDP ports
# pvdx_trx.py uses (5000 and 5001). No radio hardware; pvdx_trx.py must not be running.
# Run from gr-ccsds/stack: make cli-test
set -u
cd "$(dirname "$0")/.."
OUT=$(mktemp -d "${TMPDIR:-/tmp}/ground_cli.XXXXXX")
FAILS=0
SAT_PID=

pass() { echo "  PASS: $*"; }
fail() { echo "  FAIL: $*"; FAILS=$((FAILS + 1)); }
check() { if eval "$1"; then pass "$2"; else fail "$2"; fi; }
json() { python3 -c "import json,sys; d=json.load(open(sys.argv[1])); print(eval(sys.argv[2]))" "$1" "$2"; }

start_sat() {
    ./bin/sat_sim --out "$OUT/sat_$1" "${@:2}" 2> "$OUT/sat_$1.err" &
    SAT_PID=$!
    sleep 0.5
}
stop_sat() {
    [ -n "$SAT_PID" ] && kill "$SAT_PID" 2>/dev/null && wait "$SAT_PID" 2>/dev/null
    SAT_PID=
}
trap stop_sat EXIT

if lsof -nP -iUDP:5000 -iUDP:5001 >/dev/null 2>&1; then
    echo "UDP 5000 or 5001 is in use (pvdx_trx.py running?): stop it first"
    exit 2
fi

echo "[listen] every beacon to a JSON lines file, then exit at --listen"
start_sat listen --beacon-s 1 --beacon-frames 2
./bin/pvdx_ground --mode listen --listen 4 --out "$OUT/listen" --json "$OUT/listen.json" > "$OUT/listen.out" 2> "$OUT/listen.err"
rc=$?
stop_sat
n=$(wc -l < "$OUT/listen/beacons.jsonl" | tr -d ' ')
check "[ $rc -eq 0 ]" "exit 0"
check "[ $n -ge 4 ]" "beacons.jsonl has $n lines (at least 4)"
check "[ \"\$(json $OUT/listen.json 'd[\"stats\"][\"beacons\"]')\" = $n ]" "JSON beacon count matches the file"
check "python3 -c 'import json,sys; [json.loads(l)[\"hex\"] for l in open(sys.argv[1])]' $OUT/listen/beacons.jsonl" \
    "every line is JSON with hex"
check "grep -q 'telemetry beacon: 64 octets.*data 01203f' $OUT/listen/ground.log" "ground.log has the beacon data"

echo "[listen] SIGTERM ends it and the JSON is still written"
start_sat sigterm --beacon-s 1
./bin/pvdx_ground --mode listen --out "$OUT/sigterm" --json "$OUT/sigterm.json" > "$OUT/sigterm.out" 2> "$OUT/sigterm.err" &
G=$!
sleep 2
kill -TERM $G
wait $G
rc=$?
stop_sat
check "[ $rc -eq 0 ]" "exit 0 after SIGTERM"
check "[ \"\$(json $OUT/sigterm.json 'd[\"interrupted\"]')\" = True ]" "JSON says interrupted"

echo "[full] built uplink, SEND_PHOTO 1, over a lossy link"
start_sat lossy --loss 0.05 --corrupt 0.05 --beacon-s 0 --seed 7
./bin/pvdx_ground --photos 1 --timeout 120 --out "$OUT/lossy" --json "$OUT/lossy.json" > "$OUT/lossy.out" 2> "$OUT/lossy.err"
rc=$?
stop_sat
check "[ $rc -eq 0 ]" "exit 0"
check "[ \"\$(json $OUT/lossy.json 'd[\"link\"][\"established\"]')\" = True ]" "JSON: link established"
check "[ \"\$(json $OUT/lossy.json 'd[\"uplink\"][\"delivery\"]')\" = complete ]" "JSON: uplink delivery complete"
f=$(json "$OUT/lossy.json" 'd["received"][0]["path"]')
check "cmp -s '$f' '$OUT/sat_lossy/photo.bin'" "received photo is identical to what the satellite sent"
check "grep -q 'loss 0.050' $OUT/sat_lossy.err && grep -q 'lost' $OUT/sat_lossy.err" "the simulated link dropped frames"

echo "[full] pvdx_ground's own simulated loss (--drop-rate, --corrupt-rate), lossless satellite"
start_sat groundloss --beacon-s 0
# 240 s: each lost EOF or ACK costs CFDP_ACK_TIMEOUT_S (20 s) on a half-duplex link, so 120 s ran out in about half of
# the runs while the transfer was still recovering
./bin/pvdx_ground --photos 1 --timeout 240 --drop-rate 0.1 --corrupt-rate 0.05 --loss-seed 11 --out "$OUT/groundloss" \
    --json "$OUT/groundloss.json" > "$OUT/groundloss.out" 2> "$OUT/groundloss.err"
rc=$?
stop_sat
check "[ $rc -eq 0 ]" "exit 0"
check "[ \"\$(json $OUT/groundloss.json 'd[\"uplink\"][\"delivery\"]')\" = complete ]" "JSON: uplink delivery complete"
f=$(json "$OUT/groundloss.json" 'd["received"][0]["path"]')
check "cmp -s '$f' '$OUT/sat_groundloss/photo.bin'" "received photo is identical to what the satellite sent"
check "[ \"\$(json $OUT/groundloss.json 'd[\"stats\"][\"sim_uplink_dropped\"] > 0 and d[\"stats\"][\"sim_downlink_dropped\"] > 0')\" = True ]" \
    "JSON: frames dropped both ways"
check "[ \"\$(json $OUT/groundloss.json 'd[\"stats\"][\"sim_uplink_corrupted\"] + d[\"stats\"][\"sim_downlink_corrupted\"] > 0')\" = True ]" \
    "JSON: frames corrupted"

echo "[full] uplink only: the satellite gets the ground's last ACK(Finished) before pvdx_ground exits"
start_sat ack --beacon-s 0 --loss 0.05 --seed 3
./bin/pvdx_ground --photos 0 --timeout 60 --out "$OUT/ack" --json "$OUT/ack.json" > "$OUT/ack.out" 2> "$OUT/ack.err"
rc=$?
sleep 2
stop_sat
check "[ $rc -eq 0 ]" "exit 0"
check "grep -q 'uplink file: 1 commands (SET_UNIX_TIME)' $OUT/sat_ack.err" \
    "the satellite's receive finished (it had the ACK(Finished)) and it parsed the file"
check "! grep -q 'uplink receive failed' $OUT/sat_ack.err" "no failed receive on the satellite"
check "[ \"\$(json $OUT/ack.json 'd[\"uplink\"][\"done_unix\"] > 0')\" = True ]" "JSON: uplink done time"

echo "[full] --uplink-file as is, --receive for SEND_PHOTO 1 + SEND_IV_CURVE"
python3 - "$OUT/cmds.bin" <<'EOF'
import struct, sys, time
# The uplink file layout of uplink_parse.h, built here independently of pvdx_ground's builder:
# callsign (6), message size (4), command count (2), timestamp (4), then per command its type (2),
# data size (4) and data. SET_UNIX_TIME, SEND_PHOTO 1, SEND_IV_CURVE (1 octet).
cmds = [(9, struct.pack(">I", int(time.time()))), (7, struct.pack(">i", 1)), (3, b"\x00")]
body = b"".join(struct.pack(">HI", t, len(d)) + d for t, d in cmds)
pre = b"AC1VL " + struct.pack(">IHI", len(body), len(cmds), int(time.time()))
open(sys.argv[1], "wb").write(pre + body)
EOF
start_sat file --beacon-s 0
./bin/pvdx_ground --uplink-file "$OUT/cmds.bin" --receive 2 --timeout 60 --out "$OUT/file" --json "$OUT/file.json" \
    > "$OUT/file.out" 2> "$OUT/file.err"
rc=$?
stop_sat
check "[ $rc -eq 0 ]" "exit 0"
check "grep -q 'uplink file: 3 commands (SET_UNIX_TIME, SEND_PHOTO, SEND_IV_CURVE)' $OUT/sat_file.err" \
    "the satellite parsed all 3 commands"
check "[ \"\$(json $OUT/file.json 'len(d[\"received\"])')\" = 2 ]" "JSON: 2 files received"
check "[ \"\$(json $OUT/file.json 'd[\"received\"][1][\"octets\"]')\" = 600 ]" "JSON: second file is the 600-octet IV curve"

echo "[full] a command file the satellite would refuse is not sent"
printf 'PVDXGS0000000000garbage' > "$OUT/bad.bin"
./bin/pvdx_ground --uplink-file "$OUT/bad.bin" --out "$OUT/bad" > "$OUT/bad.out" 2> "$OUT/bad.err"
rc=$?
check "[ $rc -eq 2 ]" "exit 2"
check "grep -q 'would be refused' $OUT/bad.err" "says why"
./bin/pvdx_ground --uplink-file "$OUT/cmds.bin" --photos 1 --out "$OUT/bad2" > /dev/null 2>&1
check "[ \$? -eq 2 ]" "--uplink-file with --photos is refused"

echo "[full] --pass-s ends a run with no satellite at the deadline, with the JSON"
start=$(date +%s)
./bin/pvdx_ground --pass-s 3 --out "$OUT/deadline" --json "$OUT/deadline.json" > "$OUT/deadline.out" 2> "$OUT/deadline.err"
rc=$?
took=$(($(date +%s) - start))
check "[ $rc -eq 1 ]" "exit 1"
check "[ $took -le 6 ]" "ended in $took s (deadline 3 s)"
check "[ \"\$(json $OUT/deadline.json 'd[\"deadline_passed\"]')\" = True ]" "JSON: deadline_passed"
check "[ \"\$(json $OUT/deadline.json 'd[\"link\"][\"established\"]')\" = False ]" "JSON: no link"

if [ $FAILS -eq 0 ]; then
    echo "GROUND CLI TEST PASSED (files in $OUT)"
    exit 0
fi
echo "GROUND CLI TEST FAILED: $FAILS checks (files in $OUT)"
exit 1

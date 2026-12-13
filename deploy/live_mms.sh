#!/bin/bash
# Talk to the relay like a real relay: an IEC 61850 client on the Linux host
# connects to gt-ied (the relay's MMS server) on the QNX target, browses the
# model, reads the breaker position and the settings, enables a report, and
# receives the trip report when a fault is applied through /dev/gridtrip/plant.
#
# Usage: deploy/live_mms.sh <ip> [label]
#   The target must run the stack with the MMS server:
#     GT_MMS=1 GT_PLANT_ARGS=-s deploy/start.sh <ip>      (or deploy/start-secure.sh)
#   GT_MMS_PORT   TCP port of gt-ied (default 102)
#   GT_FAULT      the fault to apply (default "fault 3PH 0.2 0 0 temp", an instant 50 trip)
#   GT_WAIT_S     how long the client listens for reports (default 8)
#   GT_MMS_HOST   where the client connects (default the target ip); with only ssh open, forward
#                 a port first (ssh -L 10102:127.0.0.1:102 root@<ip>) and use GT_MMS_HOST=127.0.0.1 GT_MMS_PORT=10102
#   GT_OUT_DIR    evidence directory (default evidence/live); GT_TIMING_NOTE replaces the json timing note
#   GT_IEC61850_LINUX  a libiec61850 v1.6.2.1 source tree with a Linux build in build-linux;
#                 default third_party/libiec61850-linux, fetched and built here if missing
# Writes evidence/live/<date>-<label>.txt (the full transcript) and .json (the summary).
set -euo pipefail
IP="${1:-}"; LABEL="${2:-mms}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
source "$ROOT/deploy/common.sh"
need_ip "[label]"
PORT="${GT_MMS_PORT:-102}"; MHOST="${GT_MMS_HOST:-$IP}"
FAULT="${GT_FAULT:-fault 3PH 0.2 0 0 temp}"
WAIT_S="${GT_WAIT_S:-8}"
LIB="${GT_IEC61850_LINUX:-$ROOT/third_party/libiec61850-linux}"
BIN="$ROOT/build/linux-mms"

# --- the client side: libiec61850 for Linux, its mms_utility example, and gt_mms_client
if [ ! -f "$LIB/build-linux/src/libiec61850.a" ]; then
  [ -d "$LIB/.git" ] || git clone --quiet --depth 1 --branch v1.6.2.1 https://github.com/mz-automation/libiec61850.git "$LIB"
  cmake -S "$LIB" -B "$LIB/build-linux" -G Ninja -DBUILD_EXAMPLES=ON -DCMAKE_BUILD_TYPE=Release >/dev/null
  cmake --build "$LIB/build-linux" >/dev/null
fi
mkdir -p "$BIN"
B="$LIB/build-linux"
cc -O2 -Wall -o "$BIN/gt_mms_client" "$ROOT/tools/gt_mms_client.c" \
  -I"$LIB/src/iec61850/inc" -I"$LIB/src/mms/inc" -I"$LIB/src/common/inc" -I"$LIB/hal/inc" \
  -I"$B/config" -I"$LIB/src/logging" "$B/src/libiec61850.a" "$B/hal/libhal.a" -lpthread -lm
MMSU="$B/examples/mms_utility/mms_utility"

DATE="$(date -u +%Y-%m-%d)"
ODIR="${GT_OUT_DIR:-$ROOT/evidence/live}"
OUT="$ODIR/$DATE-$LABEL.txt"
JSON="$ODIR/$DATE-$LABEL.json"
CL="$(mktemp)"
mkdir -p "$ODIR"
{
echo "# GridTrip: an IEC 61850 client talks to the relay over MMS"
echo "# $(date -u +%Y-%m-%dT%H:%M:%SZ)  client: $(uname -srm) (libiec61850 v1.6.2.1 for Linux)  target: $IP, MMS at $MHOST:$PORT"
echo
echo "## target"
qnx "uname -a; echo; pidin -F '%N %b %p %J' | grep 'gt-'; echo; pidin -f an_ | grep 'gt-' || true; echo; cat /dev/gridtrip/breaker | head -c 200; echo"
echo
echo "## mms_utility (libiec61850's own example program): identity and MMS domains"
"$MMSU" -h "$MHOST" -p "$PORT" -i -d 2>&1
echo
echo "## mms_utility: read XCBR1\$ST\$Pos (the breaker position, an MMS structure: stVal, q, t, ctlModel)"
"$MMSU" -h "$MHOST" -p "$PORT" -a GTRELAY01LD0 -r 'XCBR1$ST$Pos' 2>&1
echo
echo "## gt_mms_client (tools/gt_mms_client.c): browse, read, write attempt, enable the report, wait for the trip"
} > "$OUT"
cat "$OUT"

stdbuf -oL "$BIN/gt_mms_client" -h "$MHOST" -p "$PORT" -w "$WAIT_S" > "$CL" 2>&1 &
CPID=$!
for i in $(seq 1 100); do grep -q '^READY' "$CL" && break; kill -0 $CPID 2>/dev/null || break; sleep 0.1; done
grep -q '^READY' "$CL" || { cat "$CL"; echo "the client did not get ready" >&2; exit 1; }
T_FAULT_MS="$(date +%s%3N)"; T_FAULT="$(date -u +%H:%M:%S.%3N)"
qnx "echo '$FAULT' > /dev/gridtrip/plant" && echo "FAULT $T_FAULT UTC (client clock)  applied on the target over ssh: echo '$FAULT' > /dev/gridtrip/plant" >> "$CL.fault"
wait $CPID && CRC=0 || CRC=$?
# put the fault line where it happened: right after READY
awk -v f="$(cat "$CL.fault")" '{print} /^READY/{print f}' "$CL" >> "$OUT"
{
echo
echo "## relay and breaker as their QNX resource managers report it"
qnx "cat /dev/gridtrip/relay" | python3 -c 'import json,sys; d=json.load(sys.stdin); print(json.dumps({k:d[k] for k in ("trip","ar_state","trips","last_trip")}))'
qnx "cat /dev/gridtrip/breaker" | python3 -c 'import json,sys; d=json.load(sys.stdin); print(json.dumps({k:d[k] for k in ("own_closed","up_closed","ops")}))'
echo "client exit status $CRC"
} >> "$OUT"
sed -n '/^READY/,$p' "$OUT"

python3 - "$OUT" "$JSON" "$MHOST" "$PORT" "$FAULT" "$DATE" "$LABEL" "$T_FAULT_MS" "${GT_TIMING_NOTE:-}" "${ODIR#$ROOT/}" <<'PY'
import json, re, sys
out, js, ip, port, fault, date, label, tf, note, odir = sys.argv[1:]
tf = int(tf)
t = open(out).read()
m = re.search(r'^SUMMARY (\{.*\})$', t, re.M)
s = json.loads(m.group(1)) if m else {}
relay = brk = None
lines = t.splitlines()
for i, l in enumerate(lines):
    try:
        if l.startswith('{"trip"'): relay = json.loads(l)
        if l.startswith('{"own_closed"'): brk = json.loads(l)
    except ValueError:
        pass
res = {
  "date": date, "label": label, "target": f"{ip}:{port}", "fault": fault,
  "what": "An IEC 61850 client (libiec61850 v1.6.2.1 built for Linux) connects over MMS to gt-ied on QNX 8.0, browses the relay, reads the breaker position and settings, enables the unbuffered report EventsRCB01 and receives the trip report.",
  "client": s,
  "mms_utility_identity": "vendor:\tGridTrip" in t,
  "fault_to_op_report_ms": s["op_report_epoch_ms"] - tf if s.get("op_report_epoch_ms", -1) > 0 else None,
  "fault_to_open_report_ms": s["open_report_epoch_ms"] - tf if s.get("open_report_epoch_ms", -1) > 0 else None,
  "timing_note": note or "fault command sent over ssh to report received, both on the client clock, through QEMU: emulated, and it includes the relay's own operate time",
  "relay_after": relay, "breaker_after": brk,
  "pass": bool(s.get("op_reported") and s.get("breaker_open_reported") and s.get("write_refused")),
  "transcript": odir + "/" + out.rsplit("/", 1)[-1],
}
json.dump(res, open(js, "w"), indent=1)
print(json.dumps(res, indent=1))
PY
rm -f "$CL" "$CL.fault"

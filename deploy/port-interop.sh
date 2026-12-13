#!/bin/bash
# Interop across the wire: libiec61850 clients built for Linux on the host talk to
# example servers running on QNX, over the bridge to the QNX network stack (not loopback).
# Same rule style as deploy/port-matrix.sh: the rules below were written before the run.
#
# Usage: deploy/port-interop.sh <target-ip> [arch]
# Env:   GT_UPSTREAM_DIR  tree with build-qnx-<arch> (port/build.sh) and build-linux
#                         (cmake -S . -B build-linux -DBUILD_EXAMPLES=ON on the host)
#        GT_INTEROP_OUT   raw logs and results (default evidence/port/interop-raw)
set -uo pipefail
IP="${1:?usage: deploy/port-interop.sh <target-ip> [arch]}"
ARCH="${2:-x86_64}"
HERE="$(cd "$(dirname "$0")" && pwd)"
SRC="${GT_UPSTREAM_DIR:-$HERE/../third_party/libiec61850}"
OUT="${GT_INTEROP_OUT:-$HERE/../evidence/port/interop-raw}"
QB="$SRC/build-qnx-$ARCH/examples"
LB="$SRC/build-linux/examples"
source "${QNX_SDP:-$HOME/qnx800}/qnxsdp-env.sh" >/dev/null
STRIP=ntox86_64-strip; [ "$ARCH" = aarch64le ] && STRIP=ntoaarch64-strip
SSHO=(-q -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o BatchMode=yes -o ConnectTimeout=8)
T=/tmp/gtx
rm -rf "$OUT"; mkdir -p "$OUT/bin"
: > "$OUT/checks.tsv"
tq() { timeout 60 ssh -n "${SSHO[@]}" root@"$IP" "$@"; }   # -n: never read the runner's stdin
SPID=""; SPROG=""

server() {   # server <case> <qnx binary path under examples/> [extra setup command]
  local bin; bin="$(basename "$2")"
  "$STRIP" -o "$OUT/bin/$bin" "$QB/$2"
  tq "rm -rf $T; mkdir -p $T" && scp "${SSHO[@]}" "$OUT/bin/$bin" root@"$IP":$T/ >/dev/null && tq "chmod 755 $T/$bin"
  [ -n "${3:-}" ] && tq "$3"
  ssh -tt "${SSHO[@]}" root@"$IP" "cd $T && exec ./$bin" > "$OUT/$1.qnx-server.log" 2>&1 < /dev/null &
  SPID=$!; SPROG=$bin; sleep 2
}
stop_server() {
  tq "slay -s SIGINT -f $SPROG" >/dev/null 2>&1; sleep 1.5
  tq "slay -s KILL -f $SPROG" >/dev/null 2>&1; kill "$SPID" 2>/dev/null; wait "$SPID" 2>/dev/null
}
client() {   # client <log> <seconds> <linux binary path under examples/> <args...>
  local log="$1" secs="$2" bin="$3"; shift 3
  ( cd "$OUT" && timeout -s INT "$secs" stdbuf -oL "$LB/$bin" "$@" ) > "$OUT/$log.log" 2>&1
}
rule() {     # rule <name> <log> has|hasre|lacks <pattern>
  local ok=0 f="$OUT/$2.log"
  case "$3" in
    has) grep -qF -- "$4" "$f" 2>/dev/null && ok=1 ;;
    hasre) grep -qE -- "$4" "$f" 2>/dev/null && ok=1 ;;
    lacks) [ -f "$f" ] && ! grep -qF -- "$4" "$f" && ok=1 ;;
  esac
  printf '%s\t%s\t%s\t%s\t%s\n' "$1" "$2" "$3" "$4" "$ok" >> "$OUT/checks.tsv"
}

# I1: QNX basic_io server, Linux client_example1 (read, write, data set, report, GI)
server i1 server_example_basic_io/server_example_basic_io
client i1.linux-client1 20 iec61850_client_example1/iec61850_client_example1 "$IP"
stop_server
rule "Linux client_example1 to QNX server_example_basic_io" i1.linux-client1 has "Connected"
rule "Linux client_example1 to QNX server_example_basic_io" i1.linux-client1 has "read float value: "
rule "Linux client_example1 to QNX server_example_basic_io" i1.linux-client1 has "received report for simpleIOGenericIO/LLN0.RP.EventsRCB01"
rule "Linux client_example1 to QNX server_example_basic_io" i1.linux-client1 lacks "Failed to connect"
rule "Linux client_example1 to QNX server_example_basic_io" i1.qnx-server hasre "Connection opened"

# I2: QNX control server, Linux control client (direct, SBO, enhanced security)
server i2 server_example_control/server_example_control
client i2.linux-control 30 iec61850_client_example_control/client_example_control "$IP"
stop_server
for o in SPCSO1 SPCSO2 SPCSO3 SPCSO4 SPCSO9; do
  rule "Linux client_example_control to QNX server_example_control" i2.linux-control has "simpleIOGenericIO/GGIO1.$o operated successfully"
done
rule "Linux client_example_control to QNX server_example_control" i2.linux-control has "Received CommandTermination+."
rule "Linux client_example_control to QNX server_example_control" i2.qnx-server has "control handler called"

# I3: QNX file server, Linux file-tool: directory and download across the wire
server i3 server_example_files/server_example_files "mkdir -p $T/vmd-filestore && printf 'test\n' > $T/vmd-filestore/test"
client i3.linux-dir 15 iec61850_client_example_files/file-tool -h "$IP" dir
client i3.linux-get 15 iec61850_client_example_files/file-tool -h "$IP" get test
stop_server
rule "Linux file-tool to QNX server_example_files" i3.linux-dir hasre "^test 5"
rule "Linux file-tool to QNX server_example_files" i3.linux-get has "received 5 bytes"
rule "Linux file-tool to QNX server_example_files" i3.linux-get lacks "Failed to get file"

# I4: QNX simple server, Linux mms_utility: identify, domains, directory
server i4 server_example_simple/server_example_simple
client i4.linux-mms 15 mms_utility/mms_utility -h "$IP" -i -d -t SampleIEDDevice1
stop_server
rule "Linux mms_utility to QNX server_example_simple" i4.linux-mms has "MMS connected."
rule "Linux mms_utility to QNX server_example_simple" i4.linux-mms has "MMS domain variables for domain SampleIEDDevice1"
tq "rm -rf $T"

python3 - "$OUT" <<'PY'
import sys, csv, collections, json
out = sys.argv[1]
by = collections.OrderedDict()
for name, log, kind, pat, ok in csv.reader(open(out + "/checks.tsv"), delimiter="\t", quoting=csv.QUOTE_NONE):
    by.setdefault(name, []).append((log, kind, pat, ok == "1"))
res = []
for name, rs in by.items():
    ok = all(r[3] for r in rs)
    res.append({"pair": name, "pass": ok, "rules": len(rs), "rules_held": sum(r[3] for r in rs)})
    print("%-60s %s  %d/%d rules" % (name, "PASS" if ok else "FAIL", sum(r[3] for r in rs), len(rs)))
    for r in rs:
        if not r[3]:
            print("    rule not held: %s %s %r" % r[:3])
n = sum(r["pass"] for r in res)
json.dump({"pairs": len(res), "pairs_pass": n, "results": res}, open(out + "/summary.json", "w"), indent=1)
print("\n%d of %d Linux client to QNX server pairs pass across the bridge" % (n, len(res)))
PY

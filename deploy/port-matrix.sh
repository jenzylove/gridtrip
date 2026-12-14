#!/bin/bash
# Port coverage matrix: run every libiec61850 example that port/build.sh built for QNX
# on a QNX target, each one beside a partner that exercises it, and judge it only by
# its own printed output against the rule written in this file before the run.
#
# Usage: deploy/port-matrix.sh <target-ip> [arch] [interface]
#   arch       x86_64 (default) or aarch64le, must match the target
#   interface  the target's Ethernet interface for GOOSE and SV (default vtnet0)
# Needs: root ssh to the target with a key, the QNX SDP for strip, python3.
# Env:   GT_SSH_KEY       ssh key for root on the target (default: ssh's own choice)
#        GT_UPSTREAM_DIR  libiec61850 tree built by port/build.sh (default third_party/libiec61850)
#        GT_MATRIX_OUT    where raw logs and results go (default evidence/port/raw)
#
# How a case runs: the example binaries are copied to /tmp/gtx on the target (the
# examples are static, about 0.6 MB each, so only the case's binaries are staged).
# Each program runs in its own ssh session with a pty, so its output is line buffered
# and lands in a host log as it is printed. Programs that run until stopped get
# SIGINT (their own clean exit path), then SIGKILL if still alive.
#
# How a case is judged: every rule names one example, one log and one pattern:
#   has    the log must contain this fixed text
#   hasre  the log must match this extended regex
#   lacks  the log must not contain this fixed text
#   nocore added for every example in a case: it left no core file on the target
#          (a crash once filled the target's disk and hid itself as other failures)
# An example passes when every rule written for it holds. An example with no rule,
# or whose case did not run, fails. Nothing else decides the verdict.
set -uo pipefail

IP="${1:?usage: deploy/port-matrix.sh <target-ip> [arch] [interface]}"
ARCH="${2:-x86_64}"
IFC="${3:-vtnet0}"
HERE="$(cd "$(dirname "$0")" && pwd)"
SRC="${GT_UPSTREAM_DIR:-$HERE/../third_party/libiec61850}"
BUILD="$SRC/build-qnx-$ARCH"
OUT="${GT_MATRIX_OUT:-$HERE/../evidence/port/raw}"
source "${QNX_SDP:-$HOME/qnx800}/qnxsdp-env.sh" >/dev/null
case "$ARCH" in
  x86_64) STRIP=ntox86_64-strip ;;
  aarch64le) STRIP=ntoaarch64-strip ;;
  *) echo "unknown arch $ARCH"; exit 2 ;;
esac
SSHO=(-q -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o BatchMode=yes -o ConnectTimeout=8)
if [ -n "${GT_SSH_KEY:-}" ]; then SSHO+=(-i "$GT_SSH_KEY"); fi   # e.g. the key of a cloud QNX instance
T=/tmp/gtx

[ -d "$BUILD/examples" ] || { echo "no build at $BUILD, run port/build.sh $ARCH first"; exit 2; }
rm -rf "$OUT"; mkdir -p "$OUT/bin"
for f in $(find "$BUILD/examples" -type f -perm -u+x ! -name '*.so*'); do
  "$STRIP" -o "$OUT/bin/$(basename "$f")" "$f"
done
ls "$OUT/bin" | sort > "$OUT/examples.txt"
CHECKS="$OUT/checks.tsv"; : > "$CHECKS"
PARTNERS="$OUT/partners.tsv"; : > "$PARTNERS"
CASE=""; RULES=(); HOSTPIDS=(); PROGS=(); STAGED=()

tq() { timeout 60 ssh -n "${SSHO[@]}" root@"$IP" "$@"; }   # -n: never read the runner's stdin

# stage <binary>...: fresh /tmp/gtx on the target holding just these binaries.
# Old core files of these binaries are removed so a crash in this case shows up.
DUMPS="${GT_DUMPDIR:-/var/dumper}"
stage() {
  STAGED=("$@")
  tq "rm -rf $T; mkdir -p $T; for b in $*; do rm -f $DUMPS/\$b.core; done" || return 1
  local f files=()
  for f in "$@"; do files+=("$OUT/bin/$f"); done
  scp "${SSHO[@]}" "${files[@]}" root@"$IP":$T/ >/dev/null && tq "chmod 755 $T/*"
}

begin() { CASE="$1"; RULES=(); HOSTPIDS=(); PROGS=(); mkdir -p "$OUT/cases/$CASE"; echo "== $CASE"; }
log() { echo "$OUT/cases/$CASE/$1.log"; }

# start <name> <command...>: run on the target in the background, output to <name>.log
start() {
  local name="$1"; shift
  local prog; prog="$(basename "${1%% *}")"
  local cmd="exec $*"
  [[ "$*" == *";"* ]] && cmd="$*"   # a trailing status echo needs the shell to stay
  ssh -tt "${SSHO[@]}" root@"$IP" "cd $T && $cmd" > "$(log "$name")" 2>&1 < /dev/null &
  HOSTPIDS+=($!); PROGS+=("$prog")
}

# run <name> <seconds> <command...>: run to its own end, or stop it after <seconds>
run() {
  local name="$1" secs="$2"; shift 2
  start "$name" "$@"
  local pid=${HOSTPIDS[-1]} prog=${PROGS[-1]} i
  for ((i = 0; i < secs * 10; i++)); do kill -0 "$pid" 2>/dev/null || break; sleep 0.1; done
  if kill -0 "$pid" 2>/dev/null; then
    echo "[matrix: stopped after ${secs}s with SIGINT]" >> "$(log "$name").ctl"
    tq "slay -s SIGINT -f $prog" >/dev/null 2>&1; sleep 1.5
    tq "slay -s KILL -f $prog" >/dev/null 2>&1; sleep 0.3
    kill "$pid" 2>/dev/null
  fi
  wait "$pid" 2>/dev/null
}

stopall() {
  local p
  for p in "${PROGS[@]}"; do tq "slay -s SIGINT -f $p" >/dev/null 2>&1; done
  sleep 1.5
  for p in "${PROGS[@]}"; do tq "slay -s KILL -f $p" >/dev/null 2>&1; done
  sleep 0.3
  for p in "${HOSTPIDS[@]}"; do kill "$p" 2>/dev/null; wait "$p" 2>/dev/null; done
}

# rule <example> <log name> has|hasre|lacks <pattern>
rule() { RULES+=("$1"$'\t'"$2"$'\t'"$3"$'\t'"$4"); }
partner() { printf '%s\t%s\t%s\n' "$1" "$CASE" "$2" >> "$PARTNERS"; }

judge() {
  local r ex name kind pat f ok b
  # every staged binary that has rules in this case must also leave no core file
  local cores; cores="$(tq "ls $DUMPS" 2>/dev/null)"
  for b in "${STAGED[@]}"; do
    printf '%s\n' "${RULES[@]}" | cut -f1 | grep -qx -- "$b" || continue
    ok=1; grep -qx -- "$b.core" <<< "$cores" && ok=0
    printf '%s\t%s\t%s\t%s\t%s\t%s\n' "$b" "$CASE" "target" "nocore" "$DUMPS/$b.core" "$ok" >> "$CHECKS"
    [ $ok = 0 ] && tq "rm -f $DUMPS/$b.core"
  done
  for r in "${RULES[@]}"; do
    IFS=$'\t' read -r ex name kind pat <<< "$r"
    f="$(log "$name")"; ok=0
    if [ -f "$f" ]; then
      tr -d '\r' < "$f" > "$f.txt"
      case "$kind" in
        has) grep -qF -- "$pat" "$f.txt" && ok=1 ;;
        hasre) grep -qE -- "$pat" "$f.txt" && ok=1 ;;
        lacks) grep -qF -- "$pat" "$f.txt" || ok=1 ;;
      esac
    fi
    printf '%s\t%s\t%s\t%s\t%s\t%s\n' "$ex" "$CASE" "$name" "$kind" "$pat" "$ok" >> "$CHECKS"
  done
}

# the generic MMS partner: identify, list domains, list one domain, read its first variable
mms_probe() {   # mms_probe <example> <logical device>
  local ex="$1" ld="$2"
  partner "$ex" "mms_utility over loopback TCP 102: identify, domain list, domain directory of $ld, read of its first variable"
  rule "$ex" probe has "MMS connected."
  rule "$ex" probe has "Server identity:"
  rule "$ex" probe hasre "(^|[[:space:]])${ld}([[:space:]]|\$)"
  rule "$ex" probe has "MMS domain variables for domain $ld"
  rule "$ex" probe lacks "MMS connect failed"
  rule "$ex" probe lacks "Failed to read domain directory"
  rule "$ex" probe lacks "Reading server identity failed"
  rule "$ex" read has "Read SUCCESS"
  rule "$ex" read lacks "Reading variable failed"
  rule "$ex" server lacks "Starting server failed"
  run probe 15 ./mms_utility -h localhost -i -d -t "$ld"
  local first
  first="$(tr -d '\r' < "$(log probe)" | awk -v d="MMS domain variables for domain $ld" '$0==d{f=1;next} f&&/^  [^ ]/{print $1; exit}')"
  echo "first variable of $ld: ${first:-none}" > "$(log read).ctl"
  run read 15 ./mms_utility -h localhost -a "$ld" -r "'${first:-none}'"
}

server_mms_case() {   # server_mms_case <binary> <logical device> [extra files staged by caller]
  begin "$1"
  stage "$1" mms_utility
  start server ./"$1"
  sleep 2
  mms_probe "$1" "$2"
  stopall; judge
}

###########################################################################
# Cases. The rules come first in each case; they were written from the example
# sources before the first run.
###########################################################################

# C1 basic_io server with client_example1: read, write, data set, report, GI
begin basic_io_client1
stage server_example_basic_io iec61850_client_example1
partner server_example_basic_io "iec61850_client_example1 over loopback TCP 102"
partner iec61850_client_example1 "server_example_basic_io over loopback TCP 102"
rule server_example_basic_io server has "Connection opened"
rule server_example_basic_io server has "RCB: EventsRCB01 event:"
rule server_example_basic_io server lacks "Starting server failed"
rule iec61850_client_example1 client has "Connected"
rule iec61850_client_example1 client has "read float value: "
rule iec61850_client_example1 client has "RptEna = "
rule iec61850_client_example1 client has "received report for simpleIOGenericIO/LLN0.RP.EventsRCB01"
rule iec61850_client_example1 client lacks "Failed to connect"
rule iec61850_client_example1 client lacks "Failed to read value"
rule iec61850_client_example1 client lacks "failed to read dataset"
rule iec61850_client_example1 client lacks "report activation failed"
rule iec61850_client_example1 client lacks "Error triggering a GI report"
start server ./server_example_basic_io
sleep 2
run client 20 ./iec61850_client_example1 localhost
stopall; judge

# C2 basic_io with client_example_reporting: buffered report with GI, stopped by SIGINT
begin basic_io_reporting
stage server_example_basic_io iec61850_client_example_reporting
partner iec61850_client_example_reporting "server_example_basic_io over loopback TCP 102"
# revised after run 2: the example prints the RCB reference it installed its handler for, without the instance number
rule iec61850_client_example_reporting client has "received report for simpleIOGenericIO/LLN0.RP.EventsRCB with rptId"
rule iec61850_client_example_reporting client has "(included for reason"
rule iec61850_client_example_reporting client lacks "Reading data set directory failed"
rule iec61850_client_example_reporting client lacks "failed to read dataset"
rule iec61850_client_example_reporting client lacks "getRCBValues service error"
rule iec61850_client_example_reporting client lacks "setRCBValues service error"
rule iec61850_client_example_reporting client lacks "Error triggering a GI report"
rule iec61850_client_example_reporting client lacks "Failed to connect"
start server ./server_example_basic_io
sleep 2
run client 5 ./iec61850_client_example_reporting localhost
stopall; judge

# C3 basic_io with client_example4: create a dynamic data set, read it, delete it
begin basic_io_client4
stage server_example_basic_io iec61850_client_example4
partner iec61850_client_example4 "server_example_basic_io over loopback TCP 102"
rule iec61850_client_example4 client hasre "GGIO1\.AnIn1\.mag\.f: -?[0-9]"
# revised after run 2: the example numbers its four lines from 0 (AnIn0 to AnIn3)
rule iec61850_client_example4 client hasre "GGIO1\.AnIn3\.mag\.f: -?[0-9]"
rule iec61850_client_example4 client lacks "Failed to create data set"
rule iec61850_client_example4 client lacks "Failed to read data set"
rule iec61850_client_example4 client lacks "Failed to connect"
start server ./server_example_basic_io
sleep 2
run client 20 ./iec61850_client_example4 localhost
stopall; judge

# C4 basic_io with the async client: directory, reads, variable spec, data set read and write, control
begin basic_io_async
stage server_example_basic_io iec61850_client_async
partner iec61850_client_async "server_example_basic_io over loopback TCP 102"
rule iec61850_client_async client has "LD: simpleIOGenericIO variables:"
rule iec61850_client_async client hasre "simpleIOGenericIO/GGIO1\.AnIn1\.mag\.f: -?[0-9]"
rule iec61850_client_async client has "variable: simpleIOGenericIO/GGIO1.AnIn1 has type"
rule iec61850_client_async client hasre "Data set has [0-9]+ entries"
rule iec61850_client_async client hasre "control: ID: [0-9]+ type: [0-9]+ err: 0 success: 1"
rule iec61850_client_async client lacks "Failed to connect"
rule iec61850_client_async client lacks "read object error"
rule iec61850_client_async client lacks "Failed to read object"
rule iec61850_client_async client lacks "Failed to read data set"
rule iec61850_client_async client lacks "Get server directory error"
rule iec61850_client_async client lacks "Failed to send operate"
start server ./server_example_basic_io
sleep 2
run client 20 ./iec61850_client_async localhost
stopall; judge

# C5 basic_io with the async report control block client
begin basic_io_rcbAsync
stage server_example_basic_io iec61850_client_example_rcbAsync
partner iec61850_client_example_rcbAsync "server_example_basic_io over loopback TCP 102"
# revised after run 2: the example labels its read of AnIn1 with the string "simpleIOGenericIO/GGIO1.AnIn2.mag.f"
rule iec61850_client_example_rcbAsync client hasre "simpleIOGenericIO/GGIO1\.AnIn[12]\.mag\.f: -?[0-9]"
rule iec61850_client_example_rcbAsync client hasre "Data set has [0-9]+ entries"
rule iec61850_client_example_rcbAsync client has "RptEna = "
rule iec61850_client_example_rcbAsync client has "Success triggering a GI report"
# revised after run 2: the example defines a report callback but never installs it, so it cannot print reports;
# the server side shows the RCB enabled (event 4) and the GI it triggered (event 6) instead
rule iec61850_client_example_rcbAsync server has "RCB: EventsRCB01 event: 4"
rule iec61850_client_example_rcbAsync server has "RCB: EventsRCB01 event: 6"
rule iec61850_client_example_rcbAsync client lacks "Failed to connect"
rule iec61850_client_example_rcbAsync client lacks "Failed to read object"
rule iec61850_client_example_rcbAsync client lacks "Failed to read data set"
rule iec61850_client_example_rcbAsync client lacks "Failed to get RCB Values"
rule iec61850_client_example_rcbAsync client lacks "service error"
rule iec61850_client_example_rcbAsync client lacks "Error triggering a GI report"
start server ./server_example_basic_io
sleep 2
run client 8 ./iec61850_client_example_rcbAsync localhost
stopall; judge

# C6 basic_io with mms_utility: the MMS level tool itself
begin basic_io_mms_utility
stage server_example_basic_io mms_utility
partner mms_utility "server_example_basic_io over loopback TCP 102"
rule mms_utility probe has "MMS connected."
rule mms_utility probe has "  vendor:"
rule mms_utility probe hasre "(^|[[:space:]])simpleIOGenericIO([[:space:]]|\$)"
rule mms_utility probe has "MMS domain variables for domain simpleIOGenericIO"
rule mms_utility probe has "  GGIO1"
rule mms_utility read has "Read SUCCESS"
rule mms_utility probe lacks "MMS connect failed"
rule mms_utility read lacks "Reading variable failed"
start server ./server_example_basic_io
sleep 2
run probe 15 ./mms_utility -h localhost -i -d -t simpleIOGenericIO
run read 15 ./mms_utility -h localhost -a simpleIOGenericIO -r "'GGIO1\$MX\$AnIn1\$mag\$f'"
stopall; judge

# C7 control server with the control client: direct, SBO, enhanced security, CommandTermination
begin control
stage server_example_control client_example_control
partner server_example_control "client_example_control over loopback TCP 102"
partner client_example_control "server_example_control over loopback TCP 102"
rule server_example_control server has "control handler called"
rule server_example_control server lacks "Starting server failed"
for o in SPCSO1 SPCSO2 SPCSO3 SPCSO4 SPCSO9; do
  rule client_example_control client has "simpleIOGenericIO/GGIO1.$o operated successfully"
done
rule client_example_control client has "Received CommandTermination+."
rule client_example_control client lacks "failed to operate"
rule client_example_control client lacks "failed to select"
rule client_example_control client lacks "not found in server"
rule client_example_control client lacks "Connection failed"
start server ./server_example_control
sleep 2
run client 30 ./client_example_control localhost
stopall; judge

# C8 simple server, browsed by client_example2
begin simple_client2
stage server_example_simple iec61850_client_example2
partner server_example_simple "iec61850_client_example2 browse over loopback TCP 102"
partner iec61850_client_example2 "server_example_simple over loopback TCP 102"
rule server_example_simple server lacks "Starting server failed"
rule server_example_simple client has "LD: SampleIEDDevice1"
rule iec61850_client_example2 client hasre "^LD: "
rule iec61850_client_example2 client hasre "^  LN: "
rule iec61850_client_example2 client hasre "^    DO: "
rule iec61850_client_example2 client lacks "Failed to read device list"
rule iec61850_client_example2 client lacks "Connection failed!"
start server ./server_example_simple
sleep 2
run client 30 ./iec61850_client_example2 localhost
stopall; judge

# C9 complex array server with the array client
begin complex_array
stage server_example_ca iec61850_client_example_array
partner server_example_ca "iec61850_client_example_array over loopback TCP 102"
partner iec61850_client_example_array "server_example_ca (complex_array) over loopback TCP 102"
rule server_example_ca server lacks "Starting server failed"
rule server_example_ca client lacks "Failed to read array"
rule iec61850_client_example_array client lacks "Failed to read array"
rule iec61850_client_example_array client lacks "Failed to connect"
rule iec61850_client_example_array client has "matrix-exit=0"
start server ./server_example_ca
sleep 2
run client 20 "./iec61850_client_example_array localhost; echo matrix-exit=\$?"
stopall; judge

# C10 GOOSE server: publishes on the interface, its GoCBs driven over MMS, observed over BPF
begin goose_server
stage server_example_goose goose_observer iec61850_client_example_ClientGooseControl iec61850_client_example_ClientGooseControlAsync
partner server_example_goose "goose_observer on $IFC (BPF) and both GoCB clients over loopback TCP 102"
partner goose_observer "server_example_goose publishing on $IFC"
partner iec61850_client_example_ClientGooseControl "server_example_goose over loopback TCP 102"
partner iec61850_client_example_ClientGooseControlAsync "server_example_goose over loopback TCP 102"
rule server_example_goose server has "Using GOOSE interface: $IFC"
rule server_example_goose server has "Access to GoCB: gcbEvents"
rule server_example_goose server lacks "Starting server failed"
rule server_example_goose observer has "goCbRef: simpleIOGenericIO/LLN0\$GO\$gcbEvents"
rule goose_observer observer has "GOOSE event:"
rule goose_observer observer has "vlanTag: found"
rule goose_observer observer hasre "goCbRef: simpleIOGenericIO/LLN0\\\$GO\\\$gcb"
rule goose_observer observer has "message is valid"
rule goose_observer observer lacks "Failed to start GOOSE subscriber"
rule iec61850_client_example_ClientGooseControl gc has "GoEna Value: 1"
rule iec61850_client_example_ClientGooseControl gc has "GoID Value: events"
rule iec61850_client_example_ClientGooseControl gc has "GoDatset Value: simpleIOGenericIO/LLN0\$Events"
rule iec61850_client_example_ClientGooseControl gc lacks "Failed to connect"
rule iec61850_client_example_ClientGooseControlAsync gca has "Access to GoCB"
rule iec61850_client_example_ClientGooseControlAsync gca has "GoID Value: "
rule iec61850_client_example_ClientGooseControlAsync gca lacks "Failed to connect"
rule iec61850_client_example_ClientGooseControlAsync gca lacks "getGoCBValues service error"
rule iec61850_client_example_ClientGooseControlAsync gca lacks "Failed to get GoCV values"
start server ./server_example_goose --ifc "$IFC"
sleep 1
start observer ./goose_observer "$IFC"
sleep 3
run gc 5 ./iec61850_client_example_ClientGooseControl localhost
run gca 5 ./iec61850_client_example_ClientGooseControlAsync localhost
stopall; judge

# C11 GOOSE publisher with the GOOSE subscriber, both on the interface through BPF
begin goose_pubsub
stage goose_publisher_example goose_subscriber_example
partner goose_publisher_example "goose_subscriber_example on $IFC (BPF)"
partner goose_subscriber_example "goose_publisher_example on $IFC (BPF)"
rule goose_publisher_example pub has "Using interface $IFC"
rule goose_publisher_example pub lacks "Failed to create GOOSE publisher"
rule goose_publisher_example sub hasre "stNum: 1 sqNum: [0-9]+"
rule goose_subscriber_example sub has "message is valid"
rule goose_subscriber_example sub has "allData: {1234,19840101000000.000Z,5678}"
rule goose_subscriber_example sub lacks "Failed to start GOOSE subscriber"
start sub ./goose_subscriber_example "$IFC"
sleep 1
run pub 10 ./goose_publisher_example "$IFC"
sleep 0.5
stopall; judge

# C12 SV publisher with the SV subscriber on the interface through BPF
begin sv_pubsub
stage sv_publisher_example sv_subscriber_example
partner sv_publisher_example "sv_subscriber_example on $IFC (BPF)"
partner sv_subscriber_example "sv_publisher_example on $IFC (BPF)"
rule sv_publisher_example pub has "Using interface $IFC"
rule sv_publisher_example sub has "svID=(svpub1)"
rule sv_subscriber_example sub has "svUpdateListener called"
rule sv_subscriber_example sub has "svID=(svpub2)"
rule sv_subscriber_example sub hasre "smpCnt: [0-9]+"
rule sv_subscriber_example sub hasre "DATA\[0\]: [0-9]"
rule sv_subscriber_example sub lacks "Failed to start SV subscriber"
start sub ./sv_subscriber_example "$IFC"
sleep 1
run pub 3 ./sv_publisher_example "$IFC"
sleep 0.5
stopall; judge

# C13 IEC 61850-9-2 LE merging unit: MMS server plus SV stream; sv_client_example over MMS
begin sv_9_2_LE
stage sv_9_2_LE_example sv_subscriber_example iec61850_sv_client_example mms_utility
partner sv_9_2_LE_example "sv_subscriber_example on $IFC (BPF) and mms_utility over loopback TCP 102"
partner iec61850_sv_client_example "sv_9_2_LE_example over loopback TCP 102; no shipped server carries its SVCB simpleIOGenericIO/LLN0.Volt, so the rule is the server's answer to the lookup"
rule sv_9_2_LE_example sub has "svID=(xxxxMUnn01)"
rule sv_9_2_LE_example server lacks "Cannot start SV publisher"
rule sv_9_2_LE_example server lacks "Starting server failed"
rule sv_9_2_LE_example probe hasre "(^|[[:space:]])TEMPLATEMUnn([[:space:]]|\$)"
rule iec61850_sv_client_example svc has "SVCB simpleIOGenericIO/LLN0.Volt does not exist on server!"
rule iec61850_sv_client_example svc lacks "Failed to connect"
start server ./sv_9_2_LE_example "$IFC"
sleep 2
start sub ./sv_subscriber_example "$IFC"
sleep 2
run probe 15 ./mms_utility -h localhost -d
run svc 15 ./iec61850_sv_client_example localhost
stopall; judge

# C14 file services: directory, download, upload (obtainFile), delete; async download
begin files
stage server_example_files iec61850_client_file_async file-tool
tq "mkdir -p $T/vmd-filestore $T/up && printf 'test\n' > $T/vmd-filestore/test && printf 'hello qnx\n' > $T/up/upload.txt"
partner server_example_files "file-tool and iec61850_client_file_async over loopback TCP 102"
partner file-tool "server_example_files over loopback TCP 102: dir, get, set, dir, del, dir"
partner iec61850_client_file_async "server_example_files over loopback TCP 102"
rule server_example_files server has "Connection opened"
rule server_example_files server has "fileAccessHandler: service = "
rule server_example_files server lacks "Starting server failed"
rule file-tool dir1 hasre "^test 5"
rule file-tool get has "received 5 bytes"
rule file-tool get lacks "Failed to get file"
rule file-tool set lacks "Failed to set file"
rule file-tool dir2 has "upload.txt 10"
rule file-tool del lacks "Failed to delete file"
rule file-tool dir3 lacks "upload.txt"
rule file-tool dir3 hasre "^test 5"
rule iec61850_client_file_async async has "Started file download"
rule iec61850_client_file_async async has "Received 5 bytes"
rule iec61850_client_file_async async has "File transfer complete (err:0)"
rule iec61850_client_file_async async lacks "Failed to connect"
start server ./server_example_files
sleep 2
run dir1 15 ./file-tool -h localhost dir
run get 15 ./file-tool -h localhost get test
run set 15 ./file-tool -h localhost set up/upload.txt
run dir2 15 ./file-tool -h localhost dir
run del 15 ./file-tool -h localhost del upload.txt
run dir3 15 ./file-tool -h localhost dir
run async 15 ./iec61850_client_file_async localhost test
stopall; judge

# C15 password authentication: client_example5 with the right password, mms_utility with none
begin password_auth
stage server_example_password_auth iec61850_client_example5 mms_utility
partner server_example_password_auth "iec61850_client_example5 (password user1) and mms_utility (no password, must be refused) over loopback TCP 102"
partner iec61850_client_example5 "server_example_password_auth over loopback TCP 102"
rule server_example_password_auth server has "ACSE Authenticator:"
rule server_example_password_auth server has "client ap-title: 1.2.1200.15.3"
rule server_example_password_auth nopass has "MMS connect failed!"
rule server_example_password_auth server lacks "Starting server failed"
rule iec61850_client_example5 client lacks "Failed to connect"
rule iec61850_client_example5 server has "client ap-title: 1.2.1200.15.3"
start server ./server_example_password_auth
sleep 2
run client 4 ./iec61850_client_example5 localhost
run nopass 15 ./mms_utility -h localhost -d
stopall; judge

# C16 access control server: its access handlers see an MMS client's requests
begin access_control
stage server_example_access_control mms_utility
start server ./server_example_access_control
sleep 2
rule server_example_access_control server has "Get list of logical devices from"
mms_probe server_example_access_control simpleIOGenericIO
stopall; judge

# C17 to C26: servers whose partner is the generic MMS probe
server_mms_case server_example_threadless simpleIOGenericIO
server_mms_case server_example_deadband IED1LD1
server_mms_case server_example_dynamic testmodelSENSORS
server_mms_case server_example_61400_25 WINDWTG
server_mms_case server_example_sg DEMOPROT
server_mms_case server_example_substitution IED1LD1
server_mms_case server_example_write_handler ied1Inverter

begin server_example_service_tracking
stage server_example_service_tracking mms_utility
rule server_example_service_tracking server has "Using GOOSE interface: $IFC"
start server ./server_example_service_tracking "$IFC"
sleep 2
mms_probe server_example_service_tracking simpleIOGenericIO
stopall; judge

begin server_example_config_file
stage server_example_config_file mms_utility
scp "${SSHO[@]}" "$SRC/examples/server_example_config_file/model.cfg" root@"$IP":$T/ >/dev/null
rule server_example_config_file server lacks "Error parsing config file"
rule server_example_config_file server lacks "Error getting"
start server ./server_example_config_file
sleep 2
mms_probe server_example_config_file simpleIOGenericIO
stopall; judge

###########################################################################
# Cases for the examples that only build with the optional upstream
# dependencies (GT_FULL=1 port/build.sh: mbedtls 3.6.0, sqlite). Each runs only
# when its binaries were built. Rules written before their first run.
###########################################################################
# GT_MATRIX_ONLY="<example> ...": skip the optional dependency cases (the ones gated by have: log service,
# TLS, R-GOOSE, R-SV, SNTP) unless all their examples are in the list. The other cases always run.
have() { local b; for b in "$@"; do [ -f "$OUT/bin/$b" ] || return 1
  if [ -n "${GT_MATRIX_ONLY:-}" ]; then case " $GT_MATRIX_ONLY " in *" $b "*) ;; *) return 1 ;; esac; fi; done; }
EX="$SRC/examples"

# C27 log service on sqlite: the server's own startup query, MMS journal read, the log client
if have server_example_logging iec61850_client_example_log mms_utility; then
begin logging
stage server_example_logging iec61850_client_example_log mms_utility
partner server_example_logging "mms_utility journal read and iec61850_client_example_log over loopback TCP 102"
partner iec61850_client_example_log "server_example_logging over loopback TCP 102; its hardcoded LD TestIEDGenericIO is in no shipped server, so the rule is that its log services are answered"
# revised after run 6: that print sits under #if 0 in the example; the journal read below proves the stored entry
rule server_example_logging server lacks "Starting server failed"
rule server_example_logging probe has "MMS journals for domain simpleIOGenericIO"
rule server_example_logging probe has "  LLN0\$EventLog"
rule server_example_logging journal has "EntryID:"
rule iec61850_client_example_log logc lacks "Failed to connect"
rule iec61850_client_example_log logc has "Failed to enable log"
rule iec61850_client_example_log logc has "Read LCB failed!"
start server ./server_example_logging
sleep 2
run probe 15 ./mms_utility -h localhost -t simpleIOGenericIO
run journal 15 ./mms_utility -h localhost -j "'simpleIOGenericIO/LLN0\$EventLog'"
run logc 15 ./iec61850_client_example_log localhost
stopall; judge
fi

# C28 MMS over TLS: the shipped certificates, mutual authentication, port 3782
if have tls_server_example tls_client_example; then
begin tls
stage tls_server_example tls_client_example
scp "${SSHO[@]}" "$EX/tls_server_example/server_CA1_1.key" "$EX/tls_server_example/server_CA1_1.pem" \
  "$EX/tls_server_example/root_CA1.pem" "$EX/tls_server_example/client_CA1_1.pem" \
  "$EX/tls_server_example/client_CA1_2.pem" root@"$IP":$T/ >/dev/null
# the client loads client.key and client.crt; upstream ships them as client_CA1_1.key and .pem
scp "${SSHO[@]}" "$EX/tls_client_example/client_CA1_1.key" root@"$IP":$T/client.key >/dev/null
scp "${SSHO[@]}" "$EX/tls_client_example/client_CA1_1.pem" root@"$IP":$T/client.crt >/dev/null
partner tls_server_example "tls_client_example over loopback TLS (port 3782) with the shipped certificates"
partner tls_client_example "tls_server_example over loopback TLS (port 3782) with the shipped certificates"
rule tls_server_example server has "Connection opened"
rule tls_server_example server lacks "Starting server failed"
rule tls_server_example server lacks "ERROR: Failed to load"
rule tls_server_example server lacks "Failed to load private key"
rule tls_client_example client has "read float value: "
rule tls_client_example client has "RptEna = "
rule tls_client_example client has "received report for simpleIOGenericIO/LLN0.RP.EventsRCB01"
rule tls_client_example client lacks "ERROR: Failed to load"
rule tls_client_example client lacks "Failed to connect"
rule tls_client_example client lacks "failed to read dataset"
rule tls_client_example client lacks "report activation failed"
start server ./tls_server_example
sleep 2
run client 8 ./tls_client_example localhost
stopall; judge
fi

# C29 R-GOOSE (routable GOOSE over UDP, AES-128-GCM): unicast to 127.0.0.1, then the default multicast group
if have r_goose_publisher_example r_goose_subscriber_example; then
begin r_goose
stage r_goose_publisher_example r_goose_subscriber_example
partner r_goose_publisher_example "r_goose_subscriber_example over UDP 102, unicast 127.0.0.1 and multicast 230.0.10.11"
partner r_goose_subscriber_example "r_goose_publisher_example over UDP 102, unicast 127.0.0.1 and multicast 230.0.10.11"
rule r_goose_publisher_example pub_uc has "Using destination address 127.0.0.1"
rule r_goose_publisher_example pub_uc lacks "Error sending message"
rule r_goose_publisher_example pub_mc has "Using destination address 230.0.10.11"
rule r_goose_publisher_example pub_mc lacks "Error sending message"
rule r_goose_subscriber_example recv_uc has "GOOSE event:"
rule r_goose_subscriber_example recv_uc has "message is valid"
rule r_goose_subscriber_example recv_uc has "allData: {1234,"
rule r_goose_subscriber_example recv_mc has "GOOSE event:"
rule r_goose_subscriber_example recv_mc has "message is valid"
rule r_goose_subscriber_example recv_uc lacks "Failed to start GOOSE subscriber"
start recv_uc ./r_goose_subscriber_example
sleep 1
run pub_uc 4 ./r_goose_publisher_example 127.0.0.1
stopall
PROGS=(); HOSTPIDS=()
start recv_mc ./r_goose_subscriber_example
sleep 1
run pub_mc 4 ./r_goose_publisher_example
stopall; judge
fi

# C30 R-SV (routable Sampled Values over UDP multicast 230.0.10.10, AES-128-GCM with key change)
if have r_sv_publisher_example r_sv_subscriber_example; then
begin r_sv
stage r_sv_publisher_example r_sv_subscriber_example
partner r_sv_publisher_example "r_sv_subscriber_example over UDP multicast 230.0.10.10 port 102"
partner r_sv_subscriber_example "r_sv_publisher_example over UDP multicast 230.0.10.10 port 102"
rule r_sv_publisher_example pub lacks "Failed to create SV publisher"
rule r_sv_publisher_example sub has "svID=("
rule r_sv_subscriber_example sub has "Received SV message:"
rule r_sv_subscriber_example sub hasre "smpCnt: [0-9]+"
rule r_sv_subscriber_example sub hasre "DATA\[0\]: [0-9]"
rule r_sv_subscriber_example sub lacks "Failed to start SV subscriber"
start sub ./r_sv_subscriber_example
sleep 1
run pub 4 ./r_sv_publisher_example
sleep 0.5
stopall; judge
fi

# C31 SNTP client against QNX's own ntpd. The example hardcodes server 192.168.178.74,
# so that address is added as an alias on the interface for the run and removed after.
if have sntp_example; then
begin sntp
stage sntp_example
partner sntp_example "QNX ntpd (local clock, stratum 10) on alias 192.168.178.74, UDP 123"
rule sntp_example client has "SNTP: Clock synchronized"
rule sntp_example client lacks "SNTP: Clock not synchronized"
tq "ifconfig $IFC alias 192.168.178.74/32; mkdir -p $T/ntp; printf 'server 127.127.1.0 minpoll 4 maxpoll 4\nfudge 127.127.1.0 stratum 10\ndriftfile $T/ntp/drift\n' > $T/ntp/ntp.conf; ntpd -c $T/ntp/ntp.conf -g" > "$(log ntpd)" 2>&1
# ntpd answers "not synchronized" until it has selected its clock (the * in ntpq); on QNX
# that took 309 s in a timed check on 2026-12-14, so the partner gets up to 450 s
for i in $(seq 1 90); do tq "ntpq -pn" 2>/dev/null | grep -q '^\*127.127.1.0' && break; sleep 5; done
tq "ntpq -pn" >> "$(log ntpd)" 2>&1
run client 40 ./sntp_example
tq "slay -f ntpd; ifconfig $IFC -alias 192.168.178.74" >/dev/null 2>&1
stopall; judge
fi

tq "rm -rf $T"

###########################################################################
# Verdicts
###########################################################################
python3 - "$OUT" "$ARCH" "$IP" <<'PY'
import json, sys, csv, collections
out, arch, ip = sys.argv[1:4]
examples = [l.strip() for l in open(out + "/examples.txt") if l.strip()]
checks = collections.defaultdict(list)
for row in csv.reader(open(out + "/checks.tsv"), delimiter="\t", quoting=csv.QUOTE_NONE):
    ex, case, log, kind, pat, ok = row
    checks[ex].append({"case": case, "log": log, "rule": kind, "pattern": pat, "ok": ok == "1"})
partners = collections.defaultdict(list)
for row in csv.reader(open(out + "/partners.tsv"), delimiter="\t", quoting=csv.QUOTE_NONE):
    partners[row[0]].append(row[2])
res = []
for ex in examples:
    c = checks.get(ex, [])
    ok = bool(c) and all(x["ok"] for x in c)
    res.append({"example": ex, "pass": ok, "partner": "; ".join(partners.get(ex, [])) or "none",
                "rules": len(c), "rules_held": sum(x["ok"] for x in c),
                "failed_rules": [x for x in c if not x["ok"]]})
n = sum(r["pass"] for r in res)
summary = {"arch": arch, "target": ip, "examples_built": len(examples), "examples_pass": n,
           "examples_fail": len(examples) - n, "rules": sum(r["rules"] for r in res),
           "rules_held": sum(r["rules_held"] for r in res), "results": res}
json.dump(summary, open(out + "/summary.json", "w"), indent=1)
for r in res:
    print("%-48s %s  %d/%d rules" % (r["example"], "PASS" if r["pass"] else "FAIL", r["rules_held"], r["rules"]))
    for f in r["failed_rules"]:
        print("    rule not held: [%s] %s %s %r" % (f["case"], f["log"], f["rule"], f["pattern"]))
print("\n%d of %d examples pass on QNX (%s), %d of %d rules held" %
      (n, len(examples), arch, summary["rules_held"], summary["rules"]))
PY

#!/bin/bash
# R-GOOSE and R-SV between two machines, Linux host and QNX target, both directions.
# Not part of the port matrix count. It answers two questions the matrix cannot:
#   1. On one machine the example pairs cannot work: both bind UDP port 102. Across two
#      machines, do the unchanged upstream examples work? (control)
#   2. With proposed-rsession-asdu-length.diff applied, and the R-GOOSE subscriber set to
#      the APPID its publisher sends (check-r-goose-matching-appid.diff), does routable
#      GOOSE and SV work between QNX and Linux? (fixed)
# The subscriber rules are the port matrix's own (deploy/port-matrix.sh C29, C30).
#
# Usage: sudo deploy/port-routable-crosshost.sh <qnx-ip> <host-bridge-ip> <bridge-if>
# Env:   GT_SSH_KEY         key for root on the target
#        GT_CONTROL_DIR     tree with build-linux and build-qnx-x86_64, upstream v1.6.2.1 + port patches
#        GT_FIXED_DIR       the same tree with the two diffs above applied
#        GT_CROSSHOST_OUT   logs and verdicts (default evidence/port/routable-crosshost)
set -uo pipefail
QIP="${1:?usage: port-routable-crosshost.sh <qnx-ip> <host-bridge-ip> <bridge-if>}"
HIP="${2:?host bridge ip}"; BR="${3:?bridge interface}"
HERE="$(cd "$(dirname "$0")" && pwd)"
OUT="${GT_CROSSHOST_OUT:-$HERE/../evidence/port/routable-crosshost}"
rm -rf "$OUT"; mkdir -p "$OUT"
SSHO=(-q -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o BatchMode=yes -o ConnectTimeout=8)
[ -n "${GT_SSH_KEY:-}" ] && SSHO+=(-i "$GT_SSH_KEY")
tq() { timeout 60 ssh -n "${SSHO[@]}" root@"$QIP" "$@"; }
RES="$OUT/results.tsv"; : > "$RES"
# multicast for 230.0.10.0/24 leaves through the bridge for the run, and the route is removed after
ip route add 230.0.10.0/24 dev "$BR" 2>/dev/null; trap 'ip route del 230.0.10.0/24 dev "$BR" 2>/dev/null' EXIT

# judge <label> <log> <pattern>...: every pattern must appear in the subscriber's log
judge() {
  local label="$1" f="$2"; shift 2; local ok=1 miss=""
  for p in "$@"; do grep -aqE -- "$p" "$f" || { ok=0; miss="$miss [$p]"; }; done
  local n; n=$(grep -ac -- "GOOSE event:\|Received SV message:" "$f")
  printf '%s\t%s\t%s\t%s\n' "$label" "$([ $ok = 1 ] && echo PASS || echo FAIL)" "$n" "$miss" >> "$RES"
}
SV_RULES=("Received SV message:" "svID=\(" "smpCnt: [0-9]+" "DATA\[0\]: [0-9]")
GOOSE_RULES=("GOOSE event:" "message is valid" "allData: \{1234,")

for kind in control fixed; do
  if [ "$kind" = control ]; then D="${GT_CONTROL_DIR:?}"; else D="${GT_FIXED_DIR:?}"; fi
  L="$D/build-linux/examples"; Q="$D/build-qnx-x86_64/examples"
  for b in "$L/rsv_subscriber_example/r_sv_subscriber_example" "$L/rsv_publisher_example/r_sv_publisher_example" \
           "$L/r_goose_receiver_example/r_goose_subscriber_example" "$L/r_goose_publisher_example/r_goose_publisher_example" \
           "$Q/rsv_subscriber_example/r_sv_subscriber_example" "$Q/rsv_publisher_example/r_sv_publisher_example" \
           "$Q/r_goose_receiver_example/r_goose_subscriber_example" "$Q/r_goose_publisher_example/r_goose_publisher_example"; do
    [ -x "$b" ] || { echo "missing $b, build it first"; exit 2; }
  done
  tq "rm -rf /tmp/gtrx; mkdir -p /tmp/gtrx"
  scp "${SSHO[@]}" "$Q/r_goose_publisher_example/r_goose_publisher_example" "$Q/r_goose_receiver_example/r_goose_subscriber_example" \
    "$Q/rsv_publisher_example/r_sv_publisher_example" "$Q/rsv_subscriber_example/r_sv_subscriber_example" root@"$QIP":/tmp/gtrx/ >/dev/null

  # R-SV, QNX publishes to 230.0.10.10, Linux subscribes
  f="$OUT/$kind.rsv.qnx-to-linux.log"
  timeout -s INT 8 script -qfec "$L/rsv_subscriber_example/r_sv_subscriber_example" /dev/null > "$f" 2>&1 &
  sleep 1; tq "cd /tmp/gtrx; ./r_sv_publisher_example >/dev/null 2>&1 & P=\$!; sleep 4; kill -INT \$P"; wait
  judge "$kind R-SV QNX publisher to Linux subscriber" "$f" "${SV_RULES[@]}"

  # R-SV, Linux publishes, QNX subscribes
  f="$OUT/$kind.rsv.linux-to-qnx.log"
  tq "cd /tmp/gtrx; (./r_sv_subscriber_example > sub.log 2>&1 &); sleep 8; slay -s SIGINT r_sv_subscriber_example; sleep 1; slay -f r_sv_subscriber_example; true" &
  sleep 2; timeout -s INT 4 "$L/rsv_publisher_example/r_sv_publisher_example" >/dev/null 2>&1; wait
  tq "cat /tmp/gtrx/sub.log" > "$f" 2>&1
  judge "$kind R-SV Linux publisher to QNX subscriber" "$f" "${SV_RULES[@]}"

  # R-GOOSE unicast, QNX publishes to the host, Linux subscribes
  f="$OUT/$kind.rgoose.qnx-to-linux.log"
  timeout -s INT 8 script -qfec "$L/r_goose_receiver_example/r_goose_subscriber_example" /dev/null > "$f" 2>&1 &
  sleep 1; tq "cd /tmp/gtrx; ./r_goose_publisher_example $HIP >/dev/null 2>&1 & P=\$!; sleep 4; kill -INT \$P"; wait
  judge "$kind R-GOOSE QNX publisher to Linux subscriber" "$f" "${GOOSE_RULES[@]}"

  # R-GOOSE unicast, Linux publishes to the target, QNX subscribes
  f="$OUT/$kind.rgoose.linux-to-qnx.log"
  tq "cd /tmp/gtrx; (./r_goose_subscriber_example > sub.log 2>&1 &); sleep 8; slay -s SIGINT r_goose_subscriber_example; sleep 1; slay -f r_goose_subscriber_example; true" &
  sleep 2; timeout -s INT 4 "$L/r_goose_publisher_example/r_goose_publisher_example" "$QIP" >/dev/null 2>&1; wait
  tq "cat /tmp/gtrx/sub.log" > "$f" 2>&1
  judge "$kind R-GOOSE Linux publisher to QNX subscriber" "$f" "${GOOSE_RULES[@]}"
done
tq "rm -rf /tmp/gtrx"
printf '%-52s %-5s %s\n' "case" "verdict" "messages received"
while IFS=$'\t' read -r label v n miss; do printf '%-52s %-5s %s%s\n' "$label" "$v" "$n" "${miss:+   missing:$miss}"; done < "$RES"

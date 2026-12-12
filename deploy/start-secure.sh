#!/bin/bash
# Start GridTrip on a target booted with the GridTrip security policy
# (security/gridtrip.policy, docs/SECURITY.md): every process runs under its own security type and a
# user ID of its own, none of them root. Same order and waits as start.sh.
# Usage: deploy/start-secure.sh <ip> [ifname]
# Extra arguments per process: GT_PLANT_ARGS, GT_RELAY_ARGS, GT_BREAKER_ARGS, GT_PANEL_ARGS.
# The panel listens on 127.0.0.1 only (reach it with ssh -L 8080:127.0.0.1:8080 root@<ip>);
# GT_PANEL_BIND=0.0.0.0 opens it to the network.
#
#   process      type            uid:gid
#   gt-plant     gt_plant_t      2010:2010
#   gt-relay     gt_relay_t      2011:2011
#   gt-breaker   gt_breaker_t    2012:2012
#   gt-panel     gt_panel_t      2020:2020
#
# The ssh login (user_root_t) may only start these four types (settypeid in
# the policy). /dev/bpf belongs to io-sock and is opened only for the three
# IED user IDs (an ACL entry each); the panel's user ID gets none.
set -euo pipefail
IP="${1:-}"; IF="${2:-${GT_IF:-vtnet0}}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
source "$ROOT/deploy/common.sh"
need_ip "[ifname]"
qnx "cd $GT_DIR/bin || exit 1
for p in gt-panel gt-breaker gt-relay gt-plant; do slay -f -s TERM \$p >/dev/null 2>&1; done
i=0; while pidin -F '%N' | grep -q '^gt-' && [ \$i -lt 50 ]; do sleep 0.2; i=\$((i+1)); done
setfacl -m u:2010:rw,u:2011:rw,u:2012:rw /dev/bpf || exit 1
mkdir -p $GT_DIR/records $GT_DIR/log
chown 2011:2011 $GT_DIR/records
start() { t=\$1; u=\$2; n=\$3; shift 3; on -T \$t -u \$u:\$u ./\$n \"\$@\" </dev/null >$GT_DIR/log/\$n.out 2>&1 & }
waitdev() { i=0; while [ ! -e \$1 ] && [ \$i -lt 50 ]; do sleep 0.1; i=\$((i+1)); done; [ -e \$1 ] || { echo \"\$1 did not appear\"; cat $GT_DIR/log/*.out; exit 1; }; }
start gt_plant_t 2010 gt-plant -i $IF ${GT_PLANT_ARGS:-};       waitdev /dev/gridtrip/plant
start gt_relay_t 2011 gt-relay -i $IF ${GT_RELAY_ARGS:-};       waitdev /dev/gridtrip/relay
start gt_breaker_t 2012 gt-breaker -i $IF ${GT_BREAKER_ARGS:-}; waitdev /dev/gridtrip/breaker
if [ -x ./gt-panel ]; then start gt_panel_t 2020 gt-panel -a ${GT_PANEL_BIND:-127.0.0.1} ${GT_PANEL_ARGS:-}; fi
sleep 1
pidin -F '%N %b %p %J' | grep 'gt-'
pidin -f an_ | grep 'gt-'
echo started"

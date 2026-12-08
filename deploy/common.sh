# Shared by the deploy scripts. GT_SSH_KEY picks the key (default: ssh's own choice).
GT_DIR=/data/gridtrip
SSH_OPTS=(-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o BatchMode=yes -o ConnectTimeout=8)
if [ -n "${GT_SSH_KEY:-}" ]; then SSH_OPTS+=(-i "$GT_SSH_KEY"); fi
GT_USER="${GT_USER:-root}"
qnx() { ssh "${SSH_OPTS[@]}" "$GT_USER@$IP" "$@"; }
qcp() { scp -q "${SSH_OPTS[@]}" "$@"; }
need_ip() { if [ -z "${IP:-}" ]; then echo "usage: $0 <target ip> $*" >&2; exit 2; fi; }

#!/bin/bash
# Make a new GOOSE authentication key (docs/SECURITY.md, "GOOSE authentication")
# and install it on the target as /data/gridtrip/keys/goose.key, readable only by
# root, plus the relay (2011, 2013) and breaker (2012, 2014) user IDs on a secure image.
# Usage: deploy/goose-key.sh <ip> [key id 0..255, default 1]
# Then start with GT_KEY=1 (deploy/start.sh or deploy/start-secure.sh).
# The key never stays on the host: it is written to the target over ssh only.
set -euo pipefail
IP="${1:-}"; KID="${2:-1}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
source "$ROOT/deploy/common.sh"
need_ip "[key id]"
KEY="$(python3 -c 'import secrets; print(secrets.token_hex(32))')"
printf '# GridTrip GOOSE key: key id, then 32 bytes as hex (HMAC-SHA256-128)\n%s %s\n' "$KID" "$KEY" |
  qnx "umask 077; mkdir -p $GT_DIR/keys && cat > $GT_DIR/keys/goose.key && chmod 700 $GT_DIR/keys && chmod 400 $GT_DIR/keys/goose.key
if command -v setfacl >/dev/null 2>&1; then
setfacl -m u:2011:x,u:2012:x,u:2013:x,u:2014:x $GT_DIR/keys && setfacl -m u:2011:r,u:2012:r,u:2013:r,u:2014:r $GT_DIR/keys/goose.key && echo 'ACL: uid 2011 and 2013 (relays R1 and R2), 2012 and 2014 (breaker IEDs Q1 and Q2) may read it'
else echo 'no setfacl on this image: the key is readable by root only (the processes run as root here)'; fi
ls -l $GT_DIR/keys/goose.key; getfacl $GT_DIR/keys/goose.key 2>/dev/null | grep -v '^#' || true"
unset KEY
echo "key id $KID installed on $IP"

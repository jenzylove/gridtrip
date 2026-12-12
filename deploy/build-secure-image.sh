#!/bin/bash
# Build (and optionally run) a QEMU QNX 8.0 image that boots in secure mode
# with the GridTrip security policy (security/gridtrip.policy, docs/SECURITY.md).
# Usage: deploy/build-secure-image.sh <image dir> [more mkqnximage options]
#   e.g. deploy/build-secure-image.sh ~/qnxvm-sec --cpu=2 --ram=1G \
#          --ssh-ident=$HOME/.ssh/id_ed25519.pub --ip=172.31.2.10 --run=-h
# Then: deploy/install.sh <ip> x86_64 && deploy/start-secure.sh <ip>
# The same options with --secpol=no --policy=none --maxprio=no give the
# normal image back (deploy/start.sh).
set -euo pipefail
DIR="${1:-}"; [ -n "$DIR" ] || { echo "usage: $0 <image dir> [mkqnximage options]" >&2; exit 2; }
shift
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
source "${QNX_SDP:-$HOME/qnx800}/qnxsdp-env.sh" >/dev/null
FORCE=()
if [ ! -e "$DIR/local/options" ]; then FORCE=(--force); fi
mkdir -p "$DIR/local/opt_scripts"
install -m 755 "$ROOT/security/mkqnximage/opt_maxprio" "$DIR/local/opt_scripts/opt_maxprio"
if [ -e "$DIR/local/options" ] && ! grep -q OPT_MAXPRIO "$DIR/local/options"; then
  printf "OPT_MAXPRIO='no'\nDEF_OPT_MAXPRIO='no'\n" >> "$DIR/local/options"
fi
cd "$DIR"
# --clean: mkqnximage does not notice a changed policy file or option script on its own
exec mkqnximage "${FORCE[@]}" --clean --type=qemu --arch=x86_64 --root=yes \
  --secpol=secure --policy="$ROOT/security/gridtrip.policy" --maxprio=40 "$@"

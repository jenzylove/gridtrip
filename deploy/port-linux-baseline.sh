#!/bin/bash
# Linux baseline for the routable port matrix cases that fail on QNX: run R-GOOSE and R-SV
# on a Linux host from the same upstream tree, with the same commands and the same rules
# as deploy/port-matrix.sh, so a failure on QNX can be told apart from a failure of the
# example itself.
#
# Usage: sudo deploy/port-linux-baseline.sh
#   (root, because both R-GOOSE and R-SV bind UDP port 102, as on QNX)
# Env:   GT_UPSTREAM_DIR  tree with build-linux (cmake -S . -B build-linux -DBUILD_EXAMPLES=ON
#                         with mbedtls in third_party, as port/build.sh GT_FULL=1 does)
#        GT_BASELINE_OUT  where logs and verdicts go (default evidence/port/linux-baseline)
# The matrix also adds a no core file rule per example on QNX; Linux has no such rule here.
set -uo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
SRC="${GT_UPSTREAM_DIR:-$HERE/../third_party/libiec61850-full}"
EX="$SRC/build-linux/examples"
OUT="${GT_BASELINE_OUT:-$HERE/../evidence/port/linux-baseline}"
[ -d "$EX" ] || { echo "no Linux build at $EX"; exit 2; }
rm -rf "$OUT"; mkdir -p "$OUT"
CHECKS="$OUT/checks.tsv"; : > "$CHECKS"
PIDS=()

bin() { find "$EX" -type f -name "$1" -perm -u+x | head -1; }
log() { echo "$OUT/$CASE.$1.log"; }
# start <log> <cmd...>: run in the background with a pty so output is line buffered
start() { local l="$1"; shift; script -qfec "$*" /dev/null > "$(log "$l")" 2>&1 & PIDS+=($!); }
# run <log> <seconds> <cmd...>: run in the foreground, SIGINT after the time, as the matrix does
run() { local l="$1" s="$2"; shift 2; timeout -s INT -k 2 "$s" script -qfec "$*" /dev/null > "$(log "$l")" 2>&1; }
stopall() { for p in "${PIDS[@]}"; do pkill -INT -P "$p" 2>/dev/null; kill -INT "$p" 2>/dev/null; done; sleep 1
            for p in "${PIDS[@]}"; do pkill -KILL -P "$p" 2>/dev/null; kill -KILL "$p" 2>/dev/null; done; PIDS=(); }
# rule <example> <log> has|hasre|lacks <pattern>, written before the run, judged after it
RULES=()
rule() { RULES+=("$1"$'\t'"$2"$'\t'"$3"$'\t'"$4"); }
judge() {
  for r in "${RULES[@]}"; do
    IFS=$'\t' read -r ex l kind pat <<< "$r"
    f="$(log "$l")"; ok=0
    case "$kind" in
      has)   grep -aqF -- "$pat" "$f" && ok=1 ;;
      hasre) grep -aqE -- "$pat" "$f" && ok=1 ;;
      lacks) grep -aqF -- "$pat" "$f" || ok=1 ;;
    esac
    printf '%s\t%s\t%s\t%s\t%s\t%s\n' "$ex" "$CASE" "$l" "$kind" "$pat" "$ok" >> "$CHECKS"
  done
  RULES=()
}

# C29 R-GOOSE, the matrix's rules and commands unchanged
CASE=r_goose
P=$(bin r_goose_publisher_example); S=$(bin r_goose_subscriber_example)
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
start recv_uc "$S"; sleep 1
run pub_uc 4 "$P" 127.0.0.1
stopall
start recv_mc "$S"; sleep 1
run pub_mc 4 "$P"
stopall; judge

# C30 R-SV, the matrix's rules and commands unchanged
CASE=r_sv
P=$(bin r_sv_publisher_example); S=$(bin r_sv_subscriber_example)
rule r_sv_publisher_example pub lacks "Failed to create SV publisher"
rule r_sv_publisher_example sub has "svID=("
rule r_sv_subscriber_example sub has "Received SV message:"
rule r_sv_subscriber_example sub hasre "smpCnt: [0-9]+"
rule r_sv_subscriber_example sub hasre "DATA\[0\]: [0-9]"
rule r_sv_subscriber_example sub lacks "Failed to start SV subscriber"
start sub "$S"; sleep 1
run pub 4 "$P"
sleep 0.5
stopall; judge

python3 - "$OUT" <<'PY'
import sys, csv, collections, json
out = sys.argv[1]
c = collections.defaultdict(list)
for ex, case, l, kind, pat, ok in csv.reader(open(out + "/checks.tsv"), delimiter="\t", quoting=csv.QUOTE_NONE):
    c[ex].append((case, l, kind, pat, ok == "1"))
res = {ex: {"pass": all(x[4] for x in v), "rules": len(v), "rules_held": sum(x[4] for x in v),
            "failed_rules": [{"case": x[0], "log": x[1], "rule": x[2], "pattern": x[3]} for x in v if not x[4]]} for ex, v in c.items()}
json.dump(res, open(out + "/summary.json", "w"), indent=1)
for ex, r in sorted(res.items()):
    print("%-32s %s  %d/%d rules" % (ex, "PASS" if r["pass"] else "FAIL", r["rules_held"], r["rules"]))
    for f in r["failed_rules"]:
        print("    rule not held: [%s] %s %s %r" % (f["case"], f["log"], f["rule"], f["pattern"]))
PY

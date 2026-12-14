#!/usr/bin/env python3
"""Fold the raw port runs into the committed evidence files.

Usage: python3 -I tools/port_report.py <matrix default out> <matrix full out> <interop out> <date> [notes file]

Reads summary.json and checks.tsv written by deploy/port-matrix.sh (one folder for
the default build, one for GT_FULL=1) and deploy/port-interop.sh, and writes
evidence/port/<date>-examples-x86_64.json and .txt. Verdicts are copied, never
recomputed or edited here; the text file lists every rule with its result.
"""
import csv
import json
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def rules(out):
    rows = []
    for r in csv.reader(open(Path(out) / "checks.tsv"), delimiter="\t", quoting=csv.QUOTE_NONE):
        rows.append(r)
    return rows


def partners(out):
    p = {}
    for r in csv.reader(open(Path(out) / "partners.tsv"), delimiter="\t", quoting=csv.QUOTE_NONE):
        p.setdefault(r[0], []).append(r[2])
    return p


def main():
    d_out, f_out, i_out, date = sys.argv[1:5]
    notes = Path(sys.argv[5]).read_text() if len(sys.argv) > 5 else ""
    default = json.load(open(Path(d_out) / "summary.json"))
    full = json.load(open(Path(f_out) / "summary.json"))
    interop = json.load(open(Path(i_out) / "summary.json"))
    for b in (default, full):
        for r in b["results"]:
            r.pop("failed_rules", None)
    patches = sorted(p.name[:4] for p in (ROOT / "port" / "patches").glob("*.patch"))
    doc = {"date": date, "target": "QNX 8.0.0 x86_64 in QEMU (KVM), virtio-net vtnet0 on a Linux bridge",
           "upstream": "mz-automation/libiec61850 v1.6.2.1 with port/patches/%s to %s" % (patches[0], patches[-1]),
           "runner": "deploy/port-matrix.sh (rules in the script, written before the first run)",
           "builds": {"default": default, "full": full}, "interop": interop}
    base = ROOT / "evidence" / "port" / ("%s-examples-x86_64" % date)
    base.parent.mkdir(parents=True, exist_ok=True)
    json.dump(doc, open(str(base) + ".json", "w"), indent=1)

    L = []
    L.append("libiec61850 examples on QNX 8.0, port coverage matrix, %s" % date)
    L.append("target: %s" % doc["target"])
    L.append("upstream: %s" % doc["upstream"])
    L.append("runner: %s" % doc["runner"])
    L.append("")
    if notes:
        L.append(notes.rstrip())
        L.append("")
    for key, title, out in (("full", "FULL BUILD (GT_FULL=1: mbedtls 3.6.0 and sqlite added, every example upstream CMake builds)", f_out),
                            ("default", "DEFAULT BUILD (port/build.sh as is)", d_out)):
        b = doc["builds"][key]
        L.append("=" * 78)
        L.append(title)
        L.append("%d of %d examples pass, %d of %d rules held" % (b["examples_pass"], b["examples_built"], b["rules_held"], b["rules"]))
        L.append("=" * 78)
        part = partners(out)
        by = {}
        for ex, case, log, kind, pat, ok in rules(out):
            by.setdefault(ex, []).append((case, log, kind, pat, ok == "1"))
        for r in b["results"]:
            ex = r["example"]
            L.append("%s  %s  (%d/%d rules)" % ("PASS" if r["pass"] else "FAIL", ex, r["rules_held"], r["rules"]))
            for p in part.get(ex, []):
                L.append("    partner: %s" % p)
            for case, log, kind, pat, ok in by.get(ex, []):
                L.append("    [%s] %-6s %s/%s %r" % ("ok" if ok else "NOT", kind, case, log, pat))
        L.append("")
    L.append("=" * 78)
    L.append("INTEROP: Linux clients on the host to QNX example servers across the bridge (deploy/port-interop.sh)")
    L.append("%d of %d Linux client to QNX server pairs pass" % (interop["pairs_pass"], interop["pairs"]))
    L.append("=" * 78)
    for r in interop["results"]:
        L.append("%s  %s  (%d/%d rules)" % ("PASS" if r["pass"] else "FAIL", r["pair"], r["rules_held"], r["rules"]))
    for name, log, kind, pat, ok in csv.reader(open(Path(i_out) / "checks.tsv"), delimiter="\t", quoting=csv.QUOTE_NONE):
        L.append("    [%s] %-5s %s %r   (%s)" % ("ok" if ok == "1" else "NOT", kind, log, pat, name))
    Path(str(base) + ".txt").write_text("\n".join(L) + "\n")
    print("wrote", str(base) + ".json", "and .txt")


if __name__ == "__main__":
    main()

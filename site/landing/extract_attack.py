#!/usr/bin/env python3
"""Cut the recorded attack run and a real relay reading down to what the landing shows.

Reads evidence/security/2026-12-12b-attack.txt (captured on QNX 8.0 by gt-attack and
secpolmonitor) and web/sessions/temp-3ph-2km.json (gt-record), and writes
site/landing/assets/attack.json. Rows, errors, notes and numbers are copied from the
files; the only added words are the plain names for who enforced each refusal,
taken from the evidence's own "enforced by" column.

usage: python site/landing/extract_attack.py   (from the repo root)
"""
import json
import os
import re

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
EV = os.path.join(ROOT, "evidence", "security", "2026-12-12b-attack.txt")
SESS = os.path.join(ROOT, "web", "sessions", "temp-3ph-2km.json")
OUT = os.path.join(ROOT, "site", "landing", "assets", "attack.json")


def who(enf):
    if "gt-relay" in enf:
        return "the relay"
    if "gt-breaker" in enf:
        return "the breaker"
    if "gt-plant" in enf:
        return "the grid model"
    if "io-sock" in enf:
        return "the QNX network stack"
    if "scheduler" in enf:
        return "the QNX scheduler"
    if enf.startswith("kernel"):
        return "the QNX kernel"
    return enf


def table(lines, start):
    """Rows of one gt-attack table starting after the header line at index start."""
    rows, i = [], start
    while i < len(lines) and not re.match(r"^\d+ denied, \d+ allowed", lines[i]):
        m = re.match(r"^(S\d\.\d)\s*\|", lines[i])
        if m:
            cols = [c.strip() for c in lines[i].split("|")]
            rows.append({"id": cols[0], "attack": cols[1], "result": cols[2],
                         "error": "" if cols[3] == "-" else cols[3], "enforced": cols[4],
                         "who": who(cols[4]), "note": cols[5] if len(cols) > 5 else ""})
        i += 1
    return rows, lines[i] if i < len(lines) else ""


def main():
    L = open(EV, encoding="utf-8").read().splitlines()
    find = lambda pat, frm=0: next(i for i in range(frm, len(L)) if re.search(pat, L[i]))

    out = {"source": "evidence/security/2026-12-12b-attack.txt"}
    out["captured"] = L[find(r"^captured ")].strip()
    out["target"] = L[find(r"^QNX ")].strip()
    procs = []
    for l in L[find(r"^processes \(pid"):][1:6]:
        m = re.match(r"\s+\d+ (\S+) uid (\d+) type (\S+)", l)
        if m:
            procs.append({"name": m.group(1), "uid": int(m.group(2)), "type": m.group(3)})
    out["processes"] = procs

    # the panel's own buttons over its HTTP API, refused
    http = []
    for l in L[find(r"^== the panel's own write"):find(r"relay resource manager log")]:
        m = re.match(r'\s+POST (\S+) \{"cmd":"([^"]+)"\} -> .*"message":"([^"]+)"', l)
        if m:
            http.append({"path": m.group(1), "cmd": m.group(2), "answer": m.group(3)})
    out["http"] = http

    # the protection loop under the policy, captured in the same run before the attacks
    i0 = find(r"^== protection loop under the policy")
    trip = next(json.loads(l.strip()) for l in L[i0:] if '"type":"TRIP"' in l)
    ev = [json.loads(l.strip()) for l in L[i0:find(r"^== attacks", i0)] if l.strip().startswith('{"seq"')]
    names = [e["type"] for e in ev]
    out["loop"] = {"fault_cmd": re.search(r'"cmd":"([^"]+)"', L[find(r"POST /api/plant", i0)]).group(1),
                   "fault_answer": re.search(r'"message":"([^"]+)"', L[find(r"POST /api/plant", i0)]).group(1),
                   "trip": {"element": trip["element"], "phase": trip["phase"], "i_a": trip["i_a"], "operate_ms": trip["operate_ms"]},
                   "events": names,
                   "after5s": L[find(r"relay: ar_state=", find(r"5 s later", i0))].strip()}

    # the attacks as the panel, secure mode
    ia = find(r"^--- as the panel: on -T gt_panel_t")
    out["who_line"] = L[ia + 1].strip()
    rows, summary = table(L, ia + 2)
    out["attacks"] = rows
    out["summary"] = summary.strip()
    ir = find(r"^--- starvation test repeated")
    reps, _ = table(L, ir + 1)
    out["starve_repeats"] = [r["note"] for r in reps[:3]]
    ia2 = find(r"^ after the attacks:")
    out["after"] = {"relay": L[ia2 + 1].strip(), "last_trip": L[ia2 + 4].strip()}

    # policy off, the panel as root (normal deployment)
    io = find(r"^--- as the panel runs in the normal deployment")
    off, off_sum = table(L, io + 2)
    out["off"] = {r["id"]: r for r in off}
    out["off_summary"] = off_sum.strip()

    # one real reading of /dev/gridtrip/relay: gt-panel embeds it verbatim as state.relay
    s = json.load(open(SESS, encoding="utf-8"))
    st = next(x for x in s["states"] if x["d"]["relay"]["ar_state"] == "RECLAIM" and x["d"]["plant"]["own_closed"] == 1)
    r = st["d"]["relay"]
    # an excerpt in the device's own key order: whole values, some keys left out
    keep = {"settings": ("pickup50_a", "pickup51_a", "curve", "tms", "shots", "dead_ns"),
            "sv": ("frames", "bpf_received", "bpf_dropped")}
    pick = ("trip", "ar_state", "shot", "lockout", "i_rms", "settings", "trips", "last_trip", "sv")
    ex = {}
    for k, v in r.items():
        if k in pick:
            ex[k] = {kk: vv for kk, vv in v.items() if kk in keep[k]} if k in keep else v
    out["relay_read"] = {"session": s["id"], "recorded_at": s["recorded_at"], "target": s["target"], "excerpt": ex}

    os.makedirs(os.path.dirname(OUT), exist_ok=True)
    with open(OUT, "w", encoding="utf-8") as f:
        json.dump(out, f, indent=1)
    print(out["summary"], "|", out["off_summary"], "|", len(rows), "rows |", out["loop"]["trip"], "|", out["after"])
    print(out["who_line"]); print(out["starve_repeats"])
    for k in ("S3.4", "S2.1", "S4.1", "S1.2"):
        print(k, out["off"][k]["result"], out["off"][k]["note"])


if __name__ == "__main__":
    main()

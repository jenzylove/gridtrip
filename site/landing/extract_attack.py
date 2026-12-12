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
EV = os.path.join(ROOT, "evidence", "security", "2026-12-12-attack-full.txt")      # the whole system, secure mode
EV_OFF = os.path.join(ROOT, "evidence", "security", "2026-12-12b-attack.txt")   # the policy off run
SESS = os.path.join(ROOT, "web", "sessions", "temp-3ph-2km.json")
OUT = os.path.join(ROOT, "site", "landing", "assets", "attack.json")


def who(enf):
    if "gt-relay R2" in enf:
        return "relay R2"
    if "gt-breaker Q2" in enf:
        return "breaker Q2"
    if "devb" in enf:
        return "the file system"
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
    find = lambda pat, frm=0, LL=None: next(i for i in range(frm, len(LL or L)) if re.search(pat, (LL or L)[i]))

    out = {"source": "evidence/security/2026-12-12-attack-full.txt", "source_off": "evidence/security/2026-12-12b-attack.txt"}
    out["captured"] = L[find(r"^captured ")].strip()
    out["target"] = L[find(r"^QNX ")].strip()

    # the attacks as the panel, whole system in secure mode
    ia = find(r"^--- as the panel: on -T gt_panel_t")
    out["who_line"] = L[ia + 1].strip()
    rows, summary = table(L, ia + 2)
    out["attacks"] = rows
    out["summary"] = summary.strip()
    ir = find(r"^--- starvation test repeated")
    reps, _ = table(L, ir + 1)
    out["starve_repeats"] = [r["note"] for r in reps[:3]]

    # the protection loop checks run under the same policy in the same session, before the attacks
    i1 = find(r"^== loop check 1")
    t1 = next(json.loads(l.strip()) for l in L[i1:] if '"type":"TRIP"' in l)
    i2 = find(r"^== loop check 2")
    rb = L[find(r"^\s+relay-b: ", find(r"6 s later", i2))]
    out["loops"] = {
        "coordination": {"title": L[i1].strip("= "), "r2_operate_ms": t1["operate_ms"],
                         "plant_after": L[find(r"^\s+plant: ", find(r"6 s later", i1))].strip()},
        "standby": {"title": L[i2].strip("= "), "relay_b_after": rb.strip(),
                    "operate_ms": float(re.search(r"last_trip=\S+ operate_ms=([\d.]+)", rb).group(1)),
                    "takeovers": int(re.search(r"takeovers=(\d+)", rb).group(1))},
    }

    # policy off, the panel as root (normal deployment), from the 12b run
    L2 = open(EV_OFF, encoding="utf-8").read().splitlines()
    io = next(i for i in range(len(L2)) if re.search(r"^--- as the panel runs in the normal deployment", L2[i]))
    off, off_sum = table(L2, io + 2)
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
    print(out["summary"], "|", out["off_summary"], "|", len(rows), "rows |", json.dumps(out["loops"]))
    print(out["who_line"]); print(out["starve_repeats"])
    for k in ("S3.4", "S2.1", "S4.1", "S1.2"):
        print(k, out["off"][k]["result"], out["off"][k]["note"])


if __name__ == "__main__":
    main()

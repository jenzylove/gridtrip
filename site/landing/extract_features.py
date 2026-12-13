#!/usr/bin/env python3
"""Cut the standby, coordination and signed GOOSE runs down to what the landing draws.

Reads sessions recorded by tools/gt-record (each carries where it was recorded) (web/sessions/standby-kill.json,
coord-beyond-q2.json, coord-q2-jammed.json, goose-attack.json) and the standby evidence
(evidence/live/2026-12-12-standby.json), and writes site/landing/assets/features.json.
Times are copied from the recorded events (model time on the relays' sample clock,
measured from the fault); nothing is generated.

usage: python site/landing/extract_features.py   (from the repo root)
"""
import json
import os
import re

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SESS = os.path.join(ROOT, "web", "sessions")
OUT = os.path.join(ROOT, "site", "landing", "assets", "features.json")


def load(name):
    with open(os.path.join(SESS, name + ".json"), encoding="utf-8") as f:
        return json.load(f)


def events(s, after_t):
    """Events recorded after session time after_t (earlier lines are the relays' backlog)."""
    out, seen = [], set()
    for e in s["events"]:
        if e["t"] < after_t:
            continue
        j = json.loads(e["line"])
        if j["type"] in ("SV_VALID", "SV_INVALID", "DROPOUT", "RECORD"):
            continue
        # the source: tagged by the recorder's side stream, or by gt-panel inside the line (it merges R2's
        # and relay b's streams); the same event can arrive both ways, so it is kept once
        j["src"] = e.get("src") or j.get("src") or "a"
        key = (j["src"], j.get("seq"), j["type"], j.get("t_ns"))
        if key in seen:
            continue
        seen.add(key)
        out.append(j)
    return out


def standby():
    s = load("standby-kill")
    st = s["steps"][0]
    kill_ms = float(re.search(r"gt-failover -d (\d+)", st["cmd"]).group(1))
    ans = json.loads(st["answer"])
    ev = events(s, st["t"])
    trip = next(e for e in ev if e["type"] == "TRIP")
    t0 = trip["t_fault_ns"]
    src = trip["src"]
    rel = lambda e: round((e["t_ns"] - t0) / 1e6, 2)
    mine = [e for e in ev if e["src"] == src and e["t_ns"] >= t0]
    first = lambda k: next(rel(e) for e in mine if e["type"] == k)
    ev_ok = json.load(open(os.path.join(ROOT, "evidence", "live", "2026-12-12-standby.json"), encoding="utf-8"))
    runs = [{"kill": r["kill"], "operate_ms": r["operate_ms"], "tripped_by": r["tripped_by"]} for r in ev_ok["runs"]]
    return {
        "session": s["id"], "recorded_at": s["recorded_at"], "target": s["target"],
        "kill_ms": kill_ms, "tripped_by": src,
        "kill_to_goose_us_emulated": ans["kill_to_goose_us"], "reason": ans["reason"],
        "trip_ms": trip["operate_ms"], "open_ms": first("BREAKER_OPEN"), "cleared_ms": first("FAULT_CLEARED"),
        "reclose_ms": first("RECLOSE"), "closed_ms": first("BREAKER_CLOSED"),
        "evidence_runs": runs,
    }


def coord(name, jam):
    s = load(name)
    fault_step = next(x for x in s["steps"] if x["cmd"].startswith("fault"))
    ev = events(s, fault_step["t"])
    trips = [e for e in ev if e["type"] == "TRIP"]
    t0 = trips[0]["t_fault_ns"]
    rel = lambda e: round((e["t_ns"] - t0) / 1e6, 2)
    out = {"session": s["id"], "recorded_at": s["recorded_at"], "target": s["target"], "fault": fault_step["say"], "jammed": jam}
    for e in trips:
        key = "r2" if e["src"] == "2" else "r1"
        out[key + "_trip_ms"] = e["operate_ms"]
    for e in ev:
        if e["type"] == "BREAKER_OPEN" and e["t_ns"] >= t0:
            key = "q2" if e["src"] == "2" else "q1"
            out.setdefault(key + "_open_ms", rel(e))
    out["r1_picked_up"] = any(e["type"] == "PICKUP" and e["src"] == "a" for e in ev)
    if "r1_trip_ms" in out and "r2_trip_ms" in out:
        out["margin_ms"] = round(out["r1_trip_ms"] - out["r2_trip_ms"], 2)
    return out


def goose():
    s = load("goose-attack")
    rows = []
    for st in s["steps"]:
        m = re.match(r"(A\d|--) (.+?) (REFUSED|WORKED): (.+?); breaker counters moved: (\{.*\})", st.get("say", ""))
        if not m:
            continue
        counters = json.loads(m.group(5).replace("'", '"'))
        rows.append({"id": m.group(1), "what": m.group(2), "verdict": m.group(3), "result": m.group(4), "counters": counters})
    return {"session": s["id"], "recorded_at": s["recorded_at"], "target": s["target"], "rows": rows}


if __name__ == "__main__":
    out = {"source": "web/sessions (gt-record, QNX 8.0 x86_64 under QEMU) and evidence/live/2026-12-12-standby.json",
           "standby": standby(), "coord": {"beyond": coord("coord-beyond-q2", False), "jammed": coord("coord-q2-jammed", True)},
           "goose": goose()}
    with open(OUT, "w", encoding="utf-8") as f:
        json.dump(out, f, indent=1)
    print(json.dumps({k: v for k, v in out["standby"].items() if k != "evidence_runs"}))
    print(json.dumps(out["coord"]))
    for r in out["goose"]["rows"]:
        print(r)
    print(os.path.getsize(OUT), "bytes")

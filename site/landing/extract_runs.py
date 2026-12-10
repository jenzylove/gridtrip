#!/usr/bin/env python3
"""Cut the two recorded QNX runs the landing page animates down to what it draws.

Reads web/sessions/temp-3ph-2km.json and web/sessions/perm-bc-6km.json (recorded
by tools/gt-record from GridTrip running on QNX 8.0) and writes
site/landing/assets/runs.json. Every value is copied or re-timed from the
recording; nothing is generated.

usage: python site/landing/extract_runs.py   (from the repo root)
"""
import json
import os

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SESS = os.path.join(ROOT, "web", "sessions")
OUT = os.path.join(ROOT, "site", "landing", "assets", "runs.json")


def load(name):
    with open(os.path.join(SESS, name + ".json"), encoding="utf-8") as f:
        return json.load(f)


def events_after(s, seq_floor):
    out = []
    for e in s["events"]:
        j = json.loads(e["line"])
        if j.get("seq", 0) <= seq_floor or j["type"] in ("SV_VALID", "SV_INVALID"):
            continue
        out.append(j)
    return out


def first_fault_trip(evs):
    return next(e for e in evs if e["type"] == "TRIP")


def hero():
    s = load("temp-3ph-2km")
    # events before the recorded fault are history replayed from the relay's buffer
    floor = max(json.loads(e["line"])["seq"] for e in s["events"] if e["t"] < s["steps"][0]["t"])
    evs = events_after(s, floor)
    trip = first_fault_trip(evs)
    t0 = trip["t_fault_ns"]
    rel = lambda e: round((e["t_ns"] - t0) / 1e6, 2)
    marks = {}
    for e in evs:
        k = e["type"]
        if k in ("TRIP", "BREAKER_OPEN", "FAULT_CLEARED", "RECLOSE", "BREAKER_CLOSED", "RECLAIM_OK") and k not in marks:
            marks[k] = rel(e)
    rec_name = next(e["name"] for e in evs if e["type"] == "RECORD")
    r = s["records"][rec_name]["data"]
    # the record is triggered at the trip; the fault started operate_ms earlier
    fault_in_rec_ms = r["trigger_us"] / 1000 - trip["operate_ms"]
    n = int(0.200 * r["fs"])  # first 200 ms: load, fault, interruption, dead line
    states = s["states"]
    before = states[0]["d"]["relay"]["i_rms"]
    after = next(x["d"]["relay"]["i_rms"] for x in states if x["d"]["relay"]["ar_state"] == "RECLAIM" and x["d"]["plant"]["own_closed"] == 1)
    return {
        "id": s["id"], "title": s["title"], "recorded_at": s["recorded_at"], "target": s["target"],
        "fault": s["steps"][0]["say"],
        "trip": {"element": trip["element"], "phase": trip["phase"], "operate_ms": trip["operate_ms"], "pickup_a": trip["i_a"]},
        "marks_ms": marks,
        "dead_ms": round(marks["RECLOSE"] - marks["FAULT_CLEARED"], 2),
        "load_before_a": before, "load_after_a": after,
        "wave": {
            "record": rec_name, "fs": r["fs"], "fault_at_ms": fault_in_rec_ms,
            "ia": [round(v) for v in r["ia"][:n]], "ib": [round(v) for v in r["ib"][:n]], "ic": [round(v) for v in r["ic"][:n]],
            "brk": r["brk"][:n], "trip": r["trip"][:n],
        },
    }


def lockout():
    s = load("perm-bc-6km")
    floor = max(json.loads(e["line"])["seq"] for e in s["events"] if e["t"] < s["steps"][0]["t"])
    evs = events_after(s, floor)
    t0 = first_fault_trip(evs)["t_fault_ns"]
    rel = lambda ns: round((ns - t0) / 1e6, 2)
    keep = ("TRIP", "BREAKER_OPEN", "RECLOSE", "BREAKER_CLOSED", "LOCKOUT", "RESET", "OPERATOR")
    marks = [{"t": rel(e["t_ns"]), "type": e["type"], **({"element": e["element"]} if e.get("element") else {})} for e in evs if e["type"] in keep]
    pts = []
    for x in s["states"]:
        rl = x["d"]["relay"]
        t = rel(rl["t_ns"])
        if t < -1500:
            continue
        pts.append([t, *[round(v, 1) for v in rl["i_rms"]], rl["breaker"]["own_closed"], rl["ar_state"]])
    steps = [{"t_ns_rel": None, "say": st["say"], "cmd": st["cmd"]} for st in s["steps"]]
    # place the operator steps on the relay clock: the first state recorded after each step
    for st, raw in zip(steps, s["steps"]):
        nxt = next((x for x in s["states"] if x["t"] >= raw["t"]), None)
        st["t_ns_rel"] = rel(nxt["d"]["relay"]["t_ns"]) if nxt else None
    return {"id": s["id"], "title": s["title"], "recorded_at": s["recorded_at"], "target": s["target"],
            "fault": s["steps"][0]["say"], "marks": marks, "points": pts, "steps": steps,
            "dead_ns": s["states"][0]["d"]["relay"]["settings"]["dead_ns"][:2],
            "shots": s["states"][0]["d"]["relay"]["settings"]["shots"]}


if __name__ == "__main__":
    out = {"source": "web/sessions (gt-record, QNX 8.0 x86_64 under QEMU)", "hero": hero(), "lockout": lockout()}
    os.makedirs(os.path.dirname(OUT), exist_ok=True)
    with open(OUT, "w", encoding="utf-8") as f:
        json.dump(out, f, separators=(",", ":"))
    h = out["hero"]
    print("hero", h["trip"], h["marks_ms"], h["dead_ms"], h["load_before_a"], h["load_after_a"], h["wave"]["fault_at_ms"])
    l = out["lockout"]
    print("lockout", l["marks"], len(l["points"]), l["steps"], l["dead_ns"], l["shots"])
    print(os.path.getsize(OUT), "bytes")
